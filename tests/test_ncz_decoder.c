#include "ncz_decoder.h"
#include "pkg_stream.h"
#include "log.h"
#define ZSTD_STATIC_LINKING_ONLY
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

static unsigned char raw[400000], packed[900000];
static size_t offset;
static uint8_t package[65536];
static bool short_read;

void sys_log(const char *fmt, ...) { (void)fmt; }

bool ts_http_range_fetch(const TsConfig *cfg, const char *path, uint64_t start,
                         size_t len, uint8_t *dst, size_t *got) {
    (void)cfg;
    (void)path;
    assert(start <= sizeof package && len <= sizeof package - start);
    memcpy(dst, package + start, len);
    *got = len - short_read;
    return true;
}

static uint64_t fnv1a_update(uint64_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void test_metadata(void) {
    ncz_set_test_arena_limit(0);
    PkgSession s = {0};
    s.entry_count = 2;
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    for (unsigned i = 0; i < 2; ++i) {
        size_t off = i * 0x5000;
        s.entries[i] = (PkgPfsEntry){.abs_offset=off, .size=0x4059, .is_ncz=true};
        uint8_t *p = package + off + 0x4000;
        memcpy(p, "NCZSECTN", 8);
        p[8] = 1;
        p[17] = 0x40;
        p[24] = 9;
        const uint8_t header[] = {0x28,0xb5,0x2f,0xfd,0,112,1,0,0};
        memcpy(p + 0x50, header, sizeof header);
    }
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    short_read = true;
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);
    short_read = false;

    uint8_t *block = package + 0x9050;
    // With full capacity, solid NCZ up to 128 MiB is accepted; >128 MiB is invalid.
    block[5] = 113; // 18 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[5] = 136; // 128 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[5] = 137; // 144 MiB (> 128 MiB)
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);
    block[5] = 144; // 256 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);

    // Simulated capacity cap (17 MiB arena): 16 MiB OK, 18 MiB / 128 MiB NCZ_TOO_LARGE.
    ncz_set_test_arena_limit(17u * 1024u * 1024u);
    block[5] = 112; // 16 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[5] = 113; // 18 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_TOO_LARGE);
    block[5] = 136; // 128 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_TOO_LARGE);
    ncz_set_test_arena_limit(0);

    // NCZBLOCK metadata checks: up to 64 MiB OK, 128 MiB NCZ_TOO_LARGE, 256 MiB NCZ_INVALID.
    memset(block, 0, 40);
    memcpy(block, "NCZBLOCK", 8);
    block[11] = 20; // 1 MiB
    block[12] = 1;
    block[16] = 9;
    block[24] = 9;
    s.entries[1].size = 0x4050 + 24 + 4 + 9;
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[11] = 23; // 8 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[11] = 24; // 16 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[11] = 26; // 64 MiB (== NCZ_MAX_BLOCK)
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[11] = 27; // 128 MiB (> NCZ_MAX_BLOCK)
    assert(pkg_check_ncz(&s, NULL) == NCZ_TOO_LARGE);
    block[11] = 28; // 256 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);
    block[11] = 20;
    block[24] = 10;
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);
    block[24] = 9;
    block[11] = 64;
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);
}

static bool verify(uint8_t *buf, size_t n, void *stop) {
    for (size_t i = 0; i < n; ++i)
        assert(buf[i] == raw[(offset++) % sizeof raw]);
    memset(buf, 0, n);
    return !stop;
}

typedef struct {
    uint64_t hash;
    uint64_t bytes;
} HashCtx;

static bool hash_emit(uint8_t *buf, size_t n, void *ctx) {
    HashCtx *hc = (HashCtx *)ctx;
    hc->hash = fnv1a_update(hc->hash, buf, n);
    hc->bytes += n;
    return true;
}

