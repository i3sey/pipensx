#include "torrserver_client.h"
#include "log.h"

#include <switch.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define CACHE_DIR       "sdmc:/switch/torrserver-cache"
#define INDEX_CACHE     "sdmc:/switch/torrserver-cache/index_v2.txt"
#define TASKS_CACHE     "sdmc:/switch/torrserver-cache/tasks.txt"
#define MAX_TITLES      64
#define MAX_PINNED      16
#define MAX_KNOWN_HASH  256
#define MAX_JSON_BODY   (1 * 1024 * 1024)

static Mutex g_ts_mutex;
static Mutex g_tls_rng_mutex;
static mbedtls_entropy_context g_tls_entropy;
static mbedtls_ctr_drbg_context g_tls_drbg;
static bool g_tls_rng_ready = false;
static TsTitleEntry g_titles[MAX_TITLES];
static size_t g_title_cnt = 0;

static TsTitleEntry g_pinned[MAX_PINNED];
static size_t g_pinned_cnt = 0;
static bool g_tasks_loaded = false;
static time_t g_tasks_mtime = 0;
static off_t g_tasks_size = -1;

#define DNS_CACHE_SLOTS 8
typedef struct {
    char host[128];
    char ip[64];
} DnsCacheEntry;
static DnsCacheEntry g_dns_cache[DNS_CACHE_SLOTS];
static int g_dns_cache_next = 0;

#define REDIR_CACHE_SLOTS 4
#define REDIR_CACHE_TTL_NS (120ULL * 1000000000ULL)
typedef struct {
    char orig[TS_DIRECT_URL_MAX];
    char target[TS_DIRECT_URL_MAX];
    uint64_t tick;
} RedirCacheEntry;
static RedirCacheEntry g_redir_cache[REDIR_CACHE_SLOTS];
static int g_redir_cache_next = 0;

static bool g_last_echo_ok = false;
static char g_last_echo_ver[64] = {0};

static char g_known_hashes[MAX_KNOWN_HASH][41];
static size_t g_known_cnt = 0;
static bool g_cache_loaded = false;
static uint64_t g_last_refresh_tick = 0;
static volatile bool g_ncz_streaming = false;

static int tls_client_random(void *p_rng, unsigned char *output, size_t output_len) {
    (void)p_rng;
    mutexLock(&g_tls_rng_mutex);
    int r = mbedtls_ctr_drbg_random(&g_tls_drbg, output, output_len);
    mutexUnlock(&g_tls_rng_mutex);
    return r;
}

void ts_client_init(void) {
    mutexInit(&g_ts_mutex);
    mutexInit(&g_tls_rng_mutex);
    mbedtls_entropy_init(&g_tls_entropy);
    mbedtls_ctr_drbg_init(&g_tls_drbg);
    const char *pers = "pipensx-native-tls-cli";
    if (mbedtls_ctr_drbg_seed(&g_tls_drbg, mbedtls_entropy_func, &g_tls_entropy,
                              (const unsigned char *)pers, strlen(pers)) == 0) {
        g_tls_rng_ready = true;
    }
}

void ts_set_ncz_streaming(bool active) {
    g_ncz_streaming = active;
}

void ts_dns_clear_cache(void) {
    mutexLock(&g_ts_mutex);
    memset(g_dns_cache, 0, sizeof(g_dns_cache));
    g_dns_cache_next = 0;
    memset(g_redir_cache, 0, sizeof(g_redir_cache));
    g_redir_cache_next = 0;
    mutexUnlock(&g_ts_mutex);
}

void ts_get_last_echo(bool *ok_out, char *ver_out, size_t ver_sz) {
    mutexLock(&g_ts_mutex);
    if (ok_out) *ok_out = g_last_echo_ok;
    if (ver_out && ver_sz > 0) snprintf(ver_out, ver_sz, "%s", g_last_echo_ver);
    mutexUnlock(&g_ts_mutex);
}

void ts_get_counts(size_t *indexed_out, size_t *pinned_out) {
    mutexLock(&g_ts_mutex);
    if (indexed_out) *indexed_out = g_title_cnt;
    if (pinned_out) *pinned_out = g_pinned_cnt;
    mutexUnlock(&g_ts_mutex);
}

// --- LAN UDP DNS resolver (queries router DNS from nifm first!) ---

static int dns_skip_name(const uint8_t *pkt, int pkt_len, int off) {
    int jumps = 0;
    while (off < pkt_len) {
        uint8_t len = pkt[off];
        if (len == 0) return off + 1;
        if ((len & 0xC0) == 0xC0) return (off + 2 <= pkt_len) ? (off + 2) : -1;
        off += 1 + len;
        if (++jumps > 64) return -1;
    }
    return -1;
}

static bool dns_resolve_ipv4_lan(const char *host, char *ip_out, size_t ip_sz) {
    struct in_addr ina;
    if (inet_aton(host, &ina) != 0) {
        snprintf(ip_out, ip_sz, "%.*s", (int)(ip_sz ? ip_sz - 1 : 0), host);
        return true;
    }

    mutexLock(&g_ts_mutex);
    for (int i = 0; i < DNS_CACHE_SLOTS; i++) {
        if (g_dns_cache[i].host[0] &&
            strcasecmp(g_dns_cache[i].host, host) == 0 &&
            g_dns_cache[i].ip[0]) {
            snprintf(ip_out, ip_sz, "%s", g_dns_cache[i].ip);
            mutexUnlock(&g_ts_mutex);
            return true;
        }
    }
    mutexUnlock(&g_ts_mutex);

    u32 servers[6] = {0};
    int server_cnt = 0;
    u32 cur_ip = 0, mask = 0, gw = 0, dns1 = 0, dns2 = 0;
    Result nrc = nifmGetCurrentIpConfigInfo(&cur_ip, &mask, &gw, &dns1, &dns2);
    if (R_SUCCEEDED(nrc)) {
        u32 cands[3] = { dns1, dns2, gw };
        for (int i = 0; i < 3; i++) {
            if (cands[i] == 0) continue;
            bool dup = false;
            for (int j = 0; j < server_cnt; j++) {
                if (servers[j] == cands[i]) dup = true;
            }
            if (!dup) servers[server_cnt++] = cands[i];
        }
    } else {
        sys_log("[dns] nifmGetCurrentIpConfigInfo rc=0x%08x\n", nrc);
    }
    struct in_addr fb0, fb1, fb2;
    inet_aton("192.168.1.1", &fb0);
    inet_aton("1.1.1.1", &fb1);
    inet_aton("8.8.8.8", &fb2);
    u32 fallbacks[3] = { fb0.s_addr, fb1.s_addr, fb2.s_addr };
    for (int i = 0; i < 3 && server_cnt < 6; i++) {
        bool dup = false;
        for (int j = 0; j < server_cnt; j++) {
            if (servers[j] == fallbacks[i]) dup = true;
        }
        if (!dup) servers[server_cnt++] = fallbacks[i];
    }

    uint8_t q[512];
    memset(q, 0, sizeof(q));
    q[0] = 0x42; q[1] = 0x55;
    q[2] = 0x01; q[5] = 0x01;

    int pos = 12;
    const char *p = host;
    while (*p && pos + 64 < (int)sizeof(q)) {
        const char *dot = strchr(p, '.');
        size_t l = dot ? (size_t)(dot - p) : strlen(p);
        if (l == 0 || l > 63) return false;
        q[pos++] = (uint8_t)l;
        memcpy(q + pos, p, l);
        pos += (int)l;
        p += l;
        if (*p == '.') p++;
    }
    q[pos++] = 0;
    q[pos++] = 0; q[pos++] = 1; // QTYPE A
    q[pos++] = 0; q[pos++] = 1; // QCLASS IN

    for (int s = 0; s < server_cnt; s++) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) continue;
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        dst.sin_addr.s_addr = servers[s];

        if (sendto(fd, q, (size_t)pos, 0, (struct sockaddr *)&dst, sizeof(dst)) == pos) {
            uint8_t r[512];
            ssize_t n = recvfrom(fd, r, sizeof(r), 0, NULL, NULL);
            if (n > 12 && r[0] == 0x42 && r[1] == 0x55) {
                int ancount = (r[6] << 8) | r[7];
                int off = dns_skip_name(r, (int)n, 12);
                if (off > 0 && off + 4 <= (int)n) {
                    off += 4;
                    for (int a = 0; a < ancount && off > 0 && off < (int)n; a++) {
                        off = dns_skip_name(r, (int)n, off);
                        if (off < 0 || off + 10 > (int)n) break;
                        uint16_t typ = (uint16_t)((r[off] << 8) | r[off + 1]);
                        uint16_t rdlen = (uint16_t)((r[off + 8] << 8) | r[off + 9]);
                        off += 10;
                        if (off + rdlen > (int)n) break;
                        if (typ == 1 && rdlen == 4) {
                            snprintf(ip_out, ip_sz, "%u.%u.%u.%u",
                                     r[off], r[off + 1], r[off + 2], r[off + 3]);
                            close(fd);
                            struct in_addr srv_a;
                            srv_a.s_addr = servers[s];
                            sys_log("[dns] %s -> %s (via %s)\n", host, ip_out, inet_ntoa(srv_a));
                            mutexLock(&g_ts_mutex);
                            int slot = -1;
                            for (int i = 0; i < DNS_CACHE_SLOTS; i++) {
                                if (g_dns_cache[i].host[0] &&
                                    strcasecmp(g_dns_cache[i].host, host) == 0) {
                                    slot = i;
                                    break;
                                }
                            }
                            if (slot < 0) {
                                slot = g_dns_cache_next;
                                g_dns_cache_next = (g_dns_cache_next + 1) % DNS_CACHE_SLOTS;
                            }
                            snprintf(g_dns_cache[slot].host, sizeof(g_dns_cache[slot].host), "%s", host);
                            snprintf(g_dns_cache[slot].ip, sizeof(g_dns_cache[slot].ip), "%s", ip_out);
                            mutexUnlock(&g_ts_mutex);
                            return true;
                        }
                        off += rdlen;
                    }
                }
            }
        }
        close(fd);
    }
    sys_log("[dns] failed to resolve %s (tried %d servers)\n", host, server_cnt);
    return false;
}

