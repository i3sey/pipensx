#include "nim_server.h"
#include "config.h"
#include "gcm_arm64.h"
#include "pkg_stream.h"
#include "torrserver_client.h"
#include "log.h"
#include "mirror_crt_bin.h"
#include "mirror_key_bin.h"

#include <switch.h>
#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

extern bool sys_bgtc_is_half_awake(bool *valid_out);

#ifndef PIPENSX_VERSION
#define PIPENSX_VERSION "dev"
#endif

#define MAX_SESSIONS 4

typedef struct {
    bool valid;
    int refcount;
    uint64_t last_used;
    PkgSession sess;
} SessionSlot;

static SessionSlot g_sessions[MAX_SESSIONS];
static uint64_t g_session_seq = 0;
static Mutex g_sess_mutex;
static Mutex g_drbg_mutex;
static Mutex g_stat_mutex;
static Mutex g_ncz_mutex;
static Mutex g_cfg_mutex;
static Mutex g_404_mutex;
static TsConfig g_cached_cfg;
static bool g_cfg_loaded = false;
static uint64_t g_404_last_log_tick = 0;
static uint32_t g_404_suppressed = 0;
static int g_active_streams = 0;
static char g_active_tid[17] = {0};
static _Atomic uint64_t g_active_bytes = 0;
static uint64_t g_active_total = 0;

static void reload_cached_config(TsConfig *out) {
    TsConfig fresh;
    ts_config_load(&fresh);
    gcm_arm64_set_enabled(fresh.gcm_ce);
    mutexLock(&g_cfg_mutex);
    g_cached_cfg = fresh;
    g_cfg_loaded = true;
    mutexUnlock(&g_cfg_mutex);
    if (out) *out = fresh;
}

static void get_cached_config(TsConfig *out) {
    mutexLock(&g_cfg_mutex);
    if (g_cfg_loaded) {
        *out = g_cached_cfg;
        mutexUnlock(&g_cfg_mutex);
        return;
    }
    mutexUnlock(&g_cfg_mutex);
    reload_cached_config(out);
}

static bool is_noisy_hos_path(const char *path) {
    if (!path) return false;
    return strstr(path, "nx_news") != NULL ||
           strstr(path, "penne_id") != NULL ||
           strstr(path, "elicense") != NULL ||
           strstr(path, "/v1/topics") != NULL ||
           strstr(path, "/v2/topics") != NULL ||
           strstr(path, "/v1/messages") != NULL ||
           strstr(path, "/v1/announcements") != NULL ||
           strstr(path, "/v1/reports") != NULL ||
           strstr(path, "/v1/events") != NULL ||
           strstr(path, "/v1/notifications") != NULL ||
           strstr(path, "/v1/users/") != NULL ||
           strstr(path, "/v2/users/") != NULL ||
           strstr(path, "/v3/users/") != NULL;
}

static void log_unhandled_404(const char *method, const char *path) {
    const bool noisy = is_noisy_hos_path(path);
    const uint64_t interval_ns = noisy ? 30000000000ULL : 10000000000ULL;
    uint64_t now = armGetSystemTick();
    bool should_log = false;
    uint32_t suppressed = 0;

    mutexLock(&g_404_mutex);
    if (g_404_last_log_tick == 0 ||
        armTicksToNs(now - g_404_last_log_tick) >= interval_ns) {
        should_log = true;
        suppressed = g_404_suppressed;
        g_404_suppressed = 0;
        g_404_last_log_tick = now;
    } else {
        g_404_suppressed++;
    }
    mutexUnlock(&g_404_mutex);

    if (should_log) {
        if (suppressed > 0) {
            sys_log("[nim] 404 unhandled: %s %s (+%u suppressed)\n",
                    method, path, suppressed);
        } else {
            sys_log("[nim] 404 unhandled: %s %s\n", method, path);
        }
    }
}

static int safe_drbg_random(void *p_rng, unsigned char *output, size_t output_len) {
    mutexLock(&g_drbg_mutex);
    int r = mbedtls_ctr_drbg_random(p_rng, output, output_len);
    mutexUnlock(&g_drbg_mutex);
    return r;
}

typedef struct {
    mbedtls_net_context *net;
    uint64_t send_ticks;
    uint64_t send_calls;
    uint64_t send_slow;
    uint64_t stream_bytes;
    uint64_t win_start_tick;
    uint64_t win_start_bytes;
    uint32_t win_slow_calls;
    uint32_t consec_slow;
    bool is_solid_ncz;
    bool in_stream;
    bool log_errors;
    bool startup_grace;
    bool stalled;
    int slow_log_left;
} NetBioCtx;

typedef struct {
    mbedtls_ssl_context *ssl;
    NetBioCtx *nb;
    const TsConfig *cfg;
    int32_t yield_override;
    bool track_active;
    uint8_t stage[16384];
    size_t stage_len;
} SslWriteCtx;

static int timed_net_send(void *ctx, const unsigned char *buf, size_t len) {
    NetBioCtx *nb = (NetBioCtx *)ctx;
    if (nb->stalled) {
        // Avoid spending another SO_SNDTIMEO waiting on an already-tripped
        // mbedtls_ssl_write retry after a partial socket send.
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    uint64_t t0 = armGetSystemTick();
    errno = 0;
    int r = mbedtls_net_send(nb->net, buf, len);
    int saved_errno = errno;
    uint64_t now = armGetSystemTick();
    uint64_t dt = now - t0;
    nb->send_ticks += dt;
    nb->send_calls++;
    if (r > 0) {
        nb->stream_bytes += (uint64_t)r;
    } else if (nb->in_stream && r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        // SO_SNDTIMEO expired during streaming: abort so nim reconnects with
        // HTTP 206 Range instead of blocking indefinitely on persist timer.
        nb->stalled = true;
        sys_log("[lo-watchdog] SO_SNDTIMEO on stream (calls=%llu bytes=%llu), resetting socket for nim Range retry\n",
                (unsigned long long)nb->send_calls,
                (unsigned long long)nb->stream_bytes);
        return MBEDTLS_ERR_NET_SEND_FAILED;
    } else if ((nb->in_stream || nb->log_errors) && r <= 0) {
        sys_log("[net-send-err] len=%zu r=%d errno=%d bytes=%llu calls=%llu\n",
                len, r, saved_errno,
                (unsigned long long)nb->stream_bytes,
                (unsigned long long)nb->send_calls);
    }

    uint64_t dt_ms = armTicksToNs(dt) / 1000000ULL;
    if (dt_ms >= 50) {
        nb->send_slow++;
        nb->consec_slow++;
        nb->win_slow_calls++;
        if (nb->slow_log_left > 0) {
            nb->slow_log_left--;
            sys_log("[net-send-slow] len=%zu r=%d dt=%llums errno=%d call#%llu consec=%u\n",
                    len, r, (unsigned long long)dt_ms, saved_errno,
                    (unsigned long long)nb->send_calls, nb->consec_slow);
        }
        if (nb->in_stream && !nb->stalled) {
            // Do not reset on a single slow send that succeeded (r > 0): raw NCA
            // streams on HOS lo0 routinely hit one ~4.9s TCPTV_PERSMIN wake-up
            // when SO_SNDBUF first fills, then stream at full speed (>2 MB/s).
            // Resetting on consec_slow == 1 causes a 44 KB/s Range-retry loop.
            if (dt_ms >= 4500 && nb->consec_slow >= 3) {
                nb->stalled = true;
                sys_log("[lo-watchdog] repeated persist stall (dt=%llums consec=%u bytes=%llu calls=%llu), resetting socket\n",
                        (unsigned long long)dt_ms, nb->consec_slow,
                        (unsigned long long)nb->stream_bytes,
                        (unsigned long long)nb->send_calls);
            } else if (dt_ms >= 250 && nb->consec_slow >= 16) {
                nb->stalled = true;
                sys_log("[lo-watchdog] detected lo0 stall (consec=%u calls=%llu), resetting socket for nim Range retry\n",
                        nb->consec_slow, (unsigned long long)nb->send_calls);
            }
        }
    } else {
        nb->consec_slow = 0;
    }

    // Rate-based rolling window (only abort near-dead links < 64 KB/s over >= 3s).
    // Skip for solid NCZ: HOS legitimately throttles background downloads (~38 KB/s)
    // while a game is running, and resetting a solid NCZ forces a full rewind from byte 0.
    if (nb->in_stream && !nb->stalled && !nb->is_solid_ncz && nb->win_start_tick != 0) {
        uint64_t win_dt_ms = armTicksToNs(now - nb->win_start_tick) / 1000000ULL;
        if (win_dt_ms >= 3000) {
            uint64_t win_bytes = nb->stream_bytes - nb->win_start_bytes;
            uint64_t bps = (win_bytes * 1000ULL) / win_dt_ms;
            if (nb->win_slow_calls >= 12 && bps < 64 * 1024) {
                nb->stalled = true;
                sys_log("[lo-watchdog] low-rate stall (%lluKB/s, slow=%u in %llums, calls=%llu), resetting socket\n",
                        (unsigned long long)(bps / 1024ULL), nb->win_slow_calls,
                        (unsigned long long)win_dt_ms,
                        (unsigned long long)nb->send_calls);
            }
            nb->win_start_tick = now;
            nb->win_start_bytes = nb->stream_bytes;
            nb->win_slow_calls = 0;
        }
    }
    return r;
}

static int net_bio_recv(void *ctx, unsigned char *buf, size_t len) {
    NetBioCtx *nb = (NetBioCtx *)ctx;
    return mbedtls_net_recv(nb->net, buf, len);
}

// Emit TLS records of <= cfg->tls_chunk (default 4096 B) so no record
// exceeds lo0 MSS (16332 B) and splits into a runt segment.
static bool ssl_write_chunked(mbedtls_ssl_context *ssl, NetBioCtx *nb,
                              const uint8_t *buf, size_t len,
                              uint32_t chunk_sz, int32_t yield_us) {
    if (chunk_sz < 512 || chunk_sz > 16384) chunk_sz = 4096;
    size_t sent = 0;
    while (sent < len) {
        if (nb && nb->stalled) return false;
        size_t rem = len - sent;
        size_t step = rem < chunk_sz ? rem : chunk_sz;
        int r = mbedtls_ssl_write(ssl, buf + sent, step);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (nb && nb->stalled) return false;
            continue;
        }
        if (r <= 0) return false;
        sent += (size_t)r;
        if (yield_us < 0) {
            svcSleepThread(0);
        } else if (yield_us > 0) {
            svcSleepThread((u64)yield_us * 1000ULL);
        }
    }
    return true;
}

