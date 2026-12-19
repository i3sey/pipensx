#include "util.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#if !defined(__SWITCH__)
#include <errno.h>
#include <fcntl.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

#ifdef __SWITCH__
#  include <switch.h>
#  define CLOCK_ID CLOCK_MONOTONIC
#else
#  include <time.h>
#  define CLOCK_ID CLOCK_MONOTONIC
#endif

uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000u +
           (uint64_t)(ts.tv_nsec / 1000u);
}

time_t now_sec(void) {
    return (time_t)(now_ms() / 1000u);
}

static FILE *g_logfile = NULL;
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_log_file_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_log_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_log_thread;
static int g_log_thread_started = 0;
static int g_log_stop = 0;
static int g_log_open = 0;
static atomic_int g_telemetry_enabled = 0;
static atomic_uint g_telemetry_generation = 1;

#define LOG_ROTATE_BYTES (32ULL * 1024ULL * 1024ULL)
#define LOG_FLUSH_INTERVAL_MS 500ULL
#define LOG_RING_BUF_SIZE (64u * 1024u)
#define LOG_WAKE_THRESHOLD (48u * 1024u)

static char g_log_bufs[2][LOG_RING_BUF_SIZE];
static int g_log_active = 0;
static size_t g_log_len = 0;

/* Swap the active memory buffer under g_log_mutex, then write+flush to SD
 * under g_log_file_mutex without holding g_log_mutex across file I/O. */
static void drain_log_to_file(void) {
    pthread_mutex_lock(&g_log_file_mutex);
    int idx = 0;
    size_t len = 0;
    pthread_mutex_lock(&g_log_mutex);
    if (g_log_len > 0) {
        idx = g_log_active;
        len = g_log_len;
        g_log_active ^= 1;
        g_log_len = 0;
    }
    pthread_mutex_unlock(&g_log_mutex);

    if (g_logfile && len > 0) {
        flockfile(g_logfile);
        (void)fwrite(g_log_bufs[idx], 1, len, g_logfile);
        fflush(g_logfile);
        funlockfile(g_logfile);
    }
    pthread_mutex_unlock(&g_log_file_mutex);
}

void thread_pin_background(int preferred_core_ordinal, uint32_t priority) {
#ifdef __SWITCH__
    s32 preferred = -1;
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetThreadCoreMask(&preferred, &mask, CUR_THREAD_HANDLE))) {
        s32 target = -1;
        int rem = preferred_core_ordinal;
        for (s32 core = 0; core < 4; ++core) {
            if ((mask & (1ULL << core)) == 0) continue;
            target = core;
            if (rem-- == 0) break;
        }
        if (target >= 0 && target != preferred)
            svcSetThreadCoreMask(CUR_THREAD_HANDLE, target, (u32)mask);
    }
    svcSetThreadPriority(CUR_THREAD_HANDLE, priority);
#else
    (void)preferred_core_ordinal;
    (void)priority;
#endif
}

static void *log_flush_worker(void *unused) {
    (void)unused;
    thread_pin_background(2, 0x3A);
    pthread_mutex_lock(&g_log_mutex);
    while (!g_log_stop) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += (time_t)(LOG_FLUSH_INTERVAL_MS / 1000ULL);
        deadline.tv_nsec += (long)(LOG_FLUSH_INTERVAL_MS % 1000ULL) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        while (!g_log_stop && g_log_len < LOG_WAKE_THRESHOLD &&
               pthread_cond_timedwait(&g_log_cond, &g_log_mutex,
                                      &deadline) == 0) {
        }
        int should_drain = (!g_log_stop && g_log_len > 0);
        pthread_mutex_unlock(&g_log_mutex);
        if (should_drain)
            drain_log_to_file();
        pthread_mutex_lock(&g_log_mutex);
    }
    pthread_mutex_unlock(&g_log_mutex);
    return NULL;
}

static void rotate_log_if_needed(const char *path) {
    struct stat st;
    if (!path || stat(path, &st) != 0 || st.st_size < 0 ||
        (uint64_t)st.st_size < LOG_ROTATE_BYTES)
        return;
    char backup[1024];
    int n = snprintf(backup, sizeof(backup), "%s.1", path);
    if (n <= 0 || (size_t)n >= sizeof(backup))
        return;
    remove(backup);
    rename(path, backup);
}

void log_init(const char *path) {
    if (!path) return;
    log_close();
    rotate_log_if_needed(path);
    /* "a+", not "a": the bug-report screen reads the tail back through this
     * same handle. On the Switch a second fopen() of a path this process
     * already holds open returns NULL, so there is no other way to read it. */
    FILE *file = fopen(path, "a+");
    if (file) {
        setvbuf(file, NULL, _IOFBF, 64 * 1024);
        fprintf(file, "=== pipensx log started ===\n");
        fflush(file);
        pthread_mutex_lock(&g_log_file_mutex);
        pthread_mutex_lock(&g_log_mutex);
        g_logfile = file;
        g_log_open = 1;
        g_log_len = 0;
        g_log_active = 0;
        g_log_stop = 0;
        g_log_thread_started =
            pthread_create(&g_log_thread, NULL, log_flush_worker, NULL) == 0;
        pthread_mutex_unlock(&g_log_mutex);
        pthread_mutex_unlock(&g_log_file_mutex);
    }
}

