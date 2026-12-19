#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint8_t *data;
    uint32_t slot_count;
} seed_cache_slab_t;

typedef struct {
    uint32_t max_slots;      /* configured capacity ceiling (lazy growth) */
    uint32_t slots;          /* currently allocated piece slots */
    uint32_t slot_cap;       /* allocated length of indices/slot_data */
    uint32_t used;           /* currently populated piece slots */
    uint32_t piece_length;
    uint32_t head;
    uint32_t *indices;
    uint8_t **slot_data;
    seed_cache_slab_t *slabs;
    uint32_t block_count;
    uint32_t block_cap;
    uint32_t *hash_keys;     /* open-addressing piece_index -> slot table */
    uint32_t *hash_slots;
    uint32_t hash_cap;       /* power of 2, 0 before first slab */
    int oom_capped;
} seed_cache_t;

typedef void (*seed_cache_evict_cb)(void *user, uint32_t index);

/* Creates an empty cache that grows lazily in 64 MiB slabs up to max_slots. */
seed_cache_t *seed_cache_create(uint32_t max_slots, uint32_t piece_length);
void seed_cache_destroy(seed_cache_t *cache);
/* Updates the slot ceiling, immediately freeing trailing slabs and reporting
   any evicted piece indices via on_evict when shrinking below allocated slots. */
void seed_cache_resize(seed_cache_t *cache, uint32_t new_max_slots,
                       seed_cache_evict_cb on_evict, void *user);
uint32_t seed_cache_put(seed_cache_t *cache, uint32_t index,
                        const uint8_t *data, uint32_t length);
const uint8_t *seed_cache_get(const seed_cache_t *cache, uint32_t index);