static bool nca_ssl_write_cb(const uint8_t *data, size_t len, void *ctx) {
    SslWriteCtx *wc = (SslWriteCtx *)ctx;
    if (wc->nb && wc->nb->stalled) return false;
    uint32_t chunk_sz = wc->cfg->tls_chunk;
    if (chunk_sz < 512 || chunk_sz > sizeof(wc->stage)) chunk_sz = 4096;
    int32_t yld = wc->yield_override ? wc->yield_override : wc->cfg->yield_us;

    // Coalesce unaligned incoming slices so every TLS record is exact tls_chunk bytes.
    size_t pos = 0;
    while (pos < len) {
        if (wc->nb && wc->nb->stalled) return false;
        if (wc->stage_len == 0 && (len - pos) >= chunk_sz) {
            if (!ssl_write_chunked(wc->ssl, wc->nb, data + pos, chunk_sz, chunk_sz, yld)) {
                return false;
            }
            if (wc->track_active)
                atomic_fetch_add_explicit(&g_active_bytes, chunk_sz, memory_order_relaxed);
            pos += chunk_sz;
        } else {
            size_t need = chunk_sz - wc->stage_len;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(wc->stage + wc->stage_len, data + pos, take);
            wc->stage_len += take;
            pos += take;
            if (wc->stage_len == chunk_sz) {
                if (!ssl_write_chunked(wc->ssl, wc->nb, wc->stage, chunk_sz, chunk_sz, yld)) {
                    return false;
                }
                if (wc->track_active)
                    atomic_fetch_add_explicit(&g_active_bytes, chunk_sz, memory_order_relaxed);
                wc->stage_len = 0;
            }
        }
    }
    return !(wc->nb && wc->nb->stalled);
}

static bool nca_ssl_flush(SslWriteCtx *wc) {
    if (wc->stage_len == 0) return true;
    if (wc->nb && wc->nb->stalled) return false;
    int32_t yld = wc->yield_override ? wc->yield_override : wc->cfg->yield_us;
    bool ok = ssl_write_chunked(wc->ssl, wc->nb, wc->stage, wc->stage_len,
                                wc->cfg->tls_chunk, yld);
    if (ok) {
        if (wc->track_active)
            atomic_fetch_add_explicit(&g_active_bytes, wc->stage_len, memory_order_relaxed);
        wc->stage_len = 0;
    }
    return ok;
}

typedef struct {
    mbedtls_ssl_context *ssl; // non-NULL for TLS (:443)
    int fd;                   // >= 0 for plaintext loopback (:4155)
} HttpConn;

static bool plain_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t r = send(fd, buf + sent, len - sent, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        sent += (size_t)r;
    }
    return true;
}

static bool conn_write(const HttpConn *conn, const uint8_t *buf, size_t len) {
    if (conn->ssl) {
        return ssl_write_chunked(conn->ssl, NULL, buf, len, 4096, 0);
    }
    return plain_write_all(conn->fd, buf, len);
}

static int conn_read(const HttpConn *conn, unsigned char *buf, size_t len) {
    if (conn->ssl) {
        return mbedtls_ssl_read(conn->ssl, buf, len);
    }
    ssize_t r = recv(conn->fd, buf, len, 0);
    if (r < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return MBEDTLS_ERR_SSL_WANT_READ;
        return -1;
    }
    return (int)r;
}

static void conn_send_http_resp(const HttpConn *conn, int status,
                                const char *status_text, const char *ctype,
                                const char *extra_hdrs, const uint8_t *body,
                                size_t body_len, bool is_head) {
    char hdr[1024];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "%s"
                     "\r\n",
                     status, status_text, ctype ? ctype : "application/octet-stream",
                     body_len, extra_hdrs ? extra_hdrs : "");
    if (n > 0) conn_write(conn, (const uint8_t *)hdr, (size_t)n);
    if (!is_head && body && body_len > 0) {
        conn_write(conn, body, body_len);
    }
}

static void conn_send_json(const HttpConn *conn, int status,
                           const char *json, bool is_head) {
    conn_send_http_resp(conn, status, status == 200 ? "OK" : "Error",
                        "application/json", "ETag: \"v1\"\r\n",
                        (const uint8_t *)json, strlen(json), is_head);
}

static void send_http_resp(mbedtls_ssl_context *ssl, int status,
                           const char *status_text, const char *ctype,
                           const char *extra_hdrs, const uint8_t *body,
                           size_t body_len, bool is_head) {
    HttpConn conn = { .ssl = ssl, .fd = -1 };
    conn_send_http_resp(&conn, status, status_text, ctype,
                        extra_hdrs, body, body_len, is_head);
}

static void send_json(mbedtls_ssl_context *ssl, int status, const char *json, bool is_head) {
    HttpConn conn = { .ssl = ssl, .fd = -1 };
    conn_send_json(&conn, status, json, is_head);
}

static bool is_hex16(const char *s) {
    for (int i = 0; i < 16; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool is_hex32(const char *s) {
    for (int i = 0; i < 32; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static SessionSlot *acquire_session(const TsConfig *cfg, const char *tid_hex) {
    TsTitleEntry entry;
    if (!ts_find_title(cfg, tid_hex, &entry)) {
        sys_log("[nim] no TorrServer title found for %s\n", tid_hex);
        return NULL;
    }

    mutexLock(&g_sess_mutex);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].valid &&
            strcasecmp(g_sessions[i].sess.title.title_id, entry.title_id) == 0 &&
            g_sessions[i].sess.title.version == entry.version &&
            strcasecmp(g_sessions[i].sess.title.hash, entry.hash) == 0 &&
            g_sessions[i].sess.title.file_id == entry.file_id &&
            !strcmp(g_sessions[i].sess.title.direct_url, entry.direct_url)) {
            g_sessions[i].refcount++;
            g_sessions[i].last_used = ++g_session_seq;
            mutexUnlock(&g_sess_mutex);
            return &g_sessions[i];
        }
    }
    mutexUnlock(&g_sess_mutex);

    PkgSession tmp;
    if (!pkg_session_open(&tmp, cfg, &entry)) {
        return NULL;
    }

    mutexLock(&g_sess_mutex);
    // Check if another worker opened the same title while we were fetching PFS0/CNMT
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].valid &&
            strcasecmp(g_sessions[i].sess.title.title_id, entry.title_id) == 0 &&
            g_sessions[i].sess.title.version == entry.version &&
            strcasecmp(g_sessions[i].sess.title.hash, entry.hash) == 0 &&
            g_sessions[i].sess.title.file_id == entry.file_id &&
            !strcmp(g_sessions[i].sess.title.direct_url, entry.direct_url)) {
            g_sessions[i].refcount++;
            g_sessions[i].last_used = ++g_session_seq;
            mutexUnlock(&g_sess_mutex);
            pkg_session_close(&tmp);
            return &g_sessions[i];
        }
    }

    int victim = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!g_sessions[i].valid) {
            victim = i;
            break;
        }
    }
    if (victim < 0) {
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < MAX_SESSIONS; i++) {
            if (g_sessions[i].refcount == 0 && g_sessions[i].last_used < oldest) {
                oldest = g_sessions[i].last_used;
                victim = i;
            }
        }
    }
    if (victim < 0) {
        mutexUnlock(&g_sess_mutex);
        sys_log("[nim] all %d session slots busy, cannot open %s\n", MAX_SESSIONS, entry.title_id);
        pkg_session_close(&tmp);
        return NULL;
    }

    if (g_sessions[victim].valid) {
        pkg_session_close(&g_sessions[victim].sess);
    }
    g_sessions[victim].sess = tmp;
    g_sessions[victim].valid = true;
    g_sessions[victim].refcount = 1;
    g_sessions[victim].last_used = ++g_session_seq;
    mutexUnlock(&g_sess_mutex);
    return &g_sessions[victim];
}

static void release_session(SessionSlot *slot) {
    if (!slot) return;
    mutexLock(&g_sess_mutex);
    if (slot->refcount > 0) slot->refcount--;
    mutexUnlock(&g_sess_mutex);
}

static void invalidate_sessions(const char *tid_hex, bool match_family) {
    if (!tid_hex || strlen(tid_hex) != 16) return;
    mutexLock(&g_sess_mutex);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!g_sessions[i].valid || g_sessions[i].refcount != 0) continue;
        const char *cmp = match_family ? g_sessions[i].sess.title.base_tid
                                       : g_sessions[i].sess.title.title_id;
        if (strcasecmp(cmp, tid_hex) == 0) {
            pkg_session_close(&g_sessions[i].sess);
            g_sessions[i].valid = false;
        }
    }
    mutexUnlock(&g_sess_mutex);
}

static void json_escape(const char *src, char *dst, size_t dst_sz) {
    size_t o = 0;
    for (size_t i = 0; src && src[i] && o + 2 < dst_sz; i++) {
        char c = src[i];
        if (c == '"' || c == '\\') {
            if (o + 3 >= dst_sz) break;
            dst[o++] = '\\';
            dst[o++] = c;
        } else if ((unsigned char)c >= 0x20) {
            dst[o++] = c;
        }
    }
    if (dst_sz > 0) dst[o] = '\0';
}

static bool json_get_string(const char *body, const char *key, char *out, size_t out_sz) {
    if (!body || !key || !out || out_sz == 0) return false;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return false;
    p++;
    size_t o = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) c = *p++;
        if (o + 1 < out_sz) out[o++] = c;
    }
    out[o] = '\0';
    return *p == '"';
}

static bool json_get_u64(const char *body, const char *key, uint64_t *out) {
    if (!body || !key || !out) return false;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!isdigit((unsigned char)*p)) return false;
    *out = strtoull(p, NULL, 10);
    return true;
}

static bool json_get_bool(const char *body, const char *key, bool def_val) {
    if (!body || !key) return def_val;
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(body, pat);
    if (!p) return def_val;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return def_val;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (strncmp(p, "true", 4) == 0 || *p == '1') return true;
    if (strncmp(p, "false", 5) == 0 || *p == '0') return false;
    return def_val;
}

