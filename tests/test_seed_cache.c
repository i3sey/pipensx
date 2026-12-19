#include "core/seed_cache.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static size_t max_allocation = SIZE_MAX;
static size_t allocation_budget = SIZE_MAX;
static size_t large_malloc_count = 0;
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
    if (size >= 64 * 1024)
        ++large_malloc_count;
    if (size > max_allocation || size > allocation_budget) return NULL;
    void *result = __real_malloc(size);
    if (result && allocation_budget != SIZE_MAX) allocation_budget -= size;
    return result;
}

static void test_lazy_creation_allocates_no_slabs(void) {
    const size_t MiB = 1024 * 1024;
    large_malloc_count = 0;
    /* 1.5 GiB ceiling must NOT malloc any 64 MiB slabs upfront (BUG-074). */
    seed_cache_t *cache = seed_cache_create(384, (uint32_t)(4 * MiB));
    assert(cache);
    assert(cache->max_slots == 384);
    assert(cache->slots == 0);
    assert(cache->block_count == 0);
    assert(large_malloc_count == 0);
    assert(!seed_cache_get(cache, 0));
    seed_cache_destroy(cache);
}

static void test_lazy_fragmented_heap_retains_partial_capacity(void) {
    const size_t MiB = 1024 * 1024;
    uint8_t *piece = __real_malloc(MiB);
    assert(piece);
    memset(piece, 42, MiB);

    /* With 1 MiB max allocation, slabs lazily allocate 1 MiB at a time up to 5. */
    max_allocation = MiB;
    seed_cache_t *cache = seed_cache_create(5, (uint32_t)MiB);
    assert(cache && cache->slots == 0 && cache->block_count == 0);
    for (uint32_t i = 0; i < 5; ++i) {
        piece[0] = (uint8_t)i;
        assert(seed_cache_put(cache, i, piece, (uint32_t)MiB) == UINT32_MAX);
        assert(cache->slots == i + 1 && cache->block_count == i + 1);
    }
    seed_cache_destroy(cache);

    /* Tight budget: only 3 MiB worth of data slabs fit; 4th put hits OOM cap
       and cleanly evicts piece 0 in FIFO ring order. */
    allocation_budget = 3 * MiB + 4096;
    cache = seed_cache_create(5, (uint32_t)MiB);
    assert(cache && cache->slots == 0 && cache->block_count == 0);
    for (uint32_t i = 0; i < 4; ++i) {
        piece[0] = (uint8_t)i;
        uint32_t evicted = seed_cache_put(cache, i, piece, (uint32_t)MiB);
        assert(evicted == (i == 3 ? 0 : UINT32_MAX));
    }
    assert(cache->slots == 3 && cache->block_count == 3);
    max_allocation = allocation_budget = SIZE_MAX;
    assert(!seed_cache_get(cache, 0));
    for (uint32_t i = 1; i < 4; ++i) {
        const uint8_t *stored = seed_cache_get(cache, i);
        assert(stored && stored[0] == i && stored[MiB - 1] == 42);
    }
    seed_cache_destroy(cache);
    free(piece);
}

typedef struct {
    uint32_t count;
    uint32_t evicted[32];
} evict_log_t;

static void record_evict(void *user, uint32_t index) {
    evict_log_t *log = user;
    assert(log->count < 32);
    log->evicted[log->count++] = index;
}

