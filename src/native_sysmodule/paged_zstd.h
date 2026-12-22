#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    PAGED_ZSTD_OK = 0,
    PAGED_ZSTD_STOPPED = 1,
    PAGED_ZSTD_ERROR = -1,
} PagedZstdStatus;

typedef bool (*PagedZstdEmitFn)(uint8_t *data, size_t len, void *ctx);

typedef struct {
    // Upper bound on hot RAM ring buffer (e.g. 12 MiB). If the frame's
    // windowSize fits inside the unified 14 MiB arena, no SD file is used.
    size_t max_ram_ring_bytes;
    // Cold FA-LRU cache size (must be multiple of 4096, power of 2 page count).
    // Used only when windowSize > actual ram_ring.
    size_t cold_cache_bytes;
    // Reserved for compatibility; Switch uses lazy 1 MiB eviction flushes directly
    // from the hot ring buffer.
    size_t write_buf_bytes;
    // Expected uncompressed payload size (0 if unknown). Caps SD ring file
    // (automatically excludes the trailing ram_cap bytes that never evict).
    uint64_t expected_uncomp_size;
    // Path for temporary SD ring file (Switch: "/switch/torrserver-cache/zstd_win.tmp",
    // PC: any writable path). Deleted automatically on close.
    const char *sd_temp_path;
    // Emits decompressed plaintext chunks in stream order. Return false to stop early.
    PagedZstdEmitFn emit_fn;
    void *emit_ctx;
} PagedZstdConfig;

typedef struct {
    uint64_t declared_window;
    size_t actual_ram_ring;
    size_t actual_cold_cache;
    uint64_t sd_ring_cap;
    bool used_sd;
    uint64_t frames;
    uint64_t blocks;
    uint64_t raw_blocks;
    uint64_t rle_blocks;
    uint64_t compressed_blocks;
    uint64_t total_in;
    uint64_t total_out;
    uint64_t cold_hits;
    uint64_t cold_misses;
    uint64_t sd_read_calls;
    uint64_t sd_write_calls;
    uint64_t zero_pages_skipped;
    uint64_t sd_read_bytes;
    uint64_t sd_write_bytes;
    uint64_t sd_read_us;
    uint64_t sd_write_us;
    uint64_t zstd_us;
    uint64_t emit_us;
    char error[128];
} PagedZstdStats;

typedef struct PagedZstd PagedZstd;

PagedZstd *paged_zstd_create(const PagedZstdConfig *cfg);
void paged_zstd_destroy(PagedZstd *pz);

// Feed arbitrary compressed bytes into the streaming decoder.
PagedZstdStatus paged_zstd_feed(PagedZstd *pz, const uint8_t *data, size_t len);
PagedZstdStatus paged_zstd_feed_ex(PagedZstd *pz, const uint8_t *data, size_t len,
                                   size_t *consumed_out);

// Re-attach emit callback and clear stopped flag so a parked decoder can resume
// after a Range retry without re-decompressing from offset 0.
void paged_zstd_set_emit(PagedZstd *pz, PagedZstdEmitFn emit_fn, void *emit_ctx);
void paged_zstd_resume(PagedZstd *pz);

// Read recently emitted bytes directly out of the hot RAM ring (used to replay
// overlapped bytes on Range retry). Returns false if range is outside live ring.
uint64_t paged_zstd_hist_written(const PagedZstd *pz);
size_t paged_zstd_ram_cap(const PagedZstd *pz);
bool paged_zstd_read_recent(const PagedZstd *pz, uint64_t abs_off,
                            uint8_t *dst, size_t len);

// Verify no truncated frame remains at EOF.
PagedZstdStatus paged_zstd_finish(PagedZstd *pz);

const PagedZstdStats *paged_zstd_stats(const PagedZstd *pz);

// Remove any leftover temporary SD ring file from an interrupted stream.
void paged_zstd_cleanup_temp(const char *sd_temp_path);
