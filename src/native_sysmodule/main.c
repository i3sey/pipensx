#include "config.h"
#include "gcm_arm64.h"
#include "log.h"
#include "nim_server.h"
#include "pkg_stream.h"
#include "torrserver_client.h"

#include <switch.h>
#include <stdio.h>
#include <stdlib.h>

// 4.5 MiB heap: ~2.2 MiB libnx bsd transfer memory (sb_efficiency=4, 256K tx/rx)
// + ~2.3 MiB for TLS workers, JSON /torrents list (<=1 MiB), sessions.
// NCZ streams and blocks share a separate static workspace.
#define INNER_HEAP_SIZE 0x480000

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

static volatile bool g_running = true;
static bool g_init_ok = false;
static bool g_time_ok = false;
static bool g_fs_ok = false;
static bool g_sd_mounted = false;
static bool g_nifm_ok = false;
static bool g_sock_ok = false;
static Result g_sock_rc = 0;
static bool g_used_system_bsd = false;
static int g_sock_tier = 0;
static Service g_bgtc_root;
static Service g_bgtc_task;
static bool g_bgtc_ok = false;

bool sys_bgtc_is_half_awake(bool *valid_out) {
    if (!g_bgtc_ok) {
        if (valid_out) *valid_out = false;
        return false;
    }
    u8 out = 0;
    Result rc = serviceDispatchOut(&g_bgtc_task, 4, out);
    if (R_FAILED(rc)) {
        if (valid_out) *valid_out = false;
        return false;
    }
    if (valid_out) *valid_out = true;
    return (out & 1u) != 0;
}

void __libnx_init_time(void);

void __libnx_initheap(void) {
    static u8 inner_heap[INNER_HEAP_SIZE];
    extern void *fake_heap_start;
    extern void *fake_heap_end;

    fake_heap_start = inner_heap;
    fake_heap_end   = inner_heap + sizeof(inner_heap);
}

static bool init_sockets_with_fallback(bool prefer_system_bsd) {
    const BsdServiceType primary =
        prefer_system_bsd ? BsdServiceType_System : BsdServiceType_User;
    const BsdServiceType secondary =
        prefer_system_bsd ? BsdServiceType_User : BsdServiceType_System;

    // Tier 1: preferred BSD service, full high-throughput buffers.
    static SocketInitConfig full_cfg = {
        .tcp_tx_buf_size     = 0x10000,
        .tcp_rx_buf_size     = 0x20000,
        .tcp_tx_buf_max_size = 0x40000,
        .tcp_rx_buf_max_size = 0x40000,
        .udp_tx_buf_size     = 0x2400,
        .udp_rx_buf_size     = 0xA500,
        .sb_efficiency       = 4,
        .num_bsd_sessions    = 8,
        .bsd_service_type    = BsdServiceType_System,
    };
    full_cfg.bsd_service_type = primary;
    g_used_system_bsd = (primary == BsdServiceType_System);
    g_sock_rc = socketInitialize(&full_cfg);
    if (R_SUCCEEDED(g_sock_rc)) {
        g_sock_tier = 1;
        return true;
    }

    // Tier 2: alternate BSD service, same buffers.
    full_cfg.bsd_service_type = secondary;
    g_used_system_bsd = (secondary == BsdServiceType_System);
    g_sock_rc = socketInitialize(&full_cfg);
    if (R_SUCCEEDED(g_sock_rc)) {
        g_sock_tier = 2;
        return true;
    }

    // Tier 3: reduced transfer-memory footprint for memory-constrained boots.
    static SocketInitConfig lean_cfg = {
        .tcp_tx_buf_size     = 0x8000,
        .tcp_rx_buf_size     = 0x10000,
        .tcp_tx_buf_max_size = 0x10000,
        .tcp_rx_buf_max_size = 0x10000,
        .udp_tx_buf_size     = 0x2400,
        .udp_rx_buf_size     = 0xA500,
        .sb_efficiency       = 2,
        .num_bsd_sessions    = 4,
        .bsd_service_type    = BsdServiceType_User,
    };
    g_used_system_bsd = false;
    g_sock_rc = socketInitialize(&lean_cfg);
    if (R_SUCCEEDED(g_sock_rc)) {
        g_sock_tier = 3;
        return true;
    }
    g_sock_tier = 0;
    return false;
}

