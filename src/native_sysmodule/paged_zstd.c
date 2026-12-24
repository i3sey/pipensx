#include "paged_zstd.h"

#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#define XXH_STATIC_LINKING_ONLY
#include <common/xxhash.h>
#include <decompress/zstd_decompress_internal.h>
#include <decompress/zstd_decompress_block.h>

#ifdef __SWITCH__
#include <switch.h>
#else
#include <time.h>
#include <unistd.h>
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PZ_MAGIC_ZSTD       0xFD2FB528U
#define PZ_MAGIC_SKIP_MASK  0xFFFFFFF0U
#define PZ_MAGIC_SKIP_BASE  0x184D2A50U

#define PZ_BLOCK_MAX        (128U * 1024U)
#define PZ_OUT_BUF_CAP      (2U * PZ_BLOCK_MAX + 2U * 64U)
#define PZ_COLD_PAGE_SZ     4096U
#define PZ_EVICT_FLUSH_SZ   (1024U * 1024U)

// Batch prefetch tuning (validated against balatro_patch.zst simulation & hardware):
// For <= 32 MiB windows: 10M+4M split (1024 cold pages), gap=24 KiB (6 pages).
// For > 32 MiB windows (e.g. 128 MiB solid NCZ): 6M+8M split (2048 cold pages),
// gap=4 KiB (1 page) to prevent read amplification on sparse cold misses.
#define PZ_PF_GAP_PAGES       6U
#define PZ_PF_GAP_PAGES_LARGE 1U
#define PZ_PF_MAX_SPAN_PG     64U
#define PZ_PF_BATCH_BYTES     (PZ_PF_MAX_SPAN_PG * PZ_COLD_PAGE_SZ)
#define PZ_PF_MAX_PAGES       4096U
#define PZ_PF_MAX_PINNED      1024U

#define PZ_HT_EMPTY         0xFFFFU
#define PZ_FLAG_VALID       0x01U
#define PZ_FLAG_PINNED      0x02U

#define PZ_ZERO_BM_MAX_PAGES (131072U) // covers up to 512 MiB SD ring
#define PZ_ZERO_BM_BYTES     (PZ_ZERO_BM_MAX_PAGES / 8U)

typedef enum {
    ST_MAGIC = 0,
    ST_SKIP_SIZE,
    ST_SKIP_BODY,
    ST_FHDR,
    ST_BLOCK_HDR,
    ST_BLOCK_BODY,
    ST_CHECKSUM,
} PzState;

typedef struct {
    uint32_t page_idx;
    uint16_t prev;
    uint16_t next;
    uint8_t flags;
    uint8_t pad[3];
} PzCacheMeta;

struct PagedZstd {
    PagedZstdConfig cfg;
    PagedZstdStats stats;

    ZSTD_DCtx *dctx;
    uint8_t *block_in;
    uint8_t *block_out;

    // Tier 1: Hot RAM ring buffer (unified 14 MiB arena on Switch)
    uint8_t *ram_buf;
    size_t ram_cap;
    size_t ram_pos;        // next write index in [0, ram_cap)
    uint64_t hist_written; // total decompressed bytes appended to history (current frame)

    // Tier 2: Fully-associative LRU cold cache with O(1) open-addressed hash table
    uint8_t *cache_data;
    PzCacheMeta *cache_meta;
    uint16_t *ht;
    size_t ht_mask;        // (ht_size - 1), power of 2
    size_t cache_pages;
    uint16_t lru_head;     // MRU slot
    uint16_t lru_tail;     // LRU slot

    // Pass-1 batch prefetch scratch
    uint8_t *batch_buf;
    uint32_t pf_pages[PZ_PF_MAX_PAGES];
    uint32_t pf_miss[PZ_PF_MAX_PAGES];
    uint16_t pf_count;
    bool pf_overflow;
    uint16_t pinned_slots[PZ_PF_MAX_PINNED];
    uint16_t pinned_count;

    // Tier 3: Lazy ring-eviction SD backing file + zero-page bitmap
    uint64_t sd_flushed_pos; // logical frame offset flushed to SD
    uint64_t sd_ring_cap;
    uint8_t *zero_bm;
    size_t zero_bm_pages;
    bool use_zero_bm;
    bool sd_open;
#ifdef __SWITCH__
    FsFileSystem *sd_fs;
    FsFile sd_file;
    char sd_rel_path[256];
#else
    FILE *sd_fp;
    char sd_path[256];
#endif

    // Frame / block stream state machine
    PzState state;
    uint8_t hdr_buf[32];
    size_t hdr_have;
    size_t hdr_need;
    uint64_t skip_rem;
    bool frame_last_block;
    uint32_t block_type;
    uint32_t block_csize;
    uint32_t block_orig_size;
    size_t block_have;
    bool frame_has_checksum;
    uint64_t frame_content_size;
    uint64_t frame_decoded;
    XXH64_state_t xxh;

    // Current block origin (relative to frame history start)
    uint64_t block_abs_pos;
    bool using_static_arena;
    bool stopped;
    bool failed;
};

static uint8_t g_pz_zero_page[PZ_COLD_PAGE_SZ] __attribute__((aligned(0x1000)));

#ifdef __SWITCH__
// Unified zero-fragmentation static arena inside the sysmodule's BSS:
// - Windows <= 14 MiB get the full 14 MiB hot RAM ring (zero SD).
// - Windows 14..32 MiB split 10 MiB hot ring + 4 MiB FA-LRU cold cache (1024 pages).
// - Windows > 32 MiB (e.g. 64/128 MiB solid NCZ) split 6 MiB hot ring + 8 MiB cold cache (2048 pages).
#define PZ_STATIC_ARENA_BYTES    (14U * 1024U * 1024U)
#define PZ_STATIC_MAX_COLD_PAGES 2048U
#define PZ_STATIC_HT_SIZE        4096U
static uint8_t g_pz_static_arena[PZ_STATIC_ARENA_BYTES] __attribute__((aligned(0x1000)));
static PzCacheMeta g_pz_static_meta[PZ_STATIC_MAX_COLD_PAGES];
static uint16_t g_pz_static_ht[PZ_STATIC_HT_SIZE];
static uint8_t g_pz_static_batch[PZ_PF_BATCH_BYTES] __attribute__((aligned(0x1000)));
static uint8_t g_pz_static_zero_bm[PZ_ZERO_BM_BYTES];
static uint8_t g_pz_static_block_in[PZ_BLOCK_MAX] __attribute__((aligned(0x1000)));
static uint8_t g_pz_static_block_out[PZ_OUT_BUF_CAP] __attribute__((aligned(0x1000)));
static bool g_pz_static_in_use = false;
#endif

// Active decoder instance pointer used by zstd_paged_* hooks.
// Safe because callers serialize NCZ decompression (nim_server g_ncz_mutex).
static PagedZstd *g_active_pz = NULL;

static uint64_t pz_now_us(void) {
#ifdef __SWITCH__
    return armTicksToNs(armGetSystemTick()) / 1000ULL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
#endif
}

static uint32_t pz_rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void pz_set_err(PagedZstd *pz, const char *msg) {
    if (!pz->failed) {
        pz->failed = true;
        snprintf(pz->stats.error, sizeof(pz->stats.error), "%s", msg);
    }
}

static size_t pz_floor_pow2(size_t x) {
    if (x == 0) return 0;
    size_t p = 1;
    while ((p << 1) != 0 && (p << 1) <= x) p <<= 1;
    return p;
}

static inline size_t pz_hash_page(uint32_t page_idx) {
    return (size_t)((page_idx * 2654435761U) >> 16);
}

static bool pz_is_all_zero(const uint8_t *p, size_t len) {
    size_t i = 0;
    while (i + 8 <= len) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        if (v != 0) return false;
        i += 8;
    }
    while (i < len) {
        if (p[i++] != 0) return false;
    }
    return true;
}

static inline bool pz_zbm_get(const PagedZstd *pz, size_t file_page) {
    if (!pz->use_zero_bm || file_page >= pz->zero_bm_pages) return false;
    return (pz->zero_bm[file_page >> 3] & (uint8_t)(1u << (file_page & 7))) != 0;
}

