#include "ncz_decoder.h"
#include "log.h"
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <zstd_errors.h>
#include <stdatomic.h>
#include <stdlib.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#define NCZ_MIB (1024u * 1024u)
#define NCZ_MEMLET_SINGLE_CAP (128u * NCZ_MIB)
#define NCZ_ARENA_MAX_CAP (129u * NCZ_MIB)
#define NCZ_ARENA_MIN_CAP (2u * NCZ_MIB)
#define NCZ_APPLET_MARGIN (16ULL * NCZ_MIB)

static uint8_t output[64 * 1024];
static uint8_t *g_arena;
static _Atomic size_t g_arena_cap;
static size_t g_block_cap;
static size_t g_window_max;
static ZSTD_DStream *stream;
static uint64_t position, limit;
static bool boundary;
static bool g_need_hdr;
static uint8_t g_hdr_buf[ZSTD_FRAMEHEADERSIZE_MAX];
static size_t g_hdr_len;

#ifdef __SWITCH__
static Handle g_h1 = INVALID_HANDLE;
static Handle g_h2 = INVALID_HANDLE;
static size_t g_c1;
static size_t g_c2;
static bool g_memlet_checked;
static bool g_memlet_available;

static Result memlet_alloc_chunk(u64 asked, u64 *granted_out, Handle *handle_out) {
    *granted_out = 0;
    *handle_out = INVALID_HANDLE;

    Result rc = smInitialize();
    if (R_FAILED(rc)) return rc;

    Service srv;
    rc = smGetService(&srv, "memlet");
    if (R_SUCCEEDED(rc)) {
        g_memlet_checked = true;
        g_memlet_available = true;
        Handle h = INVALID_HANDLE;
        u64 granted = 0;
        rc = serviceDispatchInOut(&srv, 65000, asked, granted,
            .out_handle_attrs = { SfOutHandleAttr_HipcMove },
            .out_handles = &h);
        if (R_SUCCEEDED(rc)) {
            *granted_out = granted;
            *handle_out = h;
        }
        serviceClose(&srv);
    } else {
        g_memlet_checked = true;
        g_memlet_available = false;
    }
    smExit();
    return rc;
}

static bool probe_memlet_service(void) {
    if (g_memlet_checked) return g_memlet_available;
    Result rc = smInitialize();
    if (R_FAILED(rc)) return false;
    Service srv;
    rc = smGetService(&srv, "memlet");
    if (R_SUCCEEDED(rc)) {
        serviceClose(&srv);
        g_memlet_available = true;
    } else {
        g_memlet_available = false;
    }
    g_memlet_checked = true;
    smExit();
    return g_memlet_available;
}
#else
static size_t g_test_arena_limit;

void ncz_set_test_arena_limit(size_t limit_bytes) {
    g_test_arena_limit = limit_bytes;
}
#endif

static size_t align_1mb(size_t n) {
    if (n < NCZ_ARENA_MIN_CAP) return NCZ_ARENA_MIN_CAP;
    return (n + (NCZ_MIB - 1u)) & ~(size_t)(NCZ_MIB - 1u);
}

size_t ncz_required_arena_solid(uint64_t window_size) {
    if (window_size == 0 || window_size > PKG_MAX_NCZ_WINDOW) return 0;
    size_t est = ZSTD_estimateDStreamSize((size_t)window_size);
    size_t total = align_1mb(est + 65536u);
    return total > NCZ_ARENA_MAX_CAP ? 0 : total;
}

size_t ncz_required_arena_block(uint64_t block_size) {
    if (block_size == 0 || block_size > NCZ_MAX_BLOCK) return 0;
    size_t total = align_1mb((size_t)block_size * 2u + 512u * 1024u);
    return total > NCZ_ARENA_MAX_CAP ? 0 : total;
}

size_t ncz_arena_bytes(void) {
    return atomic_load_explicit(&g_arena_cap, memory_order_relaxed);
}

