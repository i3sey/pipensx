#include "piece.h"
#include "sha1.h"
#include "util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define STRICT_ORDER_LOOKAHEAD 32

int64_t piece_len(const piece_mgr_t *pm, uint32_t idx) {
    if (idx + 1 < pm->num_pieces)
        return pm->mi->piece_length;
    /* Last piece */
    int64_t rem = pm->mi->total_length - (int64_t)idx * pm->mi->piece_length;
    return rem > 0 ? rem : 0;
}

uint32_t piece_num_blocks(const piece_mgr_t *pm, uint32_t idx) {
    int64_t plen = piece_len(pm, idx);
    return (uint32_t)((plen + BLOCK_SIZE - 1) / BLOCK_SIZE);
}

static size_t block_bitmap_size(uint32_t num_blocks) {
    return (num_blocks + 7u) / 8u;
}

static int block_is_set(const piece_slot_t *sl, uint32_t block) {
    if (!sl->have_blocks || block >= sl->num_blocks) return 0;
    return (sl->have_blocks[block / 8] >> (block % 8)) & 1u;
}

static int request_allowed(const piece_mgr_t *pm, uint32_t idx) {
    if (!pm->request_allowed)
        return 1;
    return pm->request_allowed(pm->request_allowed_user, idx);
}

static void block_set(piece_slot_t *sl, uint32_t block) {
    sl->have_blocks[block / 8] |= (uint8_t)(1u << (block % 8));
}

static uint32_t order_count(const piece_mgr_t *pm) {
    return pm->piece_order_count ? pm->piece_order_count : pm->num_pieces;
}

static uint32_t order_piece_at(const piece_mgr_t *pm, uint32_t n) {
    return pm->piece_order_count ? pm->piece_order[n] : n;
}

/* Slide the cursor forward past completed pieces. Amortized O(1): each order
   position is walked over at most once per completion/rewind cycle. */
static void order_cursor_advance(piece_mgr_t *pm) {
    uint32_t count = order_count(pm);
    while (pm->order_cursor < count) {
        uint32_t i = order_piece_at(pm, pm->order_cursor);
        if (i < pm->num_pieces && pm->slots[i].state != PS_DONE)
            break;
        pm->order_cursor++;
    }
}

/* A piece went back to not-DONE: pull the cursor back to its position so the
   picker sees it again. */
static void order_cursor_rewind(piece_mgr_t *pm, uint32_t idx) {
    uint32_t pos = pm->order_pos ? pm->order_pos[idx] : idx;
    if (pos != (uint32_t)-1 && pos < pm->order_cursor)
        pm->order_cursor = pos;
}

/* tests/test_piece.c forces the next N allocations to fail. */
static uint32_t buf_alloc_fail_remaining;

void piece_mgr_debug_fail_next_allocs(uint32_t n) {
    buf_alloc_fail_remaining = n;
}

/* Buffers coming out of the pool (or reused across reset_piece) are NOT
   zeroed: a piece is only hashed or written once every block has been
   received, and each block overwrites its whole range, so no stale byte can
   ever be observed. */
static uint8_t *piece_buf_get(piece_mgr_t *pm) {
    if (buf_alloc_fail_remaining) {
        buf_alloc_fail_remaining--;
        return NULL;
    }
    if (pm->buf_pool_count)
        return pm->buf_pool[--pm->buf_pool_count];
    return (uint8_t*)malloc((size_t)pm->mi->piece_length);
}

static void piece_buf_put(piece_mgr_t *pm, uint8_t *buf) {
    if (!buf)
        return;
    if (pm->buf_pool_count < PIECE_BUF_POOL_MAX)
        pm->buf_pool[pm->buf_pool_count++] = buf;
    else
        free(buf);
}

static int state_inflight(piece_state_t state) {
    return state == PS_PENDING || state == PS_HASHING;
}

static void pending_list_add(piece_mgr_t *pm, uint32_t idx) {
    if (pm->pending_count == pm->pending_cap) {
        uint32_t next_cap = pm->pending_cap ? pm->pending_cap * 2u : 16u;
        uint32_t *next = (uint32_t*)realloc(
            pm->pending_pieces, (size_t)next_cap * sizeof(uint32_t));
        if (!next) {
            pm->pending_overflow = 1;
            return;
        }
        pm->pending_pieces = next;
        pm->pending_cap = next_cap;
    }
    pm->pending_pieces[pm->pending_count++] = idx;
}

static void pending_list_remove(piece_mgr_t *pm, uint32_t idx) {
    for (uint32_t k = 0; k < pm->pending_count; k++) {
        if (pm->pending_pieces[k] == idx) {
            pm->pending_pieces[k] = pm->pending_pieces[--pm->pending_count];
            return;
        }
    }
}

static void slot_set_state(piece_mgr_t *pm, piece_slot_t *sl,
                           piece_state_t state) {
    piece_state_t prev = sl->state;
    int was = state_inflight(prev);
    int now = state_inflight(state);
    sl->state = state;
    if (prev != PS_PENDING && state == PS_PENDING) {
        pending_list_add(pm, (uint32_t)(sl - pm->slots));
    } else if (prev == PS_PENDING && state != PS_PENDING) {
        pending_list_remove(pm, (uint32_t)(sl - pm->slots));
    }
    if (was == now)
        return;
    if (now)
        pm->inflight_pieces++;
    else if (pm->inflight_pieces)
        pm->inflight_pieces--;
}