// --- HTTP/1.1 & HTTPS client ---

typedef struct {
    char *data;
    size_t size;
    size_t cap;
} MemBuf;

typedef struct {
    long status;
    int64_t content_len;
    MemBuf body;
} HttpResp;

static bool sock_send_all(int fd, const uint8_t *buf, size_t len) {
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

static bool tls_send_all(mbedtls_ssl_context *ssl, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int r = mbedtls_ssl_write(ssl, buf + sent, len - sent);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (r <= 0) return false;
        sent += (size_t)r;
    }
    return true;
}

static ssize_t url_io_recv(bool is_https, int fd, mbedtls_ssl_context *ssl,
                           uint8_t *buf, size_t len) {
    if (!is_https) {
        while (1) {
            ssize_t r = recv(fd, buf, len, 0);
            if (r < 0 && errno == EINTR) continue;
            return r;
        }
    }
    while (1) {
        int r = mbedtls_ssl_read(ssl, buf, len);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
            return 0;
        return (ssize_t)r;
    }
}

static bool ts_http_perform(const TsConfig *cfg, const char *method,
                            const char *path, const char *json_body,
                            const char *range_hdr,
                            TsStreamChunkCb stream_cb, void *stream_ctx,
                            HttpResp *resp_out) {
    char ip[64];
    if (!dns_resolve_ipv4_lan(cfg->host, ip, sizeof(ip))) return false;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        sys_log("[ts-http] socket() fail errno=%d\n", errno);
        return false;
    }

    struct timeval tv_rx = { .tv_sec = cfg->timeout_sec > 0 ? cfg->timeout_sec : 45, .tv_usec = 0 };
    struct timeval tv_tx = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_rx, sizeof(tv_rx));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_tx, sizeof(tv_tx));
    int rcvbuf = 0x40000;
    int sndbuf = 0x10000;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    int nd = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(cfg->port);
    inet_aton(ip, &sa.sin_addr);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        sys_log("[ts-http] connect %s://%s:%u (%s) fail errno=%d\n",
                cfg->is_https ? "https" : "http", cfg->host, cfg->port, ip, errno);
        close(fd);
        return false;
    }

    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    bool tls_init = false;
    bool tls_handshake_ok = false;
    char *req = NULL;
    char *hbuf = NULL;
    bool ok = false;

    if (cfg->is_https) {
        if (!g_tls_rng_ready) {
            sys_log("[ts-http] TLS RNG not ready\n");
            goto cleanup;
        }
        mbedtls_net_init(&net);
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        tls_init = true;
        net.fd = fd;

        int rc = mbedtls_ssl_config_defaults(&conf,
                                             MBEDTLS_SSL_IS_CLIENT,
                                             MBEDTLS_SSL_TRANSPORT_STREAM,
                                             MBEDTLS_SSL_PRESET_DEFAULT);
        if (rc == 0) {
            mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
            mbedtls_ssl_conf_rng(&conf, tls_client_random, NULL);
            rc = mbedtls_ssl_setup(&ssl, &conf);
        }
        if (rc == 0) {
            rc = mbedtls_ssl_set_hostname(&ssl, cfg->host);
        }
        if (rc == 0) {
            mbedtls_ssl_set_bio(&ssl, &net, mbedtls_net_send, mbedtls_net_recv, NULL);
            while ((rc = mbedtls_ssl_handshake(&ssl)) != 0) {
                if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE)
                    break;
            }
        }
        if (rc != 0) {
            sys_log("[ts-http] TLS handshake %s:%u failed -0x%04x\n",
                    cfg->host, cfg->port, -rc);
            goto cleanup;
        }
        tls_handshake_ok = true;
    }

    req = (char *)malloc(2048);
    if (!req) goto cleanup;

    char host_hdr[160];
    const uint16_t default_port = cfg->is_https ? 443 : 80;
    if (cfg->port != default_port) {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", cfg->host, cfg->port);
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s", cfg->host);
    }

    size_t body_len = (json_body && json_body[0]) ? strlen(json_body) : 0;
    int rn = snprintf(req, 2048,
                      "%s %s%s HTTP/1.1\r\n"
                      "Host: %s\r\n"
                      "User-Agent: pipensx-torrserver-sys/0.1\r\n"
                      "Accept: */*\r\n"
                      "Connection: close\r\n",
                      method, cfg->base_path, path, host_hdr);
    if (rn > 0 && rn < 2048 && cfg->auth_b64[0]) {
        rn += snprintf(req + rn, 2048 - rn, "Authorization: Basic %s\r\n", cfg->auth_b64);
    }
    if (rn > 0 && rn < 2048 && range_hdr && range_hdr[0]) {
        rn += snprintf(req + rn, 2048 - rn, "Range: bytes=%s\r\n", range_hdr);
    }
    if (rn > 0 && rn < 2048 && body_len > 0) {
        rn += snprintf(req + rn, 2048 - rn,
                       "Content-Type: application/json\r\n"
                       "Content-Length: %zu\r\n", body_len);
    }
    if (rn > 0 && rn < 2048) {
        rn += snprintf(req + rn, 2048 - rn, "\r\n");
    }

    ok = (rn > 0 && rn < 2048) &&
         (cfg->is_https
              ? (tls_send_all(&ssl, (const uint8_t *)req, (size_t)rn) &&
                 (body_len == 0 || tls_send_all(&ssl, (const uint8_t *)json_body, body_len)))
              : (sock_send_all(fd, (const uint8_t *)req, (size_t)rn) &&
                 (body_len == 0 || sock_send_all(fd, (const uint8_t *)json_body, body_len))));
    free(req);
    req = NULL;
    if (!ok) {
        sys_log("[ts-http] send fail %s %s%s (%s errno=%d)\n",
                method, cfg->base_path, path, cfg->is_https ? "https" : "http", errno);
        goto cleanup;
    }

    hbuf = (char *)malloc(16384);
    if (!hbuf) {
        ok = false;
        goto cleanup;
    }
    size_t hpos = 0;
    char *hdr_end = NULL;
    while (hpos < 16383) {
        ssize_t r = url_io_recv(cfg->is_https, fd, &ssl,
                                (uint8_t *)hbuf + hpos, 16383 - hpos);
        if (r <= 0) break;
        hpos += (size_t)r;
        hbuf[hpos] = '\0';
        hdr_end = strstr(hbuf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) {
        sys_log("[ts-http] no hdr_end %s %s%s (hpos=%zu %s errno=%d)\n",
                method, cfg->base_path, path, hpos, cfg->is_https ? "https" : "http", errno);
        ok = false;
        goto cleanup;
    }

    size_t hdr_bytes = (size_t)(hdr_end - hbuf) + 4;
    *hdr_end = '\0';
    long status = 0;
    const char *sp = strchr(hbuf, ' ');
    if (sp) status = strtol(sp + 1, NULL, 10);

    bool chunked = false;
    int64_t clen = -1;
    char *line = strstr(hbuf, "\r\n");
    while (line) {
        line += 2;
        char *next = strstr(line, "\r\n");
        if (next) *next = '\0';
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            clen = strtoll(line + 15, NULL, 10);
        } else if (strncasecmp(line, "Transfer-Encoding:", 18) == 0 &&
                   (strstr(line + 18, "chunked") || strstr(line + 18, "Chunked"))) {
            chunked = true;
        }
        line = next;
    }

    if (resp_out) {
        resp_out->status = status;
        resp_out->content_len = clen;
    }

    size_t extra_len = hpos - hdr_bytes;
    uint8_t *extra = (uint8_t *)(hbuf + hdr_bytes);

    if (status == 200 && range_hdr && range_hdr[0] && strncmp(range_hdr, "0-", 2)) {
        ok = false;
    } else if (stream_cb && (status == 200 || status == 206)) {
        uint64_t read_total = 0;
        uint64_t t_read_ticks = 0;
        uint64_t t_cb_ticks = 0;
        uint64_t t_start = armGetSystemTick();
        uint64_t t_last_log = t_start;
        if (extra_len > 0) {
            uint64_t tc0 = armGetSystemTick();
            if (stream_cb(extra, extra_len, stream_ctx) != extra_len) ok = false;
            t_cb_ticks += armGetSystemTick() - tc0;
            read_total += extra_len;
        }
        uint8_t *sbuf = (uint8_t *)malloc(65536);
        while (ok && sbuf && (clen < 0 || (int64_t)read_total < clen)) {
            uint64_t tr0 = armGetSystemTick();
            ssize_t r = url_io_recv(cfg->is_https, fd, &ssl, sbuf, 65536);
            t_read_ticks += armGetSystemTick() - tr0;
            if (r <= 0) {
                if (clen >= 0 && (int64_t)read_total < clen) {
                    sys_log("[ts-http] short read r=%zd errno=%d read=%llu/%lld\n",
                            r, errno, (unsigned long long)read_total, (long long)clen);
                    ok = false;
                }
                break;
            }
            uint64_t tc0 = armGetSystemTick();
            size_t handled = stream_cb(sbuf, (size_t)r, stream_ctx);
            t_cb_ticks += armGetSystemTick() - tc0;
            read_total += (uint64_t)r;
            if (handled != (size_t)r) {
                ok = false;
                break;
            }
            uint64_t now = armGetSystemTick();
            if (armTicksToNs(now - t_last_log) >= 5000000000ULL) {
                uint64_t dt_ms = armTicksToNs(now - t_start) / 1000000ULL;
                uint64_t rd_ms = armTicksToNs(t_read_ticks) / 1000000ULL;
                uint64_t cb_ms = armTicksToNs(t_cb_ticks) / 1000000ULL;
                uint64_t kbps = dt_ms ? (read_total * 1000ULL / dt_ms / 1024ULL) : 0;
                sys_log("[prof-in] in=%llu B dt=%llums rate=%lluKB/s read=%llums cb=%llums\n",
                        (unsigned long long)read_total, (unsigned long long)dt_ms,
                        (unsigned long long)kbps, (unsigned long long)rd_ms,
                        (unsigned long long)cb_ms);
                t_last_log = now;
            }
        }
        {
            uint64_t dt_ms = armTicksToNs(armGetSystemTick() - t_start) / 1000000ULL;
            uint64_t rd_ms = armTicksToNs(t_read_ticks) / 1000000ULL;
            uint64_t cb_ms = armTicksToNs(t_cb_ticks) / 1000000ULL;
            uint64_t kbps = dt_ms ? (read_total * 1000ULL / dt_ms / 1024ULL) : 0;
            sys_log("[prof-in] DONE in=%llu B dt=%llums rate=%lluKB/s read=%llums cb=%llums ok=%d\n",
                    (unsigned long long)read_total, (unsigned long long)dt_ms,
                    (unsigned long long)kbps, (unsigned long long)rd_ms,
                    (unsigned long long)cb_ms, (int)ok);
        }
        free(sbuf);
    } else if (resp_out) {
        MemBuf *mb = &resp_out->body;
        mb->cap = (clen > 0 && clen < MAX_JSON_BODY) ? ((size_t)clen + 16) : 32768;
        mb->data = (char *)malloc(mb->cap);
        mb->size = 0;
        if (mb->data && extra_len > 0) {
            if (extra_len + 1 > mb->cap) {
                char *nb = (char *)realloc(mb->data, extra_len + 16);
                if (nb) { mb->data = nb; mb->cap = extra_len + 16; }
            }
            if (extra_len < mb->cap) {
                memcpy(mb->data, extra, extra_len);
                mb->size = extra_len;
            }
        }
        while (mb->data && (clen < 0 || (int64_t)mb->size < clen)) {
            if (mb->size + 16384 + 1 > mb->cap) {
                size_t ncap = mb->cap * 2;
                if (ncap > MAX_JSON_BODY) ncap = MAX_JSON_BODY;
                if (mb->size + 1 >= ncap) break;
                char *nb = (char *)realloc(mb->data, ncap);
                if (!nb) break;
                mb->data = nb;
                mb->cap = ncap;
            }
            ssize_t r = url_io_recv(cfg->is_https, fd, &ssl,
                                    (uint8_t *)mb->data + mb->size,
                                    mb->cap - mb->size - 1);
            if (r <= 0) break;
            mb->size += (size_t)r;
        }
        if (mb->data) {
            mb->data[mb->size] = '\0';
            if (chunked && mb->size > 0) {
                size_t in_p = 0, out_p = 0;
                while (in_p < mb->size) {
                    char *crlf = strstr(mb->data + in_p, "\r\n");
                    if (!crlf) break;
                    size_t csz = (size_t)strtoul(mb->data + in_p, NULL, 16);
                    in_p = (size_t)(crlf - mb->data) + 2;
                    if (csz == 0 || in_p + csz > mb->size) break;
                    memmove(mb->data + out_p, mb->data + in_p, csz);
                    out_p += csz;
                    in_p += csz + 2;
                }
                mb->size = out_p;
                mb->data[mb->size] = '\0';
            }
        }
    }