bool ncz_check_capacity(size_t required_bytes) {
    if (required_bytes == 0 || required_bytes > NCZ_ARENA_MAX_CAP) return false;
#ifdef __SWITCH__
    if (!probe_memlet_service()) return false;
    size_t cur = atomic_load_explicit(&g_arena_cap, memory_order_relaxed);
    if (required_bytes <= cur) return true;
    u64 total = 0, used = 0;
    Result rt = svcGetSystemInfo(&total, SystemInfoType_TotalPhysicalMemorySize,
                                 INVALID_HANDLE, PhysicalMemorySystemInfo_Applet);
    Result ru = svcGetSystemInfo(&used, SystemInfoType_UsedPhysicalMemorySize,
                                 INVALID_HANDLE, PhysicalMemorySystemInfo_Applet);
    if (R_SUCCEEDED(rt) && R_SUCCEEDED(ru) && total > 0) {
        u64 free_b = total >= used ? (total - used) : 0;
        u64 avail = free_b + (u64)cur;
        return avail >= (u64)required_bytes + NCZ_APPLET_MARGIN;
    }
    return g_memlet_available;
#else
    return g_test_arena_limit == 0 || required_bytes <= g_test_arena_limit;
#endif
}

void ncz_release(void) {
    size_t prev = atomic_load_explicit(&g_arena_cap, memory_order_relaxed);
#ifdef __SWITCH__
    if (g_arena) {
        if (g_c2 > 0 && g_h2 != INVALID_HANDLE)
            svcUnmapSharedMemory(g_h2, g_arena + g_c1, g_c2);
        if (g_c1 > 0 && g_h1 != INVALID_HANDLE)
            svcUnmapSharedMemory(g_h1, g_arena, g_c1);
    }
    if (g_h2 != INVALID_HANDLE) {
        svcCloseHandle(g_h2);
        g_h2 = INVALID_HANDLE;
    }
    if (g_h1 != INVALID_HANDLE) {
        svcCloseHandle(g_h1);
        g_h1 = INVALID_HANDLE;
    }
    g_c1 = 0;
    g_c2 = 0;
#else
    free(g_arena);
#endif
    g_arena = NULL;
    g_block_cap = 0;
    g_window_max = 0;
    stream = NULL;
    atomic_store_explicit(&g_arena_cap, 0, memory_order_relaxed);
    if (prev > 0)
        sys_log("[ncz-mem] released %zu MiB\n", prev >> 20);
}

static bool arena_acquire(size_t needed_bytes) {
    size_t total = align_1mb(needed_bytes);
    if (total == 0 || total > NCZ_ARENA_MAX_CAP) return false;

    size_t cur = atomic_load_explicit(&g_arena_cap, memory_order_relaxed);
    if (g_arena && cur >= total && cur <= total + (16u * NCZ_MIB))
        return true;

#ifdef __SWITCH__
    ncz_release();
    size_t c1 = (total > NCZ_MEMLET_SINGLE_CAP) ? NCZ_MEMLET_SINGLE_CAP : total;
    size_t c2 = total - c1;
    u64 g1 = 0, g2 = 0;
    Handle h1 = INVALID_HANDLE, h2 = INVALID_HANDLE;

    Result rc1 = memlet_alloc_chunk((u64)c1, &g1, &h1);
    if (R_FAILED(rc1) || g1 != (u64)c1 || h1 == INVALID_HANDLE) {
        sys_log("[ncz-mem] memlet c1=%zuM failed rc=0x%08x granted=%llu\n",
                c1 >> 20, rc1, (unsigned long long)g1);
        if (h1 != INVALID_HANDLE) svcCloseHandle(h1);
        return false;
    }

    if (c2 > 0) {
        Result rc2 = memlet_alloc_chunk((u64)c2, &g2, &h2);
        if (R_FAILED(rc2) || g2 != (u64)c2 || h2 == INVALID_HANDLE) {
            sys_log("[ncz-mem] memlet c2=%zuM failed rc=0x%08x granted=%llu\n",
                    c2 >> 20, rc2, (unsigned long long)g2);
            if (h2 != INVALID_HANDLE) svcCloseHandle(h2);
            svcCloseHandle(h1);
            return false;
        }
    }

    virtmemLock();
    void *va = virtmemFindAslr(total, 0);
    Result rm1 = va ? svcMapSharedMemory(h1, va, c1, Perm_Rw) : 0xDEAD0001;
    Result rm2 = (va && R_SUCCEEDED(rm1) && c2 > 0)
        ? svcMapSharedMemory(h2, (uint8_t *)va + c1, c2, Perm_Rw)
        : 0;
    virtmemUnlock();

    if (!va || R_FAILED(rm1) || R_FAILED(rm2)) {
        sys_log("[ncz-mem] map %zuM failed va=%p rm1=0x%08x rm2=0x%08x\n",
                total >> 20, va, rm1, rm2);
        if (va && R_SUCCEEDED(rm2) && c2 > 0)
            svcUnmapSharedMemory(h2, (uint8_t *)va + c1, c2);
        if (va && R_SUCCEEDED(rm1))
            svcUnmapSharedMemory(h1, va, c1);
        if (h2 != INVALID_HANDLE) svcCloseHandle(h2);
        svcCloseHandle(h1);
        return false;
    }

    g_arena = (uint8_t *)va;
    g_h1 = h1;
    g_h2 = h2;
    g_c1 = c1;
    g_c2 = c2;
    atomic_store_explicit(&g_arena_cap, total, memory_order_relaxed);
    sys_log("[ncz-mem] acquired %zu MiB (c1=%zuM c2=%zuM)\n",
            total >> 20, c1 >> 20, c2 >> 20);
    return true;
#else
    if (g_test_arena_limit != 0 && total > g_test_arena_limit) return false;
    ncz_release();
    g_arena = (uint8_t *)malloc(total);
    if (!g_arena) return false;
    atomic_store_explicit(&g_arena_cap, total, memory_order_relaxed);
    return true;
#endif
}