void log_close(void) {
    pthread_mutex_lock(&g_log_mutex);
    if (!g_log_open) {
        pthread_mutex_unlock(&g_log_mutex);
        return;
    }
    int join_worker = g_log_thread_started;
    if (join_worker) {
        g_log_stop = 1;
        pthread_cond_signal(&g_log_cond);
    }
    pthread_mutex_unlock(&g_log_mutex);
    if (join_worker)
        pthread_join(g_log_thread, NULL);

    drain_log_to_file();
    pthread_mutex_lock(&g_log_file_mutex);
    pthread_mutex_lock(&g_log_mutex);
    if (g_logfile) {
        fflush(g_logfile);
        fclose(g_logfile);
        g_logfile = NULL;
    }
    g_log_open = 0;
    g_log_thread_started = 0;
    g_log_stop = 0;
    pthread_mutex_unlock(&g_log_mutex);
    pthread_mutex_unlock(&g_log_file_mutex);
}

void log_flush(void) {
    drain_log_to_file();
}

FILE *log_file(void) {
    return g_logfile;
}

void log_emergency(const char *text) {
    if (!text || !text[0] || !g_logfile)
        return;
    int fd = fileno(g_logfile);
    if (fd < 0)
        return;
    size_t n = strlen(text);
    (void)write(fd, text, n);
    (void)fsync(fd);
}

size_t log_read_tail(char *buf, size_t max) {
    if (!buf || max == 0) return 0;
    drain_log_to_file();
    size_t got = 0;
    pthread_mutex_lock(&g_log_file_mutex);
    if (!g_logfile) {
        pthread_mutex_unlock(&g_log_file_mutex);
        return 0;
    }
    flockfile(g_logfile);
    /* A read after a write on the same stream needs a seek in between (C11
     * 7.21.5.3); fflush also makes the appended bytes visible to the read. */
    if (fflush(g_logfile) == 0 && fseek(g_logfile, 0, SEEK_END) == 0) {
        long size = ftell(g_logfile);
        if (size > 0) {
            size_t want = (size_t)size < max ? (size_t)size : max;
            if (fseek(g_logfile, size - (long)want, SEEK_SET) == 0)
                got = fread(buf, 1, want, g_logfile);
        }
    }
    /* Back to the end: the stream stays open for append either way, but a
     * mid-file position would make the next ftell()/log_clear() lie. */
    fseek(g_logfile, 0, SEEK_END);
    funlockfile(g_logfile);
    pthread_mutex_unlock(&g_log_file_mutex);
    return got;
}

int log_clear(void) {
    drain_log_to_file();
    pthread_mutex_lock(&g_log_file_mutex);
    if (!g_logfile) {
        pthread_mutex_unlock(&g_log_file_mutex);
        return 0;
    }
    flockfile(g_logfile);
    int fd = fileno(g_logfile);
    int ok = fflush(g_logfile) == 0 && fd >= 0 && ftruncate(fd, 0) == 0;
    if (ok) {
        rewind(g_logfile);
        ok = fprintf(g_logfile, "=== pipensx log cleared ===\n") > 0 &&
             fflush(g_logfile) == 0;
    }
    funlockfile(g_logfile);
    pthread_mutex_unlock(&g_log_file_mutex);
    return ok;
}

void log_msg(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);

#ifndef __SWITCH__
    vprintf(fmt, ap);
    fflush(stdout);
#endif

    char line[1024];
    struct timespec ts;
    clock_gettime(CLOCK_ID, &ts);
    uint64_t ms = (uint64_t)ts.tv_sec * 1000u + ts.tv_nsec / 1000000u;
    int prefix = snprintf(line, sizeof(line), "[%7llu] ",
                          (unsigned long long)ms % 10000000ULL);
    int body = 0;
    if (prefix > 0 && (size_t)prefix < sizeof(line)) {
        body = vsnprintf(line + prefix, sizeof(line) - (size_t)prefix, fmt, ap2);
    }
    size_t total = 0;
    if (prefix > 0) {
        total = (size_t)prefix + (body > 0 ? (size_t)body : 0);
        if (total >= sizeof(line))
            total = sizeof(line) - 1;
    }

    if (total > 0) {
        pthread_mutex_lock(&g_log_mutex);
        if (g_log_open) {
            if (g_log_len + total <= LOG_RING_BUF_SIZE) {
                memcpy(g_log_bufs[g_log_active] + g_log_len, line, total);
                g_log_len += total;
            }
            if (g_log_len >= LOG_WAKE_THRESHOLD)
                pthread_cond_signal(&g_log_cond);
        }
        pthread_mutex_unlock(&g_log_mutex);
    }

    va_end(ap2);
    va_end(ap);
}