static inline void pz_zbm_set(PagedZstd *pz, size_t file_page, bool is_zero) {
    if (!pz->use_zero_bm || file_page >= pz->zero_bm_pages) return;
    uint8_t mask = (uint8_t)(1u << (file_page & 7));
    if (is_zero) pz->zero_bm[file_page >> 3] |= mask;
    else pz->zero_bm[file_page >> 3] &= (uint8_t)(~mask);
}

// --- FA-LRU + O(1) hash table helpers ---

static void pz_lru_init(PagedZstd *pz) {
    for (size_t i = 0; i < pz->cache_pages; i++) {
        pz->cache_meta[i].page_idx = 0;
        pz->cache_meta[i].prev = (i == 0) ? PZ_HT_EMPTY : (uint16_t)(i - 1);
        pz->cache_meta[i].next = (i + 1 == pz->cache_pages) ? PZ_HT_EMPTY : (uint16_t)(i + 1);
        pz->cache_meta[i].flags = 0;
    }
    pz->lru_head = 0;
    pz->lru_tail = (uint16_t)(pz->cache_pages - 1);
    for (size_t i = 0; i <= pz->ht_mask; i++) {
        pz->ht[i] = PZ_HT_EMPTY;
    }
    pz->pinned_count = 0;
}

static inline void pz_lru_move_to_head(PagedZstd *pz, uint16_t slot) {
    if (slot == pz->lru_head) return;
    PzCacheMeta *m = &pz->cache_meta[slot];
    if (m->prev != PZ_HT_EMPTY) pz->cache_meta[m->prev].next = m->next;
    if (m->next != PZ_HT_EMPTY) pz->cache_meta[m->next].prev = m->prev;
    if (slot == pz->lru_tail) pz->lru_tail = m->prev;
    m->prev = PZ_HT_EMPTY;
    m->next = pz->lru_head;
    if (pz->lru_head != PZ_HT_EMPTY) pz->cache_meta[pz->lru_head].prev = slot;
    pz->lru_head = slot;
}

static inline uint16_t pz_ht_find(const PagedZstd *pz, uint32_t page_idx) {
    size_t idx = pz_hash_page(page_idx) & pz->ht_mask;
    for (;;) {
        uint16_t s = pz->ht[idx];
        if (s == PZ_HT_EMPTY) return PZ_HT_EMPTY;
        if ((pz->cache_meta[s].flags & PZ_FLAG_VALID) &&
            pz->cache_meta[s].page_idx == page_idx) {
            return s;
        }
        idx = (idx + 1) & pz->ht_mask;
    }
}

static inline void pz_ht_insert(PagedZstd *pz, uint32_t page_idx, uint16_t slot) {
    size_t idx = pz_hash_page(page_idx) & pz->ht_mask;
    while (pz->ht[idx] != PZ_HT_EMPTY) {
        idx = (idx + 1) & pz->ht_mask;
    }
    pz->ht[idx] = slot;
}

static inline void pz_ht_remove(PagedZstd *pz, uint32_t page_idx, uint16_t slot) {
    size_t idx = pz_hash_page(page_idx) & pz->ht_mask;
    while (pz->ht[idx] != PZ_HT_EMPTY) {
        if (pz->ht[idx] == slot) {
            size_t hole = idx;
            size_t scan = idx;
            for (;;) {
                scan = (scan + 1) & pz->ht_mask;
                uint16_t s = pz->ht[scan];
                if (s == PZ_HT_EMPTY) {
                    pz->ht[hole] = PZ_HT_EMPTY;
                    return;
                }
                size_t home = pz_hash_page(pz->cache_meta[s].page_idx) & pz->ht_mask;
                bool between = (scan >= hole) ? (home > hole && home <= scan)
                                              : (home > hole || home <= scan);
                if (!between) {
                    pz->ht[hole] = s;
                    hole = scan;
                }
            }
        }
        idx = (idx + 1) & pz->ht_mask;
    }
}

static uint16_t pz_pick_victim(PagedZstd *pz) {
    uint16_t s = pz->lru_tail;
    while (s != PZ_HT_EMPTY) {
        if (!(pz->cache_meta[s].flags & PZ_FLAG_PINNED)) return s;
        s = pz->cache_meta[s].prev;
    }
    return PZ_HT_EMPTY; // all slots pinned
}

static inline void pz_pin_slot(PagedZstd *pz, uint16_t slot) {
    if (pz->cache_meta[slot].flags & PZ_FLAG_PINNED) return;
    if (pz->pinned_count < PZ_PF_MAX_PINNED) {
        pz->cache_meta[slot].flags |= PZ_FLAG_PINNED;
        pz->pinned_slots[pz->pinned_count++] = slot;
    }
}

static void pz_unpin_all(PagedZstd *pz) {
    for (uint16_t i = 0; i < pz->pinned_count; i++) {
        pz->cache_meta[pz->pinned_slots[i]].flags &= (uint8_t)(~PZ_FLAG_PINNED);
    }
    pz->pinned_count = 0;
}

static uint16_t pz_cache_alloc_slot(PagedZstd *pz, uint32_t page_idx) {
    uint16_t victim = pz_pick_victim(pz);
    if (victim == PZ_HT_EMPTY) return PZ_HT_EMPTY;
    if (pz->cache_meta[victim].flags & PZ_FLAG_VALID) {
        pz_ht_remove(pz, pz->cache_meta[victim].page_idx, victim);
    }
    pz->cache_meta[victim].page_idx = page_idx;
    pz->cache_meta[victim].flags = PZ_FLAG_VALID;
    pz_ht_insert(pz, page_idx, victim);
    pz_lru_move_to_head(pz, victim);
    return victim;
}

// --- SD backing file helpers ---

static void pz_sd_close(PagedZstd *pz) {
    if (!pz->sd_open) return;
#ifdef __SWITCH__
    fsFileClose(&pz->sd_file);
    if (pz->sd_fs && pz->sd_rel_path[0]) {
        fsFsDeleteFile(pz->sd_fs, pz->sd_rel_path);
    }
    pz->sd_fs = NULL;
    pz->sd_rel_path[0] = '\0';
#else
    if (pz->sd_fp) {
        fclose(pz->sd_fp);
        pz->sd_fp = NULL;
    }
    if (pz->sd_path[0]) {
        unlink(pz->sd_path);
        pz->sd_path[0] = '\0';
    }
#endif
    pz->sd_open = false;
    pz->sd_flushed_pos = 0;
    pz->sd_ring_cap = 0;
    pz->use_zero_bm = false;
    pz->zero_bm_pages = 0;
}

static bool pz_sd_open(PagedZstd *pz, uint64_t ring_cap) {
    pz_sd_close(pz);
    const char *path = pz->cfg.sd_temp_path;
    if (!path || !path[0]) {
        pz_set_err(pz, "no sd_temp_path for large zstd window");
        return false;
    }
    if (ring_cap == 0) {
        pz_set_err(pz, "sd ring_cap is 0");
        return false;
    }
#ifdef __SWITCH__
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    if (!fs) {
        pz_set_err(pz, "sdmc filesystem unavailable");
        return false;
    }
    const char *rel = path;
    if (strncmp(rel, "sdmc:", 5) == 0) rel += 5;
    snprintf(pz->sd_rel_path, sizeof(pz->sd_rel_path), "%s", rel);
    fsFsDeleteFile(fs, pz->sd_rel_path);
    // Pre-allocate ring_cap: Horizon OS fsFileWrite cannot extend a 0-byte file
    // without fsFileSetSize, and pre-allocation avoids FAT32 cluster stalls mid-stream.
    Result rc = fsFsCreateFile(fs, pz->sd_rel_path, (s64)ring_cap, 0);
    if (R_FAILED(rc)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "fsFsCreateFile(%llu) failed: 0x%08x",
                 (unsigned long long)ring_cap, rc);
        pz_set_err(pz, msg);
        return false;
    }
    rc = fsFsOpenFile(fs, pz->sd_rel_path, FsOpenMode_Read | FsOpenMode_Write, &pz->sd_file);
    if (R_FAILED(rc)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "fsFsOpenFile failed: 0x%08x", rc);
        fsFsDeleteFile(fs, pz->sd_rel_path);
        pz_set_err(pz, msg);
        return false;
    }
    pz->sd_fs = fs;
