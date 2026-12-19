#include "seed_cache.h"
#include <stdlib.h>
#include <string.h>

#define SEED_CACHE_SLAB_BYTES (64u * 1024u * 1024u)

static uint32_t hash_index(uint32_t k) {
    k ^= k >> 16;
    k *= 0x7feb352du;
    k ^= k >> 15;
    k *= 0x846ca68bu;
    k ^= k >> 16;
    return k;
}

static uint32_t next_pow2_u32(uint32_t v) {
    if (v <= 16u) return 16u;
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

static uint32_t hash_find(const seed_cache_t *cache, uint32_t index) {
    if (!cache->hash_cap) return UINT32_MAX;
    uint32_t mask = cache->hash_cap - 1u;
    uint32_t pos = hash_index(index) & mask;
    for (;;) {
        uint32_t key = cache->hash_keys[pos];
        if (key == index) return cache->hash_slots[pos];
        if (key == UINT32_MAX) return UINT32_MAX;
        pos = (pos + 1u) & mask;
    }
}

static void hash_insert_raw(uint32_t *keys, uint32_t *slots,
                            uint32_t hash_cap, uint32_t index, uint32_t slot) {
    uint32_t mask = hash_cap - 1u;
    uint32_t pos = hash_index(index) & mask;
    while (keys[pos] != UINT32_MAX) {
        if (keys[pos] == index) {
            slots[pos] = slot;
            return;
        }
        pos = (pos + 1u) & mask;
    }
    keys[pos] = index;
    slots[pos] = slot;
}

static void hash_remove(seed_cache_t *cache, uint32_t index) {
    if (!cache->hash_cap) return;
    uint32_t mask = cache->hash_cap - 1u;
    uint32_t pos = hash_index(index) & mask;
    while (cache->hash_keys[pos] != UINT32_MAX) {
        if (cache->hash_keys[pos] == index) {
            uint32_t hole = pos;
            for (;;) {
                pos = (pos + 1u) & mask;
                uint32_t key = cache->hash_keys[pos];
                if (key == UINT32_MAX) {
                    cache->hash_keys[hole] = UINT32_MAX;
                    return;
                }
                uint32_t home = hash_index(key) & mask;
                if (((hole - home) & mask) < ((pos - home) & mask)) {
                    cache->hash_keys[hole] = key;
                    cache->hash_slots[hole] = cache->hash_slots[pos];
                    hole = pos;
                }
            }
        }
        pos = (pos + 1u) & mask;
    }
}

static int seed_cache_ensure_hash(seed_cache_t *cache, uint32_t target_slots) {
    if (target_slots > (1u << 30)) return 0;
    uint32_t needed = next_pow2_u32(target_slots * 2u);
    if (needed <= cache->hash_cap) return 1;
    if ((uint64_t)needed * sizeof(uint32_t) > SIZE_MAX) return 0;
    uint32_t *new_keys = malloc((size_t)needed * sizeof(uint32_t));
    uint32_t *new_slots = malloc((size_t)needed * sizeof(uint32_t));
    if (!new_keys || !new_slots) {
        free(new_keys);
        free(new_slots);
        return 0;
    }
    memset(new_keys, 0xff, (size_t)needed * sizeof(uint32_t));
    for (uint32_t i = 0; i < cache->slots; ++i) {
        if (cache->indices[i] != UINT32_MAX)
            hash_insert_raw(new_keys, new_slots, needed, cache->indices[i], i);
    }
    free(cache->hash_keys);
    free(cache->hash_slots);
    cache->hash_keys = new_keys;
    cache->hash_slots = new_slots;
    cache->hash_cap = needed;
    return 1;
}

static int seed_cache_grow_slab(seed_cache_t *cache) {
    if (cache->slots >= cache->max_slots || cache->oom_capped)
        return 0;
    const uint32_t slab_slots = cache->piece_length < SEED_CACHE_SLAB_BYTES
        ? SEED_CACHE_SLAB_BYTES / cache->piece_length : 1u;
    uint32_t remaining = cache->max_slots - cache->slots;
    uint32_t count = remaining < slab_slots ? remaining : slab_slots;

    uint8_t *block = NULL;
    while (count && !(block = malloc((size_t)count * cache->piece_length)))
        count /= 2u;
    if (!count || !block) {
        cache->oom_capped = 1;
        return 0;
    }

    if (count > UINT32_MAX - cache->slots) {
        free(block);
        cache->oom_capped = 1;
        return 0;
    }
    const uint32_t new_slots = cache->slots + count;

    if (new_slots > cache->slot_cap) {
        if ((uint64_t)new_slots * sizeof(uint32_t) > SIZE_MAX ||
            (uint64_t)new_slots * sizeof(uint8_t *) > SIZE_MAX) {
            free(block);
            cache->oom_capped = 1;
            return 0;
        }
        uint32_t *new_indices = realloc(cache->indices,
                                        (size_t)new_slots * sizeof(uint32_t));
        if (!new_indices) {
            free(block);
            cache->oom_capped = 1;
            return 0;
        }
        cache->indices = new_indices;
        uint8_t **new_data = realloc(cache->slot_data,
                                     (size_t)new_slots * sizeof(uint8_t *));
        if (!new_data) {
            free(block);
            cache->oom_capped = 1;
            return 0;
        }
        cache->slot_data = new_data;
        cache->slot_cap = new_slots;
    }

    if (cache->block_count >= cache->block_cap) {
        uint32_t new_cap = cache->block_cap ? cache->block_cap * 2u : 8u;
        if (new_cap <= cache->block_count ||
            (uint64_t)new_cap * sizeof(seed_cache_slab_t) > SIZE_MAX) {
            free(block);
            cache->oom_capped = 1;
            return 0;
        }
        seed_cache_slab_t *new_slabs = realloc(
            cache->slabs, (size_t)new_cap * sizeof(seed_cache_slab_t));
        if (!new_slabs) {
            free(block);
            cache->oom_capped = 1;
            return 0;
        }
        cache->slabs = new_slabs;
        cache->block_cap = new_cap;
    }

    if (!seed_cache_ensure_hash(cache, new_slots)) {
        free(block);
        cache->oom_capped = 1;
        return 0;
    }

    const uint32_t old_slots = cache->slots;
    cache->slabs[cache->block_count].data = block;
    cache->slabs[cache->block_count].slot_count = count;
    cache->block_count++;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t slot = old_slots + i;
        cache->slot_data[slot] = block + (size_t)i * cache->piece_length;
        cache->indices[slot] = UINT32_MAX;
    }
    cache->slots = new_slots;
    cache->head = old_slots;
    return 1;
}