void telemetry_set_enabled(int enabled) {
    int next = enabled ? 1 : 0;
    int previous = atomic_exchange_explicit(
        &g_telemetry_enabled, next, memory_order_acq_rel);
    if (previous != next) {
        uint32_t generation = atomic_fetch_add_explicit(
            &g_telemetry_generation, 1, memory_order_acq_rel) + 1;
        log_msg("[telemetry] schema=1 stage=control enabled=%d generation=%u\n",
                next, generation);
    }
}

int telemetry_enabled(void) {
    return atomic_load_explicit(&g_telemetry_enabled, memory_order_acquire);
}

uint32_t telemetry_generation(void) {
    return atomic_load_explicit(&g_telemetry_generation,
                                memory_order_acquire);
}

void telemetry_log(const char *stage, const char *tag, const char *fmt, ...) {
    if (!telemetry_enabled())
        return;
    char body[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt ? fmt : "", ap);
    va_end(ap);
    log_msg("[telemetry] schema=1 stage=%s tag=%s %s\n",
            stage ? stage : "unknown", tag && tag[0] ? tag : "-", body);
}

static void diagnostic_log(const char *level, const char *stage,
                           const char *tag, const char *fmt, va_list ap) {
    char body[1024];
    vsnprintf(body, sizeof(body), fmt ? fmt : "", ap);
    for (char *cursor = body; *cursor; ++cursor) {
        if (*cursor == '\n' || *cursor == '\r' || *cursor == '\t')
            *cursor = ' ';
        else if (*cursor == '\'' || *cursor == '"' || *cursor == '\\')
            *cursor = '_';
    }
    log_msg("[diagnostic] schema=1 level=%s stage=%s tag=%s %s\n",
            level ? level : "info", stage ? stage : "unknown",
            tag && tag[0] ? tag : "-", body);
    log_flush();
}

void diagnostic_error(const char *stage, const char *tag,
                      const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    diagnostic_log("error", stage, tag, fmt, ap);
    va_end(ap);
}

void diagnostic_snapshot(const char *stage, const char *tag,
                         const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    diagnostic_log("snapshot", stage, tag, fmt, ap);
    va_end(ap);
}

void fmt_bytes(char *buf, size_t len, uint64_t b) {
    if      (b >= 1024ULL*1024*1024) snprintf(buf, len, "%.2f GB", b/(1024.0*1024*1024));
    else if (b >= 1024ULL*1024)      snprintf(buf, len, "%.2f MB", b/(1024.0*1024));
    else if (b >= 1024ULL)           snprintf(buf, len, "%.2f KB", b/1024.0);
    else                             snprintf(buf, len, "%llu B",  (unsigned long long)b);
}

void fmt_speed(char *buf, size_t len, uint64_t bps) {
    if      (bps >= 1024ULL*1024) snprintf(buf, len, "%.1f MB/s", bps/(1024.0*1024));
    else if (bps >= 1024ULL)      snprintf(buf, len, "%.1f KB/s", bps/1024.0);
    else                          snprintf(buf, len, "%llu B/s", (unsigned long long)bps);
}

void hex20(char buf[41], const uint8_t hash[20]) {
    static const char h[] = "0123456789abcdef";
    for (int i = 0; i < 20; i++) {
        buf[i*2]   = h[hash[i]>>4];
        buf[i*2+1] = h[hash[i]&15];
    }
    buf[40] = 0;
}

void rand_bytes(uint8_t *buf, size_t n) {
#ifdef __SWITCH__
    /* libnx provides randomGet() */
    extern void randomGet(void *buf, size_t len);
    randomGet(buf, n);
#else
    /* PC: use /dev/urandom */
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) { fread(buf, 1, n, f); fclose(f); }
    else { for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)(rand() >> 3); }
#endif
}

int crypto_random_bytes(uint8_t *out, size_t len) {
    if (len == 0)
        return 1;
    if (!out)
        return 0;
#ifdef __SWITCH__
    extern void randomGet(void *buf, size_t len);
    randomGet(out, len);
    return 1;
#else
    size_t offset = 0;
#if defined(__linux__)
    while (offset < len) {
        ssize_t got = getrandom(out + offset, len - offset, 0);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ENOSYS)
                break; /* fall through to verified /dev/urandom read */
            memset(out, 0, len);
            return 0;
        }
        if (got == 0) {
            memset(out, 0, len);
            return 0;
        }
        offset += (size_t)got;
    }
    if (offset == len)
        return 1;
#endif
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        memset(out, 0, len);
        return 0;
    }
    while (offset < len) {
        ssize_t got = read(fd, out + offset, len - offset);
        if (got < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            memset(out, 0, len);
            return 0;
        }
        if (got == 0) {
            close(fd);
            memset(out, 0, len);
            return 0;
        }
        offset += (size_t)got;
    }
    close(fd);
    return 1;
#endif
}