static void reset_piece(piece_mgr_t *pm, uint32_t idx) {
    piece_slot_t *sl = &pm->slots[idx];
    if (sl->state == PS_DONE && pm->num_done > 0) {
        uint64_t len = (uint64_t)piece_len(pm, idx);
        pm->num_done--;
        pm->completed_bytes = pm->completed_bytes >= len
            ? pm->completed_bytes - len
            : 0;
        pm->have_bf[idx / 8] &= (uint8_t)~(1u << (7 - idx % 8));
        pm->available_bf[idx / 8] &=
            (uint8_t)~(1u << (7 - idx % 8));
    }
    /* Return any attached piece buffer to the pool so a reset PS_EMPTY slot
       cannot strand piece_length RAM outside max_inflight_pieces. */
    if (sl->buf) {
        piece_buf_put(pm, sl->buf);
        sl->buf = NULL;
    }
    memset(sl->have_blocks, 0, block_bitmap_size(sl->num_blocks));
    memset(sl->request_counts, 0, sl->num_blocks);
    sl->num_blocks_done = 0;
    sl->num_blocks_requestable = sl->num_blocks;
    sl->first_requestable_block = 0;
    slot_set_state(pm, sl, PS_EMPTY);
    order_cursor_rewind(pm, idx);
}

/* Success tail shared by the inline verify path and the async apply path. */
static void mark_piece_done(piece_mgr_t *pm, uint32_t idx, uint32_t plen) {
    piece_slot_t *sl = &pm->slots[idx];
    int64_t abs_off = (int64_t)idx * pm->mi->piece_length;
    slot_set_state(pm, sl, PS_DONE);
    bf_set(pm->have_bf, idx);
    if (storage_range_readable(pm->store, abs_off, (size_t)plen))
        bf_set(pm->available_bf, idx);
    pm->num_done++;
    pm->completed_bytes += (uint64_t)plen;
    order_cursor_advance(pm);
    log_msg("[piece] verified piece %u/%u\n", pm->num_done, pm->num_pieces);
}

/* ---- async hash worker ----
   Hashes queued pieces strictly in FIFO order off the torrent thread; the
   torrent thread applies results (write + mark done) strictly from the head
   of the same ring, so writes land in exactly the order pieces completed.
   Silent by design — all logging happens at apply time on the torrent
   thread (same pattern as announce_worker in torrent.c). */
static void *hash_worker(void *arg) {
    piece_mgr_t *pm = (piece_mgr_t*)arg;
    /* Pin SHA-1 hashing to Core 2 so it runs in parallel with Core 1 networking
       and RC4 instead of inheriting Core 1 from the torrent thread. */
    thread_pin_background(2, 0x34);
    for (;;) {
        pthread_mutex_lock(&pm->hash_mutex);
        while (!pm->hash_shutdown && pm->hash_q_hashed == pm->hash_q_count)
            pthread_cond_wait(&pm->hash_cond, &pm->hash_mutex);
        if (pm->hash_shutdown && pm->hash_q_hashed == pm->hash_q_count) {
            pthread_mutex_unlock(&pm->hash_mutex);
            return NULL;
        }
        piece_hash_job_t *job = &pm->hash_q[
            (pm->hash_q_head + pm->hash_q_hashed) % PIECE_HASH_QUEUE_MAX];
        uint32_t idx  = job->idx;
        uint8_t *buf  = job->buf;
        uint32_t plen = job->plen;
        pthread_mutex_unlock(&pm->hash_mutex);

        /* buf is exclusively ours between enqueue and apply; piece_hashes
           is immutable for the torrent's life — no locking needed. */
        uint8_t digest[20];
        sha1(buf, (size_t)plen, digest);
        int ok = memcmp(digest, pm->mi->piece_hashes + idx * 20, 20) == 0;

        pthread_mutex_lock(&pm->hash_mutex);
        job->ok = ok;
        job->done = 1;
        pm->hash_q_hashed++;
        pthread_cond_signal(&pm->hash_done_cond);
        pthread_mutex_unlock(&pm->hash_mutex);
    }
}

/* Apply one finished job on the torrent thread: write + mark done, or
   reattach the buf and reset on mismatch/write failure (mirrors the inline
   paths in got_block byte for byte). */
static void hash_apply(piece_mgr_t *pm, const piece_hash_job_t *job) {
    piece_slot_t *sl = &pm->slots[job->idx];
    int status;
    if (sl->state != PS_HASHING) { /* invariant guard — should not happen */
        piece_buf_put(pm, job->buf);
        return;
    }
    if (!job->ok) {
        log_msg("[piece] SHA1 MISMATCH piece %u — resetting\n", job->idx);
        piece_buf_put(pm, job->buf);
        reset_piece(pm, job->idx);
        status = 0;
    } else {
        int64_t abs_off = (int64_t)job->idx * pm->mi->piece_length;
        if (!storage_write(pm->store, abs_off, job->buf, (size_t)job->plen)) {
            const char *error = storage_error(pm->store);
            log_msg("[piece] write error piece %u: %s\n", job->idx,
                    error[0] ? error : "storage_write failed");
            piece_buf_put(pm, job->buf);
            reset_piece(pm, job->idx);
            status = -1;
        } else {
            mark_piece_done(pm, job->idx, job->plen);
            if (pm->verified_data_cb)
                pm->verified_data_cb(pm->verified_data_user, job->idx,
                                     job->buf, job->plen);
            piece_buf_put(pm, job->buf);
            status = 2;
        }
    }
    if (pm->hash_result_cb)
        pm->hash_result_cb(pm->hash_result_user, job->idx, status);
}

