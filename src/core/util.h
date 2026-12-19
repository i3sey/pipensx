#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>

/* Monotonic time in milliseconds */
uint64_t now_ms(void);
/* Monotonic time in microseconds, for aggregate performance timing. */
uint64_t now_us(void);
/* Wall-clock seconds (for DHT) */
time_t   now_sec(void);

/* Open log file (call once at startup, path = NULL to disable) */
void log_init(const char *path);
void log_close(void);
void log_flush(void);
int log_clear(void);

/* The one open handle on the log. Everything that wants to write to or read
 * from the log must go through it: the Switch's filesystem refuses to open a
 * file that this process already holds open, so a second fopen() of the log
 * path silently yields nothing. NULL when logging is disabled. */
FILE *log_file(void);

/* Append `text` with write(2)+fsync on that same fd. Async-signal-safe;
 * crash handlers must not fopen the log path (it fails while this handle
 * is live) and must not call log_msg (stdio is not signal-safe). */
void log_emergency(const char *text);

/* Copy up to `max` bytes from the end of the log into `buf`, flushing pending
 * writes first, and return how many bytes were copied. The stream position is
 * left at the end so appending continues undisturbed. */
size_t log_read_tail(char *buf, size_t max);

/* Logging — file-only on Switch, stdout and file on PC. Ordinary messages are
 * buffered and flushed by a background worker; use log_flush only at an
 * explicit durability boundary. */
void log_msg(const char *fmt, ...);

/* Optional rate-limited throughput telemetry. Disabled by default. */
void telemetry_set_enabled(int enabled);
int telemetry_enabled(void);
uint32_t telemetry_generation(void);
void telemetry_log(const char *stage, const char *tag, const char *fmt, ...);

/* Structured problem records. Errors and explicit snapshots are always kept. */
void diagnostic_error(const char *stage, const char *tag,
                      const char *fmt, ...);
void diagnostic_snapshot(const char *stage, const char *tag,
                         const char *fmt, ...);

/* Format bytes as "1.23 MB" etc. into buf (len >= 16) */
void fmt_bytes(char *buf, size_t len, uint64_t bytes);
/* Format speed as "234.5 KB/s" into buf (len >= 16) */
void fmt_speed(char *buf, size_t len, uint64_t bytes_per_sec);

/* Hex encode 20-byte hash into buf[41] */
void hex20(char buf[41], const uint8_t hash[20]);

/* Random bytes — implemented differently per platform */
void rand_bytes(uint8_t *buf, size_t n);

/* Cryptographically secure random bytes — returns 1 on success, or 0 instead
 * of falling back to a weak PRNG. Use for keys/nonces. */
int crypto_random_bytes(uint8_t *out, size_t len);

/* Pin the calling background worker off Core 0 on Switch (no-op on PC). */
void thread_pin_background(int preferred_core_ordinal, uint32_t priority);

/* Bitfield helpers (pieces/have bitfield: MSB first per BT spec) */
static inline int bf_has(const uint8_t *bf, uint32_t idx) {
    return (bf[idx/8] >> (7 - idx%8)) & 1;
}
static inline void bf_set(uint8_t *bf, uint32_t idx) {
    bf[idx/8] |= (1u << (7 - idx%8));
}
static inline void bf_clear(uint8_t *bf, uint32_t idx) {
    bf[idx >> 3] &= (uint8_t)~(0x80u >> (idx & 7));
}
