#include "ncz_decoder.h"
#include "pkg_stream.h"
#include "log.h"
#include <assert.h>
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

static void test_metadata(void) {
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
    block[5] = 113; // 18 MiB (> 16 MiB background, <= 128 MiB foreground)
    assert(pkg_check_ncz(&s, NULL) == NCZ_TOO_LARGE);
    block[5] = 136; // 128 MiB (foreground ceiling)
    assert(pkg_check_ncz(&s, NULL) == NCZ_TOO_LARGE);
    block[5] = 137; // 144 MiB (> 128 MiB, unsupported even in Title Mode)
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);
    block[5] = 144; // 256 MiB
    assert(pkg_check_ncz(&s, NULL) == NCZ_INVALID);
    memset(block, 0, 40);
    memcpy(block, "NCZBLOCK", 8);
    block[11] = 20; // 1 MiB
    block[12] = 1;
    block[16] = 9;
    block[24] = 9;
    s.entries[1].size = 0x4050 + 24 + 4 + 9;
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[11] = 23; // 8 MiB (== NCZ_MAX_BLOCK)
    assert(pkg_check_ncz(&s, NULL) == NCZ_OK);
    block[11] = 24; // 16 MiB (> NCZ_MAX_BLOCK, <= 128 MiB)
    assert(pkg_check_ncz(&s, NULL) == NCZ_TOO_LARGE);
    block[11] = 27; // 128 MiB (<= NCZ_MAX_FOREGROUND_WINDOW)
    assert(pkg_check_ncz(&s, NULL) == NCZ_TOO_LARGE);
    block[11] = 28; // 256 MiB (> 128 MiB)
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

int main(void) {
    test_metadata();
    size_t skip;
    assert(ncz_slice(0x4000, 10, 0, 0x3fff, &skip) == 0);
    assert(ncz_slice(0x4000, 10, 0x4003, 0x4006, &skip) == 4 && skip == 3);
    assert(ncz_slice(0x4000, 10, 0x4009, UINT64_MAX, &skip) == 1 && skip == 9);
    assert(ncz_slice(0x4000, 10, 0x400a, UINT64_MAX, &skip) == 0);
    assert(ncz_slice(0x4000, 10, 0, 0x4000, &skip) == 1 && skip == 0);
    for (size_t i = 0; i < sizeof raw; ++i) raw[i] = i % 251;
    size_t len = ZSTD_compress(packed, sizeof packed, raw, sizeof raw, 3);
    assert(!ZSTD_isError(len) && len < sizeof raw);
    memcpy(packed + len, packed, len);
    size_t used;
    for (size_t step = 1; step <= 2 * len; step *= 2) {
        assert(ncz_begin(2 * sizeof raw));
        offset = 0;
        for (size_t i = 0; i < 2 * len; i += used) {
            size_t n = 2 * len - i;
            if (n > step) n = step;
            assert(ncz_feed(packed + i, n, &used, verify, NULL) == NCZ_OK && used == n);
        }
        assert(ncz_complete() && offset == 2 * sizeof raw);
    }
    assert(ncz_begin(sizeof raw));
    offset = 0;
    assert(ncz_feed(packed, len, &used, verify, raw) == NCZ_STOP);
    assert(offset == ncz_position());
    size_t rest = len - used;
    assert(ncz_feed(packed + used, rest, &used, verify, NULL) == NCZ_OK && ncz_complete());
    offset = 0;
    assert(ncz_begin(sizeof raw));
    assert(ncz_feed(packed, len - 1, &used, verify, NULL) == NCZ_OK && !ncz_complete());
    unsigned char frame[] = {0x28,0xb5,0x2f,0xfd,0,112,1,0,0};
    assert(ncz_check_frame(frame, 4) == NCZ_INVALID);
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_OK);
    frame[5] = 113; // 18 MiB
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_TOO_LARGE);
    frame[5] = 136; // 128 MiB
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_TOO_LARGE);
    frame[5] = 137; // 144 MiB (> 128 MiB)
    assert(ncz_check_frame(frame, sizeof frame) == NCZ_INVALID);
    // Late frame exceeding background window must signal NCZ_TOO_LARGE.
    frame[5] = 113;
    memcpy(packed + len, frame, sizeof frame);
    offset = 0;
    assert(ncz_begin(2 * sizeof raw));
    assert(ncz_feed(packed, len + sizeof frame, &used, verify, NULL) == NCZ_TOO_LARGE);
    // Extra output beyond declared plaintext length must fail as NCZ_INVALID.
    memcpy(packed + len, packed, len);
    offset = 0;
    assert(ncz_begin(sizeof raw));
    assert(ncz_feed(packed, 2 * len, &used, verify, NULL) == NCZ_INVALID);
    // Trailing corrupt frame descriptor must also fail as NCZ_INVALID.
    static const unsigned char junk[8] = {0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4};
    memcpy(packed + len, junk, sizeof junk);
    offset = 0;
    assert(ncz_begin(sizeof raw));
    assert(ncz_feed(packed, len + sizeof junk, &used, verify, NULL) == NCZ_INVALID);
    // Backward Range restart: reset decoder from frame start and slice arbitrary sub-range.
    assert(ncz_begin(sizeof raw));
    offset = 0;
    assert(ncz_feed(packed, len, &used, verify, NULL) == NCZ_OK && ncz_complete() && offset == sizeof raw);
    memcpy(ncz_block_input(), packed, len);
    assert(!memcmp(ncz_decode_block(len, sizeof raw), raw, sizeof raw));
    assert(!ncz_decode_block(len, len - 1));
    assert(!ncz_decode_block(len, NCZ_MAX_BLOCK + 1));
    assert(ncz_decode_block(len, len) == ncz_block_input());
}