cleanup:
    free(req);
    free(hbuf);
    if (tls_init) {
        if (tls_handshake_ok)
            mbedtls_ssl_close_notify(&ssl);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
    }
    close(fd);
    return ok;
}

bool ts_echo(const TsConfig *cfg, char *ver_out, size_t ver_sz) {
    TsConfig echo_cfg = *cfg;
    if (echo_cfg.timeout_sec <= 0 || echo_cfg.timeout_sec > 3)
        echo_cfg.timeout_sec = 3;
    HttpResp resp;
    memset(&resp, 0, sizeof(resp));
    if (!ts_http_perform(&echo_cfg, "GET", "/echo", NULL, NULL, NULL, NULL, &resp)) {
        free(resp.body.data);
        mutexLock(&g_ts_mutex);
        g_last_echo_ok = false;
        g_last_echo_ver[0] = '\0';
        mutexUnlock(&g_ts_mutex);
        return false;
    }
    bool ok = (resp.status == 200 && resp.body.data && resp.body.size > 0);
    char ver_tmp[64] = {0};
    if (ok) {
        snprintf(ver_tmp, sizeof(ver_tmp), "%s", resp.body.data);
        size_t l = strlen(ver_tmp);
        while (l > 0 && (ver_tmp[l - 1] == '\r' || ver_tmp[l - 1] == '\n' || ver_tmp[l - 1] == ' '))
            ver_tmp[--l] = '\0';
    }
    mutexLock(&g_ts_mutex);
    g_last_echo_ok = ok;
    snprintf(g_last_echo_ver, sizeof(g_last_echo_ver), "%s", ver_tmp);
    mutexUnlock(&g_ts_mutex);
    if (ok && ver_out && ver_sz > 0) {
        snprintf(ver_out, ver_sz, "%s", ver_tmp);
    }
    free(resp.body.data);
    return ok;
}

bool ts_wake_torrent(const TsConfig *cfg, const char *hash) {
    char body[256];
    snprintf(body, sizeof(body),
             "{\"action\":\"add\",\"link\":\"magnet:?xt=urn:btih:%.40s\",\"save_to_db\":true}",
             hash);
    HttpResp resp;
    memset(&resp, 0, sizeof(resp));
    bool ok = ts_http_perform(cfg, "POST", "/torrents", body, NULL, NULL, NULL, &resp);
    bool good = ok && resp.status == 200;
    free(resp.body.data);
    return good;
}

void ts_build_play_path(const char *hash, uint32_t file_id, char *path_out, size_t path_sz) {
    snprintf(path_out, path_sz, "/play/%s/%u", hash, file_id);
}

static bool is_direct_url(const char *path) {
    return path && (strncmp(path, "https://", 8) == 0 ||
                    strncmp(path, "http://", 7) == 0);
}