static void send_pipensx_status(const HttpConn *conn, const TsConfig *cfg, bool is_head) {
    bool ts_ok = false;
    char ts_ver[64] = {0};
    ts_get_last_echo(&ts_ok, ts_ver, sizeof(ts_ver));

    size_t idx_cnt = 0, pin_cnt = 0;
    ts_get_counts(&idx_cnt, &pin_cnt);

    int active_streams = 0;
    char active_tid[17] = {0};
    uint64_t active_bytes = 0, active_total = 0;
    mutexLock(&g_stat_mutex);
    active_streams = g_active_streams;
    snprintf(active_tid, sizeof(active_tid), "%s", g_active_tid);
    active_bytes = atomic_load_explicit(&g_active_bytes, memory_order_relaxed);
    active_total = g_active_total;
    mutexUnlock(&g_stat_mutex);

    PkgStreamProgress prog;
    memset(&prog, 0, sizeof(prog));
    if (active_streams > 0) {
        pkg_stream_get_progress(&prog);
    }
    const char *phase_str = "idle";
    if (active_streams > 0) {
        switch (prog.phase) {
        case PKG_PHASE_FAST_FORWARD: phase_str = "fast_forward"; break;
        case PKG_PHASE_RECONNECTING: phase_str = "reconnecting"; break;
        case PKG_PHASE_STREAMING:
        default:                     phase_str = "streaming"; break;
        }
    }

    char url_esc[320] = {0}, ver_esc[96] = {0};
    json_escape(cfg->url, url_esc, sizeof(url_esc));
    json_escape(ts_ver, ver_esc, sizeof(ver_esc));

    char out[1280];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"name\":\"pipensx-native-sysmodule\","
             "\"version\":\"%s\",\"protocol\":2,"
             "\"torrserver_url\":\"%s\",\"torrserver_ok\":%s,"
             "\"torrserver_version\":\"%s\","
             "\"indexed_titles\":%zu,\"pinned_tasks\":%zu,"
             "\"active_streams\":%d,\"active_tid\":\"%s\","
             "\"active_bytes\":%llu,\"active_total\":%llu,"
             "\"active_phase\":\"%s\",\"active_speed_bps\":%llu,"
             "\"ff_done\":%llu,\"ff_target\":%llu,\"retry_count\":%u,"
             "\"ncz_arena_bytes\":%llu,\"ncz_max_window_bytes\":%llu}",
             PIPENSX_VERSION, url_esc, ts_ok ? "true" : "false", ver_esc,
             idx_cnt, pin_cnt, active_streams, active_tid,
             (unsigned long long)active_bytes, (unsigned long long)active_total,
             phase_str, (unsigned long long)prog.speed_bps,
             (unsigned long long)prog.ff_done, (unsigned long long)prog.ff_target,
             prog.retry_count,
             (unsigned long long)ncz_arena_bytes(),
             (unsigned long long)PKG_MAX_NCZ_WINDOW);
    conn_send_json(conn, 200, out, is_head);
}

static void handle_pipensx_task(const HttpConn *conn, const TsConfig *cfg,
                                const char *body, bool is_head) {
    TsTitleEntry *entry = (TsTitleEntry *)calloc(1, sizeof(TsTitleEntry));
    if (!entry) {
        conn_send_json(conn, 500, "{\"ok\":false,\"error\":\"out of memory\"}", is_head);
        return;
    }
    char btid[32] = {0}, tid[32] = {0}, hash[64] = {0};
    uint64_t ver = 0, fid = 0, fsz = 0;

    bool have_btid = json_get_string(body, "base_tid", btid, sizeof(btid));
    bool have_tid = json_get_string(body, "title_id", tid, sizeof(tid));
    bool have_hash = json_get_string(body, "hash", hash, sizeof(hash));
    bool have_fid = json_get_u64(body, "file_id", &fid);
    bool have_url = json_get_string(body, "direct_url",
                                    entry->direct_url, sizeof(entry->direct_url));
    json_get_u64(body, "version", &ver);
    json_get_u64(body, "file_size", &fsz);
    bool is_patch = json_get_bool(body, "is_patch", false);
    bool is_nsz = json_get_bool(body, "is_nsz", false);

    bool is_direct_url = have_url &&
        (strncmp(entry->direct_url, "https://", 8) == 0 ||
         strncmp(entry->direct_url, "http://", 7) == 0);
    bool is_torrserver = have_hash && strlen(hash) == 40 && have_fid && fid > 0;

    if (!have_btid || !have_tid ||
        strlen(btid) != 16 || !is_hex16(btid) ||
        strlen(tid) != 16 || !is_hex16(tid) ||
        (!is_direct_url && !is_torrserver)) {
        free(entry);
        conn_send_json(conn, 400, "{\"ok\":false,\"error\":\"invalid task parameters\"}", is_head);
        return;
    }

    for (int i = 0; i < 16; i++) {
        entry->base_tid[i] = (char)tolower((unsigned char)btid[i]);
        entry->title_id[i] = (char)tolower((unsigned char)tid[i]);
    }
    if (is_direct_url) {
        entry->hash[0] = '\0';
        entry->file_id = 0;
    } else {
        entry->direct_url[0] = '\0';
        for (int i = 0; i < 40; i++) {
            entry->hash[i] = (char)tolower((unsigned char)hash[i]);
        }
        entry->file_id = (uint32_t)fid;
    }
    entry->is_patch = is_patch ? 1 : 0;
    entry->version = (uint32_t)ver;
    entry->file_size = fsz;
    entry->is_nsz = is_nsz;

    // Validate the candidate directly, before replacing any pinned task.
    PkgSession *session = calloc(1, sizeof *session);
    bool prepared = session && pkg_session_open(session, cfg, entry);
    free(entry);
    NczResult result = prepared ? pkg_check_ncz(session, cfg) : NCZ_INVALID;
    if (result != NCZ_OK) {
        sys_log("[nim] task/check tid=%s rejected prepared=%d result=%d\n",
                tid, (int)prepared, (int)result);
        if (session) pkg_session_close(session);
        free(session);
        if (result == NCZ_TOO_LARGE)
            conn_send_json(conn, 422, "{\"ok\":false,\"error\":\"ncz_window_too_large\"}", is_head);
        else
            conn_send_json(conn, 502, "{\"ok\":false,\"error\":\"Invalid or incomplete package metadata\"}", is_head);
        return;
    }
    sys_log("[nim] task/check tid=%s ok cnmt=%zu tik=%d\n",
            tid, session->cnmt_size, (int)(session->tik_buf && session->tik_size));
    size_t cnmt_sz = session->cnmt_size;
    bool has_tik = session->tik_buf && session->tik_size;
    uint32_t cnmt_ver = session->cnmt_version;
    uint32_t req_sys_ver = session->required_system_version;
    uint8_t key_gen = session->key_generation;
    pkg_session_close(session);
    free(session);

    char out[352];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"prepared\":%s,\"cnmt_size\":%zu,\"has_tik\":%s,"
             "\"cnmt_version\":%u,\"required_system_version\":%u,\"key_generation\":%u}",
             prepared ? "true" : "false", cnmt_sz, has_tik ? "true" : "false",
             cnmt_ver, req_sys_ver, (unsigned)key_gen);
    conn_send_json(conn, 200, out, is_head);
}

static bool handle_pipensx_request(const HttpConn *conn, const TsConfig *cfg,
                                   const char *method, const char *path,
                                   const char *body) {
    bool is_head = (strcmp(method, "HEAD") == 0);
    if (strcmp(path, "/pipensx/status") == 0) {
        ts_reload_tasks_file(false);
        send_pipensx_status(conn, cfg, is_head);
        return true;
    }
    if (strcmp(path, "/pipensx/reload") == 0) {
        bool tasks_only = json_get_bool(body, "tasks_only", false);
        ts_reload_tasks_file(true);
        TsConfig fresh;
        reload_cached_config(&fresh);
        if (!tasks_only && fresh.host[0] != '\0') {
            char ver[64] = {0};
            ts_echo(&fresh, ver, sizeof(ver));
        }
        sys_log_flush();
        send_pipensx_status(conn, &fresh, is_head);
        return true;
    }
    if (strcmp(path, "/pipensx/task/check") == 0) {
        handle_pipensx_task(conn, cfg, body, is_head);
        return true;
    }
    if (strcmp(path, "/pipensx/task/delete") == 0) {
        char btid[32] = {0};
        if (!json_get_string(body, "base_tid", btid, sizeof(btid)) ||
            strlen(btid) != 16 || !is_hex16(btid)) {
            conn_send_json(conn, 400, "{\"ok\":false,\"error\":\"invalid base_tid\"}", is_head);
            return true;
        }
        for (int i = 0; i < 16; i++) {
            btid[i] = (char)tolower((unsigned char)btid[i]);
        }
        bool cleared = ts_clear_pinned_family(btid);
        invalidate_sessions(btid, true);
        if (mutexTryLock(&g_ncz_mutex)) {
            pkg_stream_invalidate_park();
            mutexUnlock(&g_ncz_mutex);
        }
        conn_send_json(conn, 200, cleared ? "{\"ok\":true,\"removed\":true}"
                                          : "{\"ok\":true,\"removed\":false}", is_head);
        return true;
    }
    if (strcmp(path, "/pipensx/tasks") == 0) {
        TsTitleEntry *list = (TsTitleEntry *)calloc(16, sizeof(TsTitleEntry));
        char *out = (char *)malloc(8192);
        if (!list || !out) {
            free(list);
            free(out);
            conn_send_json(conn, 500, "{\"tasks\":[]}", is_head);
            return true;
        }
        size_t n = ts_copy_pinned_tasks(list, 16);
        size_t pos = (size_t)snprintf(out, 8192, "{\"tasks\":[");
        for (size_t i = 0; i < n && pos + 512 < 8192; i++) {
            if (i > 0) pos += (size_t)snprintf(out + pos, 8192 - pos, ",");
            pos += (size_t)snprintf(
                out + pos, 8192 - pos,
                "{\"base_tid\":\"%s\",\"title_id\":\"%s\",\"is_patch\":%s,"
                "\"version\":%u,\"hash\":\"%s\",\"file_id\":%u,\"file_size\":%llu,"
                "\"is_nsz\":%s,\"direct\":%s}",
                list[i].base_tid, list[i].title_id, list[i].is_patch ? "true" : "false",
                list[i].version, list[i].hash, list[i].file_id,
                (unsigned long long)list[i].file_size, list[i].is_nsz ? "true" : "false",
                list[i].direct_url[0] ? "true" : "false");
        }
        snprintf(out + pos, 8192 - pos, "]}");
        conn_send_json(conn, 200, out, is_head);
        free(list);
        free(out);
        return true;
    }
    return false;
}

static void handle_dauth_batch(mbedtls_ssl_context *ssl, const char *path,
                               const char *body, bool is_head) {
    bool is_edge = (strstr(path, "/edge_tokens") != NULL);
    static const char fake_jwt[] =
        "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9."
        "eyJzdWIiOiIxMjM0NTY3ODkwIiwiaXNzIjoiZGF1dGgiLCJleHAiOjE5OTk5OTk5OTl9."
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    static const char edge_tok[] =
        "exp=9999999999~acl=%2F%2A~data=sub=poc.sn=POC.id=0000000000000000"
        "~hmac=0000000000000000000000000000000000000000000000000000000000000000";

    char out[4096];
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, sizeof(out) - pos, "{\"results\":[");

    int count = 0;
    const char *p = body ? body : "";
    while ((p = strstr(p, "\"client_id\"")) != NULL) {
        const char *q = strchr(p + 11, '"');
        if (!q) break;
        q++;
        const char *q2 = strchr(q, '"');
        if (!q2) break;
        char cid[64] = {0};
        size_t clen = (size_t)(q2 - q);
        if (clen >= sizeof(cid)) clen = sizeof(cid) - 1;
        memcpy(cid, q, clen);
        p = q2 + 1;

        if (count > 0) pos += (size_t)snprintf(out + pos, sizeof(out) - pos, ",");
        if (is_edge) {
            pos += (size_t)snprintf(
                out + pos, sizeof(out) - pos,
                "{\"client_id\":\"%s\",\"vendor_id\":\"akamai\","
                "\"dtoken\":\"%s\",\"edge_token\":\"%s\",\"expires_in\":86400}",
                cid, edge_tok, edge_tok);
        } else {
            pos += (size_t)snprintf(
                out + pos, sizeof(out) - pos,
                "{\"client_id\":\"%s\",\"dtoken\":\"%s\","
                "\"device_auth_token\":\"%s\",\"expires_in\":86400}",
                cid, fake_jwt, fake_jwt);
        }
        count++;
        if (pos + 512 >= sizeof(out)) break;
    }

    snprintf(out + pos, sizeof(out) - pos, "]}");
    send_json(ssl, 200, out, is_head);
}