void piece_mgr_drain_hash_results(piece_mgr_t *pm) {
    if (!pm || !pm->hash_started)
        return;
    for (;;) {
        piece_hash_job_t job;
        pthread_mutex_lock(&pm->hash_mutex);
        if (pm->hash_q_count == 0 || !pm->hash_q[pm->hash_q_head].done) {
            pthread_mutex_unlock(&pm->hash_mutex);
            return;
        }
        job = pm->hash_q[pm->hash_q_head];
        pm->hash_q_head = (pm->hash_q_head + 1) % PIECE_HASH_QUEUE_MAX;
        pm->hash_q_count--;
        pm->hash_q_hashed--;
        pthread_mutex_unlock(&pm->hash_mutex);
        hash_apply(pm, &job);
    }
}

void piece_mgr_hash_flush(piece_mgr_t *pm) {
    if (!pm || !pm->hash_started)
        return;
    pthread_mutex_lock(&pm->hash_mutex);
    while (pm->hash_q_hashed < pm->hash_q_count)
        pthread_cond_wait(&pm->hash_done_cond, &pm->hash_mutex);
    pthread_mutex_unlock(&pm->hash_mutex);
    piece_mgr_drain_hash_results(pm);
}

void piece_mgr_release_verify_buf(piece_mgr_t *pm) {
    if (!pm)
        return;
    free(pm->verify_buf);
    pm->verify_buf = NULL;
}

void piece_mgr_enter_upload_only(piece_mgr_t *pm) {
    if (!pm)
        return;
    piece_mgr_hash_flush(pm);
    if (pm->hash_started) {
        pthread_mutex_lock(&pm->hash_mutex);
        pm->hash_shutdown = 1;
        pthread_cond_signal(&pm->hash_cond);
        pthread_mutex_unlock(&pm->hash_mutex);
        pthread_join(pm->hash_thread, NULL);
        pm->hash_started = 0;
        pm->hash_shutdown = 0;
    }
    for (uint32_t i = 0; i < pm->num_pieces; i++) {
        if (pm->slots[i].buf) {
            free(pm->slots[i].buf);
            pm->slots[i].buf = NULL;
        }
    }
    for (uint32_t i = 0; i < pm->buf_pool_count; i++) {
        free(pm->buf_pool[i]);
        pm->buf_pool[i] = NULL;
    }
    pm->buf_pool_count = 0;
    piece_mgr_release_verify_buf(pm);
}

/* Detach the slot's buffer into the hash ring. Returns 1 on success (slot is
   PS_HASHING, buf owned by the worker), 0 when the caller must hash inline
   (worker unavailable or store-less unit-test manager — the ring is empty in
   both modes, so inline writes cannot reorder against queued ones). */
static int hash_enqueue(piece_mgr_t *pm, uint32_t idx, piece_slot_t *sl,
                        uint32_t plen) {
    if (!pm->hash_ok || !pm->store)
        return 0;
    if (!pm->hash_started) {
        if (pthread_create(&pm->hash_thread, NULL, hash_worker, pm) != 0) {
            log_msg("[piece] hash worker spawn failed, hashing inline\n");
            pm->hash_ok = 0;
            return 0;
        }
        pm->hash_started = 1;
    }
    pthread_mutex_lock(&pm->hash_mutex);
    if (pm->hash_q_count == PIECE_HASH_QUEUE_MAX) {
        /* Backpressure: wait for the HEAD job (not hash inline — that would
           write this piece ahead of the queued ones) and apply it, freeing
           a ring slot. Bounded by at most one in-flight hash. */
        while (!pm->hash_q[pm->hash_q_head].done)
            pthread_cond_wait(&pm->hash_done_cond, &pm->hash_mutex);
        piece_hash_job_t head = pm->hash_q[pm->hash_q_head];
        pm->hash_q_head = (pm->hash_q_head + 1) % PIECE_HASH_QUEUE_MAX;
        pm->hash_q_count--;
        pm->hash_q_hashed--;
        pthread_mutex_unlock(&pm->hash_mutex);
        hash_apply(pm, &head);
        pthread_mutex_lock(&pm->hash_mutex);
    }
    piece_hash_job_t *job = &pm->hash_q[
        (pm->hash_q_head + pm->hash_q_count) % PIECE_HASH_QUEUE_MAX];
    job->idx  = idx;
    job->buf  = sl->buf;
    job->plen = plen;
    job->done = 0;
    job->ok   = 0;
    pm->hash_q_count++;
    pthread_cond_signal(&pm->hash_cond);
    pthread_mutex_unlock(&pm->hash_mutex);
    sl->buf = NULL;
    slot_set_state(pm, sl, PS_HASHING);
    return 1;
}