static bool parse_direct_url(const char *url, bool *is_https_out,
                             char *host_out, size_t host_sz,
                             uint16_t *port_out,
                             char *req_path_out, size_t req_path_sz) {
    if (!url) return false;
    bool is_https = false;
    const char *p = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        is_https = true;
        p = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        is_https = false;
        p = url + 7;
    } else {
        return false;
    }
    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : (p + strlen(p));
    const char *colon = NULL;
    for (const char *c = p; c < host_end; c++) {
        if (*c == ':') { colon = c; break; }
    }
    size_t hlen = colon ? (size_t)(colon - p) : (size_t)(host_end - p);
    if (hlen == 0 || hlen >= host_sz) return false;
    memcpy(host_out, p, hlen);
    host_out[hlen] = '\0';

    uint16_t port = is_https ? 443 : 80;
    if (colon) {
        long pv = strtol(colon + 1, NULL, 10);
        if (pv <= 0 || pv > 65535) return false;
        port = (uint16_t)pv;
    }
    if (slash) {
        snprintf(req_path_out, req_path_sz, "%s", slash);
    } else {
        snprintf(req_path_out, req_path_sz, "/");
    }
    *is_https_out = is_https;
    *port_out = port;
    return true;
}

static bool redir_cache_lookup(const char *orig, char *target_out, size_t target_sz) {
    uint64_t now = armGetSystemTick();
    bool found = false;
    mutexLock(&g_ts_mutex);
    for (int i = 0; i < REDIR_CACHE_SLOTS; i++) {
        if (g_redir_cache[i].orig[0] &&
            strcmp(g_redir_cache[i].orig, orig) == 0 &&
            g_redir_cache[i].target[0] &&
            armTicksToNs(now - g_redir_cache[i].tick) < REDIR_CACHE_TTL_NS) {
            snprintf(target_out, target_sz, "%s", g_redir_cache[i].target);
            found = true;
            break;
        }
    }
    mutexUnlock(&g_ts_mutex);
    return found;
}

static void redir_cache_store(const char *orig, const char *target) {
    if (!orig || !target || strcmp(orig, target) == 0) return;
    uint64_t now = armGetSystemTick();
    mutexLock(&g_ts_mutex);
    int slot = -1;
    for (int i = 0; i < REDIR_CACHE_SLOTS; i++) {
        if (g_redir_cache[i].orig[0] && strcmp(g_redir_cache[i].orig, orig) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = g_redir_cache_next;
        g_redir_cache_next = (g_redir_cache_next + 1) % REDIR_CACHE_SLOTS;
    }
    snprintf(g_redir_cache[slot].orig, sizeof(g_redir_cache[slot].orig), "%s", orig);
    snprintf(g_redir_cache[slot].target, sizeof(g_redir_cache[slot].target), "%s", target);
    g_redir_cache[slot].tick = now;
    mutexUnlock(&g_ts_mutex);
}

static void redir_cache_evict(const char *orig) {
    mutexLock(&g_ts_mutex);
    for (int i = 0; i < REDIR_CACHE_SLOTS; i++) {
        if (g_redir_cache[i].orig[0] && strcmp(g_redir_cache[i].orig, orig) == 0) {
            g_redir_cache[i].orig[0] = '\0';
            g_redir_cache[i].target[0] = '\0';
        }
    }
    mutexUnlock(&g_ts_mutex);
}

static bool ts_http_perform_url(const TsConfig *cfg, const char *initial_url,
                                const char *range_hdr,
                                TsStreamChunkCb stream_cb, void *stream_ctx,
                                HttpResp *resp_out) {
    char *cur_url = (char *)malloc(TS_DIRECT_URL_MAX);
    char *req_path = (char *)malloc(TS_DIRECT_URL_MAX);
    char *location = (char *)malloc(TS_DIRECT_URL_MAX);
    if (!cur_url || !req_path || !location) {
        free(cur_url);
        free(req_path);
        free(location);
        return false;
    }
    bool used_cached_redir = redir_cache_lookup(initial_url, cur_url, TS_DIRECT_URL_MAX);
    if (!used_cached_redir) {
        snprintf(cur_url, TS_DIRECT_URL_MAX, "%s", initial_url);
    }
    bool redirected = false;

    for (int hop = 0; hop < 4; hop++) {
        bool is_https = false;
        char host[128] = {0};
        uint16_t port = 443;
        req_path[0] = '\0';
        location[0] = '\0';
        if (!parse_direct_url(cur_url, &is_https, host, sizeof(host),
                              &port, req_path, TS_DIRECT_URL_MAX)) {
            sys_log("[url-http] bad url: %.96s\n", cur_url);
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }

        char ip[64] = {0};
        if (!dns_resolve_ipv4_lan(host, ip, sizeof(ip))) {
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }

        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            sys_log("[url-http] socket() fail errno=%d\n", errno);
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }

        struct timeval tv_rx = { .tv_sec = cfg->timeout_sec > 0 ? cfg->timeout_sec : 45, .tv_usec = 0 };
        struct timeval tv_tx = { .tv_sec = 15, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv_rx, sizeof(tv_rx));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv_tx, sizeof(tv_tx));
        int rcvbuf = 0x40000;
        int sndbuf = 0x10000;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        int nd = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        inet_aton(ip, &sa.sin_addr);

        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            sys_log("[url-http] connect %s:%u (%s) fail errno=%d\n", host, port, ip, errno);
            close(fd);
            if (used_cached_redir) {
                redir_cache_evict(initial_url);
                used_cached_redir = false;
                redirected = false;
                snprintf(cur_url, TS_DIRECT_URL_MAX, "%s", initial_url);
                continue;
            }
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }

        mbedtls_net_context net;
        mbedtls_ssl_context ssl;
        mbedtls_ssl_config conf;
        bool tls_init = false;
        if (is_https) {
            if (!g_tls_rng_ready) {
                sys_log("[url-http] TLS RNG not ready\n");
                close(fd);
                free(cur_url);
                free(req_path);
                free(location);
                return false;
            }
            mbedtls_net_init(&net);
            mbedtls_ssl_init(&ssl);
            mbedtls_ssl_config_init(&conf);
            tls_init = true;
            net.fd = fd;

            int rc = mbedtls_ssl_config_defaults(&conf,
                                                 MBEDTLS_SSL_IS_CLIENT,
                                                 MBEDTLS_SSL_TRANSPORT_STREAM,
                                                 MBEDTLS_SSL_PRESET_DEFAULT);
            if (rc == 0) {
                mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
                mbedtls_ssl_conf_rng(&conf, tls_client_random, NULL);
                rc = mbedtls_ssl_setup(&ssl, &conf);
            }
            if (rc == 0) {
                rc = mbedtls_ssl_set_hostname(&ssl, host);
            }
            if (rc == 0) {
                mbedtls_ssl_set_bio(&ssl, &net, mbedtls_net_send, mbedtls_net_recv, NULL);
                while ((rc = mbedtls_ssl_handshake(&ssl)) != 0) {
                    if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE)
                        break;
                }
            }
            if (rc != 0) {
                sys_log("[url-http] TLS handshake %s failed -0x%04x\n", host, -rc);
                mbedtls_ssl_free(&ssl);
                mbedtls_ssl_config_free(&conf);
                close(fd);
                if (used_cached_redir) {
                    redir_cache_evict(initial_url);
                    used_cached_redir = false;
                    redirected = false;
                    snprintf(cur_url, TS_DIRECT_URL_MAX, "%s", initial_url);
                    continue;
                }
                free(cur_url);
                free(req_path);
                free(location);
                return false;
            }
        }

        char *req = (char *)malloc(4096);
        if (!req) {
            if (tls_init) { mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); }
            close(fd);
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }
        int rn = snprintf(req, 4096,
                          "GET %s HTTP/1.1\r\n"
                          "Host: %s\r\n"
                          "User-Agent: pipensx-native-sys/0.1\r\n"
                          "Accept: */*\r\n"
                          "Connection: close\r\n",
                          req_path, host);
        if (range_hdr && range_hdr[0]) {
            rn += snprintf(req + rn, 4096 - rn, "Range: bytes=%s\r\n", range_hdr);
        }
        rn += snprintf(req + rn, 4096 - rn, "\r\n");

        bool ok = (rn > 0 && rn < 4096) &&
                  (is_https ? tls_send_all(&ssl, (const uint8_t *)req, (size_t)rn)
                            : sock_send_all(fd, (const uint8_t *)req, (size_t)rn));
        free(req);
        if (!ok) {
            sys_log("[url-http] send fail %s\n", host);
            if (tls_init) { mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); }
            close(fd);
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }

        char *hbuf = (char *)malloc(16384);
        if (!hbuf) {
            if (tls_init) { mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); }
            close(fd);
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }
        size_t hpos = 0;
        char *hdr_end = NULL;
        while (hpos < 16383) {
            ssize_t r = url_io_recv(is_https, fd, &ssl, (uint8_t *)hbuf + hpos, 16383 - hpos);
            if (r <= 0) break;
            hpos += (size_t)r;
            hbuf[hpos] = '\0';
            hdr_end = strstr(hbuf, "\r\n\r\n");
            if (hdr_end) break;
        }
        if (!hdr_end) {
            sys_log("[url-http] no hdr_end %s (hpos=%zu)\n", host, hpos);
            free(hbuf);
            if (tls_init) { mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); }
            close(fd);
            if (used_cached_redir) {
                redir_cache_evict(initial_url);
                used_cached_redir = false;
                redirected = false;
                snprintf(cur_url, TS_DIRECT_URL_MAX, "%s", initial_url);
                continue;
            }
            free(cur_url);
            free(req_path);
            free(location);
            return false;
        }

        size_t hdr_bytes = (size_t)(hdr_end - hbuf) + 4;
        *hdr_end = '\0';
        long status = 0;
        const char *sp = strchr(hbuf, ' ');
        if (sp) status = strtol(sp + 1, NULL, 10);

        int64_t clen = -1;
        char *line = strstr(hbuf, "\r\n");
        while (line) {
            line += 2;
            char *next = strstr(line, "\r\n");
            if (next) *next = '\0';
            if (strncasecmp(line, "Content-Length:", 15) == 0) {
                clen = strtoll(line + 15, NULL, 10);
            } else if (strncasecmp(line, "Location:", 9) == 0) {
                const char *v = line + 9;
                while (*v == ' ' || *v == '\t') v++;
                snprintf(location, TS_DIRECT_URL_MAX, "%s", v);
            }
            line = next;
        }

        if ((status == 301 || status == 302 || status == 303 ||
             status == 307 || status == 308) && is_direct_url(location)) {
            free(hbuf);
            if (tls_init) { mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); }
            close(fd);
            snprintf(cur_url, TS_DIRECT_URL_MAX, "%s", location);
            redirected = true;
            continue;
        }
        if (used_cached_redir && status != 200 && status != 206) {
            sys_log("[url-http] cached redir %s HTTP %ld, retrying initial URL\n",
                    host, status);
            redir_cache_evict(initial_url);
            used_cached_redir = false;
            redirected = false;
            free(hbuf);
            if (tls_init) { mbedtls_ssl_free(&ssl); mbedtls_ssl_config_free(&conf); }
            close(fd);
            snprintf(cur_url, TS_DIRECT_URL_MAX, "%s", initial_url);
            continue;
        }
        if (redirected && (status == 200 || status == 206)) {
            redir_cache_store(initial_url, cur_url);
        }
        if (status != 200 && status != 206) {
            sys_log("[url-http] %s HTTP %ld (clen=%lld)\n",
                    host, status, (long long)clen);
        }

        if (resp_out) {
            resp_out->status = status;
            resp_out->content_len = clen;
        }

        size_t extra_len = hpos - hdr_bytes;
        uint8_t *extra = (uint8_t *)(hbuf + hdr_bytes);

        bool range_nonzero = (range_hdr && range_hdr[0] && strncmp(range_hdr, "0-", 2) != 0);
        if (range_nonzero && status == 200) {
            sys_log("[url-http] %s ignored Range=%s (got HTTP 200)\n", host, range_hdr);
            ok = false;
        } else if (stream_cb && (status == 200 || status == 206)) {
            uint64_t read_total = 0;
            uint64_t t_start = armGetSystemTick();
            uint64_t t_last_log = t_start;
            if (extra_len > 0) {
                if (stream_cb(extra, extra_len, stream_ctx) != extra_len) ok = false;
                read_total += extra_len;
            }
            uint8_t *sbuf = (uint8_t *)malloc(65536);
            while (ok && sbuf && (clen < 0 || (int64_t)read_total < clen)) {
                ssize_t r = url_io_recv(is_https, fd, &ssl, sbuf, 65536);
                if (r <= 0) {
                    if (clen >= 0 && (int64_t)read_total < clen) {
                        sys_log("[url-http] short read r=%zd read=%llu/%lld\n",
                                r, (unsigned long long)read_total, (long long)clen);
                        ok = false;
                    }
                    break;
                }
                size_t handled = stream_cb(sbuf, (size_t)r, stream_ctx);
                read_total += (uint64_t)r;
                if (handled != (size_t)r) {
                    ok = false;
                    break;
                }
                uint64_t now = armGetSystemTick();
                if (armTicksToNs(now - t_last_log) >= 5000000000ULL) {
                    uint64_t dt_ms = armTicksToNs(now - t_start) / 1000000ULL;
                    uint64_t kbps = dt_ms ? (read_total * 1000ULL / dt_ms / 1024ULL) : 0;
                    sys_log("[url-in] in=%llu B dt=%llums rate=%lluKB/s\n",
                            (unsigned long long)read_total,
                            (unsigned long long)dt_ms,
                            (unsigned long long)kbps);
                    t_last_log = now;
                }
            }
            free(sbuf);
        } else if (resp_out) {
            MemBuf *mb = &resp_out->body;
            mb->cap = (clen > 0 && clen < MAX_JSON_BODY) ? ((size_t)clen + 16) : 32768;
            mb->data = (char *)malloc(mb->cap);
            mb->size = 0;
            if (mb->data && extra_len > 0) {
                if (extra_len + 1 > mb->cap) {
                    char *nb = (char *)realloc(mb->data, extra_len + 16);
                    if (nb) { mb->data = nb; mb->cap = extra_len + 16; }
                }
                if (extra_len < mb->cap) {
                    memcpy(mb->data, extra, extra_len);
                    mb->size = extra_len;
                }
            }
            while (mb->data && (clen < 0 || (int64_t)mb->size < clen)) {
                if (mb->size + 16384 + 1 > mb->cap) {
                    size_t ncap = mb->cap * 2;
                    if (ncap > MAX_JSON_BODY) ncap = MAX_JSON_BODY;
                    if (mb->size + 1 >= ncap) break;
                    char *nb = (char *)realloc(mb->data, ncap);
                    if (!nb) break;
                    mb->data = nb;
                    mb->cap = ncap;
                }
                ssize_t r = url_io_recv(is_https, fd, &ssl,
                                        (uint8_t *)mb->data + mb->size,
                                        mb->cap - mb->size - 1);
                if (r <= 0) break;
                mb->size += (size_t)r;
            }
            if (mb->data) mb->data[mb->size] = '\0';
        }

        free(hbuf);
        if (tls_init) {
            mbedtls_ssl_close_notify(&ssl);
            mbedtls_ssl_free(&ssl);
            mbedtls_ssl_config_free(&conf);
        }
        close(fd);
        free(cur_url);
        free(req_path);
        free(location);
        return ok;
    }

    sys_log("[url-http] too many redirects\n");
    free(cur_url);
    free(req_path);
    free(location);
    return false;
}

