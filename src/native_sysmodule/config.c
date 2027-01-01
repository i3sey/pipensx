#include "config.h"
#include "log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CFG_PATH "sdmc:/switch/torrserver-sys.cfg"

static void trim_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                       s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t') start++;
    if (start > 0) memmove(s, s + start, len - start + 1);
}

static void b64_encode(const char *in, char *out, size_t out_sz) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t len = strlen(in);
    size_t o = 0;
    for (size_t i = 0; i < len && o + 5 <= out_sz; i += 3) {
        uint32_t v = ((uint32_t)(unsigned char)in[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)(unsigned char)in[i + 1]) << 8;
        if (i + 2 < len) v |= (uint32_t)(unsigned char)in[i + 2];
        out[o++] = tbl[(v >> 18) & 0x3F];
        out[o++] = tbl[(v >> 12) & 0x3F];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 0x3F] : '=';
        out[o++] = (i + 2 < len) ? tbl[v & 0x3F] : '=';
    }
    out[o] = '\0';
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void percent_decode_userinfo(const char *src, size_t len,
                                    char *dst, size_t dst_sz) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < dst_sz; i++) {
        if (src[i] == '%' && i + 2 < len) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[o++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[o++] = src[i];
    }
    dst[o] = '\0';
}

void ts_config_parse_url(TsConfig *cfg) {
    cfg->is_https = false;
    cfg->host[0] = '\0';
    cfg->base_path[0] = '\0';

    const char *p = cfg->url;
    if (strncasecmp(p, "https://", 8) == 0) {
        cfg->is_https = true;
        p += 8;
    } else if (strncasecmp(p, "http://", 7) == 0) {
        cfg->is_https = false;
        p += 7;
    }

    const char *slash = strchr(p, '/');
    size_t auth_host_len = slash ? (size_t)(slash - p) : strlen(p);

    if (slash) {
        size_t plen = 0;
        while (slash[plen] != '\0' && slash[plen] != '?' && slash[plen] != '#')
            plen++;
        while (plen > 0 && slash[plen - 1] == '/')
            plen--;
        if (plen > 0) {
            if (plen >= sizeof(cfg->base_path))
                plen = sizeof(cfg->base_path) - 1;
            memcpy(cfg->base_path, slash, plen);
            cfg->base_path[plen] = '\0';
        }
    }

    // Use the last '@' before the path so passwords containing '@' still parse.
    const char *at = NULL;
    for (size_t i = 0; i < auth_host_len; i++) {
        if (p[i] == '@')
            at = p + i;
    }
    if (at) {
        char creds[192] = {0};
        percent_decode_userinfo(p, (size_t)(at - p), creds, sizeof(creds));
        b64_encode(creds, cfg->auth_b64, sizeof(cfg->auth_b64));
        auth_host_len -= (size_t)(at - p) + 1;
        p = at + 1;
    }

    const char *colon = memchr(p, ':', auth_host_len);
    size_t hlen = colon ? (size_t)(colon - p) : auth_host_len;
    if (hlen >= sizeof(cfg->host)) hlen = sizeof(cfg->host) - 1;
    memcpy(cfg->host, p, hlen);
    cfg->host[hlen] = '\0';

    const uint16_t default_port = cfg->is_https ? 443 : 80;
    cfg->port = default_port;
    if (colon) {
        long pv = strtol(colon + 1, NULL, 10);
        if (pv > 0 && pv <= 65535)
            cfg->port = (uint16_t)pv;
    }
}

void ts_config_defaults(TsConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->url, sizeof(cfg->url), "http://torrserver.home");
    // 1408 B payload + 29 B TLS 1.2 GCM framing = 1437 B <= 1460 MSS (1 segment/record, avoids lo0 TCPTV_PERSMIN stall).
    cfg->tls_chunk   = 1408;
    cfg->sndbuf      = 262144;
    cfg->rcvbuf      = 65536;
    cfg->tcp_maxseg  = 1460;
    cfg->tcp_nodelay = 1;
    cfg->yield_us    = 0;
    cfg->worker_prio = 56;
    cfg->timeout_sec = 45;
    cfg->bsd_system  = true;
    cfg->cnmt_cid_from_hash = false;
    cfg->gcm_ce      = true;
    cfg->use_park    = true;
    ts_config_parse_url(cfg);
}

void ts_config_load(TsConfig *cfg) {
    ts_config_defaults(cfg);
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        trim_ws(line);
        if (line[0] == '\0' || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_ws(key);
        trim_ws(val);
        if (strcmp(key, "url") == 0 && val[0]) {
            snprintf(cfg->url, sizeof(cfg->url), "%s", val);
        } else if (strcmp(key, "auth") == 0 && val[0]) {
            b64_encode(val, cfg->auth_b64, sizeof(cfg->auth_b64));
        } else if (strcmp(key, "tls_chunk") == 0) {
            int v = atoi(val);
            if (v >= 512 && v <= 16384) cfg->tls_chunk = (uint32_t)v;
        } else if (strcmp(key, "sndbuf") == 0) {
            cfg->sndbuf = atoi(val);
        } else if (strcmp(key, "rcvbuf") == 0) {
            cfg->rcvbuf = atoi(val);
        } else if (strcmp(key, "tcp_maxseg") == 0) {
            cfg->tcp_maxseg = atoi(val);
        } else if (strcmp(key, "tcp_nodelay") == 0) {
            cfg->tcp_nodelay = atoi(val);
        } else if (strcmp(key, "yield_us") == 0) {
            cfg->yield_us = atoi(val);
        } else if (strcmp(key, "worker_prio") == 0) {
            int v = atoi(val);
            if (v >= 24 && v <= 63) cfg->worker_prio = v;
        } else if (strcmp(key, "timeout_sec") == 0) {
            int v = atoi(val);
            if (v >= 5 && v <= 180) cfg->timeout_sec = v;
        } else if (strcmp(key, "bsd_mode") == 0) {
            cfg->bsd_system = (strcasecmp(val, "system") == 0);
        } else if (strcmp(key, "cnmt_cid_from_hash") == 0) {
            cfg->cnmt_cid_from_hash = (atoi(val) != 0);
        } else if (strcmp(key, "gcm_ce") == 0) {
            cfg->gcm_ce = (atoi(val) != 0);
        } else if (strcmp(key, "use_park") == 0) {
            cfg->use_park = (atoi(val) != 0);
        }
    }
    fclose(f);
    ts_config_parse_url(cfg);
}