static void test_128m_and_multiframe_growth(void) {
    const size_t total_len = 132u * 1024u * 1024u;
    const size_t sig_len = 64u * 1024u;
    uint8_t *big = calloc(1, total_len);
    assert(big != NULL);
    memset(big, 0x33, total_len);
    uint8_t *sig = big + (4u * 1024u * 1024u);
    for (size_t i = 0; i < sig_len; i++)
        sig[i] = (uint8_t)((i * 131 + 17) ^ (i >> 8));
    memcpy(big + (126u * 1024u * 1024u), sig, sig_len);
    uint64_t expected_hash = fnv1a_update(14695981039346656037ULL, big, total_len);

    size_t comp_cap = ZSTD_compressBound(total_len);
    uint8_t *comp = malloc(comp_cap);
    assert(comp != NULL);
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    assert(cctx != NULL);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 1);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog, 27);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_enableLongDistanceMatching, 1);
    size_t csize = ZSTD_compress2(cctx, comp, comp_cap, big, total_len);
    ZSTD_freeCCtx(cctx);
    assert(!ZSTD_isError(csize));
    free(big);

    // Direct 128 MiB window decode & release.
    ncz_set_test_arena_limit(0);
    assert(ncz_begin(total_len, 128u * 1024u * 1024u));
    assert(ncz_arena_bytes() == 129u * 1024u * 1024u);
    HashCtx hc = {14695981039346656037ULL, 0};
    size_t used = 0;
    assert(ncz_feed(comp, csize, &used, hash_emit, &hc) == NCZ_OK && used == csize);
    assert(ncz_complete() && hc.bytes == total_len && hc.hash == expected_hash);
    ncz_release();
    assert(ncz_arena_bytes() == 0);

    // Multi-frame dynamic growth: small frame (raw) followed by 128 MiB frame, fed across boundary.
    size_t combo_len = 0;
    uint8_t *combo = malloc(sizeof packed + csize);
    assert(combo != NULL);
    size_t small_c = ZSTD_compress(combo, sizeof packed, raw, sizeof raw, 1);
    assert(!ZSTD_isError(small_c));
    memcpy(combo + small_c, comp, csize);
    combo_len = small_c + csize;

    uint64_t expected_combo_hash = fnv1a_update(14695981039346656037ULL, raw, sizeof raw);
    expected_combo_hash = fnv1a_update(expected_combo_hash, NULL, 0); // no-op
    // Expected second frame bytes match `expected_hash` independently; track both frames:
    assert(ncz_begin(sizeof raw + total_len, 1u * 1024u * 1024u));
    assert(ncz_arena_bytes() == 2u * 1024u * 1024u);
    hc.hash = 14695981039346656037ULL;
    hc.bytes = 0;
    size_t pos = 0;
    while (pos < combo_len) {
        size_t chunk = combo_len - pos;
        if (chunk > 4096) chunk = 4096;
        assert(ncz_feed(combo + pos, chunk, &used, hash_emit, &hc) == NCZ_OK && used == chunk);
        pos += used;
    }
    assert(ncz_complete() && hc.bytes == sizeof raw + total_len);
    assert(ncz_arena_bytes() == 129u * 1024u * 1024u);
    ncz_release();
    assert(ncz_arena_bytes() == 0);
    (void)expected_combo_hash;

    free(combo);
    free(comp);
}