#else
    snprintf(pz->sd_path, sizeof(pz->sd_path), "%s", path);
    unlink(pz->sd_path);
    pz->sd_fp = fopen(pz->sd_path, "w+b");
    if (!pz->sd_fp) {
        pz_set_err(pz, "fopen failed for zstd window");
        return false;
    }
#endif
    pz->sd_open = true;
    pz->sd_flushed_pos = 0;
    pz->sd_ring_cap = ring_cap;
    pz->stats.sd_ring_cap = ring_cap;
    pz->stats.used_sd = true;

    if (pz->zero_bm && (ring_cap % PZ_COLD_PAGE_SZ) == 0 &&
        (ring_cap / PZ_COLD_PAGE_SZ) <= PZ_ZERO_BM_MAX_PAGES) {
        pz->zero_bm_pages = (size_t)(ring_cap / PZ_COLD_PAGE_SZ);
        memset(pz->zero_bm, 0, (pz->zero_bm_pages + 7U) / 8U);
        pz->use_zero_bm = true;
    } else {
        pz->use_zero_bm = false;
        pz->zero_bm_pages = 0;
    }
    return true;
}

static bool pz_sd_raw_write(PagedZstd *pz, uint64_t off, const uint8_t *data, size_t len) {
    if (len == 0) return true;
    uint64_t t0 = pz_now_us();
#ifdef __SWITCH__
    Result rc = fsFileWrite(&pz->sd_file, (s64)off, data, (u64)len, FsWriteOption_None);
    if (R_FAILED(rc)) {
        char msg[128];
        pz->stats.sd_write_us += pz_now_us() - t0;
        snprintf(msg, sizeof(msg), "fsFileWrite(off=%llu len=%zu) failed: 0x%08x",
                 (unsigned long long)off, len, rc);
        pz_set_err(pz, msg);
        return false;
    }
#else
    if (fseeko(pz->sd_fp, (off_t)off, SEEK_SET) != 0 ||
        fwrite(data, 1, len, pz->sd_fp) != len) {
        pz->stats.sd_write_us += pz_now_us() - t0;
        pz_set_err(pz, "fwrite failed on zstd window");
        return false;
    }
#endif
    pz->stats.sd_write_us += pz_now_us() - t0;
    pz->stats.sd_write_bytes += len;
    pz->stats.sd_write_calls++;
    return true;
}

static bool pz_sd_raw_read(PagedZstd *pz, uint64_t off, uint8_t *data, size_t len) {
    if (len == 0) return true;
    uint64_t t0 = pz_now_us();
#ifdef __SWITCH__
    u64 got = 0;
    Result rc = fsFileRead(&pz->sd_file, (s64)off, data, (u64)len, FsReadOption_None, &got);
    if (R_FAILED(rc) || got != (u64)len) {
        char msg[128];
        pz->stats.sd_read_us += pz_now_us() - t0;
        snprintf(msg, sizeof(msg), "fsFileRead(off=%llu len=%zu got=%llu) failed: 0x%08x",
                 (unsigned long long)off, len, (unsigned long long)got, rc);
        pz_set_err(pz, msg);
        return false;
    }
#else
    if (fseeko(pz->sd_fp, (off_t)off, SEEK_SET) != 0 ||
        fread(data, 1, len, pz->sd_fp) != len) {
        pz->stats.sd_read_us += pz_now_us() - t0;
        pz_set_err(pz, "fread failed on zstd window");
        return false;
    }
#endif
    pz->stats.sd_read_us += pz_now_us() - t0;
    pz->stats.sd_read_bytes += len;
    pz->stats.sd_read_calls++;
    return true;
}

// Write a contiguous slice from RAM directly to SD ring, skipping all-zero 4 KiB
// pages when zero_bm is active and coalescing adjacent non-zero pages into one IPC.
static bool pz_sd_write_contig(PagedZstd *pz, uint64_t logical_pos,
                               const uint8_t *src, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t cur = logical_pos + pos;
        uint64_t file_off = cur % pz->sd_ring_cap;
        size_t chunk = len - pos;
        if (file_off + chunk > pz->sd_ring_cap) {
            chunk = (size_t)(pz->sd_ring_cap - file_off);
        }

        if (!pz->use_zero_bm || (file_off % PZ_COLD_PAGE_SZ) != 0 || chunk < PZ_COLD_PAGE_SZ) {
            if (!pz_sd_raw_write(pz, file_off, src + pos, chunk)) return false;
            if (pz->use_zero_bm) {
                size_t p0 = (size_t)(file_off / PZ_COLD_PAGE_SZ);
                size_t p1 = (size_t)((file_off + chunk - 1) / PZ_COLD_PAGE_SZ);
                for (size_t fp = p0; fp <= p1; fp++) pz_zbm_set(pz, fp, false);
            }
            pos += chunk;
            continue;
        }

        // Page-aligned slice: skip all-zero pages, coalesce consecutive non-zero pages.
        size_t pages = chunk / PZ_COLD_PAGE_SZ;
        size_t p = 0;
        while (p < pages) {
            size_t fp = (size_t)(file_off / PZ_COLD_PAGE_SZ) + p;
            if (pz_is_all_zero(src + pos + p * PZ_COLD_PAGE_SZ, PZ_COLD_PAGE_SZ)) {
                pz_zbm_set(pz, fp, true);
                pz->stats.zero_pages_skipped++;
                p++;
                continue;
            }
            size_t run_start = p;
            while (p < pages) {
                size_t cfp = (size_t)(file_off / PZ_COLD_PAGE_SZ) + p;
                if (pz_is_all_zero(src + pos + p * PZ_COLD_PAGE_SZ, PZ_COLD_PAGE_SZ)) {
                    break;
                }
                pz_zbm_set(pz, cfp, false);
                p++;
            }
            size_t run_bytes = (p - run_start) * PZ_COLD_PAGE_SZ;
            uint64_t run_off = file_off + (uint64_t)run_start * PZ_COLD_PAGE_SZ;
            if (!pz_sd_raw_write(pz, run_off, src + pos + run_start * PZ_COLD_PAGE_SZ, run_bytes)) {
                return false;
            }
        }
        size_t done_bytes = pages * PZ_COLD_PAGE_SZ;
        pos += done_bytes;
        if (chunk > done_bytes) {
            size_t tail = chunk - done_bytes;
            uint64_t tail_off = file_off + done_bytes;
            pz_zbm_set(pz, (size_t)(tail_off / PZ_COLD_PAGE_SZ), false);
            if (!pz_sd_raw_write(pz, tail_off, src + pos, tail)) return false;
            pos += tail;
        }
    }
    return true;
}

// Lazily flush [sd_flushed_pos, sd_flushed_pos + flush_len) directly from hot RAM ring.
static bool pz_sd_flush_from_ram(PagedZstd *pz, size_t flush_len) {
    if (!pz->sd_open || flush_len == 0) return true;
    uint64_t avail = pz->hist_written - pz->sd_flushed_pos;
    if ((uint64_t)flush_len > avail) flush_len = (size_t)avail;
    if (flush_len == 0) return true;

    uint64_t cur = pz->sd_flushed_pos;
    uint64_t back = pz->hist_written - cur;
    size_t idx = (back <= pz->ram_pos)
                     ? (pz->ram_pos - (size_t)back)
                     : (pz->ram_cap - ((size_t)back - pz->ram_pos));
    size_t first = pz->ram_cap - idx;
    if (flush_len <= first) {
        if (!pz_sd_write_contig(pz, cur, pz->ram_buf + idx, flush_len)) return false;
    } else {
        if (!pz_sd_write_contig(pz, cur, pz->ram_buf + idx, first)) return false;
        if (!pz_sd_write_contig(pz, cur + first, pz->ram_buf, flush_len - first)) return false;
    }
    pz->sd_flushed_pos += flush_len;
    return true;
}