typedef struct {
    uint8_t *dst;
    size_t capacity;
    size_t used;
} RangeBuffer;

static size_t copy_range_chunk(const uint8_t *data, size_t size, void *ctx) {
    RangeBuffer *buf = ctx;
    if (size > buf->capacity - buf->used) return 0;
    memcpy(buf->dst + buf->used, data, size);
    buf->used += size;
    return size;
}

bool ts_http_range_fetch(const TsConfig *cfg, const char *path,
                         uint64_t start, size_t len,
                         uint8_t *out_buf, size_t *out_read) {
    // In particular, never buffer a second NCZBLOCK in the small BSD/TLS heap.
    *out_read = 0;
    if (!len) return true;
    if (!out_buf || len > UINT64_MAX - start) return false;
    RangeBuffer buf = {out_buf, len, 0};
    if (!ts_http_stream_range(cfg, path, start, start + len - 1, copy_range_chunk, &buf))
        return false;
    *out_read = buf.used;
    return true;
}

bool ts_http_stream_range(const TsConfig *cfg, const char *path,
                          uint64_t start, uint64_t end_inclusive,
                          TsStreamChunkCb cb, void *ctx) {
    char range_hdr[96];
    if (end_inclusive == UINT64_MAX) {
        snprintf(range_hdr, sizeof(range_hdr), "%llu-", (unsigned long long)start);
    } else {
        snprintf(range_hdr, sizeof(range_hdr), "%llu-%llu",
                 (unsigned long long)start, (unsigned long long)end_inclusive);
    }
    HttpResp resp;
    memset(&resp, 0, sizeof(resp));
    bool ok = is_direct_url(path)
        ? ts_http_perform_url(cfg, path, range_hdr, cb, ctx, &resp)
        : ts_http_perform(cfg, "GET", path, NULL, range_hdr, cb, ctx, &resp);
    free(resp.body.data);
    return ok && (resp.status == 200 || resp.status == 206);
}