static void handle_dragonst(mbedtls_ssl_context *ssl, const char *path,
                            const char *body, bool is_head) {
    if (body && body[0]) {
        sys_log("[dragonst] %s req=%.512s\n", path, body);
    }
    char tids[512] = "[]";
    if (body) {
        const char *arr = strstr(body, "\"title_ids\"");
        if (arr) {
            const char *lb = strchr(arr, '[');
            const char *rb = lb ? strchr(lb, ']') : NULL;
            if (lb && rb && (size_t)(rb - lb + 1) < sizeof(tids)) {
                memcpy(tids, lb, (size_t)(rb - lb + 1));
                tids[rb - lb + 1] = '\0';
            }
        }
    }
    char out[1024];
    if (strstr(path, "/issuable_titles")) {
        snprintf(out, sizeof(out), "{\"title_ids\":%s}", tids);
    } else {
        snprintf(out, sizeof(out),
                 "{\"dragons_edge_token\":\"edge_tok_dummy\","
                 "\"expires_in\":21600,\"title_ids\":%s}", tids);
    }
    sys_log("[dragonst] %s resp=%s\n", path, out);
    send_json(ssl, 200, out, is_head);
}

static void handle_tigers_etickets(mbedtls_ssl_context *ssl, const TsConfig *cfg,
                                   const char *body, bool is_head) {
    size_t blen = body ? strlen(body) : 0;
    sys_log("[tigers] POST /v1/etickets/publish body_len=%zu\n", blen);
    if (body && blen > 0) {
        const char *rid_pos = strstr(body, "rights_id");
        if (rid_pos) {
            sys_log("[tigers] rights_section=%.512s\n", rid_pos);
        }
        const char *tail = (blen > 512) ? (body + blen - 512) : body;
        sys_log("[tigers] body_tail=%.512s\n", tail);
    }

    // Collect all requested 32-hex rights_ids from body
    char req_rids[16][33];
    int req_cnt = 0;
    if (body && blen > 0) {
        const char *scan = strstr(body, "rights_id");
        if (!scan) scan = body;
        const char *p = scan;
        while (*p && req_cnt < 16) {
            const char *q = strchr(p, '"');
            if (!q) break;
            q++;
            const char *q2 = strchr(q, '"');
            if (!q2) break;
            if ((size_t)(q2 - q) == 32 && is_hex32(q)) {
                char rid[33];
                for (int k = 0; k < 32; k++) rid[k] = (char)tolower((unsigned char)q[k]);
                rid[32] = '\0';
                bool dup = false;
                for (int j = 0; j < req_cnt; j++) {
                    if (strcmp(req_rids[j], rid) == 0) { dup = true; break; }
                }
                if (!dup) {
                    memcpy(req_rids[req_cnt++], rid, 33);
                }
            }
            p = q2 + 1;
        }
    }

    char *out = (char *)malloc(16384);
    if (!out) {
        send_http_resp(ssl, 500, "Error", "application/json", NULL,
                       (const uint8_t *)"{}", 2, is_head);
        return;
    }

    size_t pos = (size_t)snprintf(out, 16384, "{\"etickets\":[");
    int tik_cnt = 0;
    bool has_cert = false;
    uint8_t cert_copy[0x700];
    char added_tids[8][17];
    int added_cnt = 0;

    if (req_cnt > 0) {
        for (int i = 0; i < req_cnt; i++) {
            char tid[17];
            memcpy(tid, req_rids[i], 16);
            tid[16] = '\0';

            bool already = false;
            for (int j = 0; j < added_cnt; j++) {
                if (strcmp(added_tids[j], tid) == 0) { already = true; break; }
            }
            if (already) continue;

            SessionSlot *slot = acquire_session(cfg, tid);
            if (!slot) {
                sys_log("[tigers] rid=%s (tid=%s): no session\n", req_rids[i], tid);
                continue;
            }
            if (slot->sess.tik_buf && slot->sess.tik_size > 0) {
                unsigned char tik_b64[2048] = {0};
                size_t tik_olen = 0;
                mbedtls_base64_encode(tik_b64, sizeof(tik_b64) - 1, &tik_olen,
                                      slot->sess.tik_buf, slot->sess.tik_size);
                if (tik_cnt > 0) pos += (size_t)snprintf(out + pos, 16384 - pos, ",");
                pos += (size_t)snprintf(out + pos, 16384 - pos, "\"%s\"", (char *)tik_b64);
                tik_cnt++;
                if (added_cnt < 8) memcpy(added_tids[added_cnt++], tid, 17);
                if (!has_cert && slot->sess.cert_buf && slot->sess.cert_size >= 0x700) {
                    memcpy(cert_copy, slot->sess.cert_buf, 0x700);
                    has_cert = true;
                }
                sys_log("[tigers] matched rid=%s -> tid=%s tik=%zuB cert=%zuB\n",
                        req_rids[i], tid, slot->sess.tik_size, slot->sess.cert_size);
            } else {
                sys_log("[tigers] rid=%s (tid=%s): session has NO .tik (standard-crypto)\n",
                        req_rids[i], tid);
            }
            release_session(slot);
        }
    } else {
        // Fallback: collect tickets from all currently open sessions
        mutexLock(&g_sess_mutex);
        for (int i = 0; i < MAX_SESSIONS; i++) {
            if (!g_sessions[i].valid) continue;
            PkgSession *s = &g_sessions[i].sess;
            if (!s->tik_buf || s->tik_size == 0) continue;
            unsigned char tik_b64[2048] = {0};
            size_t tik_olen = 0;
            mbedtls_base64_encode(tik_b64, sizeof(tik_b64) - 1, &tik_olen,
                                  s->tik_buf, s->tik_size);
            if (tik_cnt > 0) pos += (size_t)snprintf(out + pos, 16384 - pos, ",");
            pos += (size_t)snprintf(out + pos, 16384 - pos, "\"%s\"", (char *)tik_b64);
            tik_cnt++;
            if (!has_cert && s->cert_buf && s->cert_size >= 0x700) {
                memcpy(cert_copy, s->cert_buf, 0x700);
                has_cert = true;
            }
        }
        mutexUnlock(&g_sess_mutex);
    }

    if (tik_cnt == 0) {
        sys_log("[tigers] returning 404 (req_rids=%d matched=0)\n", req_cnt);
        free(out);
        send_http_resp(ssl, 404, "Not Found", "application/json", NULL,
                       (const uint8_t *)"{}", 2, is_head);
        return;
    }

    pos += (size_t)snprintf(out + pos, 16384 - pos, "],\"cert_chain\":[");
    if (has_cert) {
        // Standard retail cert chain: CA00000003 (0x400) + XS00000020 (0x300)
        unsigned char c1[2048] = {0}, c2[2048] = {0};
        size_t o1 = 0, o2 = 0;
        mbedtls_base64_encode(c1, sizeof(c1) - 1, &o1, cert_copy, 0x400);
        mbedtls_base64_encode(c2, sizeof(c2) - 1, &o2, cert_copy + 0x400, 0x300);
        pos += (size_t)snprintf(out + pos, 16384 - pos, "\"%s\",\"%s\"", (char *)c1, (char *)c2);
    }
    snprintf(out + pos, 16384 - pos, "]}");

    sys_log("[tigers] returning 200 (req_rids=%d etickets=%d cert_chain=%d)\n",
            req_cnt, tik_cnt, has_cert ? 2 : 0);
    send_json(ssl, 200, out, is_head);
    free(out);
}

static bool parse_range_hdr(const char *rng, uint64_t total_size,
                            uint64_t *a_out, uint64_t *b_out) {
    if (!rng || strncasecmp(rng, "bytes=", 6) != 0) return false;
    const char *p = rng + 6;
    const char *dash = strchr(p, '-');
    if (!dash) return false;
    uint64_t a = (dash > p) ? strtoull(p, NULL, 10) : 0;
    uint64_t b = (dash[1] != '\0') ? strtoull(dash + 1, NULL, 10) : (total_size - 1);
    if (b >= total_size) b = total_size - 1;
    if (a > b || a >= total_size) return false;
    *a_out = a;
    *b_out = b;
    return true;
}

static void cnmt_response_cid(const TsConfig *cfg, const PkgSession *s, char cid_out[33]) {
    if (cfg->cnmt_cid_from_hash && strlen(s->cnmt_sha256) >= 32) {
        memcpy(cid_out, s->cnmt_sha256, 32);
        cid_out[32] = '\0';
    } else {
        snprintf(cid_out, 33, "%s", s->cnmt_cid);
    }
}

