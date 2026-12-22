#include "log.h"
#include <switch.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define SYS_LOG_PATH "sdmc:/switch/torrserver-sys.log"
#define SYS_LOG_BUF_CAP 16384

static Mutex g_log_mutex;
static char g_log_buf[SYS_LOG_BUF_CAP];
static size_t g_log_len = 0;
static int g_stream_depth = 0;

static void flush_locked(void) {
    if (g_log_len == 0) return;
    FILE *f = fopen(SYS_LOG_PATH, "a");
    if (f) {
        fwrite(g_log_buf, 1, g_log_len, f);
        fclose(f);
    }
    g_log_len = 0;
}

void sys_log_init(void) {
    mutexInit(&g_log_mutex);
}

void sys_log_set_streaming(bool active) {
    mutexLock(&g_log_mutex);
    if (active) {
        g_stream_depth++;
    } else if (g_stream_depth > 0) {
        g_stream_depth--;
        if (g_stream_depth == 0) flush_locked();
    }
    mutexUnlock(&g_log_mutex);
}

void sys_log_flush(void) {
    mutexLock(&g_log_mutex);
    flush_locked();
    mutexUnlock(&g_log_mutex);
}

void sys_log(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n;
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;

    mutexLock(&g_log_mutex);
    if (g_stream_depth > 0) {
        // Buffer logs in RAM during active SD-backed streams to avoid FAT32
        // open/close contention on every log line.
        if (g_log_len + len >= SYS_LOG_BUF_CAP) {
            flush_locked();
        }
        if (len < SYS_LOG_BUF_CAP) {
            memcpy(g_log_buf + g_log_len, buf, len);
            g_log_len += len;
        }
    } else {
        if (g_log_len > 0) flush_locked();
        FILE *f = fopen(SYS_LOG_PATH, "a");
        if (f) {
            fwrite(buf, 1, len, f);
            fclose(f);
        }
    }
    mutexUnlock(&g_log_mutex);
}