piece_mgr_t *piece_mgr_create_ex(const metainfo_t *mi, storage_t *store,
                                 int strict_order,
                                 const uint32_t *piece_order,
                                 uint32_t piece_order_count) {
    piece_mgr_t *pm = (piece_mgr_t*)calloc(1, sizeof(*pm));
    if (!pm) return NULL;
    pm->mi         = mi;
    pm->store      = store;
    pm->num_pieces = mi->num_pieces;
    pm->slots      = (piece_slot_t*)calloc(mi->num_pieces, sizeof(piece_slot_t));
    pm->have_bf    = (uint8_t*)calloc((mi->num_pieces + 7) / 8, 1);
    pm->available_bf = (uint8_t*)calloc((mi->num_pieces + 7) / 8, 1);
    pm->strict_order = strict_order;
    pm->strict_order_lookahead = STRICT_ORDER_LOOKAHEAD;
    /* Async hash worker sync primitives. On failure fall back to inline
       hashing (hash_ok = 0), like the announce thread's async_ok. */
    if (pthread_mutex_init(&pm->hash_mutex, NULL) == 0) {
        if (pthread_cond_init(&pm->hash_cond, NULL) == 0) {
            if (pthread_cond_init(&pm->hash_done_cond, NULL) == 0) {
                pm->hash_ok = 1;
            } else {
                pthread_cond_destroy(&pm->hash_cond);
                pthread_mutex_destroy(&pm->hash_mutex);
            }
        } else {
            pthread_mutex_destroy(&pm->hash_mutex);
        }
    }
    if (!pm->hash_ok)
        log_msg("[piece] hash worker init failed, hashing inline\n");
    if (piece_order && piece_order_count) {
        pm->piece_order = (uint32_t*)malloc(
            piece_order_count * sizeof(uint32_t));
        pm->order_pos = (uint32_t*)malloc(
            mi->num_pieces * sizeof(uint32_t));
        if (pm->piece_order && pm->order_pos) {
            memcpy(pm->piece_order, piece_order,
                   piece_order_count * sizeof(uint32_t));
            pm->piece_order_count = piece_order_count;
            for (uint32_t i = 0; i < mi->num_pieces; i++)
                pm->order_pos[i] = (uint32_t)-1;
            for (uint32_t n = 0; n < piece_order_count; n++) {
                if (piece_order[n] < mi->num_pieces)
                    pm->order_pos[piece_order[n]] = n;
            }
        }
    }
    if (!pm->slots || !pm->have_bf || !pm->available_bf ||
        (piece_order && piece_order_count &&
         (!pm->piece_order || !pm->order_pos))) {
        if (pm->hash_ok) {
            pthread_mutex_destroy(&pm->hash_mutex);
            pthread_cond_destroy(&pm->hash_cond);
            pthread_cond_destroy(&pm->hash_done_cond);
        }
        free(pm->slots); free(pm->have_bf); free(pm->available_bf);
        free(pm->piece_order); free(pm->order_pos); free(pm);
        return NULL;
    }
    size_t total_bitmap_bytes = 0;
    size_t total_req_bytes = 0;
    for (uint32_t i = 0; i < mi->num_pieces; i++) {
        uint32_t nb = piece_num_blocks(pm, i);
        pm->slots[i].num_blocks = nb;
        pm->slots[i].num_blocks_requestable = nb;
        total_bitmap_bytes += block_bitmap_size(nb);
        total_req_bytes += nb;
    }
    if (total_bitmap_bytes > 0) {
        pm->have_blocks_slab = (uint8_t*)calloc(total_bitmap_bytes, 1);
        pm->request_counts_slab = (uint8_t*)calloc(total_req_bytes, 1);
        if (!pm->have_blocks_slab || !pm->request_counts_slab) {
            piece_mgr_destroy(pm);
            return NULL;
        }
        uint8_t *hb_ptr = pm->have_blocks_slab;
        uint8_t *rc_ptr = pm->request_counts_slab;
        for (uint32_t i = 0; i < mi->num_pieces; i++) {
            uint32_t nb = pm->slots[i].num_blocks;
            size_t bitmap_size = block_bitmap_size(nb);
            pm->slots[i].have_blocks = hb_ptr;
            pm->slots[i].request_counts = rc_ptr;
            hb_ptr += bitmap_size;
            rc_ptr += nb;
        }
    }
    return pm;
}

piece_mgr_t *piece_mgr_create(const metainfo_t *mi, storage_t *store) {
    return piece_mgr_create_ex(mi, store, 0, NULL, 0);
}

