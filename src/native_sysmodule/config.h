#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char url[256];       // e.g. "http://torrserver.home" or "http://192.168.1.126:80"
    char host[128];
    uint16_t port;
    char auth_b64[256];  // optional Basic base64(user:pass)

    // Live-tunable loopback / TLS parameters (reloaded per stream from CFG)
    uint32_t tls_chunk;  // bytes per mbedtls_ssl_write (default 1408, <= 16384)
    int32_t sndbuf;      // SO_SNDBUF on client_fd (default 32768, 0 = leave default)
    int32_t rcvbuf;      // SO_RCVBUF on client_fd (default 65536, 0 = leave default)
    int32_t tcp_maxseg;  // TCP_MAXSEG on client_fd (default 1460, 0 = leave default)
    int32_t tcp_nodelay; // TCP_NODELAY (default 1)
    int32_t yield_us;    // 0 = none, -1 = svcSleepThread(0), >0 = sleep N us per write
    int32_t worker_prio; // thread priority on Core 3 (default 56; higher = lower prio)
    int32_t timeout_sec; // TorrServer HTTP recv timeout (default 45)
    bool bsd_system;     // false = BsdServiceType_User (default), true = System
    bool cnmt_cid_from_hash; // if true, send SHA-256[:16] as X-Nintendo-Content-ID for CNMT
    bool gcm_ce;         // true = ARMv8 CE AES-GCM (default), false = software fallback
    bool use_park;       // true = park/reuse the DStream across Range retries (default)
} TsConfig;

void ts_config_defaults(TsConfig *cfg);
void ts_config_load(TsConfig *cfg);