NczResult ncz_check_frame(const void *src, size_t size) {
    ZSTD_frameHeader header;
    if (ZSTD_getFrameHeader(&header, src, size) != 0 ||
        header.frameType != ZSTD_frame || header.dictID != 0)
        return NCZ_INVALID;
    if (header.windowSize > NCZ_MAX_FOREGROUND_WINDOW)
        return NCZ_INVALID;
    size_t req = ncz_required_arena_solid(header.windowSize);
    if (header.windowSize > PKG_MAX_NCZ_WINDOW || req == 0 || !ncz_check_capacity(req))
        return NCZ_TOO_LARGE;
    return NCZ_OK;
}

size_t ncz_slice(uint64_t start, size_t length, uint64_t first, uint64_t last, size_t *skip) {
    if (!length || first > last || start > last) return 0;
    *skip = first > start ? first - start : 0;
    if (*skip >= length) return 0;
    size_t end = last - start < length ? last - start + 1 : length;
    return end - *skip;
}

static bool init_stream_for_window(uint64_t win) {
    size_t req = ncz_required_arena_solid(win);
    if (req == 0 || !arena_acquire(req)) return false;
    size_t cap = atomic_load_explicit(&g_arena_cap, memory_order_relaxed);
    stream = ZSTD_initStaticDStream(g_arena, cap);
    if (!stream || ZSTD_isError(ZSTD_DCtx_setMaxWindowSize(stream, (size_t)win))) {
        stream = NULL;
        return false;
    }
    g_window_max = (size_t)win;
    return true;
}

bool ncz_begin(uint64_t expected, uint64_t window_hint) {
    position = 0;
    limit = expected;
    boundary = true;
    g_need_hdr = true;
    g_hdr_len = 0;
    g_block_cap = 0;

    uint64_t win = window_hint;
    if (win == 0) {
        win = (expected > (16ULL * NCZ_MIB)) ? (16ULL * NCZ_MIB) : expected;
    }
    if (win < NCZ_MIB) win = NCZ_MIB;
    if (win > PKG_MAX_NCZ_WINDOW) return false;

    if (!init_stream_for_window(win)) {
        ncz_release();
        return false;
    }
    return true;
}

static NczResult flush_hdr_to_stream(NczEmit emit, void *ctx) {
    ZSTD_inBuffer hin = { g_hdr_buf, g_hdr_len, 0 };
    while (hin.pos < hin.size) {
        ZSTD_outBuffer out = { output, sizeof output, 0 };
        size_t rc = ZSTD_decompressStream(stream, &out, &hin);
        if (ZSTD_isError(rc)) {
            return ZSTD_getErrorCode(rc) == ZSTD_error_frameParameter_windowTooLarge
                ? NCZ_TOO_LARGE : NCZ_INVALID;
        }
        if (out.pos > limit - position) return NCZ_INVALID;
        position += out.pos;
        if (out.pos && !emit(output, out.pos, ctx)) return NCZ_STOP;
        if (rc == 0) {
            boundary = true;
            g_need_hdr = true;
            g_hdr_len = 0;
            return NCZ_OK;
        }
    }
    boundary = false;
    g_need_hdr = false;
    g_hdr_len = 0;
    return NCZ_OK;
}

