#include "ncz_decoder.h"
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <zstd_errors.h>

// DStream includes history, input, and output buffers. Block decoding
// instead uses the same storage for its two buffers and a static DCtx.
static _Alignas(64) uint8_t arena[PKG_MAX_NCZ_WINDOW + 512 * 1024];
static uint8_t output[64 * 1024];
static ZSTD_DStream *stream;
static uint64_t position, limit;
static bool boundary;

NczResult ncz_check_frame(const void *src, size_t size) {
    ZSTD_frameHeader header;
    if (ZSTD_getFrameHeader(&header, src, size) != 0 ||
        header.frameType != ZSTD_frame || header.dictID != 0)
        return NCZ_INVALID;
    if (header.windowSize > NCZ_MAX_FOREGROUND_WINDOW)
        return NCZ_INVALID;
    return header.windowSize > PKG_MAX_NCZ_WINDOW ? NCZ_TOO_LARGE : NCZ_OK;
}

size_t ncz_slice(uint64_t start, size_t length, uint64_t first, uint64_t last, size_t *skip) {
    if (!length || first > last || start > last) return 0;
    *skip = first > start ? first - start : 0;
    if (*skip >= length) return 0;
    size_t end = last - start < length ? last - start + 1 : length;
    return end - *skip;
}

bool ncz_begin(uint64_t expected) {
    position = 0;
    limit = expected;
    boundary = true;
    if (ZSTD_estimateDStreamSize(PKG_MAX_NCZ_WINDOW) > sizeof arena) return false;
    stream = ZSTD_initStaticDStream(arena, sizeof arena);
    return stream && !ZSTD_isError(ZSTD_DCtx_setMaxWindowSize(stream, PKG_MAX_NCZ_WINDOW));
}

NczResult ncz_feed(const void *src, size_t size, size_t *used, NczEmit emit, void *ctx) {
    ZSTD_inBuffer in = {src, size, 0};
    *used = 0;
    while (in.pos < size) {
        // Force the streaming header path even for a complete tiny frame.
        // The one-shot shortcut can bypass the DStream window limit.
        in.size = boundary ? in.pos + 1 : size;
        ZSTD_outBuffer out = {output, sizeof output, 0};
        size_t rc = ZSTD_decompressStream(stream, &out, &in);
        if (ZSTD_isError(rc)) {
            return ZSTD_getErrorCode(rc) == ZSTD_error_frameParameter_windowTooLarge
                ? NCZ_TOO_LARGE : NCZ_INVALID;
        }
        if ((!out.pos && in.pos == *used) || out.pos > limit - position)
            return NCZ_INVALID;
        *used = in.pos;
        boundary = rc == 0;
        position += out.pos;
        if (out.pos && !emit(output, out.pos, ctx)) return NCZ_STOP;
    }
    return NCZ_OK;
}

bool ncz_complete(void) { return boundary && position == limit; }
uint64_t ncz_position(void) { return position; }

uint8_t *ncz_block_input(void) { return arena; }

uint8_t *ncz_decode_block(size_t compressed, size_t plain) {
    if (!compressed || compressed > plain || plain > NCZ_MAX_BLOCK) return NULL;
    if (compressed == plain) return arena;
    if (ncz_check_frame(arena, compressed) != NCZ_OK) return NULL;
    uint8_t *dst = arena + NCZ_MAX_BLOCK;
    ZSTD_DCtx *ctx = ZSTD_initStaticDCtx(dst + NCZ_MAX_BLOCK, sizeof arena - 2 * NCZ_MAX_BLOCK);
    if (!ctx || ZSTD_findFrameCompressedSize(arena, compressed) != compressed) return NULL;
    return ZSTD_decompressDCtx(ctx, dst, plain, arena, compressed) == plain ? dst : NULL;
}