static void serve_nca_stream(mbedtls_ssl_context *ssl, NetBioCtx *nb,
                             const TsConfig *cfg, SessionSlot *slot,
                             const char *tid, const char *cid,
                             const char *sha256_opt, const char *range_hdr,
                             bool is_head, bool is_control) {
    const PkgPfsEntry *ent = pkg_find_cid(&slot->sess, cid);
    PkgNcaMeta meta;
    if (!ent) {
        sys_log("[nim] CID %s missing from package tid=%s (entries=%u)\n",
                cid, tid, slot->sess.entry_count);
        send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
        return;
    }
    if (!pkg_prepare_nca(&slot->sess, cfg, ent, &meta)) {
        sys_log("[nim] CID %s prepare failed in tid=%s\n", cid, tid);
        send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
        return;
    }

    uint64_t ra = 0, rb = meta.total_size - 1;
    bool is_range = false;
    if (range_hdr[0]) {
        if (!parse_range_hdr(range_hdr, meta.total_size, &ra, &rb)) {
            char cr[96];
            snprintf(cr, sizeof(cr), "Content-Range: bytes */%llu\r\n",
                     (unsigned long long)meta.total_size);
            pkg_free_nca_meta(&meta);
            send_http_resp(ssl, 416, "Range Not Satisfiable", "text/plain",
                           cr, NULL, 0, is_head);
            return;
        }
        is_range = true;
    }

    uint64_t send_len = rb - ra + 1;
    char extra[512];
    size_t epos = 0;
    if (is_range) {
        epos += (size_t)snprintf(
            extra + epos, sizeof(extra) - epos,
            "Accept-Ranges: bytes\r\n"
            "Content-Range: bytes %llu-%llu/%llu\r\n"
            "ETag: \"%s\"\r\n"
            "X-Nintendo-Content-ID: %s\r\n",
            (unsigned long long)ra, (unsigned long long)rb,
            (unsigned long long)meta.total_size, cid, cid);
    } else {
        epos += (size_t)snprintf(
            extra + epos, sizeof(extra) - epos,
            "Accept-Ranges: bytes\r\n"
            "ETag: \"%s\"\r\n"
            "X-Nintendo-Content-ID: %s\r\n",
            cid, cid);
    }
    if (sha256_opt && sha256_opt[0] && epos + 100 < sizeof(extra)) {
        epos += (size_t)snprintf(extra + epos, sizeof(extra) - epos,
                 "X-Nintendo-Content-Hash: %s\r\n", sha256_opt);
    }
    if (is_control && epos + 48 < sizeof(extra)) {
        epos += (size_t)snprintf(extra + epos, sizeof(extra) - epos,
                 "X-Nintendo-Title-Version: %u\r\n", slot->sess.title.version);
    }

    if (is_range) {
        send_http_resp(ssl, 206, "Partial Content", "application/octet-stream",
                       extra, NULL, (size_t)send_len, true);
    } else {
        send_http_resp(ssl, 200, "OK", "application/octet-stream",
                       extra, NULL, (size_t)send_len, true);
    }

    if (!is_head) {
        // Control NCA downloads (/c1/a/d/) are small (~1 MiB) and read by ns
        // with a smaller receive window: disable lo-watchdog (which would reset
        // the socket at ~256 KiB), keep 15s SO_SNDTIMEO, reduce SO_SNDBUF, and
        // yield per chunk so ns drains concurrently without hitting TCP persist.
        if (is_control) {
            int ctrl_sb = 65536;
            setsockopt(nb->net->fd, SOL_SOCKET, SO_SNDBUF, &ctrl_sb, sizeof(ctrl_sb));
        } else {
            if (cfg->sndbuf > 0) {
                int sb = cfg->sndbuf;
                setsockopt(nb->net->fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof(sb));
            }
            // Keep SO_SNDTIMEO above FreeBSD/HOS TCPTV_PERSMIN (~5s) so a single
            // initial persist probe recovers instead of aborting the stream.
            struct timeval tv_stream_tx = { .tv_sec = 8, .tv_usec = 0 };
            setsockopt(nb->net->fd, SOL_SOCKET, SO_SNDTIMEO, &tv_stream_tx, sizeof(tv_stream_tx));
        }

        nb->send_ticks = 0;
        nb->send_calls = 0;
        nb->send_slow = 0;
        nb->stream_bytes = 0;
        nb->win_start_tick = armGetSystemTick();
        nb->win_start_bytes = 0;
        nb->win_slow_calls = 0;
        nb->consec_slow = 0;
        nb->is_solid_ncz = (meta.is_ncz && !meta.is_block);
        nb->in_stream = !is_control;
        nb->log_errors = true;
        nb->startup_grace = false;
        nb->stalled = false;
        nb->slow_log_left = 12;
        sys_log("[nim] streaming%s tid=%s cid=%s (%llu..%llu / %llu, %s) tls_chunk=%u sndbuf=%d yield=%d prio=%d\n",
                is_control ? "-ctrl" : "",
                tid, cid, (unsigned long long)ra, (unsigned long long)rb,
                (unsigned long long)meta.total_size,
                meta.is_ncz ? "NCZ" : "NCA",
                cfg->tls_chunk, is_control ? 65536 : cfg->sndbuf,
                is_control ? -1 : cfg->yield_us, cfg->worker_prio);
        SslWriteCtx *wctx = (SslWriteCtx *)calloc(1, sizeof(SslWriteCtx));
        bool ok = false;
        if (wctx) {
            wctx->ssl = ssl;
            wctx->nb = nb;
            wctx->cfg = cfg;
            wctx->yield_override = is_control ? -1 : 0;
            wctx->track_active = !is_control;
            if (!is_control) {
                mutexLock(&g_stat_mutex);
                g_active_streams++;
                snprintf(g_active_tid, sizeof(g_active_tid), "%s", tid);
                atomic_store_explicit(&g_active_bytes, ra, memory_order_relaxed);
                g_active_total = meta.total_size;
                mutexUnlock(&g_stat_mutex);
                sys_log_set_streaming(true);
            }
            if (meta.is_ncz) {
                mutexLock(&g_ncz_mutex);
                ts_set_ncz_streaming(true);
            }
            ok = pkg_stream_nca(&slot->sess, cfg, &meta, ra, rb, nca_ssl_write_cb, wctx);
            if (ok) ok = nca_ssl_flush(wctx);
            if (meta.is_ncz) {
                ts_set_ncz_streaming(false);
                mutexUnlock(&g_ncz_mutex);
            }
            if (!is_control) {
                sys_log_set_streaming(false);
                mutexLock(&g_stat_mutex);
                if (g_active_streams > 0) g_active_streams--;
                if (g_active_streams == 0) {
                    g_active_tid[0] = '\0';
                    atomic_store_explicit(&g_active_bytes, 0, memory_order_relaxed);
                    g_active_total = 0;
                }
                mutexUnlock(&g_stat_mutex);
            }
            free(wctx);
        }
        nb->is_solid_ncz = false;
        nb->in_stream = false;
        nb->log_errors = false;
        nb->startup_grace = false;
        if (!is_control) {
            struct timeval tv_def_tx = { .tv_sec = 15, .tv_usec = 0 };
            setsockopt(nb->net->fd, SOL_SOCKET, SO_SNDTIMEO, &tv_def_tx, sizeof(tv_def_tx));
        }
        sys_log("[nim] stream%s %s done=%d net_send=%llums calls=%llu slow=%llu\n",
                is_control ? "-ctrl" : "", cid, (int)ok,
                (unsigned long long)(armTicksToNs(nb->send_ticks) / 1000000ULL),
                (unsigned long long)nb->send_calls,
                (unsigned long long)nb->send_slow);
    }

    pkg_free_nca_meta(&meta);
}

