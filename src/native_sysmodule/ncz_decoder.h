#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PKG_MAX_NCZ_WINDOW (128u * 1024u * 1024u)
#define NCZ_MAX_BLOCK (64u * 1024u * 1024u)
#define NCZ_MAX_FOREGROUND_WINDOW (128u * 1024u * 1024u)

typedef bool (*NczEmit)(uint8_t *, size_t, void *);
typedef enum { NCZ_OK, NCZ_STOP, NCZ_INVALID, NCZ_TOO_LARGE } NczResult;

// Intersect a decoded chunk with an inclusive byte Range.
size_t ncz_slice(uint64_t start, size_t length, uint64_t first, uint64_t last, size_t *skip);

// On-demand arena sizing and capacity queries (0 bytes held in System pool).
size_t ncz_required_arena_solid(uint64_t window_size);
size_t ncz_required_arena_block(uint64_t block_size);
bool ncz_check_capacity(size_t required_bytes);
size_t ncz_arena_bytes(void);

// The caller holds g_ncz_mutex throughout streaming. Resetting the workspace
// invalidates any parked stream, including when switching to block mode.
bool ncz_begin(uint64_t expected, uint64_t window_hint);
NczResult ncz_feed(const void *src, size_t size, size_t *used, NczEmit emit, void *ctx);
bool ncz_complete(void);
uint64_t ncz_position(void);
NczResult ncz_check_frame(const void *src, size_t size);
bool ncz_begin_blocks(size_t block_size);
uint8_t *ncz_block_input(void);
uint8_t *ncz_decode_block(size_t compressed, size_t plain);
void ncz_release(void);

#ifndef __SWITCH__
void ncz_set_test_arena_limit(size_t limit_bytes);
#endif