static bool pz_sd_ensure_room(PagedZstd *pz, size_t incoming_len) {
    if (!pz->sd_open) return true;
    uint64_t needed_end = pz->hist_written + incoming_len;
    if (needed_end - pz->sd_flushed_pos <= pz->ram_cap) return true;

    uint64_t must_flush = (needed_end - pz->sd_flushed_pos) - pz->ram_cap;
    uint64_t avail = pz->hist_written - pz->sd_flushed_pos;
    size_t target = (size_t)must_flush;
    if (target < PZ_EVICT_FLUSH_SZ && PZ_EVICT_FLUSH_SZ <= avail) {
        target = PZ_EVICT_FLUSH_SZ;
    }
    // Never let the 1 MiB lazy batch overshoot sd_ring_cap on pass 1 and wrap over byte 0.
    if (pz->sd_flushed_pos < pz->sd_ring_cap &&
        pz->sd_flushed_pos + target > pz->sd_ring_cap &&
        pz->sd_flushed_pos + must_flush <= pz->sd_ring_cap) {
        target = (size_t)(pz->sd_ring_cap - pz->sd_flushed_pos);
    }
    // Round up to 4 KiB page boundary when possible so zero_bm stays page-aligned.
    if ((target % PZ_COLD_PAGE_SZ) != 0) {
        size_t rounded = (target + PZ_COLD_PAGE_SZ - 1U) & ~(size_t)(PZ_COLD_PAGE_SZ - 1U);
        if (rounded <= avail &&
            !(pz->sd_flushed_pos < pz->sd_ring_cap &&
              pz->sd_flushed_pos + rounded > pz->sd_ring_cap &&
              pz->sd_flushed_pos + must_flush <= pz->sd_ring_cap)) {
            target = rounded;
        }
    }
    if (target > avail) target = (size_t)avail;
    return pz_sd_flush_from_ram(pz, target);
}

static void pz_ram_append(PagedZstd *pz, const uint8_t *data, size_t len) {
    if (!pz->ram_buf || pz->ram_cap == 0 || len == 0) return;
    if (len >= pz->ram_cap) {
        memcpy(pz->ram_buf, data + (len - pz->ram_cap), pz->ram_cap);
        pz->ram_pos = 0;
        return;
    }
    size_t first = pz->ram_cap - pz->ram_pos;
    if (len <= first) {
        memcpy(pz->ram_buf + pz->ram_pos, data, len);
        pz->ram_pos += len;
        if (pz->ram_pos == pz->ram_cap) pz->ram_pos = 0;
    } else {
        memcpy(pz->ram_buf + pz->ram_pos, data, first);
        size_t second = len - first;
        memcpy(pz->ram_buf, data + first, second);
        pz->ram_pos = second;
    }
}

static void pz_ram_read(const PagedZstd *pz, uint64_t src_abs, uint8_t *dst, size_t len) {
    // Caller guarantees src_abs and src_abs+len reside inside the live RAM ring.
    uint64_t back = pz->hist_written - src_abs;
    size_t idx = (back <= pz->ram_pos)
                     ? (pz->ram_pos - (size_t)back)
                     : (pz->ram_cap - ((size_t)back - pz->ram_pos));
    size_t first = pz->ram_cap - idx;
    if (len <= first) {
        memcpy(dst, pz->ram_buf + idx, len);
    } else {
        memcpy(dst, pz->ram_buf + idx, first);
        memcpy(dst + first, pz->ram_buf, len - first);
    }
}

// --- Cold page read + Pass-1 coalesced batch prefetch ---

static const uint8_t *pz_cold_get_page(PagedZstd *pz, uint32_t page_idx) {
    uint64_t page_start = (uint64_t)page_idx * PZ_COLD_PAGE_SZ;
    uint64_t page_end = page_start + PZ_COLD_PAGE_SZ;

    if (pz->use_zero_bm && page_end <= pz->sd_flushed_pos) {
        size_t fp = (size_t)((page_start % pz->sd_ring_cap) / PZ_COLD_PAGE_SZ);
        if (pz_zbm_get(pz, fp)) {
            pz->stats.cold_hits++;
            return g_pz_zero_page;
        }
    }

    uint16_t slot = pz_ht_find(pz, page_idx);
    if (slot != PZ_HT_EMPTY) {
        pz_lru_move_to_head(pz, slot);
        pz->stats.cold_hits++;
        return pz->cache_data + (size_t)slot * PZ_COLD_PAGE_SZ;
    }

    pz->stats.cold_misses++;
    if (page_end > pz->sd_flushed_pos) {
        size_t need = (size_t)(page_end - pz->sd_flushed_pos);
        if (!pz_sd_flush_from_ram(pz, need)) return NULL;
    }

    uint64_t avail = (page_start < pz->sd_flushed_pos)
                         ? (pz->sd_flushed_pos - page_start)
                         : 0;
    size_t to_read = (avail < PZ_COLD_PAGE_SZ) ? (size_t)avail : PZ_COLD_PAGE_SZ;

    if (to_read == PZ_COLD_PAGE_SZ) {
        uint16_t dst_slot = pz_cache_alloc_slot(pz, page_idx);
        if (dst_slot == PZ_HT_EMPTY) {
            pz_unpin_all(pz);
            dst_slot = pz_cache_alloc_slot(pz, page_idx);
        }
        uint8_t *line = pz->cache_data + (size_t)dst_slot * PZ_COLD_PAGE_SZ;
        uint64_t file_off = page_start % pz->sd_ring_cap;
        if (file_off + to_read > pz->sd_ring_cap) {
            size_t part1 = (size_t)(pz->sd_ring_cap - file_off);
            if (!pz_sd_raw_read(pz, file_off, line, part1)) return NULL;
            if (!pz_sd_raw_read(pz, 0, line + part1, to_read - part1)) return NULL;
        } else {
            if (!pz_sd_raw_read(pz, file_off, line, to_read)) return NULL;
        }
        return line;
    }

    // Partial tail page: read into batch_buf without polluting LRU cache.
    if (to_read > 0) {
        uint64_t file_off = page_start % pz->sd_ring_cap;
        if (file_off + to_read > pz->sd_ring_cap) {
            size_t part1 = (size_t)(pz->sd_ring_cap - file_off);
            if (!pz_sd_raw_read(pz, file_off, pz->batch_buf, part1)) return NULL;
            if (!pz_sd_raw_read(pz, 0, pz->batch_buf + part1, to_read - part1)) return NULL;
        } else {
            if (!pz_sd_raw_read(pz, file_off, pz->batch_buf, to_read)) return NULL;
        }
    }
    return pz->batch_buf;
}

static void pz_shell_sort_u32(uint32_t *a, size_t n) {
    for (size_t gap = n / 2; gap > 0; gap /= 2) {
        for (size_t i = gap; i < n; i++) {
            uint32_t v = a[i];
            size_t j = i;
            while (j >= gap && a[j - gap] > v) {
                a[j] = a[j - gap];
                j -= gap;
            }
            a[j] = v;
        }
    }
}

int zstd_paged_need_prefetch(void) {
    PagedZstd *pz = g_active_pz;
    return (pz && pz->sd_open && pz->cache_data && pz->batch_buf) ? 1 : 0;
}

void zstd_paged_prefetch_begin(void) {
    PagedZstd *pz = g_active_pz;
    if (!pz) return;
    pz_unpin_all(pz);
    pz->pf_count = 0;
    pz->pf_overflow = false;
}