void piece_mgr_destroy(piece_mgr_t *pm) {
    if (!pm) return;
    /* Finish and apply in-flight hashes first (storage is still open), then
       stop the worker before freeing anything it could touch. */
    piece_mgr_hash_flush(pm);
    if (pm->hash_started) {
        pthread_mutex_lock(&pm->hash_mutex);
        pm->hash_shutdown = 1;
        pthread_cond_signal(&pm->hash_cond);
        pthread_mutex_unlock(&pm->hash_mutex);
        pthread_join(pm->hash_thread, NULL);
        pm->hash_started = 0;
    }
    if (pm->hash_ok) {
        pthread_mutex_destroy(&pm->hash_mutex);
        pthread_cond_destroy(&pm->hash_cond);
        pthread_cond_destroy(&pm->hash_done_cond);
        pm->hash_ok = 0;
    }
    for (uint32_t i = 0; i < pm->hash_q_count; i++)
        free(pm->hash_q[(pm->hash_q_head + i) % PIECE_HASH_QUEUE_MAX].buf);
    for (uint32_t i = 0; i < pm->num_pieces; i++) {
        free(pm->slots[i].buf);
    }
    free(pm->have_blocks_slab);
    free(pm->request_counts_slab);
    free(pm->slots);
    free(pm->have_bf);
    free(pm->available_bf);
    free(pm->piece_order);
    free(pm->order_pos);
    free(pm->pending_pieces);
    free(pm->verify_buf);
    for (uint32_t i = 0; i < pm->buf_pool_count; i++)
        free(pm->buf_pool[i]);
    free(pm);
}

void piece_mgr_set_strict_policy(piece_mgr_t *pm, uint32_t lookahead,
                                 int fill_pending_first) {
    if (!pm)
        return;
    pm->strict_order_lookahead = lookahead ? lookahead
                                           : STRICT_ORDER_LOOKAHEAD;
    pm->strict_fill_pending_first = fill_pending_first != 0;
}

void piece_mgr_set_buf_limit(piece_mgr_t *pm, uint32_t max_inflight) {
    if (!pm)
        return;
    pm->max_inflight_pieces = max_inflight;
}

void piece_mgr_mark_pending(piece_mgr_t *pm, uint32_t idx) {
    if (idx >= pm->num_pieces) return;
    piece_slot_t *sl = &pm->slots[idx];
    if (sl->state == PS_DONE || sl->state == PS_HASHING)
        return; /* complete (or completing) — never re-alloc a buf */
    if (sl->state == PS_EMPTY)
        slot_set_state(pm, sl, PS_PENDING);
    /* buf is allocated on the first got_block, not on request. */
}

static void piece_fail(piece_mgr_t *pm, const char *msg) {
    if (pm && pm->store && msg)
        storage_set_error(pm->store, msg);
}

int piece_mgr_got_block(piece_mgr_t *pm, uint32_t idx, uint32_t offset,
                        const uint8_t *data, uint32_t len) {
    if (!pm || idx >= pm->num_pieces || !data) {
        piece_fail(pm, "invalid piece block request");
        return -1;
    }
    piece_slot_t *sl = &pm->slots[idx];
    if (sl->state == PS_DONE || sl->state == PS_HASHING)
        return 1; /* already have it (buf may be detached to the worker) */

    int64_t plen = piece_len(pm, idx);
    if (offset % BLOCK_SIZE != 0 || (int64_t)offset >= plen) {
        piece_fail(pm, "invalid piece block offset");
        return -1;
    }

    uint32_t blk = offset / BLOCK_SIZE;
    uint32_t expected_len = ((int64_t)offset + BLOCK_SIZE <= plen)
                          ? BLOCK_SIZE : (uint32_t)(plen - offset);
    if (blk >= sl->num_blocks || len != expected_len) {
        piece_fail(pm, "invalid piece block size");
        return -1;
    }

    if (!sl->buf) {
        sl->buf = piece_buf_get(pm);
        if (!sl->buf) {
            /* A finished hash may have just freed a buffer into the pool. */
            piece_mgr_drain_hash_results(pm);
            sl->buf = piece_buf_get(pm);
        }
        if (!sl->buf) {
            /* Transient: do not piece_fail — torrent.c treats storage_error
               as fatal and would kill the download. Drop this block and
               clear its request so the picker can ask again after a buffer
               returns to the pool. Status 3 tells the caller the block was
               NOT stored, so hedged duplicates must survive. */
            log_msg("[piece] out of memory for piece buffer (piece %u) "
                    "— dropping block\n", idx);
            piece_mgr_clear_all_block_requests(pm, idx, blk);
            return 3;
        }
    }
    slot_set_state(pm, sl, PS_PENDING);
    memcpy(sl->buf + offset, data, len);

    if (!block_is_set(sl, blk)) {
        if (sl->request_counts[blk] == 0 && sl->num_blocks_requestable > 0)
            sl->num_blocks_requestable--;
        block_set(sl, blk);
        sl->num_blocks_done++;
        if (blk == sl->first_requestable_block)
            sl->first_requestable_block++;
    }
    piece_mgr_clear_all_block_requests(pm, idx, blk);
    if (sl->num_blocks_done != sl->num_blocks)
        return 1; /* not yet complete */

    /* Piece complete: hand it to the hash worker; verification finishes on
       a later drain. Inline fallback when the worker is unavailable. */
    if (hash_enqueue(pm, idx, sl, (uint32_t)plen))
        return 1;

    uint8_t digest[20];
    sha1(sl->buf, (size_t)plen, digest);
    const uint8_t *expected = pm->mi->piece_hashes + idx * 20;
    if (memcmp(digest, expected, 20) != 0) {
        log_msg("[piece] SHA1 MISMATCH piece %u — resetting\n", idx);
        reset_piece(pm, idx);
        return 0;
    }

    int64_t abs_off = (int64_t)idx * pm->mi->piece_length;
    if (!storage_write(pm->store, abs_off, sl->buf, (size_t)plen)) {
        const char *error = storage_error(pm->store);
        log_msg("[piece] write error piece %u: %s\n", idx,
                error[0] ? error : "storage_write failed");
        reset_piece(pm, idx);
        return -1;
    }

    mark_piece_done(pm, idx, (uint32_t)plen);
    if (pm->verified_data_cb)
        pm->verified_data_cb(pm->verified_data_user, idx, sl->buf,
                             (uint32_t)plen);

    /* Release buffer — piece is written */
    piece_buf_put(pm, sl->buf);
    sl->buf = NULL;
    return 2;
}