seed_cache_t *seed_cache_create(uint32_t max_slots, uint32_t piece_length) {
    if (!max_slots || !piece_length ||
        max_slots > (1u << 30) ||
        (uint64_t)max_slots * piece_length > SIZE_MAX ||
        (uint64_t)max_slots * sizeof(uint32_t) > SIZE_MAX ||
        (uint64_t)max_slots * sizeof(uint8_t *) > SIZE_MAX)
        return NULL;
    seed_cache_t *cache = calloc(1, sizeof(*cache));
    if (!cache) return NULL;
    cache->max_slots = max_slots;
    cache->piece_length = piece_length;
    return cache;
}

void seed_cache_destroy(seed_cache_t *cache) {
    if (!cache) return;
    free(cache->indices);
    for (uint32_t i = 0; i < cache->block_count; ++i)
        free(cache->slabs[i].data);
    free(cache->slabs);
    free(cache->slot_data);
    free(cache->hash_keys);
    free(cache->hash_slots);
    free(cache);
}

void seed_cache_resize(seed_cache_t *cache, uint32_t new_max_slots,
                       seed_cache_evict_cb on_evict, void *user) {
    if (!cache) return;
    if (new_max_slots > (1u << 30)) new_max_slots = 1u << 30;
    while (cache->block_count > 0 && cache->slots > new_max_slots) {
        seed_cache_slab_t *slab = &cache->slabs[cache->block_count - 1u];
        uint32_t first_slot = cache->slots - slab->slot_count;
        for (uint32_t s = first_slot; s < cache->slots; ++s) {
            uint32_t idx = cache->indices[s];
            if (idx != UINT32_MAX) {
                hash_remove(cache, idx);
                cache->indices[s] = UINT32_MAX;
                if (cache->used) --cache->used;
                if (on_evict) on_evict(user, idx);
            }
        }
        free(slab->data);
        cache->block_count--;
        cache->slots = first_slot;
    }
    cache->max_slots = new_max_slots;
    cache->oom_capped = 0;
    if (cache->slots == 0) {
        cache->head = 0;
        cache->used = 0;
        free(cache->hash_keys);
        free(cache->hash_slots);
        cache->hash_keys = NULL;
        cache->hash_slots = NULL;
        cache->hash_cap = 0;
    } else if (cache->head >= cache->slots) {
        cache->head = 0;
    }
}

const uint8_t *seed_cache_get(const seed_cache_t *cache, uint32_t index) {
    if (!cache || index == UINT32_MAX) return NULL;
    uint32_t slot = hash_find(cache, index);
    return slot != UINT32_MAX ? cache->slot_data[slot] : NULL;
}

uint32_t seed_cache_put(seed_cache_t *cache, uint32_t index,
                        const uint8_t *data, uint32_t length) {
    if (!cache || !data || index == UINT32_MAX ||
        !length || length > cache->piece_length)
        return UINT32_MAX;
    uint32_t existing = hash_find(cache, index);
    if (existing != UINT32_MAX) {
        memcpy(cache->slot_data[existing], data, length);
        return UINT32_MAX;
    }
    if (cache->used >= cache->slots && cache->slots < cache->max_slots &&
        !cache->oom_capped) {
        seed_cache_grow_slab(cache);
    }
    if (!cache->slots)
        return UINT32_MAX;
    uint32_t slot = cache->head;
    uint32_t evicted = cache->indices[slot];
    if (evicted != UINT32_MAX)
        hash_remove(cache, evicted);
    else
        cache->used++;
    memcpy(cache->slot_data[slot], data, length);
    cache->indices[slot] = index;
    hash_insert_raw(cache->hash_keys, cache->hash_slots,
                    cache->hash_cap, index, slot);
    cache->head = (slot + 1u) % cache->slots;
    return evicted;
}