void zstd_paged_prefetch_add(size_t in_block_pos, size_t offset, size_t hist_len) {
    PagedZstd *pz = g_active_pz;
    if (!pz || !pz->sd_open || pz->pf_overflow || offset == 0 || hist_len == 0) return;

    uint64_t abs_pos = pz->block_abs_pos + (uint64_t)in_block_pos;
    if ((uint64_t)offset > abs_pos) return;
    if (pz->stats.declared_window > 0 && (uint64_t)offset > pz->stats.declared_window) return;

    uint64_t ram_floor = (pz->hist_written > pz->ram_cap)
                             ? (pz->hist_written - pz->ram_cap)
                             : 0;
    uint64_t src_abs = abs_pos - (uint64_t)offset;
    if (src_abs >= ram_floor) return;

    uint64_t cold_end = src_abs + hist_len;
    if (cold_end > ram_floor) cold_end = ram_floor;
    if (cold_end <= src_abs) return;

    uint32_t p0 = (uint32_t)(src_abs / PZ_COLD_PAGE_SZ);
    uint32_t p1 = (uint32_t)((cold_end - 1) / PZ_COLD_PAGE_SZ);
    for (uint32_t p = p0; p <= p1; p++) {
        uint64_t ps = (uint64_t)p * PZ_COLD_PAGE_SZ;
        if (ps + PZ_COLD_PAGE_SZ > pz->sd_flushed_pos) continue;
        if (pz->use_zero_bm) {
            size_t fp = (size_t)((ps % pz->sd_ring_cap) / PZ_COLD_PAGE_SZ);
            if (pz_zbm_get(pz, fp)) continue;
        }
        if (pz->pf_count >= PZ_PF_MAX_PAGES) {
            pz->pf_overflow = true;
            return;
        }
        pz->pf_pages[pz->pf_count++] = p;
    }
}

void zstd_paged_prefetch_flush(void) {
    PagedZstd *pz = g_active_pz;
    if (!pz || !pz->sd_open || pz->pf_count == 0) return;

    pz_shell_sort_u32(pz->pf_pages, pz->pf_count);

    // Deduplicate and separate cache hits (pin!) from misses.
    uint32_t *miss = pz->pf_miss;
    uint16_t mc = 0;
    uint32_t prev = UINT32_MAX;
    for (uint16_t i = 0; i < pz->pf_count; i++) {
        uint32_t p = pz->pf_pages[i];
        if (p == prev) continue;
        prev = p;
        uint16_t slot = pz_ht_find(pz, p);
        if (slot != PZ_HT_EMPTY) {
            pz_lru_move_to_head(pz, slot);
            pz_pin_slot(pz, slot);
        } else {
            miss[mc++] = p;
        }
    }

    // Coalesce sorted misses into batch reads (span<=256 KiB, no ring wrap).
    // For very large windows (>32 MiB), tighten gap tolerance to 1 page to avoid
    // over-fetching gigabytes of unused gap pages between sparse cold misses.
    const uint32_t gap_pages =
        (pz->stats.declared_window > (32ULL * 1024U * 1024U))
            ? PZ_PF_GAP_PAGES_LARGE
            : PZ_PF_GAP_PAGES;
    uint16_t i = 0;
    while (i < mc) {
        uint32_t start = miss[i];
        uint32_t end = start;
        uint64_t start_foff = ((uint64_t)start * PZ_COLD_PAGE_SZ) % pz->sd_ring_cap;
        uint16_t j = (uint16_t)(i + 1);
        while (j < mc) {
            uint32_t cand = miss[j];
            if (cand > end + 1U + gap_pages) break;
            if ((uint32_t)(cand - start + 1U) > PZ_PF_MAX_SPAN_PG) break;
            uint64_t span_bytes = (uint64_t)(cand - start + 1U) * PZ_COLD_PAGE_SZ;
            if (start_foff + span_bytes > pz->sd_ring_cap) break;
            end = cand;
            j++;
        }

        size_t read_bytes = (size_t)(end - start + 1U) * PZ_COLD_PAGE_SZ;
        if (!pz_sd_raw_read(pz, start_foff, pz->batch_buf, read_bytes)) {
            // Stop prefetching; pass-2 will surface any real SD error cleanly.
            break;
        }
        for (uint16_t k = i; k < j; k++) {
            uint32_t p = miss[k];
            uint16_t dst_slot = pz_cache_alloc_slot(pz, p);
            if (dst_slot == PZ_HT_EMPTY) {
                // Out of unpinned slots; leave remaining misses for on-demand reads.
                pz->pf_count = 0;
                return;
            }
            size_t off_in_batch = (size_t)(p - start) * PZ_COLD_PAGE_SZ;
            memcpy(pz->cache_data + (size_t)dst_slot * PZ_COLD_PAGE_SZ,
                   pz->batch_buf + off_in_batch, PZ_COLD_PAGE_SZ);
            pz_pin_slot(pz, dst_slot);
            // Count as a cold miss once here (pass-2 will hit it in cache).
            pz->stats.cold_misses++;
        }
        i = j;
    }
    pz->pf_count = 0;
}

static bool pz_hist_read(PagedZstd *pz, uint64_t src_abs, uint8_t *dst, size_t len) {
    if (len == 0) return true;
    uint64_t ram_floor = (pz->hist_written > pz->ram_cap)
                             ? (pz->hist_written - pz->ram_cap)
                             : 0;
    // Fast path: completely in Hot RAM ring
    if (src_abs >= ram_floor) {
        pz_ram_read(pz, src_abs, dst, len);
        return true;
    }
    if (!pz->sd_open || !pz->cache_data) {
        pz_set_err(pz, "match offset exceeds RAM ring without SD backing");
        return false;
    }
    // Slow path: part or all before ram_floor -> read cold part from FA-LRU/SD
    size_t cold_len = len;
    if (src_abs + len > ram_floor) {
        cold_len = (size_t)(ram_floor - src_abs);
    }
    size_t done = 0;
    while (done < cold_len) {
        uint64_t cur = src_abs + done;
        uint32_t page_idx = (uint32_t)(cur / PZ_COLD_PAGE_SZ);
        size_t page_off = (size_t)(cur % PZ_COLD_PAGE_SZ);
        size_t take = PZ_COLD_PAGE_SZ - page_off;
        if (take > cold_len - done) take = cold_len - done;
        const uint8_t *pg = pz_cold_get_page(pz, page_idx);
        if (!pg) return false;
        memcpy(dst + done, pg + page_off, take);
        done += take;
    }
    if (len > cold_len) {
        pz_ram_read(pz, ram_floor, dst + cold_len, len - cold_len);
    }
    return true;
}

int zstd_paged_copy_match(unsigned char *dst,
                          const unsigned char *block_start,
                          size_t in_block_pos,
                          size_t offset,
                          size_t match_len) {
    PagedZstd *pz = g_active_pz;
    if (!pz || offset == 0) return 0;

    uint64_t abs_pos = pz->block_abs_pos + (uint64_t)in_block_pos;
    if ((uint64_t)offset > abs_pos) return 0;
    if (pz->stats.declared_window > 0 && (uint64_t)offset > pz->stats.declared_window) {
        return 0;
    }

    uint64_t src_abs = abs_pos - (uint64_t)offset;
    size_t avail_hist = offset - in_block_pos; // strictly >= 1
    size_t len1 = (match_len < avail_hist) ? match_len : avail_hist;
    if (!pz_hist_read(pz, src_abs, dst, len1)) {
        return 0;
    }
    if (match_len > len1) {
        size_t len2 = match_len - len1;
        unsigned char *out = dst + len1;
        for (size_t i = 0; i < len2; i++) {
            out[i] = block_start[i];
        }
    }
    return 1;
}

static void pz_free_tier_buffers(PagedZstd *pz) {
    pz_unpin_all(pz);
    pz_sd_close(pz);
    if (!pz->using_static_arena) {
        free(pz->ram_buf);
        free(pz->cache_data);
        free(pz->cache_meta);
        free(pz->ht);
        free(pz->batch_buf);
        free(pz->zero_bm);
    }
    pz->ram_buf = NULL;
    pz->ram_cap = 0;
    pz->ram_pos = 0;
    pz->cache_data = NULL;
    pz->cache_meta = NULL;
    pz->ht = NULL;
    pz->ht_mask = 0;
    pz->cache_pages = 0;
    pz->lru_head = PZ_HT_EMPTY;
    pz->lru_tail = PZ_HT_EMPTY;
    pz->batch_buf = NULL;
    pz->zero_bm = NULL;
    pz->stats.actual_ram_ring = 0;
    pz->stats.actual_cold_cache = 0;
}