static void test_resize_shrinks_slabs_and_preserves_retained_pieces(void) {
    const size_t MiB = 1024 * 1024;
    uint8_t *piece = __real_malloc(MiB);
    assert(piece);
    memset(piece, 0x77, MiB);

    /* Force 1 MiB slabs (1 slot per slab): 6 slots -> 6 slabs. */
    max_allocation = MiB;
    seed_cache_t *cache = seed_cache_create(6, (uint32_t)MiB);
    assert(cache);
    for (uint32_t i = 0; i < 6; ++i) {
        piece[0] = (uint8_t)(10 + i);
        assert(seed_cache_put(cache, 100 + i, piece, (uint32_t)MiB) == UINT32_MAX);
    }
    assert(cache->slots == 6 && cache->block_count == 6);

    /* Shrink to 2 slots: trailing 4 slabs (pieces 102..105) must be freed and
       reported via callback; slabs 0..1 (pieces 100..101) stay intact. */
    evict_log_t log = {0};
    seed_cache_resize(cache, 2, record_evict, &log);
    assert(cache->max_slots == 2);
    assert(cache->slots == 2);
    assert(cache->block_count == 2);
    assert(log.count == 4);
    for (uint32_t i = 0; i < 2; ++i) {
        const uint8_t *p = seed_cache_get(cache, 100 + i);
        assert(p && p[0] == (uint8_t)(10 + i));
    }
    for (uint32_t i = 2; i < 6; ++i)
        assert(!seed_cache_get(cache, 100 + i));

    /* Growing max_slots back allows lazy slab growth to resume. */
    seed_cache_resize(cache, 4, NULL, NULL);
    assert(cache->max_slots == 4 && cache->slots == 2);
    piece[0] = 0xAB;
    assert(seed_cache_put(cache, 200, piece, (uint32_t)MiB) == UINT32_MAX);
    assert(cache->slots == 3 && cache->block_count == 3);
    assert(seed_cache_get(cache, 100) && seed_cache_get(cache, 101));
    assert(seed_cache_get(cache, 200)[0] == 0xAB);

    max_allocation = SIZE_MAX;
    seed_cache_destroy(cache);
    free(piece);
}

static void test_o1_hash_table_under_heavy_churn(void) {
    /* 1024 slots x 64 bytes with 20,000 puts: exercises hash table growth,
       backward-shift deletion on evictions, overwrites, and lookups. */
    const uint32_t slots = 1024;
    const uint32_t plen = 64;
    uint8_t buf[64];
    seed_cache_t *cache = seed_cache_create(slots, plen);
    assert(cache);

    const uint32_t total = 20000;
    for (uint32_t i = 0; i < total; ++i) {
        uint32_t key = i * 7u + 3u; /* sparse non-contiguous piece indices */
        memset(buf, (uint8_t)(i & 0xFF), plen);
        memcpy(buf, &key, sizeof(key));
        uint32_t evicted = seed_cache_put(cache, key, buf, plen);
        if (i < slots) {
            assert(evicted == UINT32_MAX);
        } else {
            uint32_t expected_old = (i - slots) * 7u + 3u;
            assert(evicted == expected_old);
            assert(!seed_cache_get(cache, expected_old));
        }
    }
    assert(cache->slots == slots && cache->used == slots);
    for (uint32_t i = total - slots; i < total; ++i) {
        uint32_t key = i * 7u + 3u;
        const uint8_t *got = seed_cache_get(cache, key);
        assert(got);
        uint32_t stored_key = 0;
        memcpy(&stored_key, got, sizeof(stored_key));
        assert(stored_key == key);
    }
    seed_cache_destroy(cache);
}

int main(void) {
    test_lazy_creation_allocates_no_slabs();
    test_lazy_fragmented_heap_retains_partial_capacity();
    test_resize_shrinks_slabs_and_preserves_retained_pieces();
    test_o1_hash_table_under_heavy_churn();

    uint8_t data[16];
    memset(data, 42, sizeof(data));
    assert(!seed_cache_create(0, 16));
    assert(!seed_cache_create(2, 0));
    seed_cache_t *cache = seed_cache_create(2, 16);
    assert(cache);
    assert(seed_cache_put(cache, 7, data, 16) == UINT32_MAX);
    assert(seed_cache_put(cache, 9, data, 3) == UINT32_MAX);
    assert(!memcmp(seed_cache_get(cache, 7), data, 16));
    data[0] = 99;
    assert(seed_cache_put(cache, 7, data, 16) == UINT32_MAX);
    assert(seed_cache_put(cache, 10, data, 16) == 7);
    assert(!seed_cache_get(cache, 7));
    assert(seed_cache_get(cache, 9)[0] == 42);
    assert(seed_cache_get(cache, 10)[0] == 99);
    assert(seed_cache_put(cache, 11, data, 16) == 9);
    assert(!seed_cache_get(cache, 9));
    assert(seed_cache_put(cache, 12, data, 17) == UINT32_MAX);
    assert(!seed_cache_get(cache, 12));
    seed_cache_destroy(cache);
    seed_cache_destroy(NULL);
    puts("seed cache tests passed");
}