static void handle_request(mbedtls_ssl_context *ssl, NetBioCtx *nb, const TsConfig *cfg,
                           const char *method, const char *raw_path,
                           const char *range_hdr, const char *body) {
    bool is_head = (strcmp(method, "HEAD") == 0);
    char path[512];
    snprintf(path, sizeof(path), "%s", raw_path);
    char *q = strchr(path, '?');
    if (q) *q = '\0';

    if (!is_noisy_hos_path(path)) {
        sys_log("[nim] %s %s %s%s\n", method, path,
                range_hdr[0] ? "Range=" : "", range_hdr);
        if (body && body[0] && !strstr(path, "/etickets/publish")) {
            sys_log("[nim] body=%.120s\n", body);
        }
    }

    // 0. ctest
    if (strcmp(path, "/") == 0) {
        send_http_resp(ssl, 200, "OK", "text/plain",
                       "X-Organization: Nintendo\r\n",
                       (const uint8_t *)"ok", 2, is_head);
        return;
    }

    // 0b. /bench: stream 2 MiB zeroes over TLS
    if (strcmp(path, "/bench") == 0) {
        const size_t total = 2 * 1024 * 1024;
        send_http_resp(ssl, 200, "OK", "application/octet-stream", NULL, NULL, total, true);
        if (!is_head) {
            uint8_t *z = (uint8_t *)calloc(1, 65536);
            if (z) {
                uint64_t t0 = armGetSystemTick();
                size_t rem = total;
                while (rem > 0) {
                    size_t n = rem < 65536 ? rem : 65536;
                    if (!ssl_write_chunked(ssl, nb, z, n, cfg->tls_chunk, cfg->yield_us)) break;
                    rem -= n;
                }
                uint64_t dt_ms = armTicksToNs(armGetSystemTick() - t0) / 1000000ULL;
                sys_log("[bench] sent=%zu dt=%llums cipher=%s chunk=%u\n",
                        total - rem, (unsigned long long)dt_ms,
                        mbedtls_ssl_get_ciphersuite(ssl), cfg->tls_chunk);
                free(z);
            }
        }
        return;
    }

    // 0c. pipensx local control endpoints (never collide with Nintendo CDN paths)
    {
        HttpConn conn = { .ssl = ssl, .fd = -1 };
        if (handle_pipensx_request(&conn, cfg, method, path, body))
            return;
    }

    // 1. aqua / sun
    if (strcmp(path, "/required_system_update_meta") == 0) {
        const char *j = "{\"contents_delivery_required_title_id\":\"0100000000000816\","
                        "\"contents_delivery_required_title_version\":0}";
        send_http_resp(ssl, 200, "OK", "application/json",
                       "ETag: \"v0\"\r\n", (const uint8_t *)j, strlen(j), is_head);
        return;
    }
    if (strcmp(path, "/v1/system_update_meta") == 0) {
        const char *j = "{\"timestamp\":1700000000,\"system_update_metas\":["
                        "{\"title_id\":\"0100000000000816\",\"title_version\":0}]}";
        send_json(ssl, 200, j, is_head);
        return;
    }

    // 2. veer
    if (strstr(path, "/policy.json") != NULL) {
        send_json(ssl, 200,
                  "{\"weights\":[{\"vendor\":\"akamai\",\"weight\":100},"
                  "{\"vendor\":\"fastly\",\"weight\":0}],\"ttl\":3600}",
                  is_head);
        return;
    }

    // 3. dauth / dcert
    if (strcmp(path, "/v7/challenge") == 0 || strcmp(path, "/v8/challenge") == 0) {
        send_json(ssl, 200, "{\"challenge\":\"AAAA\",\"data\":\"BBBBBBBBBBBBBBBBBBBBBA==\"}", is_head);
        return;
    }
    if (strcmp(path, "/v7/device_auth_token") == 0) {
        send_json(ssl, 200, "{\"device_auth_token\":\"dummy_dev_tok\"}", is_head);
        return;
    }
    if (strcmp(path, "/v7/edge_token") == 0) {
        send_json(ssl, 200, "{\"edge_token\":\"exp=9999999999~acl=%2F%2A~data=sub=poc~hmac=00\"}", is_head);
        return;
    }
    if (strstr(path, "/device_auth_tokens") || strstr(path, "/edge_tokens")) {
        handle_dauth_batch(ssl, path, body, is_head);
        return;
    }
    if (strcmp(path, "/keys") == 0) {
        send_json(ssl, 200, "{\"keys\":[]}", is_head);
        return;
    }

    // 4. dragonst / tigers
    if (strstr(path, "/edge_token/")) {
        handle_dragonst(ssl, path, body, is_head);
        return;
    }
    if (strstr(path, "/etickets/publish")) {
        handle_tigers_etickets(ssl, cfg, body, is_head);
        return;
    }

    // 5. superfly: /v1/a/<tid>/dv or /v1/t/<tid>/dv (Base Application + Patch)
    if (strncmp(path, "/v1/", 4) == 0 && (path[4] == 'a' || path[4] == 't') &&
        path[5] == '/' && is_hex16(path + 6) && strcmp(path + 22, "/dv") == 0) {
        char tid[17] = {0};
        memcpy(tid, path + 6, 16);
        TsTitleEntry app, patch;
        bool has_app = false, has_patch = false;
        if (ts_find_family(cfg, tid, &app, &has_app, &patch, &has_patch)) {
            char out[512];
            size_t pos = (size_t)snprintf(out, sizeof(out), "[");
            if (has_app) {
                pos += (size_t)snprintf(
                    out + pos, sizeof(out) - pos,
                    "{\"title_id\":\"%s\",\"title_type\":\"Application\",\"version\":%u}",
                    app.title_id, app.version);
            }
            if (has_patch) {
                if (has_app) pos += (size_t)snprintf(out + pos, sizeof(out) - pos, ",");
                pos += (size_t)snprintf(
                    out + pos, sizeof(out) - pos,
                    "{\"title_id\":\"%s\",\"title_type\":\"Patch\",\"version\":%u}",
                    patch.title_id, patch.version);
            }
            snprintf(out + pos, sizeof(out) - pos, "]");
            sys_log("[superfly] %s -> %s\n", tid, out);
            send_json(ssl, 200, out, is_head);
            return;
        }
        send_json(ssl, 200, "[]", is_head);
        return;
    }

    // 5b. pegasus (HOS 20.0.0+ / 23.0.0+): /v1/apps/<tid>/recommend-versions,
    // /v1/versionlist, /v1/ratinglist
    if (strncmp(path, "/v1/apps/", 9) == 0 && is_hex16(path + 9) &&
        strcmp(path + 25, "/recommend-versions") == 0) {
        char tid[17] = {0};
        memcpy(tid, path + 9, 16);
        TsTitleEntry app, patch;
        bool has_app = false, has_patch = false;
        char out[512];
        size_t pos = (size_t)snprintf(out, sizeof(out), "{\"recommendVersions\":[");
        if (ts_find_family(cfg, tid, &app, &has_app, &patch, &has_patch)) {
            if (has_app) {
                pos += (size_t)snprintf(
                    out + pos, sizeof(out) - pos,
                    "{\"cnmtId\":\"%s\",\"cnmtType\":\"Application\",\"recommendVersion\":%u}",
                    app.title_id, app.version);
            }
            if (has_patch) {
                if (has_app) pos += (size_t)snprintf(out + pos, sizeof(out) - pos, ",");
                pos += (size_t)snprintf(
                    out + pos, sizeof(out) - pos,
                    "{\"cnmtId\":\"%s\",\"cnmtType\":\"Patch\",\"recommendVersion\":%u}",
                    patch.title_id, patch.version);
            }
        }
        snprintf(out + pos, sizeof(out) - pos, "]}");
        sys_log("[pegasus] %s -> %s\n", tid, out);
        send_json(ssl, 200, out, is_head);
        return;
    }
    if (strcmp(path, "/v1/versionlist") == 0) {
        send_json(ssl, 200,
                  "{\"lastModified\":1700000000,\"cnmts\":[],\"formatVersion\":2}",
                  is_head);
        return;
    }
    if (strcmp(path, "/v1/ratinglist") == 0) {
        send_json(ssl, 200,
                  "{\"fv\":1,\"lm\":1700000000,\"apps\":[]}",
                  is_head);
        return;
    }

    // 6. atum: /c[12]/t/a/<tid>/<ver> (Base Application OR Patch)
    if ((strncmp(path, "/c1/t/a/", 8) == 0 || strncmp(path, "/c2/t/a/", 8) == 0) &&
        is_hex16(path + 8) && path[24] == '/') {
        char tid[17] = {0};
        memcpy(tid, path + 8, 16);

        SessionSlot *slot = acquire_session(cfg, tid);
        if (!slot) {
            send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
            return;
        }
        char resp_cid[33];
        cnmt_response_cid(cfg, &slot->sess, resp_cid);
        sys_log("[atum-cnmt] %s tid=%s cid=%s sha=%.16s.. size=%zu\n",
                method, tid, resp_cid, slot->sess.cnmt_sha256, slot->sess.cnmt_size);
        char extra[256];
        snprintf(extra, sizeof(extra),
                 "Accept-Ranges: bytes\r\n"
                 "X-Nintendo-Content-ID: %s\r\n"
                 "X-Nintendo-Content-Hash: %s\r\n",
                 resp_cid, slot->sess.cnmt_sha256);
        send_http_resp(ssl, 200, "OK", "application/octet-stream", extra,
                       slot->sess.cnmt_buf, slot->sess.cnmt_size, is_head);
        release_session(slot);
        return;
    }

    // 7. atum: /c[12]/<tid>/c/a/<cid>
    if ((strncmp(path, "/c1/", 4) == 0 || strncmp(path, "/c2/", 4) == 0) &&
        is_hex16(path + 4) && strncmp(path + 20, "/c/a/", 5) == 0 &&
        is_hex32(path + 25)) {
        char tid[17] = {0}, req_cid[33] = {0};
        memcpy(tid, path + 4, 16);
        memcpy(req_cid, path + 25, 32);

        SessionSlot *slot = acquire_session(cfg, tid);
        if (!slot) {
            send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
            return;
        }
        bool cid_ok = (strncasecmp(slot->sess.cnmt_cid, req_cid, 32) == 0) ||
                      (strncasecmp(slot->sess.cnmt_sha256, req_cid, 32) == 0);
        if (!cid_ok) {
            sys_log("[atum-cnmt] mismatch tid=%s req_cid=%s expected=%s/%.32s\n",
                    tid, req_cid, slot->sess.cnmt_cid, slot->sess.cnmt_sha256);
            release_session(slot);
            send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
            return;
        }
        char resp_cid[33];
        cnmt_response_cid(cfg, &slot->sess, resp_cid);
        char extra[256];
        snprintf(extra, sizeof(extra),
                 "Accept-Ranges: bytes\r\n"
                 "X-Nintendo-Content-ID: %s\r\n"
                 "X-Nintendo-Content-Hash: %s\r\n",
                 resp_cid, slot->sess.cnmt_sha256);
        send_http_resp(ssl, 200, "OK", "application/octet-stream", extra,
                       slot->sess.cnmt_buf, slot->sess.cnmt_size, is_head);
        release_session(slot);
        return;
    }

    // 7b. atum: /c[12]/a/d/<tid> or /c[12]/a/d/<tid>/<ver> (Control NCA: icon + name)
    if ((strncmp(path, "/c1/a/d/", 8) == 0 || strncmp(path, "/c2/a/d/", 8) == 0) &&
        is_hex16(path + 8) && (path[24] == '\0' || path[24] == '/')) {
        char tid[17] = {0};
        memcpy(tid, path + 8, 16);
        uint32_t req_ver = (path[24] == '/') ? (uint32_t)strtoul(path + 25, NULL, 10) : 0;

        SessionSlot *slot = NULL;
        if (req_ver > 0) {
            uint64_t tid_val = strtoull(tid, NULL, 16);
            if ((tid_val & 0xFFFULL) == 0) {
                char patch_tid[17];
                snprintf(patch_tid, sizeof(patch_tid), "%016llx",
                         (unsigned long long)(tid_val | 0x800ULL));
                SessionSlot *pslot = acquire_session(cfg, patch_tid);
                if (pslot) {
                    if (pslot->sess.control_cid[0]) {
                        slot = pslot;
                    } else {
                        release_session(pslot);
                    }
                }
            }
        }
        if (!slot) slot = acquire_session(cfg, tid);
        if (!slot || !slot->sess.control_cid[0]) {
            sys_log("[atum-ctrl] %s tid=%s ver=%u: no control NCA\n",
                    method, tid, req_ver);
            if (slot) release_session(slot);
            send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
            return;
        }
        sys_log("[atum-ctrl] %s tid=%s req_ver=%u title_ver=%u -> cid=%s sha=%.16s..\n",
                method, tid, req_ver, slot->sess.title.version,
                slot->sess.control_cid, slot->sess.control_sha256);
        serve_nca_stream(ssl, nb, cfg, slot, slot->sess.title.title_id,
                         slot->sess.control_cid, slot->sess.control_sha256,
                         range_hdr, is_head, true);
        release_session(slot);
        return;
    }

    // 8. atum: /c[12]/<tid>/c/c/<cid>/d -> 404 (forces SHA-256 verification from CNMT)
    if ((strncmp(path, "/c1/", 4) == 0 || strncmp(path, "/c2/", 4) == 0) &&
        is_hex16(path + 4) && strncmp(path + 20, "/c/c/", 5) == 0 &&
        is_hex32(path + 25) && strcmp(path + 57, "/d") == 0) {
        send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
        return;
    }

    // 9. atum: /c[12]/<tid>/c/c/<cid> (streaming NSP/NSZ directly from TorrServer!)
    if ((strncmp(path, "/c1/", 4) == 0 || strncmp(path, "/c2/", 4) == 0) &&
        is_hex16(path + 4) && strncmp(path + 20, "/c/c/", 5) == 0 &&
        is_hex32(path + 25)) {
        char tid[17] = {0}, cid[33] = {0};
        memcpy(tid, path + 4, 16);
        memcpy(cid, path + 25, 32);

        SessionSlot *slot = acquire_session(cfg, tid);
        if (!slot) {
            send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
            return;
        }
        serve_nca_stream(ssl, nb, cfg, slot, tid, cid, NULL, range_hdr, is_head, false);
        release_session(slot);
        return;
    }

    log_unhandled_404(method, path);
    send_http_resp(ssl, 404, "Not Found", "text/plain", NULL, NULL, 0, is_head);
}