// --- Minimal JSON scanner & strict Patch filename parser ---

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *skip_json_str(const char *p) {
    if (*p != '"') return p;
    p++;
    while (*p) {
        if (*p == '\\' && p[1]) { p += 2; continue; }
        if (*p == '"') return p + 1;
        p++;
    }
    return p;
}

static const char *skip_json_val(const char *p) {
    p = skip_ws(p);
    if (*p == '"') return skip_json_str(p);
    if (*p == '{' || *p == '[') {
        char open = *p, close = (open == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') { p = skip_json_str(p); continue; }
            if (*p == open) depth++;
            else if (*p == close) depth--;
            p++;
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
    return p;
}

static bool extract_json_str(const char *p, char *out, size_t out_sz) {
    if (*p != '"') return false;
    p++;
    size_t pos = 0;
    while (*p && *p != '"') {
        char ch = *p++;
        if (ch == '\\' && *p) {
            char esc = *p++;
            switch (esc) {
                case '"': ch = '"'; break;
                case '\\': ch = '\\'; break;
                case '/': ch = '/'; break;
                case 'n': ch = '\n'; break;
                case 'r': ch = '\r'; break;
                case 't': ch = '\t'; break;
                default: ch = esc; break;
            }
        }
        if (pos + 1 < out_sz) out[pos++] = ch;
    }
    out[pos] = '\0';
    return *p == '"';
}

static bool ends_with_ci(const char *s, const char *suf) {
    size_t sl = strlen(s), sufl = strlen(suf);
    if (sl < sufl) return false;
    return strcasecmp(s + sl - sufl, suf) == 0;
}

// Base + Patch filter: .nsp/.nsz basename must carry a 16-hex TID starting with "01",
// where (tid & 0xFFF) == 0x000 (Base Application; [v0] optional) or == 0x800 (Patch; version > 0 required).
// Non-01... homebrew NSPs and DLC (...001..7FF, ...801..FFF) are rejected.
static bool parse_package_filename(const char *path, uint8_t *is_patch_out,
                                   char base_tid_out[17], char title_id_out[17],
                                   uint32_t *ver_out, bool *is_nsz_out) {
    const char *base = strrchr(path, '/');
    const char *bs = strrchr(path, '\\');
    if (bs && (!base || bs > base)) base = bs;
    base = base ? (base + 1) : path;

    bool is_nsp = ends_with_ci(base, ".nsp");
    bool is_nsz = ends_with_ci(base, ".nsz");
    if (!is_nsp && !is_nsz) return false;

    uint64_t found_tid_val = 0;
    uint8_t is_patch = 0;
    bool found_tid = false;
    size_t blen = strlen(base);
    for (size_t i = 0; i + 16 <= blen; i++) {
        if (i > 0 && isxdigit((unsigned char)base[i - 1])) continue;
        if (i + 16 < blen && isxdigit((unsigned char)base[i + 16])) continue;
        if (base[i] != '0' || base[i + 1] != '1') continue;
        bool all_hex = true;
        for (size_t j = 0; j < 16; j++) {
            if (!isxdigit((unsigned char)base[i + j])) { all_hex = false; break; }
        }
        if (!all_hex) continue;
        char tmp[17];
        memcpy(tmp, base + i, 16);
        tmp[16] = '\0';
        uint64_t tid = strtoull(tmp, NULL, 16);
        uint64_t low = tid & 0xFFFULL;
        if (low == 0x000ULL) {
            found_tid_val = tid;
            is_patch = 0;
            found_tid = true;
            break;
        } else if (low == 0x800ULL) {
            found_tid_val = tid;
            is_patch = 1;
            found_tid = true;
            break;
        }
    }
    if (!found_tid) return false;

    uint32_t ver = 0;
    bool has_ver = false;
    for (size_t i = 0; i + 2 < blen; i++) {
        char c = base[i];
        if ((c == 'v' || c == 'V') && isdigit((unsigned char)base[i + 1])) {
            char prev = (i > 0) ? base[i - 1] : '[';
            if (prev == '[' || prev == '(' || prev == '.' || prev == '_' || prev == ' ' || prev == '-') {
                char *end = NULL;
                unsigned long v = strtoul(base + i + 1, &end, 10);
                if (end && end > base + i + 1 &&
                    (*end == ']' || *end == ')' || *end == '.' || *end == '_' || *end == ' ' || *end == '\0')) {
                    ver = (uint32_t)v;
                    has_ver = true;
                    break;
                }
            }
        }
    }

    if (is_patch) {
        if (!has_ver || ver == 0) return false;
    } else {
        // Base Application: [v0] is optional; ignore stray small numbers like "v2" in title text
        if (!has_ver || (ver != 0 && (ver % 65536U) != 0)) {
            ver = 0;
        }
    }

    uint64_t btid = found_tid_val & ~0xFFFULL;
    snprintf(base_tid_out, 17, "%016llx", (unsigned long long)btid);
    snprintf(title_id_out, 17, "%016llx", (unsigned long long)found_tid_val);
    *is_patch_out = is_patch;
    *ver_out = ver;
    *is_nsz_out = is_nsz;
    return true;
}

static void upsert_title_locked(const TsTitleEntry *cand) {
    for (size_t i = 0; i < g_title_cnt; i++) {
        if (strcmp(g_titles[i].title_id, cand->title_id) == 0) {
            if (cand->version > g_titles[i].version ||
                (cand->version == g_titles[i].version && (!cand->is_nsz || g_titles[i].is_nsz))) {
                g_titles[i] = *cand;
            }
            return;
        }
    }
    if (g_title_cnt < MAX_TITLES) {
        g_titles[g_title_cnt++] = *cand;
    }
}

static bool is_known_hash_locked(const char *hash) {
    for (size_t i = 0; i < g_known_cnt; i++) {
        if (strcasecmp(g_known_hashes[i], hash) == 0) return true;
    }
    return false;
}

static void add_known_hash_locked(const char *hash) {
    if (is_known_hash_locked(hash)) return;
    if (g_known_cnt < MAX_KNOWN_HASH) {
        snprintf(g_known_hashes[g_known_cnt++], 41, "%s", hash);
    }
}

static void load_index_cache_locked(void) {
    if (g_cache_loaded) return;
    g_cache_loaded = true;
    FILE *f = fopen(INDEX_CACHE, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "KNOWN ", 6) == 0) {
            char h[41] = {0};
            if (sscanf(line + 6, "%40s", h) == 1 && strlen(h) == 40) {
                add_known_hash_locked(h);
            }
        } else if (strncmp(line, "TITLE ", 6) == 0) {
            TsTitleEntry e;
            memset(&e, 0, sizeof(e));
            unsigned long long sz = 0;
            int is_p = 0, nsz = 0;
            if (sscanf(line + 6, "%d %16s %16s %u %40s %u %llu %d",
                       &is_p, e.base_tid, e.title_id, &e.version,
                       e.hash, &e.file_id, &sz, &nsz) == 8) {
                e.is_patch = (uint8_t)(is_p != 0);
                e.file_size = (uint64_t)sz;
                e.is_nsz = (nsz != 0);
                upsert_title_locked(&e);
            }
        }
    }
    fclose(f);
    sys_log("[ts-idx] loaded SD cache v2: known=%zu titles=%zu\n", g_known_cnt, g_title_cnt);
}

static void save_index_cache_locked(void) {
    mkdir(CACHE_DIR, 0777);
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", INDEX_CACHE);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (size_t i = 0; i < g_known_cnt; i++) {
        fprintf(f, "KNOWN %s\n", g_known_hashes[i]);
    }
    for (size_t i = 0; i < g_title_cnt; i++) {
        const TsTitleEntry *e = &g_titles[i];
        fprintf(f, "TITLE %u %s %s %u %s %u %llu %d\n",
                (unsigned)e->is_patch, e->base_tid, e->title_id, e->version,
                e->hash, e->file_id, (unsigned long long)e->file_size,
                e->is_nsz ? 1 : 0);
    }
    fclose(f);
    if (rename(tmp, INDEX_CACHE) != 0) {
        unlink(INDEX_CACHE);
        rename(tmp, INDEX_CACHE);
    }
}