static uint64_t pz_calc_sd_cap(const PagedZstd *pz, uint64_t window_size, size_t ram_cap) {
    uint64_t sd_cap = window_size;
    // Trailing ram_cap bytes never leave the hot ring before EOF, so exclude them
    // from the SD backing file size (saves both pre-alloc and SD writes).
    if (pz->cfg.expected_uncomp_size > (uint64_t)ram_cap) {
        uint64_t max_evict = pz->cfg.expected_uncomp_size - (uint64_t)ram_cap;
        // Round up to 4 KiB page boundary so zero_bm remains aligned.
        max_evict = (max_evict + PZ_COLD_PAGE_SZ - 1ULL) & ~(uint64_t)(PZ_COLD_PAGE_SZ - 1ULL);
        if (max_evict < sd_cap) sd_cap = max_evict;
    }
    if (sd_cap < PZ_COLD_PAGE_SZ) sd_cap = PZ_COLD_PAGE_SZ;
    return sd_cap;
}

static bool pz_setup_window(PagedZstd *pz, uint64_t window_size) {
    pz_free_tier_buffers(pz);
    pz->hist_written = 0;
    pz->block_abs_pos = 0;
    if (window_size > pz->stats.declared_window) {
        pz->stats.declared_window = window_size;
    }

#ifdef __SWITCH__
    if (pz->using_static_arena) {
        size_t need = (size_t)window_size;
        if (pz->cfg.expected_uncomp_size > 0 &&
            pz->cfg.expected_uncomp_size < (uint64_t)need) {
            need = (size_t)pz->cfg.expected_uncomp_size;
        }
        // Fast path: full 14 MiB unified arena as hot RAM ring (zero SD)!
        if (window_size <= (uint64_t)PZ_STATIC_ARENA_BYTES) {
            if (need < 64U * 1024U) need = 64U * 1024U;
            if (need > PZ_STATIC_ARENA_BYTES) need = PZ_STATIC_ARENA_BYTES;
            pz->ram_buf = g_pz_static_arena;
            pz->ram_cap = need;
            pz->stats.actual_ram_ring = need;
            return true;
        }
        // Split unified 14 MiB arena dynamically by declared window size:
        // - > 32 MiB (64M/128M solid NCZ): 6 MiB hot ring + 8 MiB cold cache (2048 pages).
        // - 14..32 MiB: 10 MiB hot ring + 4 MiB cold cache (1024 pages).
        size_t r = (window_size > (32ULL * 1024U * 1024U))
                       ? (6U * 1024U * 1024U)
                       : (10U * 1024U * 1024U);
        if (window_size <= (32ULL * 1024U * 1024U) &&
            pz->cfg.max_ram_ring_bytes >= 8U * 1024U * 1024U &&
            pz->cfg.max_ram_ring_bytes <= 12U * 1024U * 1024U) {
            r = (pz->cfg.max_ram_ring_bytes / (1024U * 1024U)) * (1024U * 1024U);
        }
        size_t c = PZ_STATIC_ARENA_BYTES - r;
        if (c > PZ_STATIC_MAX_COLD_PAGES * PZ_COLD_PAGE_SZ) {
            c = PZ_STATIC_MAX_COLD_PAGES * PZ_COLD_PAGE_SZ;
        }
        size_t pages = pz_floor_pow2(c / PZ_COLD_PAGE_SZ);
        if (pages > PZ_STATIC_MAX_COLD_PAGES) pages = PZ_STATIC_MAX_COLD_PAGES;
        c = pages * PZ_COLD_PAGE_SZ;

        pz->ram_buf = g_pz_static_arena;
        pz->ram_cap = r;
        pz->cache_data = g_pz_static_arena + r;
        pz->cache_meta = g_pz_static_meta;
        pz->ht = g_pz_static_ht;
        pz->ht_mask = PZ_STATIC_HT_SIZE - 1U;
        pz->cache_pages = pages;
        pz->batch_buf = g_pz_static_batch;
        pz->zero_bm = g_pz_static_zero_bm;
        pz_lru_init(pz);
        pz->stats.actual_ram_ring = r;
        pz->stats.actual_cold_cache = c;

        uint64_t sd_cap = pz_calc_sd_cap(pz, window_size, r);
        return pz_sd_open(pz, sd_cap);
    }
#endif

    size_t max_ram = pz->cfg.max_ram_ring_bytes;
    if (max_ram < 256U * 1024U) max_ram = 256U * 1024U;

    if (window_size <= (uint64_t)max_ram) {
        size_t need = (size_t)window_size;
        if (pz->cfg.expected_uncomp_size > 0 &&
            pz->cfg.expected_uncomp_size < (uint64_t)need) {
            need = (size_t)pz->cfg.expected_uncomp_size;
        }
        if (need < 64U * 1024U) need = 64U * 1024U;
        pz->ram_buf = (uint8_t *)malloc(need);
        if (pz->ram_buf) {
            pz->ram_cap = need;
            pz->stats.actual_ram_ring = need;
            return true;
        }
    }

    size_t cold_target = pz->cfg.cold_cache_bytes;
    if (cold_target == 0) cold_target = 2U * 1024U * 1024U;
    size_t pages = pz_floor_pow2(cold_target / PZ_COLD_PAGE_SZ);
    if (pages < 4) pages = 4;
    size_t cbytes = pages * PZ_COLD_PAGE_SZ;
    size_t ht_sz = pz_floor_pow2(pages * 2U);
    if (ht_sz < pages * 2U) ht_sz <<= 1;
    if (ht_sz < 16U) ht_sz = 16U;

    pz->ram_buf = (uint8_t *)malloc(max_ram);
    pz->cache_data = (uint8_t *)malloc(cbytes);
    pz->cache_meta = (PzCacheMeta *)calloc(pages, sizeof(PzCacheMeta));
    pz->ht = (uint16_t *)malloc(ht_sz * sizeof(uint16_t));
    pz->batch_buf = (uint8_t *)malloc(PZ_PF_BATCH_BYTES);
    pz->zero_bm = (uint8_t *)calloc(1, PZ_ZERO_BM_BYTES);
    if (!pz->ram_buf || !pz->cache_data || !pz->cache_meta ||
        !pz->ht || !pz->batch_buf || !pz->zero_bm) {
        pz_free_tier_buffers(pz);
        pz_set_err(pz, "out of memory allocating paged zstd window");
        return false;
    }
    pz->ram_cap = max_ram;
    pz->cache_pages = pages;
    pz->ht_mask = ht_sz - 1U;
    pz_lru_init(pz);
    pz->stats.actual_ram_ring = max_ram;
    pz->stats.actual_cold_cache = cbytes;

    uint64_t sd_cap = pz_calc_sd_cap(pz, window_size, max_ram);
    return pz_sd_open(pz, sd_cap);
}

static bool pz_emit_block(PagedZstd *pz, uint8_t *data, size_t len) {
    if (len == 0) return true;
    if (pz->frame_has_checksum) {
        XXH64_update(&pz->xxh, data, len);
    }
    // Lazily evict 1 MiB from the hot ring to SD before overwriting older history.
    if (!pz_sd_ensure_room(pz, len)) {
        return false;
    }
    pz_ram_append(pz, data, len);
    pz->hist_written += len;
    pz->frame_decoded += len;
    pz->stats.total_out += len;

    if (pz->cfg.emit_fn) {
        uint64_t t0 = pz_now_us();
        bool ok = pz->cfg.emit_fn(data, len, pz->cfg.emit_ctx);
        pz->stats.emit_us += pz_now_us() - t0;
        if (!ok) {
            pz->stopped = true;
            return false;
        }
    }
    return true;
}