static void serve_client(mbedtls_net_context *client_fd, mbedtls_ssl_config *conf) {
    TsConfig cfg;
    get_cached_config(&cfg);

    // Lower initial header/handshake recv timeout (5s) so stalled/idle HOS
    // clients cannot pin a :443 worker slot.
    struct timeval tv_rx = { .tv_sec = 5, .tv_usec = 0 };
    struct timeval tv_tx = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(client_fd->fd, SOL_SOCKET, SO_RCVTIMEO, &tv_rx, sizeof(tv_rx));
    setsockopt(client_fd->fd, SOL_SOCKET, SO_SNDTIMEO, &tv_tx, sizeof(tv_tx));

    if (cfg.tcp_nodelay >= 0) {
        int nd = cfg.tcp_nodelay;
        setsockopt(client_fd->fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
    }
    if (cfg.rcvbuf > 0) {
        int rb = cfg.rcvbuf;
        setsockopt(client_fd->fd, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
    }
#ifdef TCP_MAXSEG
    int mss_rc = -99, cur_mss = 0;
    if (cfg.tcp_maxseg > 0) {
        int req_mss = cfg.tcp_maxseg;
        mss_rc = setsockopt(client_fd->fd, IPPROTO_TCP, TCP_MAXSEG, &req_mss, sizeof(req_mss));
    }
    socklen_t mss_len = sizeof(cur_mss);
    getsockopt(client_fd->fd, IPPROTO_TCP, TCP_MAXSEG, &cur_mss, &mss_len);
    static int last_logged_mss = -1, last_logged_sb = -1;
    static uint32_t last_logged_chunk = 0;
    if (cur_mss != last_logged_mss || cfg.sndbuf != last_logged_sb || cfg.tls_chunk != last_logged_chunk) {
        last_logged_mss = cur_mss;
        last_logged_sb = cfg.sndbuf;
        last_logged_chunk = cfg.tls_chunk;
        sys_log("[lo-diag] mss_rc=%d mss=%d stream_sndbuf=%d tls_chunk=%u nodelay=%d yield=%d prio=%d cnmt_hash_cid=%d\n",
                mss_rc, cur_mss, cfg.sndbuf, cfg.tls_chunk, cfg.tcp_nodelay, cfg.yield_us, cfg.worker_prio,
                (int)cfg.cnmt_cid_from_hash);
    }
#endif

    mbedtls_ssl_context ssl;
    mbedtls_ssl_init(&ssl);
    if (mbedtls_ssl_setup(&ssl, conf) != 0) {
        mbedtls_net_free(client_fd);
        mbedtls_ssl_free(&ssl);
        return;
    }
    NetBioCtx nb;
    memset(&nb, 0, sizeof(nb));
    nb.net = client_fd;
    nb.slow_log_left = 12;
    mbedtls_ssl_set_bio(&ssl, &nb, timed_net_send, net_bio_recv, NULL);

    uint64_t hs_t0 = armGetSystemTick();
    int hrc;
    while ((hrc = mbedtls_ssl_handshake(&ssl)) != 0) {
        if (hrc != MBEDTLS_ERR_SSL_WANT_READ && hrc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            sys_log("[tls] handshake err -0x%04x\n", -hrc);
            mbedtls_net_free(client_fd);
            mbedtls_ssl_free(&ssl);
            return;
        }
        if (armTicksToNs(armGetSystemTick() - hs_t0) >= 5000000000ULL) {
            sys_log("[tls] handshake timeout\n");
            mbedtls_net_free(client_fd);
            mbedtls_ssl_free(&ssl);
            return;
        }
    }

    char *req_buf = (char *)malloc(16384);
    if (!req_buf) {
        mbedtls_net_free(client_fd);
        mbedtls_ssl_free(&ssl);
        return;
    }

    while (1) {
        size_t pos = 0;
        char *hdr_end = NULL;
        uint64_t hdr_t0 = armGetSystemTick();
        while (pos < 16383) {
            int r = mbedtls_ssl_read(&ssl, (unsigned char *)req_buf + pos, 16383 - pos);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (armTicksToNs(armGetSystemTick() - hdr_t0) >= 5000000000ULL) break;
                continue;
            }
            if (r <= 0) break;
            pos += (size_t)r;
            req_buf[pos] = '\0';
            hdr_end = strstr(req_buf, "\r\n\r\n");
            if (hdr_end) break;
        }
        if (!hdr_end) break;

        static bool logged_c2_req = false;
        if (!logged_c2_req && strstr(req_buf, "GET /c2/")) {
            logged_c2_req = true;
            sys_log("[nim-req-c2] %.400s\n", req_buf);
        }
        static bool logged_ctrl_req = false;
        if (!logged_ctrl_req && (strstr(req_buf, "GET /c1/a/d/") || strstr(req_buf, "GET /c2/a/d/"))) {
            logged_ctrl_req = true;
            sys_log("[nim-req-ctrl] %.400s\n", req_buf);
        }

        size_t hdr_len = (size_t)(hdr_end - req_buf) + 4;
        *hdr_end = '\0';

        char method[16] = {0}, path[512] = {0}, range_hdr[128] = {0};
        sscanf(req_buf, "%15s %511s", method, path);

        size_t content_len = 0;
        char *line = strstr(req_buf, "\r\n");
        while (line) {
            line += 2;
            char *next = strstr(line, "\r\n");
            if (next) *next = '\0';
            if (strncasecmp(line, "Content-Length:", 15) == 0) {
                content_len = (size_t)strtoul(line + 15, NULL, 10);
            } else if (strncasecmp(line, "Range:", 6) == 0) {
                const char *v = line + 6;
                while (*v == ' ' || *v == '\t') v++;
                snprintf(range_hdr, sizeof(range_hdr), "%s", v);
            }
            line = next;
        }

        char *body = NULL;
        if (content_len > 0 && content_len <= 65536) {
            body = (char *)malloc(content_len + 1);
            if (body) {
                size_t already = pos - hdr_len;
                size_t copy = (already < content_len) ? already : content_len;
                if (copy > 0) memcpy(body, req_buf + hdr_len, copy);
                uint64_t body_t0 = armGetSystemTick();
                while (copy < content_len) {
                    int r = mbedtls_ssl_read(&ssl, (unsigned char *)body + copy, content_len - copy);
                    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                        if (armTicksToNs(armGetSystemTick() - body_t0) >= 5000000000ULL) break;
                        continue;
                    }
                    if (r <= 0) break;
                    copy += (size_t)r;
                }
                body[copy] = '\0';
            }
        }

        handle_request(&ssl, &nb, &cfg, method, path, range_hdr, body);
        free(body);
        break; // Connection: close
    }

    free(req_buf);
    if (!nb.stalled)
        mbedtls_ssl_close_notify(&ssl);
    mbedtls_net_free(client_fd);
    mbedtls_ssl_free(&ssl);
}

#define PIPENSX_CTRL_PORT 4155
#define MAX_CTRL_WORKERS 2
#define WORKER_STACK_SIZE 0xC000

typedef struct {
    int client_fd;
    volatile bool active;
    bool used;
    Thread th;
} CtrlWorkerSlot;

static CtrlWorkerSlot g_ctrl_workers[MAX_CTRL_WORKERS];
static u8 g_ctrl_worker_stacks[MAX_CTRL_WORKERS][WORKER_STACK_SIZE] __attribute__((aligned(0x1000)));
static u8 g_ctrl_listener_stack[0x4000] __attribute__((aligned(0x1000)));

static void serve_ctrl_client(int fd) {
    struct timeval tv_rx = { .tv_sec = 5, .tv_usec = 0 };
    struct timeval tv_tx = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_rx, sizeof(tv_rx));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_tx, sizeof(tv_tx));
    int nd = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));

    HttpConn conn = { .ssl = NULL, .fd = fd };
    char *req_buf = (char *)malloc(8192);
    if (!req_buf) {
        close(fd);
        return;
    }

    size_t pos = 0;
    char *hdr_end = NULL;
    uint64_t hdr_t0 = armGetSystemTick();
    while (pos < 8191) {
        int r = conn_read(&conn, (unsigned char *)req_buf + pos, 8191 - pos);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (armTicksToNs(armGetSystemTick() - hdr_t0) >= 5000000000ULL) break;
            continue;
        }
        if (r <= 0) break;
        pos += (size_t)r;
        req_buf[pos] = '\0';
        hdr_end = strstr(req_buf, "\r\n\r\n");
        if (hdr_end) break;
    }

    if (hdr_end) {
        size_t hdr_len = (size_t)(hdr_end - req_buf) + 4;
        *hdr_end = '\0';

        char method[16] = {0}, raw_path[512] = {0};
        sscanf(req_buf, "%15s %511s", method, raw_path);

        char path[512];
        snprintf(path, sizeof(path), "%s", raw_path);
        char *q = strchr(path, '?');
        if (q) *q = '\0';

        size_t content_len = 0;
        char *line = strstr(req_buf, "\r\n");
        while (line) {
            line += 2;
            char *next = strstr(line, "\r\n");
            if (next) *next = '\0';
            if (strncasecmp(line, "Content-Length:", 15) == 0) {
                content_len = (size_t)strtoul(line + 15, NULL, 10);
            }
            line = next;
        }

        char *body = NULL;
        if (content_len > 0 && content_len <= 65536) {
            body = (char *)malloc(content_len + 1);
            if (body) {
                size_t already = pos - hdr_len;
                size_t copy = (already < content_len) ? already : content_len;
                if (copy > 0) memcpy(body, req_buf + hdr_len, copy);
                uint64_t body_t0 = armGetSystemTick();
                while (copy < content_len) {
                    int r = conn_read(&conn, (unsigned char *)body + copy, content_len - copy);
                    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                        if (armTicksToNs(armGetSystemTick() - body_t0) >= 5000000000ULL) break;
                        continue;
                    }
                    if (r <= 0) break;
                    copy += (size_t)r;
                }
                body[copy] = '\0';
            }
        }

        sys_log("[ctrl] %s %s\n", method, path);
        TsConfig cfg;
        get_cached_config(&cfg);
        if (!handle_pipensx_request(&conn, &cfg, method, path, body)) {
            conn_send_json(&conn, 404, "{\"ok\":false,\"error\":\"not found\"}",
                           strcmp(method, "HEAD") == 0);
        }
        free(body);
    }

    free(req_buf);
    close(fd);
}

static void ctrl_worker_thread_fn(void *arg) {
    CtrlWorkerSlot *w = (CtrlWorkerSlot *)arg;
    serve_ctrl_client(w->client_fd);
    w->client_fd = -1;
    w->active = false;
}

static int open_listen_ctrl(volatile bool *running) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        sys_log("[ctrl] socket() fail errno=%d\n", errno);
        return -1;
    }
    int yes = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PIPENSX_CTRL_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    bool logged_bind_err = false;
    while (*running) {
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0) break;
        if (!logged_bind_err) {
            sys_log("[ctrl] bind 127.0.0.1:%d failed errno=%d\n", PIPENSX_CTRL_PORT, errno);
            logged_bind_err = true;
        }
        svcSleepThread(2000000000ULL);
    }
    if (!*running) { close(lfd); return -1; }
    if (listen(lfd, 8) != 0) {
        sys_log("[ctrl] listen() fail errno=%d\n", errno);
        close(lfd);
        return -1;
    }
    return lfd;
}