// Scan JSON array of {"id":N,"path":"...","length":N} objects (either file_stats or data.Files).
static size_t scan_files_array_locked(const char *arr_start, const char *hash) {
    size_t found = 0;
    const char *p = skip_ws(arr_start);
    if (*p != '[') return 0;
    p++;
    while (*p) {
        p = skip_ws(p);
        if (*p == ']' || *p == '\0') break;
        if (*p == ',') { p++; continue; }
        if (*p != '{') { p = skip_json_val(p); continue; }
        p++;

        uint32_t fid = 0;
        uint64_t flen = 0;
        char fpath[512] = {0};

        while (*p && *p != '}') {
            p = skip_ws(p);
            if (*p == ',') { p++; continue; }
            if (*p != '"') break;
            char key[32] = {0};
            extract_json_str(p, key, sizeof(key));
            p = skip_ws(skip_json_str(p));
            if (*p != ':') break;
            p = skip_ws(p + 1);
            if (strcmp(key, "id") == 0 && isdigit((unsigned char)*p)) {
                fid = (uint32_t)strtoul(p, NULL, 10);
            } else if (strcmp(key, "length") == 0 && isdigit((unsigned char)*p)) {
                flen = (uint64_t)strtoull(p, NULL, 10);
            } else if (strcmp(key, "path") == 0 && *p == '"') {
                extract_json_str(p, fpath, sizeof(fpath));
            }
            p = skip_json_val(p);
        }
        if (*p == '}') p++;

        if (fid > 0 && fpath[0]) {
            TsTitleEntry cand;
            memset(&cand, 0, sizeof(cand));
            if (parse_package_filename(fpath, &cand.is_patch, cand.base_tid, cand.title_id,
                                       &cand.version, &cand.is_nsz)) {
                snprintf(cand.hash, sizeof(cand.hash), "%s", hash);
                cand.file_id = fid;
                cand.file_size = flen;
                upsert_title_locked(&cand);
                sys_log("[ts-idx] %s %s -> %s v%u (hash=%.8s.. #%u %lluB %s)\n",
                        cand.is_patch ? "PATCH" : "APP  ",
                        cand.base_tid, cand.title_id, cand.version,
                        cand.hash, cand.file_id, (unsigned long long)cand.file_size,
                        cand.is_nsz ? "NSZ" : "NSP");
                found++;
            }
        }
    }
    return found;
}

static bool inspect_torrent_via_add(const TsConfig *cfg, const char *hash) {
    char body[256];
    snprintf(body, sizeof(body),
             "{\"action\":\"add\",\"link\":\"magnet:?xt=urn:btih:%.40s\",\"save_to_db\":true}",
             hash);
    HttpResp resp;
    memset(&resp, 0, sizeof(resp));
    if (!ts_http_perform(cfg, "POST", "/torrents", body, NULL, NULL, NULL, &resp) ||
        resp.status != 200 || !resp.body.data) {
        free(resp.body.data);
        return false;
    }

    // Locate "file_stats" array in response
    const char *p = resp.body.data;
    const char *fs = NULL;
    while ((p = strstr(p, "\"file_stats\"")) != NULL) {
        const char *q = skip_ws(p + 12);
        if (*q == ':') {
            q = skip_ws(q + 1);
            if (*q == '[') { fs = q; break; }
        }
        p += 12;
    }
    if (fs) {
        mutexLock(&g_ts_mutex);
        scan_files_array_locked(fs, hash);
        add_known_hash_locked(hash);
        mutexUnlock(&g_ts_mutex);
    }
    free(resp.body.data);
    return fs != NULL;
}

bool ts_refresh_index(const TsConfig *cfg, bool force) {
    if (!force && g_ncz_streaming) {
        return true;
    }
    mutexLock(&g_ts_mutex);
    load_index_cache_locked();
    uint64_t now = armGetSystemTick();
    if (!force && g_last_refresh_tick != 0 &&
        armTicksToNs(now - g_last_refresh_tick) < 30000000000ULL) {
        mutexUnlock(&g_ts_mutex);
        return true;
    }
    mutexUnlock(&g_ts_mutex);

    HttpResp resp;
    memset(&resp, 0, sizeof(resp));
    if (!ts_http_perform(cfg, "POST", "/torrents", "{\"action\":\"list\"}",
                         NULL, NULL, NULL, &resp) ||
        resp.status != 200 || !resp.body.data) {
        sys_log("[ts-idx] /torrents list failed (status=%ld)\n", resp.status);
        free(resp.body.data);
        return false;
    }

    char hashes_to_wake[32][41];
    size_t wake_cnt = 0;

    const char *p = skip_ws(resp.body.data);
    if (*p == '[') {
        p++;
        while (*p) {
            p = skip_ws(p);
            if (*p == ']' || *p == '\0') break;
            if (*p == ',') { p++; continue; }
            if (*p != '{') { p = skip_json_val(p); continue; }
            p++;

            char hash[41] = {0};
            char *data_str = NULL;

            while (*p && *p != '}') {
                p = skip_ws(p);
                if (*p == ',') { p++; continue; }
                if (*p != '"') break;
                char key[32] = {0};
                extract_json_str(p, key, sizeof(key));
                p = skip_ws(skip_json_str(p));
                if (*p != ':') break;
                p = skip_ws(p + 1);
                if (strcmp(key, "hash") == 0 && *p == '"') {
                    extract_json_str(p, hash, sizeof(hash));
                } else if (strcmp(key, "data") == 0 && *p == '"') {
                    const char *end = skip_json_str(p);
                    size_t raw_len = (size_t)(end - p);
                    if (raw_len > 16 && raw_len < 512 * 1024) {
                        data_str = (char *)malloc(raw_len + 1);
                        if (data_str) extract_json_str(p, data_str, raw_len + 1);
                    }
                }
                p = skip_json_val(p);
            }
            if (*p == '}') p++;

            if (strlen(hash) == 40) {
                mutexLock(&g_ts_mutex);
                bool known = is_known_hash_locked(hash);
                if (!known) {
                    const char *files_arr = data_str ? strstr(data_str, "\"Files\"") : NULL;
                    if (files_arr) {
                        const char *q = skip_ws(files_arr + 7);
                        if (*q == ':') q = skip_ws(q + 1);
                        if (*q == '[') {
                            scan_files_array_locked(q, hash);
                            add_known_hash_locked(hash);
                            known = true;
                        }
                    }
                }
                mutexUnlock(&g_ts_mutex);

                if (!known && wake_cnt < 32) {
                    snprintf(hashes_to_wake[wake_cnt++], 41, "%s", hash);
                }
            }
            free(data_str);
        }
    }
    free(resp.body.data);

    for (size_t i = 0; i < wake_cnt; i++) {
        sys_log("[ts-idx] inspecting new hash %.8s.. via action=add\n", hashes_to_wake[i]);
        inspect_torrent_via_add(cfg, hashes_to_wake[i]);
    }

    mutexLock(&g_ts_mutex);
    g_last_refresh_tick = armGetSystemTick();
    save_index_cache_locked();
    size_t tcnt = g_title_cnt;
    mutexUnlock(&g_ts_mutex);

    sys_log("[ts-idx] index ready: %zu title(s) available\n", tcnt);
    return true;
}

static void lower_copy(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    size_t i = 0;
    for (; i + 1 < dst_sz && src && src[i]; i++) {
        dst[i] = (char)tolower((unsigned char)src[i]);
    }
    dst[i] = '\0';
}

static void upsert_pinned_locked(const TsTitleEntry *cand) {
    for (size_t i = 0; i < g_pinned_cnt; i++) {
        if (strcmp(g_pinned[i].title_id, cand->title_id) == 0) {
            g_pinned[i] = *cand;
            return;
        }
    }
    if (g_pinned_cnt < MAX_PINNED) {
        g_pinned[g_pinned_cnt++] = *cand;
    }
}

static void clear_pinned_family_locked(const char *base_lower) {
    size_t dst = 0;
    for (size_t i = 0; i < g_pinned_cnt; i++) {
        if (strcmp(g_pinned[i].base_tid, base_lower) != 0) {
            if (dst != i) g_pinned[dst] = g_pinned[i];
            dst++;
        }
    }
    g_pinned_cnt = dst;
}

static void save_tasks_file_locked(void) {
    mkdir(CACHE_DIR, 0777);
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", TASKS_CACHE);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (size_t i = 0; i < g_pinned_cnt; i++) {
        const TsTitleEntry *e = &g_pinned[i];
        if (e->direct_url[0]) {
            fprintf(f, "URLTASK %u %s %s %u %llu %d %s\n",
                    (unsigned)e->is_patch, e->base_tid, e->title_id, e->version,
                    (unsigned long long)e->file_size, e->is_nsz ? 1 : 0,
                    e->direct_url);
        } else {
            fprintf(f, "TASK %u %s %s %u %s %u %llu %d\n",
                    (unsigned)e->is_patch, e->base_tid, e->title_id, e->version,
                    e->hash, e->file_id, (unsigned long long)e->file_size,
                    e->is_nsz ? 1 : 0);
        }
    }
    fclose(f);
    if (rename(tmp, TASKS_CACHE) != 0) {
        unlink(TASKS_CACHE);
        rename(tmp, TASKS_CACHE);
    }
    struct stat st;
    if (stat(TASKS_CACHE, &st) == 0) {
        g_tasks_mtime = st.st_mtime;
        g_tasks_size = st.st_size;
    }
}