static bool pz_begin_frame(PagedZstd *pz, const uint8_t *hdr, size_t hdr_len) {
    ZSTD_frameHeader fh;
    size_t rc = ZSTD_getFrameHeader(&fh, hdr, hdr_len);
    if (rc != 0) {
        pz_set_err(pz, "invalid ZSTD frame header");
        return false;
    }
    if (fh.dictID != 0) {
        pz_set_err(pz, "external ZSTD dictionary unsupported");
        return false;
    }
    if (fh.windowSize == 0) {
        pz_set_err(pz, "ZSTD frame windowSize is 0");
        return false;
    }

    if (ZSTD_isError(ZSTD_decompressBegin(pz->dctx))) {
        pz_set_err(pz, "ZSTD_decompressBegin failed");
        return false;
    }
    pz->dctx->fParams = fh;
    pz->dctx->validateChecksum = fh.checksumFlag ? 1 : 0;
    pz->dctx->isFrameDecompression = 1;
    pz->frame_has_checksum = fh.checksumFlag != 0;
    pz->frame_content_size = fh.frameContentSize;
    pz->frame_decoded = 0;
    if (pz->frame_has_checksum) {
        XXH64_reset(&pz->xxh, 0);
    }

    if (!pz_setup_window(pz, fh.windowSize)) {
        return false;
    }
    pz->stats.frames++;
    return true;
}

static bool pz_process_block(PagedZstd *pz) {
    uint64_t t0 = pz_now_us();
    size_t decoded = 0;
    pz->block_abs_pos = pz->hist_written;

    switch (pz->block_type) {
    case 0: // Raw block
        if (pz->block_csize > PZ_BLOCK_MAX) {
            pz_set_err(pz, "raw block exceeds 128 KiB");
            return false;
        }
        memcpy(pz->block_out, pz->block_in, pz->block_csize);
        decoded = pz->block_csize;
        pz->stats.raw_blocks++;
        break;
    case 1: // RLE block
        if (pz->block_orig_size > PZ_BLOCK_MAX) {
            pz_set_err(pz, "RLE block exceeds 128 KiB");
            return false;
        }
        memset(pz->block_out, pz->block_in[0], pz->block_orig_size);
        decoded = pz->block_orig_size;
        pz->stats.rle_blocks++;
        break;
    case 2: // Compressed block
        pz->dctx->prefixStart = pz->block_out;
        pz->dctx->previousDstEnd = pz->block_out;
        pz->dctx->virtualStart = pz->block_out;
        pz->dctx->dictEnd = pz->block_out;
        g_active_pz = pz;
        decoded = ZSTD_decompressBlock_internal(
            pz->dctx, pz->block_out, PZ_OUT_BUF_CAP,
            pz->block_in, pz->block_csize, not_streaming);
        pz_unpin_all(pz);
        g_active_pz = NULL;
        if (ZSTD_isError(decoded)) {
            char msg[128];
            snprintf(msg, sizeof(msg), "ZSTD block error: %s", ZSTD_getErrorName(decoded));
            pz_set_err(pz, msg);
            return false;
        }
        pz->stats.compressed_blocks++;
        break;
    default:
        pz_set_err(pz, "reserved ZSTD block type");
        return false;
    }

    pz->stats.zstd_us += pz_now_us() - t0;
    pz->stats.blocks++;
    return pz_emit_block(pz, pz->block_out, decoded);
}

PagedZstd *paged_zstd_create(const PagedZstdConfig *cfg) {
    if (!cfg) return NULL;
    PagedZstd *pz = (PagedZstd *)calloc(1, sizeof(PagedZstd));
    if (!pz) return NULL;
    pz->cfg = *cfg;
    pz->lru_head = PZ_HT_EMPTY;
    pz->lru_tail = PZ_HT_EMPTY;
    pz->dctx = ZSTD_createDCtx();
#ifdef __SWITCH__
    if (!g_pz_static_in_use) {
        g_pz_static_in_use = true;
        pz->using_static_arena = true;
        pz->block_in = g_pz_static_block_in;
        pz->block_out = g_pz_static_block_out;
    } else
#endif
    {
        pz->block_in = (uint8_t *)malloc(PZ_BLOCK_MAX);
        pz->block_out = (uint8_t *)malloc(PZ_OUT_BUF_CAP);
    }
    if (!pz->dctx || !pz->block_in || !pz->block_out) {
        paged_zstd_destroy(pz);
        return NULL;
    }
    pz->state = ST_MAGIC;
    pz->hdr_have = 0;
    pz->hdr_need = 4;
    return pz;
}

void paged_zstd_destroy(PagedZstd *pz) {
    if (!pz) return;
    if (g_active_pz == pz) g_active_pz = NULL;
    pz_free_tier_buffers(pz);
#ifdef __SWITCH__
    if (pz->using_static_arena) {
        g_pz_static_in_use = false;
    } else
#endif
    {
        free(pz->block_out);
        free(pz->block_in);
    }
    if (pz->dctx) ZSTD_freeDCtx(pz->dctx);
    free(pz);
}

void paged_zstd_set_emit(PagedZstd *pz, PagedZstdEmitFn emit_fn, void *emit_ctx) {
    if (!pz) return;
    pz->cfg.emit_fn = emit_fn;
    pz->cfg.emit_ctx = emit_ctx;
}

void paged_zstd_resume(PagedZstd *pz) {
    if (!pz) return;
    pz->stopped = false;
}

uint64_t paged_zstd_hist_written(const PagedZstd *pz) {
    return pz ? pz->hist_written : 0;
}

size_t paged_zstd_ram_cap(const PagedZstd *pz) {
    return pz ? pz->ram_cap : 0;
}

bool paged_zstd_read_recent(const PagedZstd *pz, uint64_t abs_off,
                            uint8_t *dst, size_t len) {
    if (!pz || !pz->ram_buf || pz->ram_cap == 0) return false;
    if (len == 0) return true;
    uint64_t ram_floor = (pz->hist_written > pz->ram_cap)
                             ? (pz->hist_written - pz->ram_cap)
                             : 0;
    if (abs_off < ram_floor || abs_off + len > pz->hist_written) return false;
    pz_ram_read(pz, abs_off, dst, len);
    return true;
}

PagedZstdStatus paged_zstd_feed(PagedZstd *pz, const uint8_t *data, size_t len) {
    size_t consumed = 0;
    return paged_zstd_feed_ex(pz, data, len, &consumed);
}