int main(void) {
    for (size_t i = 0; i < sizeof raw; ++i) raw[i] = i % 251;
    test_metadata();

    size_t skip;
    assert(ncz_slice(0x4000, 10, 0, 0x3fff, &skip) == 0);
    assert(ncz_slice(0x4000, 10, 0x4003, 0x4006, &skip) == 4 && skip == 3);
    assert(ncz_slice(0x4000, 10, 0x4009, UINT64_MAX, &skip) == 1 && skip == 9);
    assert(ncz_slice(0x4000, 10, 0x400a, UINT64_MAX, &skip) == 0);
    assert(ncz_slice(0x4000, 10, 0, 0x4000, &skip) == 1 && skip == 0);

    size_t len = ZSTD_compress(packed, sizeof packed, raw, sizeof raw, 3);
    assert(!ZSTD_isError(len) && len < sizeof raw);
    memcpy(packed + len, packed, len);
    size_t used;
    for (size_t step = 1; step <= 2 * len; step *= 2) {
        assert(ncz_begin(2 * sizeof raw, 0));
        offset = 0;
        for (size_t i = 0; i < 2 * len; i += used) {
            size_t n = 2 * len - i;
            if (n > step) n = step;
            assert(ncz_feed(packed + i, n, &used, verify, NULL) == NCZ_OK && used == n);
        }
        assert(ncz_complete() && offset == 2 * sizeof raw);
        ncz_release();
        assert(ncz_arena_bytes() == 0);
    }

    assert(ncz_begin(sizeof raw, 0));
    offset = 0;
    assert(ncz_feed(packed, len, &used, verify, raw) == NCZ_STOP);
    assert(offset == ncz_position());
    size_t rest = len - used;
    assert(ncz_feed(packed + used, rest, &used, verify, NULL) == NCZ_OK && ncz_complete());
    ncz_release();

    offset = 0;
    assert(ncz_begin(sizeof raw, 0));
    assert(ncz_feed(packed, len - 1, &used, verify, NULL) == NCZ_OK && !ncz_complete());
    ncz_release();

    unsigned char frame[] = {0x28,0xb5,0x2f,0xfd,0,112,1,0,0};
    assert(ncz_check_frame(frame, 4) == NCZ_INVALID);
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_OK);
    frame[5] = 113; // 18 MiB
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_OK);
    frame[5] = 136; // 128 MiB
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_OK);
    frame[5] = 137; // 144 MiB (> 128 MiB)
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_INVALID);

    // Late frame exceeding capacity cap must signal NCZ_TOO_LARGE.
    ncz_set_test_arena_limit(17u * 1024u * 1024u);
    frame[5] = 113; // 18 MiB
    memcpy(packed + len, frame, sizeof frame);
    offset = 0;
    assert(ncz_begin(2 * sizeof raw, 0));
    assert(ncz_feed(packed, len + sizeof frame, &used, verify, NULL) == NCZ_TOO_LARGE);
    ncz_release();
    ncz_set_test_arena_limit(0);

    // Extra output beyond declared plaintext length must fail as NCZ_INVALID.
    memcpy(packed + len, packed, len);
    offset = 0;
    assert(ncz_begin(sizeof raw, 0));
    assert(ncz_feed(packed, 2 * len, &used, verify, NULL) == NCZ_INVALID);
    ncz_release();

    // Trailing corrupt frame descriptor must also fail as NCZ_INVALID.
    static const unsigned char junk[8] = {0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4};
    memcpy(packed + len, junk, sizeof junk);
    offset = 0;
    assert(ncz_begin(sizeof raw, 0));
    assert(ncz_feed(packed, len + sizeof junk, &used, verify, NULL) == NCZ_INVALID);
    ncz_release();

    // Backward Range restart: reset decoder from frame start.
    assert(ncz_begin(sizeof raw, 0));
    offset = 0;
    assert(ncz_feed(packed, len, &used, verify, NULL) == NCZ_OK && ncz_complete() && offset == sizeof raw);
    ncz_release();

    // Block mode tests.
    assert(ncz_begin_blocks(1u * 1024u * 1024u));
    memcpy(ncz_block_input(), packed, len);
    assert(!memcmp(ncz_decode_block(len, sizeof raw), raw, sizeof raw));
    assert(!ncz_decode_block(len, len - 1));
    assert(!ncz_decode_block(len, (1u * 1024u * 1024u) + 1));
    assert(ncz_decode_block(len, len) == ncz_block_input());
    ncz_release();
    assert(ncz_arena_bytes() == 0);

    test_128m_and_multiframe_growth();
    return 0;
}