static void load_tasks_file_locked(bool force) {
    struct stat st;
    if (stat(TASKS_CACHE, &st) != 0) {
        if (g_tasks_loaded && g_tasks_size >= 0) {
            g_pinned_cnt = 0;
            g_tasks_size = -1;
            g_tasks_mtime = 0;
        }
        g_tasks_loaded = true;
        return;
    }
    if (!force && g_tasks_loaded && st.st_mtime == g_tasks_mtime && st.st_size == g_tasks_size) {
        return;
    }
    FILE *f = fopen(TASKS_CACHE, "r");
    if (!f) return;
    g_pinned_cnt = 0;
    char *line = (char *)malloc(4096);
    TsTitleEntry *e = (TsTitleEntry *)malloc(sizeof(TsTitleEntry));
    if (!line || !e) {
        free(line);
        free(e);
        fclose(f);
        return;
    }
    while (fgets(line, 4096, f)) {
        if (strncmp(line, "TASK ", 5) == 0) {
            memset(e, 0, sizeof(*e));
            char btid[32] = {0}, tid[32] = {0}, h[64] = {0};
            unsigned long long sz = 0;
            int is_p = 0, nsz = 0;
            if (sscanf(line + 5, "%d %16s %16s %u %40s %u %llu %d",
                       &is_p, btid, tid, &e->version,
                       h, &e->file_id, &sz, &nsz) == 8 &&
                strlen(btid) == 16 && strlen(tid) == 16 && strlen(h) == 40 && e->file_id > 0) {
                e->is_patch = (uint8_t)(is_p != 0);
                lower_copy(e->base_tid, sizeof(e->base_tid), btid);
                lower_copy(e->title_id, sizeof(e->title_id), tid);
                lower_copy(e->hash, sizeof(e->hash), h);
                e->file_size = (uint64_t)sz;
                e->is_nsz = (nsz != 0);
                upsert_pinned_locked(e);
            }
        } else if (strncmp(line, "URLTASK ", 8) == 0) {
            memset(e, 0, sizeof(*e));
            char btid[32] = {0}, tid[32] = {0};
            unsigned long long sz = 0;
            int is_p = 0, nsz = 0;
            if (sscanf(line + 8, "%d %16s %16s %u %llu %d %2047s",
                       &is_p, btid, tid, &e->version,
                       &sz, &nsz, e->direct_url) == 7 &&
                strlen(btid) == 16 && strlen(tid) == 16 &&
                is_direct_url(e->direct_url)) {
                e->is_patch = (uint8_t)(is_p != 0);
                lower_copy(e->base_tid, sizeof(e->base_tid), btid);
                lower_copy(e->title_id, sizeof(e->title_id), tid);
                e->file_size = (uint64_t)sz;
                e->is_nsz = (nsz != 0);
                upsert_pinned_locked(e);
            }
        }
    }
    free(line);
    free(e);
    fclose(f);
    g_tasks_loaded = true;
    g_tasks_mtime = st.st_mtime;
    g_tasks_size = st.st_size;
    sys_log("[ts-tasks] loaded %zu pinned task(s) from %s\n", g_pinned_cnt, TASKS_CACHE);
}

void ts_reload_tasks_file(bool force) {
    mutexLock(&g_ts_mutex);
    load_tasks_file_locked(force);
    mutexUnlock(&g_ts_mutex);
}

bool ts_clear_pinned_family(const char *base_tid_hex) {
    if (!base_tid_hex || strlen(base_tid_hex) != 16) return false;
    char base[17];
    lower_copy(base, sizeof(base), base_tid_hex);
    uint64_t v = strtoull(base, NULL, 16) & ~0xFFFULL;
    snprintf(base, sizeof(base), "%016llx", (unsigned long long)v);

    mutexLock(&g_ts_mutex);
    load_tasks_file_locked(false);
    clear_pinned_family_locked(base);
    save_tasks_file_locked();
    mutexUnlock(&g_ts_mutex);
    return true;
}

size_t ts_copy_pinned_tasks(TsTitleEntry *out, size_t max_out) {
    mutexLock(&g_ts_mutex);
    load_tasks_file_locked(false);
    size_t n = g_pinned_cnt < max_out ? g_pinned_cnt : max_out;
    if (out && n > 0) memcpy(out, g_pinned, n * sizeof(TsTitleEntry));
    mutexUnlock(&g_ts_mutex);
    return n;
}

static bool find_title_in_mem_locked(const char *tid_lower, TsTitleEntry *out) {
    for (size_t i = 0; i < g_pinned_cnt; i++) {
        if (strcmp(g_pinned[i].title_id, tid_lower) == 0) {
            *out = g_pinned[i];
            return true;
        }
    }
    for (size_t i = 0; i < g_title_cnt; i++) {
        if (strcmp(g_titles[i].title_id, tid_lower) == 0) {
            *out = g_titles[i];
            return true;
        }
    }
    return false;
}

bool ts_find_title(const TsConfig *cfg, const char *tid_hex, TsTitleEntry *out) {
    char tid[17] = {0};
    for (int i = 0; i < 16 && tid_hex[i]; i++) {
        tid[i] = (char)tolower((unsigned char)tid_hex[i]);
    }

    ts_reload_tasks_file(false);
    mutexLock(&g_ts_mutex);
    for (size_t i = 0; i < g_pinned_cnt; i++) {
        if (strcmp(g_pinned[i].title_id, tid) == 0) {
            *out = g_pinned[i];
            mutexUnlock(&g_ts_mutex);
            return true;
        }
    }
    mutexUnlock(&g_ts_mutex);

    ts_refresh_index(cfg, false);

    mutexLock(&g_ts_mutex);
    bool found = find_title_in_mem_locked(tid, out);
    mutexUnlock(&g_ts_mutex);
    if (found) return true;

    ts_refresh_index(cfg, true);
    mutexLock(&g_ts_mutex);
    found = find_title_in_mem_locked(tid, out);
    mutexUnlock(&g_ts_mutex);
    return found;
}

static bool find_pinned_family_locked(const char *base_lower,
                                      TsTitleEntry *app_out, bool *has_app,
                                      TsTitleEntry *patch_out, bool *has_patch) {
    *has_app = false;
    *has_patch = false;
    for (size_t i = 0; i < g_pinned_cnt; i++) {
        if (strcmp(g_pinned[i].base_tid, base_lower) == 0) {
            if (g_pinned[i].is_patch) {
                if (patch_out) *patch_out = g_pinned[i];
                *has_patch = true;
            } else {
                if (app_out) *app_out = g_pinned[i];
                *has_app = true;
            }
        }
    }
    return *has_app || *has_patch;
}

static bool find_family_in_mem_locked(const char *base_lower,
                                      TsTitleEntry *app_out, bool *has_app,
                                      TsTitleEntry *patch_out, bool *has_patch) {
    if (find_pinned_family_locked(base_lower, app_out, has_app, patch_out, has_patch)) {
        return true;
    }
    *has_app = false;
    *has_patch = false;
    for (size_t i = 0; i < g_title_cnt; i++) {
        if (strcmp(g_titles[i].base_tid, base_lower) == 0) {
            if (g_titles[i].is_patch) {
                if (patch_out) *patch_out = g_titles[i];
                *has_patch = true;
            } else {
                if (app_out) *app_out = g_titles[i];
                *has_app = true;
            }
        }
    }
    return *has_app || *has_patch;
}

bool ts_find_family(const TsConfig *cfg, const char *tid_hex,
                    TsTitleEntry *app_out, bool *has_app,
                    TsTitleEntry *patch_out, bool *has_patch) {
    char base[17] = {0};
    for (int i = 0; i < 16 && tid_hex[i]; i++) {
        base[i] = (char)tolower((unsigned char)tid_hex[i]);
    }
    uint64_t tid_val = strtoull(base, NULL, 16);
    tid_val &= ~0xFFFULL;
    snprintf(base, sizeof(base), "%016llx", (unsigned long long)tid_val);

    ts_reload_tasks_file(false);
    mutexLock(&g_ts_mutex);
    if (find_pinned_family_locked(base, app_out, has_app, patch_out, has_patch)) {
        mutexUnlock(&g_ts_mutex);
        return true;
    }
    mutexUnlock(&g_ts_mutex);

    ts_refresh_index(cfg, false);

    mutexLock(&g_ts_mutex);
    bool found = find_family_in_mem_locked(base, app_out, has_app, patch_out, has_patch);
    mutexUnlock(&g_ts_mutex);
    if (found) return true;

    ts_refresh_index(cfg, true);
    mutexLock(&g_ts_mutex);
    found = find_family_in_mem_locked(base, app_out, has_app, patch_out, has_patch);
    mutexUnlock(&g_ts_mutex);
    return found;
}