/* Shared scratch for the verification paths: they run one piece at a time on
   the torrent thread, so a single lazily-allocated piece_length buffer
   replaces a malloc/free churn of one piece size per verified piece. */
static uint8_t *verify_scratch(piece_mgr_t *pm) {
    if (!pm->verify_buf)
        pm->verify_buf = (uint8_t*)malloc((size_t)pm->mi->piece_length);
    return pm->verify_buf;
}

int piece_mgr_verify_piece(piece_mgr_t *pm, uint32_t idx) {
    if (!pm || idx >= pm->num_pieces) return 0;
    piece_slot_t *sl = &pm->slots[idx];
    if (sl->state != PS_DONE) return 0;

    int64_t plen = piece_len(pm, idx);
    int64_t abs_off = (int64_t)idx * pm->mi->piece_length;
    if (!storage_range_readable(pm->store, abs_off, (size_t)plen))
        return sl->state == PS_DONE;
    uint8_t *buf = verify_scratch(pm);
    if (!buf) return 0;

    uint8_t digest[20];
    int valid = 1;
    if (storage_read(pm->store, abs_off, buf, (size_t)plen) != plen) {
        log_msg("[piece] final read error piece %u — resetting\n", idx);
        valid = 0;
    } else {
        sha1(buf, (size_t)plen, digest);
        if (memcmp(digest, pm->mi->piece_hashes + idx * 20, 20) != 0) {
            log_msg("[piece] final SHA1 MISMATCH piece %u — resetting\n", idx);
            valid = 0;
        }
    }
    if (!valid) reset_piece(pm, idx);
    return valid;
}

/* Mark a piece DONE without hashing it. Shared by the skipped-range branch
   of piece_mgr_check_existing and the fast-resume preset. */
static void mark_done_unhashed(piece_mgr_t *pm, uint32_t idx, int readable) {
    piece_slot_t *sl = &pm->slots[idx];
    slot_set_state(pm, sl, PS_DONE);
    sl->num_blocks_done = sl->num_blocks;
    sl->num_blocks_requestable = 0;
    sl->first_requestable_block = sl->num_blocks;
    memset(sl->have_blocks, 0xff, block_bitmap_size(sl->num_blocks));
    bf_set(pm->have_bf, idx);
    if (readable)
        bf_set(pm->available_bf, idx);
    pm->num_done++;
    pm->completed_bytes += (uint64_t)piece_len(pm, idx);
    order_cursor_advance(pm);
}

int piece_mgr_check_existing(piece_mgr_t *pm, uint32_t idx) {
    if (!pm || idx >= pm->num_pieces)
        return -1;

    piece_slot_t *sl = &pm->slots[idx];
    int64_t plen = piece_len(pm, idx);
    int64_t abs_off = (int64_t)idx * pm->mi->piece_length;
    if (storage_range_skipped(pm->store, abs_off, (size_t)plen)) {
        if (sl->state != PS_DONE)
            mark_done_unhashed(pm, idx, 0);
        return 1;
    }
    uint8_t *buf = verify_scratch(pm);
    if (!buf)
        return 0;

    uint8_t digest[20];
    int valid = storage_read(pm->store, abs_off, buf, (size_t)plen) == plen;
    if (valid) {
        sha1(buf, (size_t)plen, digest);
        valid = memcmp(digest, pm->mi->piece_hashes + idx * 20, 20) == 0;
    }

    if (valid) {
        if (sl->state != PS_DONE)
            mark_done_unhashed(pm, idx, 1);
        return 1;
    }

    reset_piece(pm, idx);
    return 0;
}

void piece_mgr_preset_have(piece_mgr_t *pm, const uint8_t *bf,
                           uint32_t bf_len) {
    if (!pm || !bf || bf_len != (pm->num_pieces + 7) / 8)
        return;
    for (uint32_t idx = 0; idx < pm->num_pieces; idx++) {
        if (!bf_has(bf, idx) || pm->slots[idx].state == PS_DONE)
            continue;
        int64_t plen = piece_len(pm, idx);
        int64_t abs_off = (int64_t)idx * pm->mi->piece_length;
        /* Re-derive availability instead of trusting the saved bit: a SINK
           range whose install journal regressed since the bitfield was
           written must be downloaded again, not marked done. */
        if (storage_range_skipped(pm->store, abs_off, (size_t)plen))
            mark_done_unhashed(pm, idx, 0);
        else if (storage_range_readable(pm->store, abs_off, (size_t)plen))
            mark_done_unhashed(pm, idx, 1);
    }
}