static void ctrl_listener_thread_fn(void *arg) {
    volatile bool *running = (volatile bool *)arg;
    int lfd = open_listen_ctrl(running);
    if (lfd < 0) return;

    sys_log("[ctrl] listening on 127.0.0.1:%d (plaintext HTTP/1.1)\n", PIPENSX_CTRL_PORT);
    sys_log_flush();

    while (*running) {
        struct pollfd pfd = { .fd = lfd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 500);
        bool sock_bad = (pr < 0 && errno != EINTR) ||
                        (pfd.revents & (POLLERR | POLLHUP | POLLNVAL));
        if (sock_bad) {
            close(lfd);
            lfd = -1;
            while (*running && (lfd = open_listen_ctrl(running)) < 0) {
                svcSleepThread(2000000000ULL);
            }
            if (lfd < 0) break;
            continue;
        }
        if (pr <= 0 || !(pfd.revents & POLLIN)) {
            continue;
        }

        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            svcSleepThread(50000000ULL);
            continue;
        }

        int slot_idx = -1;
        while (*running && slot_idx < 0) {
            for (int i = 0; i < MAX_CTRL_WORKERS; i++) {
                if (!g_ctrl_workers[i].active) {
                    if (g_ctrl_workers[i].used) {
                        threadWaitForExit(&g_ctrl_workers[i].th);
                        threadClose(&g_ctrl_workers[i].th);
                        g_ctrl_workers[i].used = false;
                    }
                    slot_idx = i;
                    break;
                }
            }
            if (slot_idx < 0) svcSleepThread(10000000ULL);
        }
        if (slot_idx < 0) { close(cfd); continue; }

        CtrlWorkerSlot *slot = &g_ctrl_workers[slot_idx];
        slot->client_fd = cfd;
        slot->active = true;
        if (R_SUCCEEDED(threadCreate(&slot->th, ctrl_worker_thread_fn, slot,
                                     g_ctrl_worker_stacks[slot_idx],
                                     sizeof(g_ctrl_worker_stacks[slot_idx]), 52, -2))) {
            slot->used = true;
            threadStart(&slot->th);
        } else {
            slot->active = false;
            slot->client_fd = -1;
            close(cfd);
        }
    }

    for (int i = 0; i < MAX_CTRL_WORKERS; i++) {
        if (g_ctrl_workers[i].used) {
            threadWaitForExit(&g_ctrl_workers[i].th);
            threadClose(&g_ctrl_workers[i].th);
            g_ctrl_workers[i].used = false;
        }
    }
    if (lfd >= 0) close(lfd);
}

#define MAX_WORKERS 4

typedef struct {
    mbedtls_net_context client_fd;
    mbedtls_ssl_config *conf;
    volatile bool active;
    bool used;
    Thread th;
} WorkerSlot;

static WorkerSlot g_workers[MAX_WORKERS];
static u8 g_worker_stacks[MAX_WORKERS][WORKER_STACK_SIZE] __attribute__((aligned(0x1000)));

static void client_thread_fn(void *arg) {
    WorkerSlot *w = (WorkerSlot *)arg;
    serve_client(&w->client_fd, w->conf);
    w->active = false;
}

static int open_listen_443(volatile bool *running) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        sys_log("[srv] socket() fail errno=%d\n", errno);
        return -1;
    }
    int yes = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(443);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    bool logged_bind_err = false;
    while (*running) {
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0) break;
        if (!logged_bind_err) {
            sys_log("[srv] bind :443 failed errno=%d\n", errno);
            logged_bind_err = true;
        }
        svcSleepThread(2000000000ULL);
    }
    if (!*running) { close(lfd); return -1; }
    if (listen(lfd, 32) != 0) {
        sys_log("[srv] listen() fail errno=%d\n", errno);
        close(lfd);
        return -1;
    }
    return lfd;
}

static void refresh_network_after_wake(const char *reason) {
    sys_log("[wake] recovering network (%s)\n", reason);
    ts_dns_clear_cache();
}

bool nim_server_run(volatile bool *running) {
    mutexInit(&g_sess_mutex);
    mutexInit(&g_drbg_mutex);
    mutexInit(&g_stat_mutex);
    mutexInit(&g_ncz_mutex);
    mutexInit(&g_cfg_mutex);
    mutexInit(&g_404_mutex);
    memset(g_sessions, 0, sizeof(g_sessions));
    memset(g_ctrl_workers, 0, sizeof(g_ctrl_workers));
    reload_cached_config(NULL);

    mbedtls_net_context listen_fd;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt srvcert;
    mbedtls_pk_context pkey;

    mbedtls_net_init(&listen_fd);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&ctr_drbg);
    mbedtls_ssl_config_init(&conf);
    mbedtls_x509_crt_init(&srvcert);
    mbedtls_pk_init(&pkey);

    const char *pers = "torrserver_nim";
    int rc = mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy,
                                   (const unsigned char *)pers, strlen(pers));
    if (rc != 0) { sys_log("[srv] ctr_drbg_seed -0x%04x\n", -rc); return false; }

    rc = mbedtls_x509_crt_parse_der(&srvcert, mirror_crt_bin, mirror_crt_bin_size);
    if (rc != 0) { sys_log("[srv] x509_crt_parse_der -0x%04x\n", -rc); return false; }

    rc = mbedtls_pk_parse_key(&pkey, mirror_key_bin, mirror_key_bin_size, NULL, 0);
    if (rc != 0) { sys_log("[srv] pk_parse_key -0x%04x\n", -rc); return false; }

    rc = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER,
                                     MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) return false;

    static const int srv_ciphers[] = {
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
        MBEDTLS_TLS_RSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA,
        MBEDTLS_TLS_RSA_WITH_AES_128_CBC_SHA,
        0
    };
    mbedtls_ssl_conf_ciphersuites(&conf, srv_ciphers);
    mbedtls_ssl_conf_rng(&conf, safe_drbg_random, &ctr_drbg);
    mbedtls_ssl_conf_ca_chain(&conf, srvcert.next, NULL);
    rc = mbedtls_ssl_conf_own_cert(&conf, &srvcert, &pkey);
    if (rc != 0) return false;

    int lfd = open_listen_443(running);
    if (lfd < 0) return false;
    listen_fd.fd = lfd;

    Thread ctrl_th;
    bool has_ctrl = R_SUCCEEDED(threadCreate(&ctrl_th, ctrl_listener_thread_fn,
                                             (void *)running,
                                             g_ctrl_listener_stack,
                                             sizeof(g_ctrl_listener_stack),
                                             50, -2));
    if (has_ctrl) threadStart(&ctrl_th);

    bool bgtc_valid = false;
    bool last_half_awake = sys_bgtc_is_half_awake(&bgtc_valid);
    uint64_t last_loop_tick = armGetSystemTick();
    uint64_t last_wake_tick = 0;

    sys_log("[srv] listening on 0.0.0.0:443 (torrserver-sysmodule v3 optimized, bgtc=%d)\n",
            (int)bgtc_valid);
    sys_log_flush();
    while (*running) {
        struct pollfd pfd = { .fd = listen_fd.fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 1000);
        uint64_t now_tick = armGetSystemTick();
        uint64_t gap_ns = armTicksToNs(now_tick - last_loop_tick);
        last_loop_tick = now_tick;

        bool cur_valid = false;
        bool cur_half_awake = sys_bgtc_is_half_awake(&cur_valid);
        bool wake_edge = (cur_valid && bgtc_valid && cur_half_awake != last_half_awake);
        last_half_awake = cur_half_awake;
        bgtc_valid = cur_valid;

        bool sock_bad = (pr < 0 && errno != EINTR) ||
                        (pfd.revents & (POLLERR | POLLHUP | POLLNVAL));
        bool has_client = (pr > 0) && (pfd.revents & POLLIN) && !sock_bad;
        bool tick_jump = (gap_ns > 5000000000ULL);
        bool wake_cd_ok = (last_wake_tick == 0 || armTicksToNs(now_tick - last_wake_tick) > 5000000000ULL);
        if (sock_bad || (wake_edge && !has_client && wake_cd_ok)) {
            const char *reason = wake_edge ? (cur_half_awake ? "half-awake-enter" : "half-awake-exit")
                                           : "listen-sock-error";
            last_wake_tick = now_tick;
            mbedtls_net_free(&listen_fd);
            refresh_network_after_wake(reason);
            int nlfd = -1;
            while (*running && (nlfd = open_listen_443(running)) < 0) {
                svcSleepThread(2000000000ULL);
            }
            if (nlfd < 0) break;
            listen_fd.fd = nlfd;
            last_loop_tick = armGetSystemTick();
            continue;
        } else if ((wake_edge || tick_jump) && wake_cd_ok) {
            // Do not close/reopen listen_fd on tick_jump (or wake_edge with a
            // pending client) unless sock_bad is true; only refresh DNS cache.
            last_wake_tick = now_tick;
            refresh_network_after_wake(wake_edge ? "wake-dns-only" : "tick-jump-dns-only");
        }
        if (mutexTryLock(&g_ncz_mutex)) {
            pkg_stream_maybe_reap_park();
            mutexUnlock(&g_ncz_mutex);
        }
        if (pr <= 0 || !(pfd.revents & POLLIN)) {
            sys_log_maybe_flush();
            continue;
        }

        mbedtls_net_context client_fd;
        mbedtls_net_init(&client_fd);
        rc = mbedtls_net_accept(&listen_fd, &client_fd, NULL, 0, NULL);
        if (rc != 0) {
            mbedtls_net_free(&client_fd);
            svcSleepThread(200000000ULL);
            continue;
        }
        int slot_idx = -1;
        while (*running && slot_idx < 0) {
            for (int i = 0; i < MAX_WORKERS; i++) {
                if (!g_workers[i].active) {
                    if (g_workers[i].used) {
                        threadWaitForExit(&g_workers[i].th);
                        threadClose(&g_workers[i].th);
                        g_workers[i].used = false;
                    }
                    slot_idx = i;
                    break;
                }
            }
            if (slot_idx < 0) svcSleepThread(10000000ULL);
        }
        if (slot_idx < 0) { mbedtls_net_free(&client_fd); continue; }

        TsConfig cfg;
        get_cached_config(&cfg);
        int prio = cfg.worker_prio;
        if (prio < 24 || prio > 63) prio = 56;

        WorkerSlot *slot = &g_workers[slot_idx];
        slot->client_fd = client_fd;
        slot->conf = &conf;
        slot->active = true;
        if (R_SUCCEEDED(threadCreate(&slot->th, client_thread_fn, slot,
                                     g_worker_stacks[slot_idx],
                                     sizeof(g_worker_stacks[slot_idx]), prio, -2))) {
            slot->used = true;
            threadStart(&slot->th);
        } else {
            slot->active = false;
            mbedtls_net_free(&slot->client_fd);
        }
        last_loop_tick = armGetSystemTick();
    }

    if (has_ctrl) {
        threadWaitForExit(&ctrl_th);
        threadClose(&ctrl_th);
    }

    for (int i = 0; i < MAX_WORKERS; i++) {
        if (g_workers[i].used) {
            threadWaitForExit(&g_workers[i].th);
            threadClose(&g_workers[i].th);
            g_workers[i].used = false;
        }
    }
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].valid) {
            pkg_session_close(&g_sessions[i].sess);
            g_sessions[i].valid = false;
        }
    }
    mutexLock(&g_ncz_mutex);
    pkg_stream_invalidate_park();
    mutexUnlock(&g_ncz_mutex);
    mbedtls_net_free(&listen_fd);
    mbedtls_x509_crt_free(&srvcert);
    mbedtls_pk_free(&pkey);
    mbedtls_ssl_config_free(&conf);
    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_entropy_free(&entropy);
    return true;
}
