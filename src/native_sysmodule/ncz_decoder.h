#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKG_MAX_NCZ_WINDOW (16u * 1024 * 1024)
#define NCZ_MAX_BLOCK (PKG_MAX_NCZ_WINDOW / 2)
#define NCZ_MAX_FOREGROUND_WINDOW (128u * 1024 * 1024)

typedef bool (*NczEmit)(uint8_t *, size_t, void *);
typedef enum { NCZ_OK, NCZ_STOP, NCZ_INVALID, NCZ_TOO_LARGE } NczResult;

// Intersect a decoded chunk with an inclusive byte Range.
size_t ncz_slice(uint64_t start, size_t length, uint64_t first, uint64_t last, size_t *skip);

// The caller holds g_ncz_mutex throughout streaming. Resetting the workspace
// invalidates any parked stream, including when switching to block mode.
bool ncz_begin(uint64_t expected);
NczResult ncz_feed(const void *src, size_t size, size_t *used, NczEmit emit, void *ctx);
bool ncz_complete(void);
uint64_t ncz_position(void);
NczResult ncz_check_frame(const void *src, size_t size);
uint8_t *ncz_block_input(void);
uint8_t *ncz_decode_block(size_t compressed, size_t plain);
