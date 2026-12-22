#pragma once
#include "metainfo.h"
#include "piece.h"
#include "dht.h"
#include "peer_handoff.h"
#include <stdint.h>

typedef struct torrent torrent_t;

typedef struct {
    const storage_file_config_t *files; /* metainfo.num_files entries */
    int strict_piece_order;
    const uint32_t *piece_order;
    uint32_t piece_order_count;
    int (*request_allowed)(void *user, uint32_t piece);
    void *request_allowed_user;
    uint32_t strict_order_lookahead; /* 0 = default */
    uint32_t request_pipeline_limit; /* per peer, 0 = MAX_PIPELINE */
    uint32_t hedge_after_ms; /* duplicate critical requests after this age */
    int strict_fill_pending_first;
    uint32_t max_inflight_pieces; /* 0 = unlimited (no piece-buffer RAM cap) */
    const char *telemetry_tag; /* copied by torrent_create_ex */
    /*
     * Fast resume: have-bitfield saved by torrent_copy_have_bitfield at a
     * previous orderly teardown. Used only when have_bitfield_len equals
     * (num_pieces+7)/8; copied during create, need not outlive the call.
     * Skips the startup hash scan entirely; the final verification pass at
     * completion still re-hashes everything, so a wrong bitfield self-heals
     * at the cost of serving unverified pieces until then. Live downloads
     * (no bitfield) skip that pass: pieces were already hashed in RAM.
     */
    const uint8_t *have_bitfield;
    uint32_t have_bitfield_len;
    int upload_enabled;
    int disable_mse;
    int defer_completed;
    uint64_t seed_cache_bytes;
} torrent_options_t;

typedef struct {
    uint32_t num_pieces_done;
    uint32_t num_pieces;
    uint32_t num_peers;        /* occupied peer slots, incl. connecting */
    uint32_t num_active_peers; /* peers past handshake (PS_ACTIVE) */
    uint32_t dht_good;
    uint32_t dht_dubious;
    uint64_t downloaded;  /* bytes received during this session */
    uint64_t uploaded;
    uint64_t upload_bps;
    uint64_t seed_cache_bytes;
    uint32_t available_pieces;
    uint64_t completed_bytes;
    uint64_t total_bytes;
    /* Bytes never wanted: pieces over SKIP files (and the consumed prefix of
       resumed SINK files) are pre-marked done at startup, so completed_bytes
       already includes them. The UI progress denominators must subtract
       skipped_bytes or a partial selection shows a pre-inflated percentage. */
    uint64_t skipped_bytes;
    uint64_t speed_bps;   /* bytes/sec, updated ~1/sec */
    uint64_t last_payload_ms; /* monotonic time of last accepted payload */
    uint32_t num_pieces_verified;
    int      verifying;   /* startup or final verification is in progress */
    int      complete;    /* 1 when all pieces verified */
} torrent_stat_t;

/*
 * Create torrent engine.
 * Starts network (tracker, DHT) automatically.
 * listen_port: TCP port advertised to the swarm and bound for incoming
 * peers (plaintext). DHT uses a separate shared UDP socket.
 * outdir: where to write downloaded files.
 */
torrent_t *torrent_create(const metainfo_t *mi,
                          uint16_t listen_port,
                          const char *outdir);
torrent_t *torrent_create_ex(const metainfo_t *mi,
                             uint16_t listen_port,
                             const char *outdir,
                             const torrent_options_t *options);
void        torrent_destroy(torrent_t *t);
/* Cancel and wait for all in-flight asynchronous event=stopped tracker
 * announces to finish before curl/socket teardown. */
void        torrent_wait_stopped_announces(void);

/* Queue compact IPv4 endpoints (4-byte address + 2-byte port, network order)
 * before the first tick. Returns the number accepted after validation and
 * deduplication. */
uint32_t torrent_add_initial_peers(torrent_t *t, const uint8_t *compact,
                                   uint32_t count);

/* Install stashed magnet sockets as PS_ACTIVE peers (ext handshake, bitfield,
   interested, replay pending). Returns how many were slotted. */
uint32_t torrent_adopt_stashed_peers(torrent_t *t);

/*
 * Run one tick of the event loop.
 * Returns 0 when download is complete.
 */
int  torrent_tick(torrent_t *t);
void torrent_enter_upload_only(torrent_t *t, int committed);
void torrent_set_seed_cache_limit(torrent_t *t, uint64_t bytes);
void torrent_set_upload_enabled(torrent_t *t, int enabled);
void torrent_set_prefer_mse(torrent_t *t, int prefer_mse);

/*
 * Web-seed (BEP-19) support. The application fetches whole pieces over HTTP and
 * hands them to the engine, which verifies and stores them exactly like peer
 * blocks. Both functions touch the piece manager and MUST be called on the same
 * thread as torrent_tick (the single-owner torrent thread) — the HTTP fetching
 * itself runs on other threads, only the hand-off happens here.
 */

/* Non-zero if the piece is already downloaded and verified. */
int torrent_piece_done(const torrent_t *t, uint32_t piece);

/*
 * Submit a whole piece fetched from a web seed. `len` must equal the piece's
 * length. Returns 2 if the piece is now complete and verified inline, 1 if
 * stored (final verification may complete asynchronously on a later tick),
 * 0 if ignored (already done / bad args), <0 on storage error.
 */
int torrent_submit_web_piece(torrent_t *t, uint32_t piece,
                             const uint8_t *data, uint32_t len);

/*
 * Snapshot the have-bitfield for fast-resume persistence. Torrent-thread
 * only. Flushes any in-flight background piece verification first, so a
 * verified piece is never dropped at pause/teardown, then fflush()es disk
 * storage so a same-session pause/resume does not race stdio buffers.
 * Returns the required byte count when out is NULL, the bytes copied
 * otherwise. Returns 0 while startup verification is still running — the
 * bitfield is incomplete then and MUST NOT be persisted (arming it would
 * skip the scan that reclaims unscanned-but-valid pieces on disk).
 */
uint32_t torrent_copy_have_bitfield(torrent_t *t, uint8_t *out,
                                    uint32_t out_len);

/* Fill stats for UI */
void torrent_stat(const torrent_t *t, torrent_stat_t *s);
const char *torrent_last_error(const torrent_t *t);

/*
 * Resize the strict-order lookahead window at runtime (PERF_PLAN 5.1).
 * No-op unless the torrent runs in strict piece order; lookahead 0 is ignored.
 */
void torrent_set_strict_lookahead(torrent_t *t, uint32_t lookahead);

/*
 * Cap concurrent in-flight piece buffers (PENDING+HASHING). No-op when t
 * is NULL; 0 removes the cap. Live updates from the stream RAM budget.
 */
void torrent_set_piece_buf_limit(torrent_t *t, uint32_t max_inflight);

/*
 * Freeze or resume per-peer download-rate sampling (PERF_PLAN 7.2). While
 * frozen, dl_rate EMAs hold their last value and intervals are discarded:
 * used when the application's request gate curtails new requests, so peers
 * idling through no fault of their own keep their pipeline depth.
 */
void torrent_set_rate_freeze(torrent_t *t, int freeze);