PagedZstdStatus paged_zstd_feed_ex(PagedZstd *pz, const uint8_t *data, size_t len,
                                   size_t *consumed_out) {
    if (consumed_out) *consumed_out = 0;
    if (!pz) return PAGED_ZSTD_ERROR;
    if (pz->failed) return PAGED_ZSTD_ERROR;
    if (pz->stopped) return PAGED_ZSTD_STOPPED;

    size_t pos = 0;

    while (pos < len) {
        if (pz->failed) {
            if (consumed_out) *consumed_out = pos;
            pz->stats.total_in += pos;
            return PAGED_ZSTD_ERROR;
        }
        if (pz->stopped) {
            if (consumed_out) *consumed_out = pos;
            pz->stats.total_in += pos;
            return PAGED_ZSTD_STOPPED;
        }

        switch (pz->state) {
        case ST_MAGIC: {
            size_t need = 4 - pz->hdr_have;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(pz->hdr_buf + pz->hdr_have, data + pos, take);
            pz->hdr_have += take;
            pos += take;
            if (pz->hdr_have < 4) break;
            uint32_t magic = pz_rd_le32(pz->hdr_buf);
            if (magic == PZ_MAGIC_ZSTD) {
                pz->state = ST_FHDR;
                pz->hdr_need = 5;
            } else if ((magic & PZ_MAGIC_SKIP_MASK) == PZ_MAGIC_SKIP_BASE) {
                pz->state = ST_SKIP_SIZE;
                pz->hdr_have = 0;
            } else {
                pz_set_err(pz, "invalid ZSTD frame magic");
                if (consumed_out) *consumed_out = pos;
                pz->stats.total_in += pos;
                return PAGED_ZSTD_ERROR;
            }
            break;
        }
        case ST_SKIP_SIZE: {
            size_t need = 4 - pz->hdr_have;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(pz->hdr_buf + pz->hdr_have, data + pos, take);
            pz->hdr_have += take;
            pos += take;
            if (pz->hdr_have < 4) break;
            pz->skip_rem = pz_rd_le32(pz->hdr_buf);
            pz->hdr_have = 0;
            pz->state = (pz->skip_rem > 0) ? ST_SKIP_BODY : ST_MAGIC;
            break;
        }
        case ST_SKIP_BODY: {
            size_t take = (len - pos < pz->skip_rem) ? (len - pos) : (size_t)pz->skip_rem;
            pos += take;
            pz->skip_rem -= take;
            if (pz->skip_rem == 0) {
                pz->state = ST_MAGIC;
                pz->hdr_have = 0;
            }
            break;
        }
        case ST_FHDR: {
            size_t need = pz->hdr_need - pz->hdr_have;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(pz->hdr_buf + pz->hdr_have, data + pos, take);
            pz->hdr_have += take;
            pos += take;
            if (pz->hdr_have < pz->hdr_need) break;

            if (pz->hdr_need == 5) {
                uint8_t fhd = pz->hdr_buf[4];
                unsigned fcs_flag = fhd >> 6;
                unsigned single = (fhd >> 5) & 1u;
                unsigned dict_flag = fhd & 3u;
                size_t total = 5;
                if (!single) total += 1;
                if (dict_flag == 1) total += 1;
                else if (dict_flag == 2) total += 2;
                else if (dict_flag == 3) total += 4;
                if (fcs_flag == 0) { if (single) total += 1; }
                else if (fcs_flag == 1) total += 2;
                else if (fcs_flag == 2) total += 4;
                else total += 8;
                if (total > sizeof(pz->hdr_buf)) {
                    pz_set_err(pz, "ZSTD frame header too large");
                    if (consumed_out) *consumed_out = pos;
                    pz->stats.total_in += pos;
                    return PAGED_ZSTD_ERROR;
                }
                pz->hdr_need = total;
                if (pz->hdr_have < pz->hdr_need) break;
            }

            if (!pz_begin_frame(pz, pz->hdr_buf, pz->hdr_have)) {
                if (consumed_out) *consumed_out = pos;
                pz->stats.total_in += pos;
                return PAGED_ZSTD_ERROR;
            }
            pz->state = ST_BLOCK_HDR;
            pz->hdr_have = 0;
            break;
        }
        case ST_BLOCK_HDR: {
            size_t need = 3 - pz->hdr_have;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(pz->hdr_buf + pz->hdr_have, data + pos, take);
            pz->hdr_have += take;
            pos += take;
            if (pz->hdr_have < 3) break;

            uint32_t bh = (uint32_t)pz->hdr_buf[0] |
                          ((uint32_t)pz->hdr_buf[1] << 8) |
                          ((uint32_t)pz->hdr_buf[2] << 16);
            pz->frame_last_block = (bh & 1u) != 0;
            pz->block_type = (bh >> 1) & 3u;
            uint32_t bsz = bh >> 3;
            if (pz->block_type == 3) {
                pz_set_err(pz, "reserved ZSTD block type");
                if (consumed_out) *consumed_out = pos;
                pz->stats.total_in += pos;
                return PAGED_ZSTD_ERROR;
            }
            if (bsz > PZ_BLOCK_MAX) {
                pz_set_err(pz, "ZSTD block size exceeds 128 KiB");
                if (consumed_out) *consumed_out = pos;
                pz->stats.total_in += pos;
                return PAGED_ZSTD_ERROR;
            }
            pz->block_orig_size = bsz;
            pz->block_csize = (pz->block_type == 1) ? 1u : bsz;
            pz->block_have = 0;
            pz->hdr_have = 0;
            if (pz->block_csize == 0) {
                bool blk_ok = pz_process_block(pz);
                if (pz->frame_last_block) {
                    pz->state = pz->frame_has_checksum ? ST_CHECKSUM : ST_MAGIC;
                    if (!pz->frame_has_checksum) {
                        if (pz->frame_content_size != ZSTD_CONTENTSIZE_UNKNOWN &&
                            pz->frame_decoded != pz->frame_content_size) {
                            pz_set_err(pz, "ZSTD frame content size mismatch");
                            if (consumed_out) *consumed_out = pos;
                            pz->stats.total_in += pos;
                            return PAGED_ZSTD_ERROR;
                        }
                        pz->hdr_have = 0;
                    }
                }
                if (!blk_ok) {
                    if (consumed_out) *consumed_out = pos;
                    pz->stats.total_in += pos;
                    return pz->stopped ? PAGED_ZSTD_STOPPED : PAGED_ZSTD_ERROR;
                }
            } else {
                pz->state = ST_BLOCK_BODY;
            }
            break;
        }
        case ST_BLOCK_BODY: {
            size_t need = pz->block_csize - pz->block_have;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(pz->block_in + pz->block_have, data + pos, take);
            pz->block_have += take;
            pos += take;
            if (pz->block_have < pz->block_csize) break;

            bool blk_ok = pz_process_block(pz);
            // Advance state machine even if emit_fn stopped so a parked decoder
            // resumes cleanly at the next block header / checksum.
            if (pz->frame_last_block) {
                pz->hdr_have = 0;
                if (pz->frame_has_checksum) {
                    pz->state = ST_CHECKSUM;
                } else {
                    if (pz->frame_content_size != ZSTD_CONTENTSIZE_UNKNOWN &&
                        pz->frame_decoded != pz->frame_content_size) {
                        pz_set_err(pz, "ZSTD frame content size mismatch");
                        if (consumed_out) *consumed_out = pos;
                        pz->stats.total_in += pos;
                        return PAGED_ZSTD_ERROR;
                    }
                    pz->state = ST_MAGIC;
                }
            } else {
                pz->state = ST_BLOCK_HDR;
            }
            if (!blk_ok) {
                if (consumed_out) *consumed_out = pos;
                pz->stats.total_in += pos;
                return pz->stopped ? PAGED_ZSTD_STOPPED : PAGED_ZSTD_ERROR;
            }
            break;
        }
        case ST_CHECKSUM: {
            size_t need = 4 - pz->hdr_have;
            size_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(pz->hdr_buf + pz->hdr_have, data + pos, take);
            pz->hdr_have += take;
            pos += take;
            if (pz->hdr_have < 4) break;
            uint32_t expected = pz_rd_le32(pz->hdr_buf);
            uint32_t actual = (uint32_t)XXH64_digest(&pz->xxh);
            if (expected != actual) {
                pz_set_err(pz, "ZSTD content checksum mismatch");
                if (consumed_out) *consumed_out = pos;
                pz->stats.total_in += pos;
                return PAGED_ZSTD_ERROR;
            }
            if (pz->frame_content_size != ZSTD_CONTENTSIZE_UNKNOWN &&
                pz->frame_decoded != pz->frame_content_size) {
                pz_set_err(pz, "ZSTD frame content size mismatch");
                if (consumed_out) *consumed_out = pos;
                pz->stats.total_in += pos;
                return PAGED_ZSTD_ERROR;
            }
            pz->hdr_have = 0;
            pz->state = ST_MAGIC;
            break;
        }
        }
    }

    if (consumed_out) *consumed_out = pos;
    pz->stats.total_in += pos;
    return PAGED_ZSTD_OK;
}

PagedZstdStatus paged_zstd_finish(PagedZstd *pz) {
    if (!pz) return PAGED_ZSTD_ERROR;
    if (pz->failed) return PAGED_ZSTD_ERROR;
    if (pz->stopped) return PAGED_ZSTD_STOPPED;
    if (pz->state != ST_MAGIC || pz->hdr_have != 0) {
        pz_set_err(pz, "truncated ZSTD frame");
        return PAGED_ZSTD_ERROR;
    }
    return PAGED_ZSTD_OK;
}

const PagedZstdStats *paged_zstd_stats(const PagedZstd *pz) {
    return pz ? &pz->stats : NULL;
}

void paged_zstd_cleanup_temp(const char *sd_temp_path) {
    if (!sd_temp_path || !sd_temp_path[0]) return;
#ifdef __SWITCH__
    FsFileSystem *fs = fsdevGetDeviceFileSystem("sdmc");
    if (!fs) return;
    const char *rel = sd_temp_path;
    if (strncmp(rel, "sdmc:", 5) == 0) rel += 5;
    fsFsDeleteFile(fs, rel);
#else
    unlink(sd_temp_path);
#endif
}