int piece_mgr_verify_all(piece_mgr_t *pm) {
    if (!pm) return 0;
    piece_mgr_hash_flush(pm);
    if (!storage_flush(pm->store)) return 0;

    int all_valid = 1;
    for (uint32_t idx = 0; idx < pm->num_pieces; idx++) {
        if (!piece_mgr_verify_piece(pm, idx))
            all_valid = 0;
    }
    piece_mgr_release_verify_buf(pm);
    return all_valid && pm->num_done == pm->num_pieces;
}

int piece_mgr_has_block(const piece_mgr_t *pm, uint32_t idx, uint32_t block) {
    if (!pm || idx >= pm->num_pieces) return 0;
    return block_is_set(&pm->slots[idx], block);
}

int piece_mgr_block_requested(const piece_mgr_t *pm, uint32_t idx,
                              uint32_t block) {
    return piece_mgr_block_request_count(pm, idx, block) != 0;
}

uint32_t piece_mgr_block_request_count(const piece_mgr_t *pm, uint32_t idx,
                                       uint32_t block) {
    if (!pm || idx >= pm->num_pieces) return 0;
    const piece_slot_t *sl = &pm->slots[idx];
    if (!sl->request_counts || block >= sl->num_blocks) return 0;
    return sl->request_counts[block];
}

void piece_mgr_mark_block_requested(piece_mgr_t *pm, uint32_t idx,
                                    uint32_t block) {
    if (!pm || idx >= pm->num_pieces) return;
    piece_slot_t *sl = &pm->slots[idx];
    if (!sl->request_counts || block >= sl->num_blocks) return;
    if (sl->request_counts[block] == 0 && !block_is_set(sl, block) &&
        sl->num_blocks_requestable > 0)
        sl->num_blocks_requestable--;
    if (sl->request_counts[block] != UINT8_MAX)
        sl->request_counts[block]++;
    if (block == sl->first_requestable_block)
        sl->first_requestable_block++;
}

void piece_mgr_clear_block_requested(piece_mgr_t *pm, uint32_t idx,
                                     uint32_t block) {
    if (!pm || idx >= pm->num_pieces) return;
    piece_slot_t *sl = &pm->slots[idx];
    if (!sl->request_counts || block >= sl->num_blocks) return;
    if (sl->request_counts[block] > 0) {
        sl->request_counts[block]--;
        if (sl->request_counts[block] == 0 && !block_is_set(sl, block)) {
            sl->num_blocks_requestable++;
            if (block < sl->first_requestable_block)
                sl->first_requestable_block = block;
        }
    }
}

void piece_mgr_clear_all_block_requests(piece_mgr_t *pm, uint32_t idx,
                                        uint32_t block) {
    if (!pm || idx >= pm->num_pieces) return;
    piece_slot_t *sl = &pm->slots[idx];
    if (!sl->request_counts || block >= sl->num_blocks) return;
    if (sl->request_counts[block] > 0) {
        sl->request_counts[block] = 0;
        if (!block_is_set(sl, block)) {
            sl->num_blocks_requestable++;
            if (block < sl->first_requestable_block)
                sl->first_requestable_block = block;
        }
    }
}

static int at_buf_cap(const piece_mgr_t *pm) {
    return pm->max_inflight_pieces &&
           pm->inflight_pieces >= pm->max_inflight_pieces;
}

static int slot_has_requestable_block(const piece_slot_t *slot) {
    return slot && slot->num_blocks_requestable > 0;
}

static inline uint64_t load_be64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return __builtin_bswap64(v);
#else
    return v;
#endif
}