void __appInit(void) {
    // Never abort with diagAbortWithResult during boot: exit cleanly on fatal
    // init failures so Atmosphère does not crash on boot.
    Result rc = smInitialize();
    if (R_FAILED(rc))
        return;

    bool supported = false;
    rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
            supported = fw.major >= 23;
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        }
        setsysExit();
    }
    if (!supported) {
        smExit();
        return;
    }

    rc = timeInitialize();
    if (R_SUCCEEDED(rc)) {
        g_time_ok = true;
        __libnx_init_time();
    }

    rc = fsInitialize();
    if (R_FAILED(rc)) {
        smExit();
        return;
    }
    g_fs_ok = true;

    if (fsdevMountSdmc() == 0) {
        g_sd_mounted = true;
    }

    rc = nifmInitialize(NifmServiceType_User);
    if (R_SUCCEEDED(rc)) {
        g_nifm_ok = true;
    }

    if (R_SUCCEEDED(smGetService(&g_bgtc_root, "bgtc:t"))) {
        if (R_SUCCEEDED(serviceDispatch(&g_bgtc_root, 100,
                                        .out_num_objects = 1,
                                        .out_objects = &g_bgtc_task))) {
            g_bgtc_ok = true;
        }
    }

    TsConfig boot_cfg;
    ts_config_load(&boot_cfg);

    g_sock_ok = init_sockets_with_fallback(boot_cfg.bsd_system);
    g_init_ok = g_sock_ok;

    smExit();
}

void __appExit(void) {
    if (g_bgtc_ok) {
        serviceClose(&g_bgtc_task);
        g_bgtc_ok = false;
    }
    if (serviceIsActive(&g_bgtc_root)) {
        serviceClose(&g_bgtc_root);
    }
    if (g_sock_ok) {
        socketExit();
        g_sock_ok = false;
    }
    if (g_nifm_ok) {
        nifmExit();
        g_nifm_ok = false;
    }
    if (g_sd_mounted) {
        fsdevUnmountAll();
        g_sd_mounted = false;
    }
    if (g_fs_ok) {
        fsExit();
        g_fs_ok = false;
    }
    if (g_time_ok) {
        timeExit();
        g_time_ok = false;
    }
}

static u8 g_warmup_stack[0x10000] __attribute__((aligned(0x1000)));

static void warmup_thread_fn(void *arg) {
    (void)arg;

    // One-shot NIFM check + immediate close off the main startup path so
    // 127.0.0.1:443 binds immediately even while offline or in Airplane Mode.
    if (g_nifm_ok) {
        NifmRequest req = {0};
        if (R_SUCCEEDED(nifmCreateRequest(&req, true))) {
            Result rc = nifmRequestSubmitAndWait(&req);
            sys_log("[sys] nifmSubmitAndWait: 0x%08x accepted=%d\n",
                    rc, nifmIsAnyInternetRequestAccepted(nifmGetClientId()));
            nifmRequestClose(&req);
        }
    }

    TsConfig cfg;
    ts_config_load(&cfg);
    if (cfg.host[0] == '\0')
        return;

    // Wait for Wi-Fi after boot (up to 30s) without delaying :443 bind.
    for (int attempt = 0; attempt < 15 && g_running; attempt++) {
        char ver[64] = {0};
        if (ts_echo(&cfg, ver, sizeof(ver))) {
            sys_log("[sys] TorrServer OK: %s (%s://%s:%u%s)\n",
                    ver, cfg.is_https ? "https" : "http",
                    cfg.host, cfg.port, cfg.base_path);
            ts_refresh_index(&cfg, true);
            return;
        }
        svcSleepThread(2000000000ULL);
    }
    sys_log("[sys] TorrServer warmup timed out (will retry on first nim request)\n");
}

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    if (!g_init_ok) {
        if (g_sd_mounted) {
            sys_log_init();
            sys_log("[sys] startup aborted cleanly (sock_rc=0x%08x tier=%d)\n",
                    g_sock_rc, g_sock_tier);
            sys_log_flush();
        }
        return 0;
    }

#ifndef PIPENSX_VERSION
#define PIPENSX_VERSION "dev"
#endif

    sys_log_init();
    ts_client_init();
    ts_reload_tasks_file(true);

    bool gcm_ce_ok = gcm_arm64_self_test();

    TsConfig cfg;
    ts_config_load(&cfg);
    sys_log("\n=== pipensx-native-sysmodule %s starting (sock=0x%08x tier=%d bsd=%s gcm_ce=%d bgtc=%d ts=%s://%s:%u%s auth=%d tls_chunk=%u maxseg=%d sndbuf=%d prio=%d) ===\n",
            PIPENSX_VERSION, g_sock_rc, g_sock_tier,
            g_used_system_bsd ? "system" : "user",
            (int)gcm_ce_ok, (int)g_bgtc_ok,
            cfg.is_https ? "https" : "http", cfg.host, cfg.port, cfg.base_path,
            cfg.auth_b64[0] != '\0' ? 1 : 0,
            cfg.tls_chunk, cfg.tcp_maxseg, cfg.sndbuf, cfg.worker_prio);
    sys_log_flush();

    Thread warmup_th;
    bool has_warmup = R_SUCCEEDED(threadCreate(&warmup_th, warmup_thread_fn, NULL,
                                               g_warmup_stack, sizeof(g_warmup_stack), 58, -2));
    if (has_warmup) threadStart(&warmup_th);

    nim_server_run(&g_running);

    if (has_warmup) {
        threadWaitForExit(&warmup_th);
        threadClose(&warmup_th);
    }
    sys_log("=== torrserver-sysmodule exiting ===\n");
    sys_log_flush();
    return 0;
}