NczResult ncz_feed(const void *src, size_t size, size_t *used, NczEmit emit, void *ctx) {
    const uint8_t *bytes = (const uint8_t *)src;
    size_t pos = 0;
    *used = 0;

    while (pos < size) {
        if (boundary && g_need_hdr) {
            if (g_hdr_len >= sizeof(g_hdr_buf)) return NCZ_INVALID;
            g_hdr_buf[g_hdr_len++] = bytes[pos++];
            *used = pos;

            ZSTD_frameHeader fh;
            size_t hr = ZSTD_getFrameHeader(&fh, g_hdr_buf, g_hdr_len);
            if (ZSTD_isError(hr)) return NCZ_INVALID;
            if (hr > 0) continue; // Need more header bytes.

            if (fh.frameType != ZSTD_frame || fh.dictID != 0 ||
                fh.windowSize > NCZ_MAX_FOREGROUND_WINDOW)
                return NCZ_INVALID;
            if (fh.windowSize > PKG_MAX_NCZ_WINDOW)
                return NCZ_TOO_LARGE;

            if (fh.windowSize > g_window_max) {
                size_t req = ncz_required_arena_solid(fh.windowSize);
                if (!ncz_check_capacity(req) || !init_stream_for_window(fh.windowSize))
                    return NCZ_TOO_LARGE;
            }

            NczResult hres = flush_hdr_to_stream(emit, ctx);
            if (hres != NCZ_OK) return hres;
            continue;
        }

        ZSTD_inBuffer in = { bytes + pos, size - pos, 0 };
        ZSTD_outBuffer out = { output, sizeof output, 0 };
        size_t rc = ZSTD_decompressStream(stream, &out, &in);
        if (ZSTD_isError(rc)) {
            return ZSTD_getErrorCode(rc) == ZSTD_error_frameParameter_windowTooLarge
                ? NCZ_TOO_LARGE : NCZ_INVALID;
        }
        if ((!out.pos && in.pos == 0) || out.pos > limit - position)
            return NCZ_INVALID;
        pos += in.pos;
        *used = pos;
        boundary = (rc == 0);
        if (boundary) {
            g_need_hdr = true;
            g_hdr_len = 0;
        }
        position += out.pos;
        if (out.pos && !emit(output, out.pos, ctx)) return NCZ_STOP;
    }
    return NCZ_OK;
}

bool ncz_complete(void) { return boundary && g_hdr_len == 0 && position == limit; }
uint64_t ncz_position(void) { return position; }

bool ncz_begin_blocks(size_t block_size) {
    if (block_size == 0 || block_size > NCZ_MAX_BLOCK) return false;
    size_t req = ncz_required_arena_block(block_size);
    if (!arena_acquire(req)) {
        ncz_release();
        return false;
    }
    g_block_cap = block_size;
    stream = NULL;
    return true;
}

uint8_t *ncz_block_input(void) { return g_arena; }

uint8_t *ncz_decode_block(size_t compressed, size_t plain) {
    if (!g_arena || !g_block_cap || !compressed || compressed > plain || plain > g_block_cap)
        return NULL;
    if (compressed == plain) return g_arena;
    if (ncz_check_frame(g_arena, compressed) != NCZ_OK) return NULL;
    size_t cap = atomic_load_explicit(&g_arena_cap, memory_order_relaxed);
    if (cap < 2 * g_block_cap) return NULL;
    uint8_t *dst = g_arena + g_block_cap;
    ZSTD_DCtx *ctx = ZSTD_initStaticDCtx(dst + g_block_cap, cap - 2 * g_block_cap);
    if (!ctx || ZSTD_findFrameCompressedSize(g_arena, compressed) != compressed) return NULL;
    return ZSTD_decompressDCtx(ctx, dst, plain, g_arena, compressed) == plain ? dst : NULL;
}