uint32_t piece_mgr_pick_excluding(const piece_mgr_t *pm,
                                  const uint8_t *peer_bf, uint32_t bf_bytes,
                                  uint32_t exclude) {
    if (!pm || !peer_bf || bf_bytes == 0)
        return (uint32_t)-1;
    if (pm->strict_order) {
        uint32_t count = order_count(pm);
        uint32_t unfinished = 0;
        uint32_t pending_candidate = (uint32_t)-1;
        uint32_t empty_candidate = (uint32_t)-1;
        uint32_t lookahead = pm->strict_order_lookahead
                           ? pm->strict_order_lookahead
                           : STRICT_ORDER_LOOKAHEAD;
        /* Start at the maintained frontier instead of rescanning every
           completed piece from position 0 on each pick. */
        for (uint32_t n = pm->order_cursor; n < count; n++) {
            uint32_t i = order_piece_at(pm, n);
            if (i >= pm->num_pieces)
                continue;
            if (pm->slots[i].state == PS_DONE)
                continue;
            if (!request_allowed(pm, i))
                break;
            if (unfinished++ >= lookahead)
                break;
            /* Still counts toward the window so exclusion cannot stretch
               lookahead past the sequential frontier. */
            if (i == exclude)
                continue;
            if (i / 8 < bf_bytes && bf_has(peer_bf, i)) {
                if (pm->slots[i].state == PS_PENDING &&
                    slot_has_requestable_block(&pm->slots[i]) &&
                    pending_candidate == (uint32_t)-1) {
                    pending_candidate = i;
                    if (pm->strict_fill_pending_first)
                        return i;
                } else if (pm->slots[i].state == PS_EMPTY &&
                           empty_candidate == (uint32_t)-1) {
                    if (at_buf_cap(pm))
                        continue;
                    empty_candidate = i;
                    if (!pm->strict_fill_pending_first)
                        return i;
                }
            }
        }
        if (pending_candidate != (uint32_t)-1)
            return pending_candidate;
        if (empty_candidate != (uint32_t)-1)
            return empty_candidate;
        return (uint32_t)-1;
    }

    uint32_t max_bytes = (pm->num_pieces + 7u) / 8u;
    if (bf_bytes < max_bytes)
        max_bytes = bf_bytes;
    uint32_t limit_pieces = pm->num_pieces;
    if (max_bytes < (UINT32_MAX / 8u) && max_bytes * 8u < limit_pieces)
        limit_pieces = max_bytes * 8u;

    int allow_empty = !at_buf_cap(pm);
    if (!allow_empty && !pm->pending_overflow) {
        /* At the in-flight buffer cap we can only help already-pending pieces:
           walk the compact active list instead of scanning slots[]. */
        uint32_t best = (uint32_t)-1;
        for (uint32_t k = 0; k < pm->pending_count; k++) {
            uint32_t i = pm->pending_pieces[k];
            if (i >= limit_pieces || i == exclude || i >= best)
                continue;
            if (pm->slots[i].state != PS_PENDING ||
                !slot_has_requestable_block(&pm->slots[i]))
                continue;
            if (bf_has(pm->have_bf, i) || !bf_has(peer_bf, i))
                continue;
            if (!request_allowed(pm, i))
                continue;
            best = i;
        }
        return best;
    }

    /* Non-strict single-pass bitfield scan starting at order_cursor: filter
       64 pieces per word via (peer_bf & ~have_bf) before touching slots[],
       returning the first PS_EMPTY piece and remembering the first requestable
       PS_PENDING piece as fallback without a second full-array pass. */
    uint32_t start = pm->piece_order_count ? 0u : pm->order_cursor;
    uint32_t start_byte = start / 8u;
    uint32_t byte_off = start_byte;
    uint32_t pending_fallback = (uint32_t)-1;

    while (byte_off < max_bytes && max_bytes - byte_off >= 8u) {
        uint64_t cand = load_be64(peer_bf + byte_off) &
                        ~load_be64(pm->have_bf + byte_off);
        if (byte_off == start_byte && (start & 7u))
            cand &= UINT64_MAX >> (start & 7u);
        while (cand) {
            uint32_t bit = (uint32_t)__builtin_clzll(cand);
            cand ^= 1ULL << (63u - bit);
            uint32_t i = byte_off * 8u + bit;
            if (i >= limit_pieces)
                break;
            if (i == exclude)
                continue;
            piece_state_t st = pm->slots[i].state;
            if (allow_empty && st == PS_EMPTY) {
                if (request_allowed(pm, i))
                    return i;
            } else if (st == PS_PENDING &&
                       pending_fallback == (uint32_t)-1 &&
                       slot_has_requestable_block(&pm->slots[i]) &&
                       request_allowed(pm, i)) {
                if (!allow_empty)
                    return i;
                pending_fallback = i;
            }
        }
        byte_off += 8u;
    }
    for (; byte_off < max_bytes; byte_off++) {
        uint8_t cand = (uint8_t)(peer_bf[byte_off] &
                                 (uint8_t)~pm->have_bf[byte_off]);
        if (byte_off == start_byte && (start & 7u))
            cand &= (uint8_t)(0xFFu >> (start & 7u));
        while (cand) {
            uint32_t bit = (uint32_t)__builtin_clz((unsigned)cand) -
                           (uint32_t)(sizeof(unsigned) * 8u - 8u);
            cand ^= (uint8_t)(0x80u >> bit);
            uint32_t i = byte_off * 8u + bit;
            if (i >= limit_pieces)
                break;
            if (i == exclude)
                continue;
            piece_state_t st = pm->slots[i].state;
            if (allow_empty && st == PS_EMPTY) {
                if (request_allowed(pm, i))
                    return i;
            } else if (st == PS_PENDING &&
                       pending_fallback == (uint32_t)-1 &&
                       slot_has_requestable_block(&pm->slots[i]) &&
                       request_allowed(pm, i)) {
                if (!allow_empty)
                    return i;
                pending_fallback = i;
            }
        }
    }
    return pending_fallback;
}

uint32_t piece_mgr_pick(const piece_mgr_t *pm,
                        const uint8_t *peer_bf, uint32_t bf_bytes) {
    return piece_mgr_pick_excluding(pm, peer_bf, bf_bytes, UINT32_MAX);
}

uint32_t piece_mgr_head_piece(const piece_mgr_t *pm) {
    if (!pm)
        return UINT32_MAX;
    uint32_t count = order_count(pm);
    for (uint32_t n = pm->order_cursor; n < count; n++) {
        uint32_t i = order_piece_at(pm, n);
        if (i < pm->num_pieces && pm->slots[i].state != PS_DONE)
            return i;
    }
    return UINT32_MAX;
}
