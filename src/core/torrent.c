#include "torrent.h"
#include "client_identity.h"
#include "seed_cache.h"
#include "piece.h"
#include "tracker.h"
#include "net.h"
#include "peer.h"
#include "peer_handoff.h"
#include "util.h"
#include "utp.h"
#include "../platform/storage.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <pthread.h>

#ifdef __SWITCH__
#  include <switch.h>
#  include <miniupnpc/miniupnpc.h>
#  include <miniupnpc/upnpcommands.h>
#endif

#define MAX_PEER_QUEUE 1024
#define CONNECT_INTERVAL_MS 50
/* Connect timeouts separated by transport (BUG-110 Q14=A):
   Switch Wi-Fi / mobile hotspots / VPNs need >1.5s for TCP SYN, and libutp
   requires ~1s+2s+4s for SYN retransmits so a 1.5s cap killed every uTP dial
   before the first retransmit could land. */
#define CONNECT_TIMEOUT_MS     3000
#define UTP_CONNECT_TIMEOUT_MS 5000
#define HANDSHAKE_TIMEOUT_MS   4000
/* LEDBAT μTP yields to TCP and, in the GTA5 log, a swarm of μTP peers made
   sequential stream-install slower than the same 3 TCP unchokes alone. Cap
   how many μTP slots we occupy; TCP still retries SYN-hangs into μTP up to
   this many. */
#define MAX_UTP_PEERS 8
#define SEED_PEER_GRACE_MS 5000
#define HOLEPUNCH_PENDING 32
#define HOLEPUNCH_WINDOW_MS 20000
/* Keep this many sockets mid-connect at once (PERF: dial in bursts instead of
   one peer per CONNECT_INTERVAL_MS) so the reachable TCP peers in a large
   announce are found in ~one pass rather than dribbled out over seconds. */
#define CONNECT_IN_FLIGHT   16
/* Evict an ACTIVE peer that keeps us choked with no piece for this long: it is
   dead weight holding a slot a productive peer could use. 60s, not 20s:
   stock BitTorrent optimistic-unchokes every 30s, so a 20s give-up evicts
   peers just before they would unchoke us — the log showed a steady
   evict/reconnect churn (active 8-13, unchoked only 5-6) with speed
   collapsing between reconnect slow-starts. */
#define PEER_CHOKE_GIVEUP_MS 60000ULL
#define TRACKER_REANNOUNCE_MS (30*60*1000ULL)  /* 30 min */
/* When the swarm is peer-starved, don't wait the full interval — re-announce
   early to pull in a fresh peer set (PERF_PLAN 1.6). Rate-limited so we never
   hammer the tracker more than once per this window. */
#define TRACKER_STARVED_REANNOUNCE_MS 15000ULL
#define TRACKER_STARVED_ACTIVE_PEERS  5
/* μTP LEDBAT/retransmit timers must be serviced regularly regardless of I/O. */
#define UTP_TIMEOUT_INTERVAL_MS 500
#define PEER_TIMEOUT_MS       60000
#define REQUEST_TIMEOUT_MS    15000
#define EXPIRE_INTERVAL_MS    250
#define SEED_DROP_INTERVAL_MS 1000
#define MAX_ACTIVE_PEERS      MAX_PEERS
#define TELEMETRY_INTERVAL_MS 5000
#define MIN_REQUEST_PIPELINE  8
/* Adaptive per-peer request pipeline (PERF_PLAN 5.2): size the in-flight window
   to roughly PIPELINE_TARGET_MS of the peer's measured download rate. Until a
   peer has a rate sample, assume PIPELINE_BOOTSTRAP_BPS so it can ramp. */
#define PIPELINE_TARGET_MS     2000ULL
#define PIPELINE_BOOTSTRAP_BPS (1024ULL * 1024ULL)  /* 1 MiB/s */
/* A peer that has never delivered a block gets only a shallow probe window:
   a bootstrap-rate window (128 requests) on a peer that turns out to be dead
   locks that many head-piece blocks for the whole request timeout. */
#define BOOTSTRAP_PIPELINE     16
/* Requests to a zero-delivery peer expire on a short fuse so hostage blocks
   return to the pool quickly; the full REQUEST_TIMEOUT_MS applies only once
   the peer has proven it delivers. 8s, not 4s: half this swarm is \u03bcTP
   (TCP dial fails -> fallback) and LEDBAT + Switch WiFi routinely needs
   >4s for the first block (handshake + bitfield + LEDBAT ramp), so 4s
   expired whole probe windows (256 expired per 10s in the log), slapped a
   strike + cooldown on peers that were merely slow, and the speed
   oscillated 633bps..3MB/s. */
#define FIRST_BLOCK_TIMEOUT_MS 8000
/* A peer whose requests expired but that delivered a block this recently is
   servicing its queue — release the stale blocks without a strike/cooldown,
   otherwise the cooldown starves a productive peer and its rate EMA (and
   with it the adaptive pipeline) collapses. */
#define STRIKE_GRACE_MS        2000
#define TIMEOUT_COOLDOWN_BASE_MS 2000
#define TIMEOUT_COOLDOWN_MAX_MS  10000
/* After the install gate releases (rate_freeze 1->0) the request pipelines
   are still refilling — the gate re-anchored its admission edge and the
   first 1 s rate sample would measure that refill trickle, ratcheting the
   EMA (and with it the pipeline depth) down a notch per throttle cycle.
   Samples inside this window after a lift are discarded like frozen ones
   (bugfix-guide 2026-09-28 F1: speed ratcheted to a stop over ~1 h). */
#define RATE_FREEZE_RESUME_GUARD_MS 2000
#define TIMEOUT_DISCONNECT_STRIKES 3
#define TIMEOUT_DISCONNECT_IDLE_MS (REQUEST_TIMEOUT_MS * 2)
#define MAX_HEDGES_PER_TICK   16
#define MAX_ENDGAME_HEDGES_PER_TICK 32
#define MAX_HEDGED_BLOCKS     64
#define HEDGE_INTERVAL_MS     250
/* Last 1 MiB of the head piece (64 × 16 KiB): duplicate outstanding blocks
   to every other unchoked peer instead of waiting out hedge_after_ms=5 s.
   A 16 MiB piece with 4 leftover blocks sat 8–22 s in the GTA5 log. */
#define HEDGE_ENDGAME_REMAINING 64
#define HEDGE_ENDGAME_AFTER_MS  500
#define HEDGE_ENDGAME_COPIES    4
/* Adaptive hedge threshold (PERF_PLAN 5.1): duplicate a head-window request
   once it is HEDGE_LATENCY_MULT times older than the median active-peer block
   latency, instead of waiting for the static hedge_after_ms. The static value
   stays as the upper bound; the floor keeps a noisy estimate from spraying
   duplicates. Below HEDGE_MIN_LATENCY_PEERS sampled peers the static value is
   used — with one peer there is nobody to hedge to anyway. */
#define HEDGE_LATENCY_MULT      4
#define HEDGE_ADAPTIVE_MIN_MS   500
#define HEDGE_MIN_LATENCY_PEERS 2
#define DEFAULT_HEDGE_AFTER_MS  5000
#define KEEPALIVE_INTERVAL_MS   60000
#define PEX_INTERVAL_MS         60000
#define PEX_SEND_MAX            32
#define LISTEN_BACKLOG          16
#define MAX_PEER_TELEMETRY    8
/* One tracker announce carries ~120 peers; a 64-slot blocklist cannot hold a
   single bad announce, so dead endpoints were re-dialed every re-announce
   (840 TCP fails + 1490 handshake timeouts in one session). 256 holds two
   full announces. */
#define PEER_BLOCKLIST_SIZE   256
#define PEER_BLOCKLIST_MS     60000
/* Startup verification runs in time-budgeted batches per tick so the tick
   still reaches poll(): sockets stay serviced and dials/handshakes proceed
   while pieces are being checked. Request scheduling stays gated until the
   check finishes, so nothing is downloaded that may already be on disk. */
#define STARTUP_VERIFY_BUDGET_MS 50

struct peer_addr {
    uint32_t ip;   /* network byte order */
    uint16_t port; /* network byte order */
    uint8_t  no_mse;  /* skip MSE on this attempt (a plaintext fallback retry) */
    uint8_t  use_utp; /* dial this endpoint over μTP (TCP→μTP fallback) */
};

static uint64_t ema_update(uint64_t previous, uint64_t sample) {
    if (sample >= previous)
        return previous + (sample - previous) * 3 / 10;
    return previous - (previous - sample) * 3 / 10;
}

struct torrent {
    metainfo_t   mi;
    piece_mgr_t *pm;
    storage_t   *store;
    dht_session_t *dht;

    /* μTP uses the advertised peer port; DHT has a separate shared socket. */
    utp_context *utp;
    socket_t     utp_fd;
    int          utp_fd_dead;
    uint64_t     last_utp_reopen_ms;
    uint64_t     last_utp_ms;

    uint8_t peer_id[20];

    peer_t  *peers[MAX_ACTIVE_PEERS];
    int      num_peers;

    /* Separate TCP and uTP dial queues so uTP retries never starve fresh TCP
       peers when count_utp_peers >= MAX_UTP_PEERS (BUG-110). */
    struct peer_addr queue[MAX_PEER_QUEUE];
    int      qhead, qtail, qsize;
    struct peer_addr utp_queue[MAX_PEER_QUEUE];
    int      utp_qhead, utp_qtail, utp_qsize;
    uint32_t connect_rr;

    /* O(1) membership test across both queues (open addressing, tombstone
       deletion). Sized 4x MAX_PEER_QUEUE (>= 2x combined capacity) so a free
       slot always exists. */
    struct {
        uint32_t ip;
        uint16_t port;
        uint8_t  state; /* QH_EMPTY / QH_USED / QH_DEAD */
    } qhash[4 * MAX_PEER_QUEUE];
    uint32_t qhash_tombstones;

    struct {
        uint32_t ip;
        uint16_t port;
        uint64_t until_ms;
    } blocklist[PEER_BLOCKLIST_SIZE];
    uint32_t blocklist_next;
    struct {
        uint32_t ip;
        uint16_t port;
        uint64_t until_ms;
    } holepunch_pending[HOLEPUNCH_PENDING];
    uint32_t holepunch_next;
    uint64_t last_holepunch_request_ms;
    struct {
        uint32_t ip, introducer_ip;
        uint16_t port, introducer_port;
        uint64_t until_ms;
    } pex_routes[64];
    unsigned pex_route_next;

    uint16_t listen_port;

    /* Stats */
    uint64_t downloaded;
    uint64_t uploaded, upload_bps, last_uploaded;
    uint64_t upload_token_time;
    uint32_t upload_tokens, upload_cursor;
    int upload_enabled, upload_only, defer_completed, install_committed;
    int disable_mse;
    seed_cache_t *seed_cache;
    uint32_t available_pieces;
    uint64_t speed_bytes; /* accumulated since last speed update */
    uint64_t speed_bps;
    uint64_t speed_time_ms;
    uint64_t last_payload_ms;
    uint64_t last_health_ms;
    uint32_t expired_requests;
    /* Cached DHT routing-table counts. dht_shared_nodes() locks the shared
       engine's global mutex and walks the whole table under it, while the
       engine thread holds that same mutex across a full receive burst — so
       reading it per torrent_stat() (every tick, ~100 Hz) parked the peer
       event loop behind the DHT thread. These two numbers only feed a UI
       counter; sample them on the 1 Hz speed tick instead. */
    uint32_t dht_good;
    uint32_t dht_dubious;

    char     telemetry_tag[48];
    uint32_t telemetry_generation;
    uint64_t telemetry_last_ms;
    uint64_t telemetry_cb_bytes;
    uint64_t telemetry_verified_bytes;
    uint64_t telemetry_cb_work_us;
    uint64_t telemetry_cb_max_us;
    uint32_t telemetry_cb_calls;
    uint32_t telemetry_expired_requests;
    uint32_t telemetry_hedged_requests;
    uint32_t telemetry_cancelled_requests;
    uint32_t telemetry_released_requests;

    uint32_t request_pipeline_limit;
    /* Requests are curtailed by the application's install gate (PERF_PLAN
       7.2): peers idle through no fault of their own, so per-peer rate EMAs
       hold instead of decaying to bootstrap. */
    int      rate_freeze;
    /* Samples left to discard after a rate_freeze lift, ms of the 1 s
       sampling clock (RATE_FREEZE_RESUME_GUARD_MS); consumed by
       sample_peer_rates. */
    uint64_t rate_resume_guard_ms;
    uint32_t hedge_after_ms;
    uint32_t hedge_effective_ms; /* last adaptive threshold, for telemetry */
    uint32_t schedule_cursor;
    uint64_t last_hedge_ms;
    uint64_t last_pex_ms;

    uint64_t last_tracker_ms;
    uint64_t last_connect_ms;
    uint64_t last_seed_drop_ms;
    uint64_t last_expire_ms;
    uint64_t last_poll_us;

    socket_t listen_fd;
    uint64_t last_listen_reopen_ms;

    /* Async tracker announce: tracker_announce() blocks on tracker/network
       timeouts, so it runs on a worker thread instead of freezing the event
       loop. The loop launches a run (announce_start), keeps servicing peers,
       and drains results on a later tick (announce_collect). async_ok is 0
       only if the mutex failed to init, in which case announces fall back to
       synchronous. */
    pthread_t       announce_thread;
    pthread_mutex_t announce_mutex;
    int             async_ok;
    int             announce_active;  /* thread launched, not yet collected */
    int             announce_done;    /* guarded by announce_mutex */
    uint32_t        announce_count;   /* guarded by announce_mutex */
    uint8_t         announce_compact[200*6];
    int64_t         announce_downloaded;
    int64_t         announce_uploaded;
    int64_t         announce_left;
    int             announce_event;
    int             tracker_started_event_sent;
    int             tracker_completed_event_sent;
    /* Set by torrent_destroy before it joins the announce thread, read by
       that thread between trackers and from curl's progress callback. */
    atomic_int      announce_stop;
    uint32_t startup_verify_index;
    int      startup_verifying;
    /* Sum of piece lengths lying entirely in skipped storage ranges (SKIP
       files, consumed SINK prefixes). Constant after startup; computed once
       the startup scan (or fast-resume preset) has run, because the scan is
       what pre-marks those pieces done. */
    uint64_t skipped_bytes;
    /* Set when startup verification finished with every piece already valid
       on disk: the resume path then skips the final verification pass, which
       would re-read and re-hash the exact same bytes a second time. */
    int      startup_verified_all;
    int      fast_resume_preset;
    uint32_t final_verify_index;
    int      final_verifying;
    int      fatal_error;
    char     error[256];

#ifdef __SWITCH__
    pthread_t       upnp_thread;
    int             upnp_thread_active;
    struct UPNPUrls upnp_urls;
    struct IGDdatas upnp_data;
    char            upnp_lanaddr[64];
    char            upnp_port_str[16];
    int             upnp_mapped;
    int             upnp_urls_valid;
#endif
};

static void broadcast_have(torrent_t *t, uint32_t idx);

static void blocklist_add(torrent_t *t, uint32_t ip, uint16_t port,
                          uint64_t now) {
    uint32_t index = t->blocklist_next++ % PEER_BLOCKLIST_SIZE;
    t->blocklist[index].ip = ip;
    t->blocklist[index].port = port;
    t->blocklist[index].until_ms = now + PEER_BLOCKLIST_MS;
}

static int blocklist_blocked(const torrent_t *t, uint32_t ip, uint16_t port,
                             uint64_t now) {
    for (uint32_t i = 0; i < PEER_BLOCKLIST_SIZE; ++i) {
        if (t->blocklist[i].ip == ip && t->blocklist[i].port == port &&
            t->blocklist[i].until_ms > now)
            return 1;
    }
    return 0;
}

/* ---- peer queue ---- */
#define QUEUE_HASH_CAP (4u * MAX_PEER_QUEUE)
enum { QH_EMPTY = 0, QH_USED = 1, QH_DEAD = 2 };

static uint32_t queue_hash_index(uint32_t ip, uint16_t port) {
    uint32_t h = ip * 2654435761u;
    h ^= (uint32_t)port * 40503u;
    return h & (QUEUE_HASH_CAP - 1);
}

static int queue_hash_contains(const torrent_t *t, uint32_t ip,
                               uint16_t port) {
    uint32_t idx = queue_hash_index(ip, port);
    for (uint32_t probe = 0; probe < QUEUE_HASH_CAP; probe++) {
        uint32_t slot = (idx + probe) & (QUEUE_HASH_CAP - 1);
        if (t->qhash[slot].state == QH_EMPTY)
            return 0;
        if (t->qhash[slot].state == QH_USED &&
            t->qhash[slot].ip == ip && t->qhash[slot].port == port)
            return 1;
    }
    return 0;
}

static void queue_hash_add_raw(torrent_t *t, uint32_t ip, uint16_t port) {
    uint32_t idx = queue_hash_index(ip, port);
    for (uint32_t probe = 0; probe < QUEUE_HASH_CAP; probe++) {
        uint32_t slot = (idx + probe) & (QUEUE_HASH_CAP - 1);
        if (t->qhash[slot].state != QH_USED) {
            if (t->qhash[slot].state == QH_DEAD && t->qhash_tombstones)
                t->qhash_tombstones--;
            t->qhash[slot].state = QH_USED;
            t->qhash[slot].ip    = ip;
            t->qhash[slot].port  = port;
            return;
        }
    }
}

/* Compact away tombstones by rehashing the live queue. Rare: fires only after
   QUEUE_HASH_CAP/4 deletions have accumulated. Keeping used+dead below
   capacity guarantees probes always hit an empty slot and terminate. */
static void queue_hash_rebuild(torrent_t *t) {
    memset(t->qhash, 0, sizeof(t->qhash));
    t->qhash_tombstones = 0;
    for (int i = 0; i < t->qsize; i++) {
        const struct peer_addr *a =
            &t->queue[(t->qhead + i) % MAX_PEER_QUEUE];
        queue_hash_add_raw(t, a->ip, a->port);
    }
    for (int i = 0; i < t->utp_qsize; i++) {
        const struct peer_addr *a =
            &t->utp_queue[(t->utp_qhead + i) % MAX_PEER_QUEUE];
        queue_hash_add_raw(t, a->ip, a->port);
    }
}

static void queue_hash_add(torrent_t *t, uint32_t ip, uint16_t port) {
    if (t->qhash_tombstones > QUEUE_HASH_CAP / 4)
        queue_hash_rebuild(t);
    queue_hash_add_raw(t, ip, port);
}

static void queue_hash_remove(torrent_t *t, uint32_t ip, uint16_t port) {
    uint32_t idx = queue_hash_index(ip, port);
    for (uint32_t probe = 0; probe < QUEUE_HASH_CAP; probe++) {
        uint32_t slot = (idx + probe) & (QUEUE_HASH_CAP - 1);
        if (t->qhash[slot].state == QH_EMPTY)
            return;
        if (t->qhash[slot].state == QH_USED &&
            t->qhash[slot].ip == ip && t->qhash[slot].port == port) {
            t->qhash[slot].state = QH_DEAD;
            t->qhash_tombstones++;
            return;
        }
    }
}

static int queue_insert(torrent_t *t, uint32_t ip, uint16_t port, int front,
                        int no_mse, uint8_t use_utp) {
    uint16_t host_port = ntohs(port);
    if (ip == 0 || ip == INADDR_NONE || host_port < 2)
        return 0;
    uint32_t host_ip = ntohl(ip);
    uint8_t first = (uint8_t)(host_ip >> 24);
    uint8_t second = (uint8_t)(host_ip >> 16);
    if (first == 0 || first == 10 || first == 127 || first >= 224 ||
        (first == 169 && second == 254) ||
        (first == 172 && second >= 16 && second <= 31) ||
        (first == 192 && second == 168))
        return 0;
    if (use_utp) {
        if (t->utp_qsize >= MAX_PEER_QUEUE) return 0;
    } else {
        if (t->qsize >= MAX_PEER_QUEUE) return 0;
    }
    /* Dedup: skip if already queued or connected */
    if (queue_hash_contains(t, ip, port))
        return 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        if (t->peers[i] && t->peers[i]->addr.sin_addr.s_addr == ip &&
            t->peers[i]->addr.sin_port == port) return 0;
    }
    if (blocklist_blocked(t, ip, port, now_ms()))
        return 0;
    if (use_utp) {
        int index;
        if (front) {
            t->utp_qhead = (t->utp_qhead + MAX_PEER_QUEUE - 1) % MAX_PEER_QUEUE;
            index = t->utp_qhead;
        } else {
            index = t->utp_qtail;
            t->utp_qtail = (t->utp_qtail + 1) % MAX_PEER_QUEUE;
        }
        t->utp_queue[index].ip      = ip;
        t->utp_queue[index].port    = port;
        t->utp_queue[index].no_mse  = (uint8_t)no_mse;
        t->utp_queue[index].use_utp = 1;
        t->utp_qsize++;
    } else {
        int index;
        if (front) {
            t->qhead = (t->qhead + MAX_PEER_QUEUE - 1) % MAX_PEER_QUEUE;
            index = t->qhead;
        } else {
            index = t->qtail;
            t->qtail = (t->qtail + 1) % MAX_PEER_QUEUE;
        }
        t->queue[index].ip      = ip;
        t->queue[index].port    = port;
        t->queue[index].no_mse  = (uint8_t)no_mse;
        t->queue[index].use_utp = 0;
        t->qsize++;
    }
    queue_hash_add(t, ip, port);
    return 1;
}

static int queue_push(torrent_t *t, uint32_t ip, uint16_t port) {
    return queue_insert(t, ip, port, 0, 0, 0);
}

static int queue_pop_tcp(torrent_t *t, uint32_t *ip, uint16_t *port,
                         uint8_t *no_mse) {
    if (t->qsize == 0) return 0;
    *ip     = t->queue[t->qhead].ip;
    *port   = t->queue[t->qhead].port;
    *no_mse = t->queue[t->qhead].no_mse;
    t->qhead = (t->qhead + 1) % MAX_PEER_QUEUE;
    t->qsize--;
    queue_hash_remove(t, *ip, *port);
    return 1;
}

static int queue_pop_utp(torrent_t *t, uint32_t *ip, uint16_t *port,
                         uint8_t *no_mse) {
    if (t->utp_qsize == 0) return 0;
    *ip     = t->utp_queue[t->utp_qhead].ip;
    *port   = t->utp_queue[t->utp_qhead].port;
    *no_mse = t->utp_queue[t->utp_qhead].no_mse;
    t->utp_qhead = (t->utp_qhead + 1) % MAX_PEER_QUEUE;
    t->utp_qsize--;
    queue_hash_remove(t, *ip, *port);
    return 1;
}

static int __attribute__((unused)) queue_pop(torrent_t *t, uint32_t *ip, uint16_t *port,
                     uint8_t *no_mse, uint8_t *use_utp) {
    if (t->utp_qsize > 0) {
        *use_utp = 1;
        return queue_pop_utp(t, ip, port, no_mse);
    }
    if (t->qsize > 0) {
        *use_utp = 0;
        return queue_pop_tcp(t, ip, port, no_mse);
    }
    return 0;
}

uint32_t torrent_add_initial_peers(torrent_t *t, const uint8_t *compact,
                                   uint32_t count) {
    if (!t || !compact || count == 0)
        return 0;
    uint32_t accepted = 0;
    /* Forward walk appends in list order and the queue's hash dedup keeps the
       earliest occurrence of a repeated endpoint. The verified list must sit
       ahead of anything already queued, so afterwards the pre-existing
       entries are rotated to the back (their relative order and dial flags
       preserved). */
    int prior = t->qsize;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t ip;
        uint16_t port;
        const uint8_t *endpoint = compact + i * 6;
        memcpy(&ip, endpoint, sizeof(ip));
        memcpy(&port, endpoint + sizeof(ip), sizeof(port));
        accepted += (uint32_t)queue_push(t, ip, port);
    }
    if (accepted > 0) {
        for (int k = 0; k < prior; ++k) {
            uint32_t ip;
            uint16_t port;
            uint8_t no_mse;
            if (!queue_pop_tcp(t, &ip, &port, &no_mse))
                break;
            queue_insert(t, ip, port, 0, no_mse, 0);
        }
    }
    log_msg("[torrent] queued %u/%u verified initial peers\n",
            accepted, count);
    telemetry_log("torrent", t->telemetry_tag,
                  "event=initial_peers supplied=%u accepted=%u",
                  count, accepted);
    return accepted;
}

static void cancel_duplicate_requests(torrent_t *t, uint32_t piece,
                                      uint32_t offset, uint32_t len) {
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *peer = t->peers[i];
        if (!peer || peer->state != PS_ACTIVE)
            continue;
        if (peer_cancel_block(peer, piece, offset, len)) {
            peer->telemetry_cancelled_requests++;
            t->telemetry_cancelled_requests++;
        }
    }
}

/* ---- callbacks ---- */
static void cb_block(void *ud, uint32_t idx, uint32_t off,
                     const uint8_t *data, uint32_t len) {
    torrent_t *t = (torrent_t*)ud;
    uint64_t started_us = telemetry_enabled() ? now_us() : 0;
    t->downloaded   += len;
    t->speed_bytes  += len;
    uint32_t block = off / BLOCK_SIZE;
    int already_had_block = piece_mgr_has_block(t->pm, idx, block);
    int duplicated = piece_mgr_block_request_count(t->pm, idx, block) > 1;
    int result = piece_mgr_got_block(t->pm, idx, off, data, len);
    if (result == 3) {
        /* Transient piece-buffer drop: the block is not stored and its
           request count was cleared for re-picking. The pipeline entries
           stay live, so duplicate (hedged) requests must NOT be cancelled
           here and the bytes must not count as received. */
    } else {
        if (result >= 1 && !already_had_block)
            t->last_payload_ms = now_ms();
        if (result >= 1 && duplicated)
            cancel_duplicate_requests(t, idx, off, len);
        if (result == 2)
            broadcast_have(t, idx);
    }
    if (started_us) {
        uint64_t elapsed_us = now_us() - started_us;
        t->telemetry_cb_bytes += len;
        t->telemetry_cb_work_us += elapsed_us;
        if (elapsed_us > t->telemetry_cb_max_us)
            t->telemetry_cb_max_us = elapsed_us;
        t->telemetry_cb_calls++;
        if (result == 2)
            t->telemetry_verified_bytes += (uint64_t)piece_len(t->pm, idx);
    }
    if (result < 0) {
        t->fatal_error = 1;
        snprintf(t->error, sizeof(t->error), "%s",
                 storage_error(t->store)[0]
                    ? storage_error(t->store)
                    : "piece processing failed");
    }
}

/* Applied-async-hash bookkeeping. Runs on the torrent thread from the
   piece manager's drain/flush/backpressure paths; piece.c already logged
   and reset. Mirrors cb_block's result==2 / result<0 handling. */
static void cb_hash_result(void *ud, uint32_t idx, int status) {
    torrent_t *t = (torrent_t*)ud;
    if (status == 2) {
        broadcast_have(t, idx);
        if (telemetry_enabled())
            t->telemetry_verified_bytes += (uint64_t)piece_len(t->pm, idx);
    }
    if (status < 0) {
        t->fatal_error = 1;
        snprintf(t->error, sizeof(t->error), "%s",
                 storage_error(t->store)[0]
                    ? storage_error(t->store)
                    : "piece processing failed");
    }
}

/* ---- web-seed (BEP-19) hand-off ----
   Called on the torrent thread only (see torrent.h). Reuses the same piece
   store/verify path as peer blocks, so a web-seed piece is verified against its
   SHA-1 exactly like anything received from the swarm. */
int torrent_piece_done(const torrent_t *t, uint32_t piece) {
    if (!t || !t->pm || piece >= t->pm->num_pieces)
        return 0;
    /* PS_HASHING counts as done: every block is received, so a web-seed
       re-fetch of the piece would be wasted work. */
    return (bf_has(t->pm->have_bf, piece) ||
            t->pm->slots[piece].state == PS_HASHING) ? 1 : 0;
}

int torrent_submit_web_piece(torrent_t *t, uint32_t piece,
                             const uint8_t *data, uint32_t len) {
    if (!t || !t->pm || !data || piece >= t->pm->num_pieces)
        return 0;
    if (bf_has(t->pm->have_bf, piece) ||
        t->pm->slots[piece].state == PS_HASHING)
        return 0; /* a peer already finished it */
    if (len != (uint32_t)piece_len(t->pm, piece))
        return 0;

    uint8_t has_piece_req[MAX_ACTIVE_PEERS] = {0};
    int any_piece_req = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *peer = t->peers[i];
        if (!peer || peer->state != PS_ACTIVE)
            continue;
        for (int j = 0; j < peer->pipeline_len; ++j) {
            if (peer->pipeline[j].index == (int)piece) {
                has_piece_req[i] = 1;
                any_piece_req = 1;
                break;
            }
        }
    }

    uint8_t corked[MAX_ACTIVE_PEERS] = {0};
    int result = 1;
    uint64_t received = 0;
    for (uint32_t off = 0; off < len; off += BLOCK_SIZE) {
        uint32_t block = off / BLOCK_SIZE;
        if (piece_mgr_has_block(t->pm, piece, block))
            continue;
        uint32_t blen = (off + BLOCK_SIZE <= len) ? BLOCK_SIZE : (len - off);
        int r = piece_mgr_got_block(t->pm, piece, off, data + off, blen);
        if (r < 0) {
            for (int i = 0; i < MAX_ACTIVE_PEERS; ++i)
                if (corked[i] && t->peers[i]) peer_uncork(t->peers[i]);
            t->fatal_error = 1;
            snprintf(t->error, sizeof(t->error), "%s",
                     storage_error(t->store)[0]
                        ? storage_error(t->store)
                        : "web-seed piece processing failed");
            return -1;
        }
        if (r == 3) {
            /* Transient piece-buffer OOM: stop immediately instead of spamming
               OOM logs for every remaining block and falsely returning 1. */
            for (int i = 0; i < MAX_ACTIVE_PEERS; ++i)
                if (corked[i] && t->peers[i]) peer_uncork(t->peers[i]);
            if (received)
                t->last_payload_ms = now_ms();
            return 0;
        }
        t->downloaded  += blen;
        t->speed_bytes += blen;
        received += blen;
        if (any_piece_req) {
            for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
                if (!has_piece_req[i])
                    continue;
                peer_t *peer = t->peers[i];
                if (!peer || peer->state != PS_ACTIVE)
                    continue;
                if (!corked[i]) {
                    peer_cork(peer);
                    corked[i] = 1;
                }
                if (peer_cancel_block(peer, piece, off, blen)) {
                    peer->telemetry_cancelled_requests++;
                    t->telemetry_cancelled_requests++;
                }
            }
        }
        result = r;
    }
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i)
        if (corked[i] && t->peers[i]) peer_uncork(t->peers[i]);
    if (received)
        t->last_payload_ms = now_ms();
    if (result == 2)
        broadcast_have(t, piece);
    return result;
}

static void reset_telemetry_window(torrent_t *t, uint64_t now) {
    t->telemetry_generation = telemetry_generation();
    t->telemetry_last_ms = now;
    t->telemetry_cb_bytes = 0;
    t->telemetry_verified_bytes = 0;
    t->telemetry_cb_work_us = 0;
    t->telemetry_cb_max_us = 0;
    t->telemetry_cb_calls = 0;
    t->telemetry_expired_requests = 0;
    t->telemetry_hedged_requests = 0;
    t->telemetry_cancelled_requests = 0;
    t->telemetry_released_requests = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *peer = t->peers[i];
        if (!peer)
            continue;
        peer->telemetry_piece_bytes = 0;
        peer->telemetry_expired_requests = 0;
        peer->telemetry_hedged_requests = 0;
        peer->telemetry_cancelled_requests = 0;
        peer->telemetry_released_requests = 0;
    }
}

static int64_t last_piece_age_ms(uint64_t now, uint64_t last_piece_ms) {
    if (!last_piece_ms || last_piece_ms > now)
        return -1;
    return (int64_t)(now - last_piece_ms);
}

static void emit_telemetry(torrent_t *t, uint64_t now) {
    uint32_t generation = telemetry_generation();
    if (!telemetry_enabled()) {
        if (t->telemetry_generation != generation)
            reset_telemetry_window(t, now);
        return;
    }
    if (t->telemetry_generation != generation) {
        reset_telemetry_window(t, now);
        return;
    }
    uint64_t elapsed_ms = now - t->telemetry_last_ms;
    if (elapsed_ms < TELEMETRY_INTERVAL_MS)
        return;

    int connecting = 0, handshaking = 0, active = 0;
    int unchoked = 0, choked = 0, inflight = 0;
    int cooldown_peers = 0, penalized_peers = 0;
    uint64_t oldest_request_ms = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *p = t->peers[i];
        if (!p)
            continue;
        if (p->state == PS_CONNECTING) {
            connecting++;
            continue;
        }
        if (p->state == PS_HANDSHAKE || p->state == PS_EXTENSION) {
            handshaking++;
            continue;
        }
        if (p->state != PS_ACTIVE)
            continue;
        active++;
        if (p->am_choked) choked++; else unchoked++;
        if (p->request_cooldown_until_ms > now) cooldown_peers++;
        if (p->timeout_strikes > 0) penalized_peers++;
        inflight += p->pipeline_len;
        for (int j = 0; j < p->pipeline_len; ++j) {
            uint64_t requested = p->pipeline[j].requested_ms;
            if (requested <= now && now - requested > oldest_request_ms)
                oldest_request_ms = now - requested;
        }
    }

    uint32_t head = piece_mgr_head_piece(t->pm);
    uint32_t head_done = 0, head_total = 0, head_requested = 0;
    uint32_t head_request_copies = 0, head_hedged = 0;
    if (head != UINT32_MAX) {
        piece_slot_t *slot = &t->pm->slots[head];
        head_done = slot->num_blocks_done;
        head_total = slot->num_blocks;
        for (uint32_t block = 0; block < slot->num_blocks; ++block) {
            uint32_t requests = piece_mgr_block_request_count(
                t->pm, head, block);
            if (requests > 0)
                head_requested++;
            head_request_copies += requests;
            if (requests > 1)
                head_hedged++;
        }
    }

    uint64_t rx_bps = t->telemetry_cb_bytes * 1000 / (elapsed_ms + 1);
    uint64_t verified_bps = t->telemetry_verified_bytes * 1000 /
                            (elapsed_ms + 1);
    uint64_t cb_busy_permille = t->telemetry_cb_work_us * 1000 /
                                (elapsed_ms * 1000 + 1);
    telemetry_log("torrent", t->telemetry_tag,
        "interval_ms=%llu rx_bps=%llu verified_bps=%llu speed_bps=%llu "
        "connecting=%d handshaking=%d active=%d unchoked=%d choked=%d "
        "inflight=%d expired=%u oldest_request_ms=%llu peer_queue=%d "
        "cooldown_peers=%d penalized_peers=%d request_limit=%u "
        "lookahead=%u hedge_ms=%u "
        "hedged=%u cancelled=%u released=%u "
        "head_piece=%u head_done=%u head_total=%u head_requested=%u "
        "head_request_copies=%u head_hedged=%u "
        "piece_cb_calls=%u piece_cb_busy_permille=%llu piece_cb_max_us=%llu",
        (unsigned long long)elapsed_ms,
        (unsigned long long)rx_bps,
        (unsigned long long)verified_bps,
        (unsigned long long)t->speed_bps,
        connecting, handshaking, active, unchoked, choked, inflight,
        t->telemetry_expired_requests,
        (unsigned long long)oldest_request_ms,
        t->qsize + t->utp_qsize, cooldown_peers, penalized_peers,
        t->request_pipeline_limit,
        t->pm->strict_order_lookahead, t->hedge_effective_ms,
        t->telemetry_hedged_requests,
        t->telemetry_cancelled_requests, t->telemetry_released_requests,
        head, head_done, head_total, head_requested,
        head_request_copies, head_hedged,
        t->telemetry_cb_calls, (unsigned long long)cb_busy_permille,
        (unsigned long long)t->telemetry_cb_max_us);

    int selected[MAX_ACTIVE_PEERS] = {0};
    int emitted = 0;
    for (int pass = 0; pass < 2 && emitted < MAX_PEER_TELEMETRY; ++pass) {
        for (int i = 0; i < MAX_ACTIVE_PEERS &&
                        emitted < MAX_PEER_TELEMETRY; ++i) {
            peer_t *peer = t->peers[i];
            if (!peer || peer->state != PS_ACTIVE || selected[i])
                continue;
            int unhealthy = peer->timeout_strikes > 0 ||
                            peer->telemetry_expired_requests > 0;
            if ((pass == 0) != unhealthy)
                continue;
            selected[i] = 1;
            emitted++;
            uint64_t peer_rx_bps = peer->telemetry_piece_bytes * 1000 /
                                   (elapsed_ms + 1);
            int64_t last_piece_age = last_piece_age_ms(
                now, peer->last_piece_ms);
            uint64_t cooldown_ms = peer->request_cooldown_until_ms > now
                                 ? peer->request_cooldown_until_ms - now : 0;
            telemetry_log("peer", t->telemetry_tag,
                "rx_bps=%llu pipeline=%d unchoked=%d "
                "expired=%u hedged=%u cancelled=%u released=%u strikes=%u "
                "cooldown_ms=%llu last_piece_age_ms=%lld",
                (unsigned long long)peer_rx_bps,
                peer->pipeline_len, !peer->am_choked,
                peer->telemetry_expired_requests,
                peer->telemetry_hedged_requests,
                peer->telemetry_cancelled_requests,
                peer->telemetry_released_requests,
                peer->timeout_strikes,
                (unsigned long long)cooldown_ms,
                (long long)last_piece_age);
        }
    }
    reset_telemetry_window(t, now);
}

static void cb_have(void *ud, uint32_t idx) {
    (void)ud; (void)idx;
}

static void cb_peers(void *ud, const uint8_t *compact, uint32_t cnt) {
    torrent_t *t = (torrent_t*)ud;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t ip;
        uint16_t port;
        memcpy(&ip, compact + (size_t)i * 6, sizeof(ip));
        memcpy(&port, compact + (size_t)i * 6 + 4, sizeof(port));
        queue_push(t, ip, port);
    }
}

static void clear_request(void *ud, const block_req_t *req) {
    torrent_t *t = (torrent_t*)ud;
    if (!t || !req || req->index < 0 || req->offset < 0)
        return;
    piece_mgr_clear_block_requested(t->pm, (uint32_t)req->index,
                                    (uint32_t)req->offset / BLOCK_SIZE);
}

static void clear_peer_requests(torrent_t *t, peer_t *p) {
    if (!t || !p)
        return;
    for (int i = 0; i < p->pipeline_len; i++)
        clear_request(t, &p->pipeline[i]);
    p->pipeline_len = 0;
}

/* ---- peer_ctx helper ---- */
static int peer_slot_taken(const torrent_t *t, uint32_t ip, uint16_t port);

static void cb_holepunch(void *user, peer_t *peer, uint8_t type,
                         uint32_t ip, uint16_t port, uint32_t error);
static void cb_pex(void *user, peer_t *source, const uint8_t *compact,
                   const uint8_t *flags, uint32_t count);
static int count_utp_peers(const torrent_t *t);

static void fill_ctx(torrent_t *t, peer_ctx_t *ctx) {
    ctx->info_hash   = t->mi.info_hash;
    ctx->peer_id     = t->peer_id;
    ctx->num_pieces  = t->mi.num_pieces;
    ctx->bf_bytes    = (t->mi.num_pieces + 7) / 8;
    ctx->our_bf      = t->pm->available_bf;
    ctx->have_bf     = t->pm->have_bf;
    ctx->listen_port = t->listen_port;
    ctx->use_mse     = !t->disable_mse; /* try MSE/PE first to reach encryption-required peers */
    ctx->piece_length = (uint32_t)t->mi.piece_length;
    ctx->total_length = (uint64_t)t->mi.total_length;
    ctx->private_torrent = t->mi.is_private;
    ctx->upload_only = t->upload_only;
    ctx->uploaded_total = &t->uploaded;
    ctx->on_holepunch = t->utp ? cb_holepunch : NULL;
    ctx->holepunch_user = t;
    ctx->on_pex = cb_pex;
    ctx->pex_user = t;
}

/* Magnet → torrent live sockets. Compact IPs (PERF_PLAN 7.7) still reconnect;
   these fds are already past the BT handshake. */
uint32_t torrent_adopt_stashed_peers(torrent_t *t) {
    if (!t)
        return 0;
    torrent_peer_handoff_t taken[PEER_HANDOFF_MAX];
    int n = torrent_take_stashed_peers(t->mi.info_hash, taken, PEER_HANDOFF_MAX);
    uint32_t adopted = 0;
    for (int i = 0; i < n; i++) {
        torrent_peer_handoff_t *h = &taken[i];
        socket_t fd = h->fd;
        h->fd = INVALID_SOCK;
        if (t->num_peers >= MAX_ACTIVE_PEERS ||
            peer_slot_taken(t, h->addr.sin_addr.s_addr, h->addr.sin_port)) {
            net_close(fd);
            free((void*)h->pending);
            continue;
        }
        peer_ctx_t ctx;
        fill_ctx(t, &ctx);
        ctx.use_mse = 0;
        peer_t *p = peer_create(fd, h->addr, &ctx);
        if (!p) {
            net_close(fd);
            free((void*)h->pending);
            continue;
        }
        p->mse_enabled = 0;
        p->supports_ext = 1;
        p->dl_rate_bps = PIPELINE_BOOTSTRAP_BPS;
        /* Pending bytes are already plaintext; inject before mse_active. */
        if (h->pending_len && h->pending &&
            peer_rbuf_append(p, h->pending, h->pending_len) < 0) {
            peer_destroy(p);
            free((void*)h->pending);
            continue;
        }
        if (h->mse_active) {
            p->mse.send_rc4 = h->send_rc4;
            p->mse.recv_rc4 = h->recv_rc4;
            p->mse_active = 1;
        }
        p->state = PS_ACTIVE;
        p->last_recv_ms = now_ms();
        p->last_send_ms = p->last_recv_ms;
        peer_cork(p);
        int ok = 1;
        if (!peer_send_ext_handshake(p, ctx.listen_port))
            ok = 0;
        if (ok && ctx.our_bf && ctx.bf_bytes &&
            !peer_send_bitfield(p, ctx.our_bf, ctx.bf_bytes))
            ok = 0;
        if (ok && !peer_set_interested(p, !ctx.upload_only))
            ok = 0;
        if (!peer_uncork(p))
            ok = 0;
        if (ok && peer_process(p, &ctx, cb_block, cb_have, cb_peers, t) < 0)
            ok = 0;
        free((void*)h->pending);
        h->pending = NULL;
        if (!ok) {
            peer_destroy(p);
            continue;
        }
        int slotted = 0;
        for (int s = 0; s < MAX_ACTIVE_PEERS; s++) {
            if (!t->peers[s]) {
                t->peers[s] = p;
                t->num_peers++;
                slotted = 1;
                adopted++;
                break;
            }
        }
        if (!slotted)
            peer_destroy(p);
    }
    if (adopted)
        log_msg("[torrent] adopted %u magnet sockets\n", adopted);
    telemetry_log("torrent", t->telemetry_tag,
                  "event=adopt_peers count=%u", adopted);
    return adopted;
}

static void broadcast_have(torrent_t *t, uint32_t idx) {
    if (!bf_has(t->pm->available_bf, idx)) return;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (p && p->state == PS_ACTIVE)
            peer_send_have(p, idx);
    }
}

static void on_seed_cache_evict(void *user, uint32_t index) {
    torrent_t *t = user;
    if (!storage_range_readable(t->store, (int64_t)index * t->mi.piece_length,
                                (size_t)piece_len(t->pm, index))) {
        if (bf_has(t->pm->available_bf, index)) {
            bf_clear(t->pm->available_bf, index);
            if (t->available_pieces) --t->available_pieces;
        }
    }
}

static void cache_verified(void *user, uint32_t index,
                            const uint8_t *data, uint32_t len) {
    torrent_t *t = user;
    if (!t->seed_cache || !t->upload_enabled) {
        if (bf_has(t->pm->available_bf, index)) ++t->available_pieces;
        return;
    }
    uint32_t old = seed_cache_put(t->seed_cache, index, data, len);
    if (!seed_cache_get(t->seed_cache, index)) {
        if (bf_has(t->pm->available_bf, index)) ++t->available_pieces;
        return;
    }
    ++t->available_pieces;
    if (old != UINT32_MAX)
        on_seed_cache_evict(t, old);
    bf_set(t->pm->available_bf, index);
}

static int read_upload(void *user, uint32_t index, uint32_t offset,
                        uint8_t *out, uint32_t len) {
    torrent_t *t = user;
    const uint8_t *data = seed_cache_get(t->seed_cache, index);
    if (data) { memcpy(out, data + offset, len); return 1; }
    return storage_read(t->store, (int64_t)index * t->mi.piece_length + offset,
                         out, len) == (int)len;
}

void torrent_set_seed_cache_limit(torrent_t *t, uint64_t bytes) {
    if (!t || !t->pm || t->mi.piece_length <= 0) return;
    uint64_t slots64 = bytes / (uint64_t)t->mi.piece_length;
    uint32_t slots = slots64 < t->mi.num_pieces ? (uint32_t)slots64 : t->mi.num_pieces;
    if (!slots && !t->seed_cache) return;
    if (t->seed_cache && slots == t->seed_cache->max_slots) return;
    if (!slots) {
        seed_cache_resize(t->seed_cache, 0, on_seed_cache_evict, t);
        seed_cache_destroy(t->seed_cache);
        t->seed_cache = NULL;
    } else if (!t->seed_cache) {
        t->seed_cache = seed_cache_create(slots, (uint32_t)t->mi.piece_length);
    } else {
        seed_cache_resize(t->seed_cache, slots, on_seed_cache_evict, t);
    }
    uint32_t allocated = t->seed_cache ? t->seed_cache->slots : 0;
    uint32_t max_slots = t->seed_cache ? t->seed_cache->max_slots : 0;
    log_msg("[seed] cache slots=%u/%u bytes=%llu limit_bytes=%llu blocks=%u\n",
        allocated, max_slots,
        (unsigned long long)allocated * (uint64_t)t->mi.piece_length,
        (unsigned long long)max_slots * (uint64_t)t->mi.piece_length,
        t->seed_cache ? t->seed_cache->block_count : 0);
}

void torrent_set_upload_enabled(torrent_t *t, int enabled) {
    t->upload_enabled = !!enabled;
    if (!enabled) torrent_set_seed_cache_limit(t, 0);
}

void torrent_set_prefer_mse(torrent_t *t, int prefer_mse) {
    if (t) t->disable_mse = !prefer_mse;
}

static void upload_tick(torrent_t *t, uint64_t now) {
    peer_ctx_t ctx; fill_ctx(t, &ctx);
    uint64_t elapsed = now - t->upload_token_time;
    uint64_t tokens = t->upload_tokens + elapsed * (1024 * 1024) / 1000;
    t->upload_tokens = (uint32_t)(tokens > 65536 ? 65536 : tokens);
    t->upload_token_time = now;
    uint32_t slots = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *p = t->peers[i];
        if (!p || p->state != PS_ACTIVE) continue;
        int unchoke = t->upload_enabled && p->peer_interested && slots < 4;
        if (unchoke) ++slots;
        if (!peer_set_choked(p, !unchoke)) p->state = PS_DEAD;
    }
    for (uint32_t j = 0; j < MAX_ACTIVE_PEERS; ++j) {
        uint32_t i = (t->upload_cursor + j) % MAX_ACTIVE_PEERS;
        peer_t *p = t->peers[i];
        if (!p || p->state != PS_ACTIVE) continue;
        if (!peer_upload(p, &ctx, read_upload, t, &t->upload_tokens))
            p->state = PS_DEAD;
    }
    t->upload_cursor = (t->upload_cursor + 1) % MAX_ACTIVE_PEERS;
}

static int peer_has_all_pieces(const torrent_t *t, const peer_t *p) {
    if (!t->pm->num_pieces || !p->bitfield) return 0;
    uint32_t bytes = (t->pm->num_pieces + 7) / 8;
    if (p->bf_bytes < bytes) return 0;
    for (uint32_t i = 0; i < bytes; ++i) {
        uint8_t mask = 255;
        if (i + 1 == bytes && t->pm->num_pieces % 8)
            mask = (uint8_t)(255u << (8 - t->pm->num_pieces % 8));
        if ((p->bitfield[i] & mask) != mask) return 0;
    }
    return 1;
}

static void drop_seed_only_peers(torrent_t *t, uint64_t now) {
    if (!t->upload_only) return;
    peer_t *introducer = NULL;
    unsigned best_routes = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *p = t->peers[i];
        unsigned routes = 0;
        if (p)
            for (unsigned j = 0; j < 64; ++j)
                routes += t->pex_routes[j].until_ms > now &&
                    t->pex_routes[j].introducer_ip == p->addr.sin_addr.s_addr &&
                    t->pex_routes[j].introducer_port == p->addr.sin_port;
        if (p && p->state == PS_ACTIVE && p->holepunch_enabled &&
            p->peer_ext_holepunch &&
            (!introducer || routes > best_routes || (routes == best_routes && (
             (p->transport == TRANSPORT_UTP && introducer->transport != TRANSPORT_UTP) ||
             (p->transport == introducer->transport &&
              p->connect_time_ms < introducer->connect_time_ms))))) {
            introducer = p;
            best_routes = routes;
        }
    }
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *p = t->peers[i];
        if (!p || p == introducer || p->state != PS_ACTIVE || p->peer_interested ||
            p->upload_count || p->upload_end ||
            p->connect_time_ms > now ||
            now - p->connect_time_ms < SEED_PEER_GRACE_MS)
            continue;
        if (!p->remote_upload_only && !peer_has_all_pieces(t, p)) continue;
        log_msg("[seed] release seed-only peer transport=%d partial=%d\n",
                p->transport, p->remote_upload_only);
        blocklist_add(t, p->addr.sin_addr.s_addr, p->addr.sin_port, now);
        clear_peer_requests(t, p);
        peer_destroy(p);
        t->peers[i] = NULL;
        --t->num_peers;
    }
}

static int peer_slot_taken(const torrent_t *t, uint32_t ip, uint16_t port) {
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        const peer_t *p = t->peers[i];
        if (p && p->addr.sin_addr.s_addr == ip && p->addr.sin_port == port)
            return 1;
    }
    return 0;
}

static int holepunch_pending(const torrent_t *t, uint32_t ip, uint16_t port,
                             uint64_t now) {
    for (unsigned i = 0; i < HOLEPUNCH_PENDING; ++i)
        if (t->holepunch_pending[i].ip == ip &&
            t->holepunch_pending[i].port == port &&
            t->holepunch_pending[i].until_ms > now) return 1;
    return 0;
}

static void remember_holepunch(torrent_t *t, uint32_t ip, uint16_t port,
                               uint64_t now) {
    unsigned i = t->holepunch_next++ % HOLEPUNCH_PENDING;
    t->holepunch_pending[i].ip = ip;
    t->holepunch_pending[i].port = port;
    t->holepunch_pending[i].until_ms = now + HOLEPUNCH_WINDOW_MS;
}

static int holepunch_public_endpoint(uint32_t ip, uint16_t port) {
    uint32_t host = ntohl(ip);
    uint8_t a = (uint8_t)(host >> 24), b = (uint8_t)(host >> 16);
    return ntohs(port) >= 2 && a && a != 10 && a != 127 && a < 224 &&
        !(a == 100 && b >= 64 && b <= 127) && !(a == 169 && b == 254) &&
        !(a == 172 && b >= 16 && b <= 31) && !(a == 192 && b == 168);
}

static void cb_holepunch(void *user, peer_t *peer, uint8_t type,
                         uint32_t ip, uint16_t port, uint32_t error) {
    torrent_t *t = user;
    if (!t || t->mi.is_private || !peer->holepunch_enabled ||
        !peer->peer_ext_holepunch) return;
    uint64_t now = now_ms();
    if (peer->last_holepunch_ms && now - peer->last_holepunch_ms < 1000) return;
    peer->last_holepunch_ms = now;
    if (type == 2) {
        log_msg("[holepunch] rendezvous error=%u\n", error);
        return;
    }
    if (!holepunch_public_endpoint(ip, port)) {
        if (type == 0) peer_send_holepunch(peer, 2, ip, port, 1);
        return;
    }
    if (type == 0) {
        peer_t *target = NULL;
        for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
            peer_t *p = t->peers[i];
            if (p && p->state == PS_ACTIVE && p->addr.sin_addr.s_addr == ip &&
                p->addr.sin_port == port) { target = p; break; }
        }
        uint32_t failure = !target ? 2 : target == peer ? 1 :
            !target->holepunch_enabled || !target->peer_ext_holepunch ? 3 : 0;
        if (failure) {
            peer_send_holepunch(peer, 2, ip, port, failure);
            return;
        }
        if (!peer_send_holepunch(peer, 1, ip, port, 0)) peer->state = PS_DEAD;
        if (!peer_send_holepunch(target, 1, peer->addr.sin_addr.s_addr,
                                 peer->addr.sin_port, 0)) target->state = PS_DEAD;
        return;
    }
    if (type != 1 || !t->utp) return;
    int pending = holepunch_pending(t, ip, port, now);
    if (blocklist_blocked(t, ip, port, now) && !pending) return;
    if (pending)
        for (unsigned i = 0; i < PEER_BLOCKLIST_SIZE; ++i)
            if (t->blocklist[i].ip == ip && t->blocklist[i].port == port)
                t->blocklist[i].until_ms = 0;
    remember_holepunch(t, ip, port, now);
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *p = t->peers[i];
        if (p && p->addr.sin_addr.s_addr == ip && p->addr.sin_port == port) {
            if (p->state == PS_CONNECTING && p->transport == TRANSPORT_TCP)
                p->connect_time_ms = 0;
            return;
        }
    }
    int queued = 0;
    /* If already queued for TCP, remove from TCP queue and promote to uTP front. */
    for (int i = 0; i < t->qsize; ++i) {
        int index = (t->qhead + i) % MAX_PEER_QUEUE;
        if (t->queue[index].ip != ip || t->queue[index].port != port) continue;
        for (int j = i; j > 0; --j)
            t->queue[(t->qhead + j) % MAX_PEER_QUEUE] =
                t->queue[(t->qhead + j - 1) % MAX_PEER_QUEUE];
        t->qhead = (t->qhead + 1) % MAX_PEER_QUEUE;
        t->qsize--;
        queue_hash_remove(t, ip, port);
        break;
    }
    /* If already in uTP queue, move to front with fresh MSE flag. */
    for (int i = 0; i < t->utp_qsize; ++i) {
        int index = (t->utp_qhead + i) % MAX_PEER_QUEUE;
        if (t->utp_queue[index].ip != ip || t->utp_queue[index].port != port) continue;
        struct peer_addr entry = t->utp_queue[index];
        entry.use_utp = 1;
        entry.no_mse = 0;
        for (int j = i; j > 0; --j)
            t->utp_queue[(t->utp_qhead + j) % MAX_PEER_QUEUE] =
                t->utp_queue[(t->utp_qhead + j - 1) % MAX_PEER_QUEUE];
        t->utp_queue[t->utp_qhead] = entry;
        queued = 1;
        break;
    }
    if (!queued) queued = queue_insert(t, ip, port, 1, 0, 1);
    log_msg("[holepunch] coordinated uTP queued=%d\n", queued);
}

static void request_holepunch(torrent_t *t, uint32_t ip, uint16_t port,
                              uint64_t now);

static void cb_pex(void *user, peer_t *source, const uint8_t *compact,
                   const uint8_t *flags, uint32_t count) {
    torrent_t *t = user;
    if (t->mi.is_private || !flags) return;
    unsigned candidates = 0;
    uint32_t candidate_ip = 0;
    uint16_t candidate_port = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if ((flags[i] & 0x02) || !(flags[i] & 0x08)) continue;
        uint32_t ip; uint16_t port;
        memcpy(&ip, compact + 6 * i, 4);
        memcpy(&port, compact + 6 * i + 4, 2);
        if (!holepunch_public_endpoint(ip, port)) continue;
        unsigned slot = t->pex_route_next++ % 64;
        t->pex_routes[slot].ip = ip;
        t->pex_routes[slot].port = port;
        t->pex_routes[slot].introducer_ip = source->addr.sin_addr.s_addr;
        t->pex_routes[slot].introducer_port = source->addr.sin_port;
        t->pex_routes[slot].until_ms = now_ms() + 120000;
        queue_insert(t, ip, port, 1, 0, 0);
        if (!candidate_ip && !peer_slot_taken(t, ip, port) &&
            !blocklist_blocked(t, ip, port, now_ms())) {
            candidate_ip = ip;
            candidate_port = port;
        }
        ++candidates;
    }
    log_msg("[pex] received=%u holepunch_downloaders=%u\n", count, candidates);
    /* A seed may close this connection before a TCP timeout. Ask its PEX
       source while it is still connected to both endpoints. */
    if (t->upload_only && candidate_ip)
        request_holepunch(t, candidate_ip, candidate_port, now_ms());
}

static void request_holepunch(torrent_t *t, uint32_t ip, uint16_t port,
                              uint64_t now) {
    if (!t->utp || t->mi.is_private || !holepunch_public_endpoint(ip, port) ||
        holepunch_pending(t, ip, port, now) ||
        (t->last_holepunch_request_ms && now - t->last_holepunch_request_ms < 1000))
        return;
    int sent = 0;
    peer_t *preferred = NULL;
    for (unsigned route = 0; route < 64 && !preferred; ++route) {
        if (t->pex_routes[route].ip != ip || t->pex_routes[route].port != port ||
            t->pex_routes[route].until_ms <= now) continue;
        for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
            peer_t *p = t->peers[i];
            if (p && p->state == PS_ACTIVE && p->peer_ext_holepunch &&
                p->holepunch_enabled &&
                p->addr.sin_addr.s_addr == t->pex_routes[route].introducer_ip &&
                p->addr.sin_port == t->pex_routes[route].introducer_port) {
                preferred = p;
                break;
            }
        }
    }
    /* Never spray blind rendezvous requests to random peers without a known
       PEX introducer route (BUG-110 / #141: eliminated 419 error=2 storms). */
    if (!preferred)
        return;
    if (peer_send_holepunch(preferred, 0, ip, port, 0))
        ++sent;
    else
        preferred->state = PS_DEAD;
    if (sent) {
        remember_holepunch(t, ip, port, now);
        t->last_holepunch_request_ms = now;
        log_msg("[holepunch] rendezvous requested introducers=%d\n", sent);
    }
}

static int try_accept(torrent_t *t) {
    if (t->listen_fd == INVALID_SOCK)
        return 0;
    int accepted = 0;
    while (t->num_peers < MAX_ACTIVE_PEERS) {
        struct sockaddr_in addr;
        socket_t fd = net_accept(t->listen_fd, &addr);
        if (fd == INVALID_SOCK)
            break;
        uint32_t ip = addr.sin_addr.s_addr;
        uint16_t port = addr.sin_port;
        if (blocklist_blocked(t, ip, port, now_ms()) ||
            peer_slot_taken(t, ip, port)) {
            net_close(fd);
            continue;
        }
        peer_ctx_t ctx;
        fill_ctx(t, &ctx);
        ctx.use_mse = 0;
        peer_t *p = peer_create(fd, addr, &ctx);
        if (!p) {
            net_close(fd);
            continue;
        }
        p->incoming = 1;
        p->mse_enabled = 0;
        if (!peer_connected(p, &ctx)) {
            peer_destroy(p);
            continue;
        }
        int slotted = 0;
        for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
            if (!t->peers[i]) {
                t->peers[i] = p;
                t->num_peers++;
                slotted = 1;
                accepted++;
                break;
            }
        }
        if (!slotted)
            peer_destroy(p);
    }
    return accepted;
}

static void flush_pex(torrent_t *t, uint64_t now) {
    if (t->last_pex_ms && now - t->last_pex_ms < PEX_INTERVAL_MS)
        return;
    t->last_pex_ms = now;
    uint8_t compact[PEX_SEND_MAX * 6];
    uint32_t count = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS && count < PEX_SEND_MAX; i++) {
        peer_t *p = t->peers[i];
        if (!p || p->state != PS_ACTIVE)
            continue;
        memcpy(compact + count * 6, &p->addr.sin_addr.s_addr, 4);
        memcpy(compact + count * 6 + 4, &p->addr.sin_port, 2);
        count++;
    }
    if (count == 0)
        return;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (!p || p->state != PS_ACTIVE || !p->peer_ext_pex)
            continue;
        peer_send_pex(p, compact, count);
    }
}

static void send_keepalives(torrent_t *t, uint64_t now) {
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (!p || p->state != PS_ACTIVE)
            continue;
        uint64_t last = p->last_send_ms ? p->last_send_ms : p->connect_time_ms;
        if (last <= now && now - last >= KEEPALIVE_INTERVAL_MS)
            peer_send_keepalive(p);
    }
}

/* Count peers that have not reached PS_ACTIVE yet — the in-flight dials the
   burst connector is allowed to top up. */
static int count_connecting(const torrent_t *t) {
    int n = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (p && p->state != PS_ACTIVE && p->state != PS_DEAD)
            n++;
    }
    return n;
}

/* ---- μTP transport (BEP-29) ----
 * libutp is callback-driven: it never touches the socket itself, it calls back
 * to send datagrams and to deliver bytes. Peers are reached via the socket's
 * userdata (the peer_t*) and the torrent via the context userdata. A peer that
 * dies inside a callback is only flagged PS_DEAD — destroying it inline is
 * unsafe while libutp still holds the socket — and reclaimed by the per-tick
 * eviction sweep in torrent_tick. */
static void release_choked_requests(torrent_t *t, peer_t *p, uint64_t now) {
    if (!p->am_choked || p->supports_fast || p->pipeline_len <= 0)
        return;
    uint32_t released = (uint32_t)p->pipeline_len;
    clear_peer_requests(t, p);
    p->telemetry_released_requests += released;
    t->telemetry_released_requests += released;
    p->request_cooldown_until_ms = now + TIMEOUT_COOLDOWN_BASE_MS;
}

static void utp_mark_dead(peer_t *p) {
    if (!p) return;
    if (p->state == PS_MSE)
        p->dead_during_mse = 1;
    p->state = PS_DEAD;
}

static int torrent_is_fatal_sock_errno(int err) {
    return err == EPIPE || err == ENETDOWN || err == ENETRESET ||
           err == EBADF || err == ENOTCONN;
}

static uint64 utp_cb_sendto(utp_callback_arguments *a) {
    torrent_t *t = (torrent_t*)utp_context_get_userdata(a->context);
    if (t && t->utp_fd != INVALID_SOCK) {
        ssize_t r = sendto(t->utp_fd, a->buf, a->len, 0,
                           a->address, a->address_len);
        if (r < 0) {
            int err = errno;
            if (torrent_is_fatal_sock_errno(err)) {
                if (!t->utp_fd_dead)
                    log_msg("[utp] sendto failed errno=%d, scheduling socket recovery\n",
                            err);
                t->utp_fd_dead = 1;
            }
        }
    }
    return 0;
}

static uint64 utp_cb_on_read(utp_callback_arguments *a) {
    torrent_t *t = (torrent_t*)utp_context_get_userdata(a->context);
    peer_t *p = (peer_t*)utp_get_userdata(a->socket);
    if (t && p && p->state != PS_DEAD) {
        if (peer_rbuf_append(p, a->buf, (uint32_t)a->len) < 0) {
            utp_mark_dead(p);
        } else {
            peer_ctx_t ctx; fill_ctx(t, &ctx);
            if (peer_process(p, &ctx, cb_block, cb_have, cb_peers, t) < 0 ||
                !peer_flush(p)) {
                utp_mark_dead(p);
            } else {
                release_choked_requests(t, p, now_ms());
            }
        }
    }
    /* Always ack the read to libutp so its receive window reopens. */
    utp_read_drained(a->socket);
    return 0;
}

static uint64 utp_cb_get_read_buffer_size(utp_callback_arguments *a) {
    peer_t *p = (peer_t*)utp_get_userdata(a->socket);
    return p ? peer_rbuf_space(p) : PEER_RECV_BUFFER_SIZE;
}

static uint64 utp_cb_on_state_change(utp_callback_arguments *a) {
    torrent_t *t = (torrent_t*)utp_context_get_userdata(a->context);
    peer_t *p = (peer_t*)utp_get_userdata(a->socket);
    if (!p) return 0;
    switch (a->state) {
    case UTP_STATE_CONNECT: {
        if (p->state != PS_CONNECTING) break;
        /* μTP three-way handshake done — mirror the TCP connect-complete path. */
        peer_ctx_t ctx; fill_ctx(t, &ctx);
        if (!peer_connected(p, &ctx))
            utp_mark_dead(p);
        break;
    }
    case UTP_STATE_WRITABLE:
        if (!peer_flush(p))
            utp_mark_dead(p);
        break;
    case UTP_STATE_EOF:
        utp_mark_dead(p);
        break;
    case UTP_STATE_DESTROYING:
        /* libutp is freeing the socket now: drop our back-reference so
           peer_destroy neither re-closes nor dereferences it. */
        p->us = NULL;
        utp_mark_dead(p);
        break;
    }
    return 0;
}

static uint64 utp_cb_on_error(utp_callback_arguments *a) {
    peer_t *p = (peer_t*)utp_get_userdata(a->socket);
    if (p) {
        log_msg("[utp] peer error: %s\n", utp_error_code_names[a->error_code]);
        utp_mark_dead(p);
    }
    return 0;
}

static uint64 utp_cb_on_firewall(utp_callback_arguments *a) {
    torrent_t *t = (torrent_t*)utp_context_get_userdata(a->context);
    if (!t || !a->address || a->address->sa_family != AF_INET ||
        t->num_peers >= MAX_ACTIVE_PEERS) return 1;
    const struct sockaddr_in *addr = (const struct sockaddr_in*)a->address;
    uint64_t now = now_ms();
    int pending = holepunch_pending(t, addr->sin_addr.s_addr, addr->sin_port, now);
    if (blocklist_blocked(t, addr->sin_addr.s_addr, addr->sin_port, now) && !pending)
        return 1;
    if (!pending && !t->upload_only && count_utp_peers(t) >= MAX_UTP_PEERS)
        return 1;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i)
        if (t->peers[i] && t->peers[i]->state == PS_ACTIVE &&
            t->peers[i]->addr.sin_addr.s_addr == addr->sin_addr.s_addr &&
            t->peers[i]->addr.sin_port == addr->sin_port) return 1;
    return 0;
}

static uint64 utp_cb_on_accept(utp_callback_arguments *a) {
    torrent_t *t = (torrent_t*)utp_context_get_userdata(a->context);
    struct sockaddr_in addr = {0};
    socklen_t size = sizeof(addr);
    if (!t || t->num_peers >= MAX_ACTIVE_PEERS ||
        utp_getpeername(a->socket, (struct sockaddr*)&addr, &size) != 0 ||
        addr.sin_family != AF_INET) { utp_close(a->socket); return 0; }
    peer_ctx_t ctx; fill_ctx(t, &ctx);
    ctx.use_mse = 0;
    peer_t *p = peer_create_utp(a->socket, addr, &ctx);
    if (!p) { utp_close(a->socket); return 0; }
    p->incoming = 1;
    utp_set_userdata(a->socket, p);
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        if (t->peers[i]) continue;
        t->peers[i] = p;
        ++t->num_peers;
        if (!peer_connected(p, &ctx)) utp_mark_dead(p);
        log_msg("[utp] incoming connection accepted\n");
        return 0;
    }
    peer_destroy(p);
    return 0;
}

static uint64 utp_cb_get_udp_mtu(utp_callback_arguments *a) {
    (void)a;
    return 1500; /* concrete MTU: libutp asserts mtu_floor(576) <= ceiling */
}

static uint64 utp_cb_get_milliseconds(utp_callback_arguments *a) {
    (void)a;
    return now_ms();
}

static uint64 utp_cb_get_microseconds(utp_callback_arguments *a) {
    (void)a;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64)ts.tv_sec * 1000000ULL + (uint64)ts.tv_nsec / 1000ULL;
}

static uint64 utp_cb_get_random(utp_callback_arguments *a) {
    (void)a;
    return (uint64)rand();
}

/* Create the shared μTP context + its dedicated UDP socket. Best-effort: on
   failure μTP stays disabled (utp==NULL) and the client runs TCP-only. */
static void utp_setup(torrent_t *t) {
    t->utp_fd = net_udp_socket(t->listen_port);
    if (t->utp_fd == INVALID_SOCK && t->listen_port) {
        log_msg("[utp] peer UDP port unavailable; using an ephemeral port for holepunch\n");
        t->utp_fd = net_udp_socket(0);
    }
    if (t->utp_fd == INVALID_SOCK) {
        log_msg("[utp] UDP socket create failed; μTP disabled\n");
        return;
    }
    net_set_udp_buffers(t->utp_fd);
    t->utp = utp_init(2);
    if (!t->utp) {
        log_msg("[utp] context init failed; μTP disabled\n");
        net_close(t->utp_fd);
        t->utp_fd = INVALID_SOCK;
        return;
    }
    utp_context_set_userdata(t->utp, t);
    utp_set_callback(t->utp, UTP_SENDTO,                utp_cb_sendto);
    utp_set_callback(t->utp, UTP_ON_READ,               utp_cb_on_read);
    utp_set_callback(t->utp, UTP_GET_READ_BUFFER_SIZE,  utp_cb_get_read_buffer_size);
    utp_set_callback(t->utp, UTP_ON_STATE_CHANGE,       utp_cb_on_state_change);
    utp_set_callback(t->utp, UTP_ON_ERROR,              utp_cb_on_error);
    utp_set_callback(t->utp, UTP_ON_FIREWALL,           utp_cb_on_firewall);
    utp_set_callback(t->utp, UTP_ON_ACCEPT,             utp_cb_on_accept);
    utp_set_callback(t->utp, UTP_GET_UDP_MTU,           utp_cb_get_udp_mtu);
    utp_set_callback(t->utp, UTP_GET_MILLISECONDS,      utp_cb_get_milliseconds);
    utp_set_callback(t->utp, UTP_GET_MICROSECONDS,      utp_cb_get_microseconds);
    utp_set_callback(t->utp, UTP_GET_RANDOM,            utp_cb_get_random);
    log_msg("[utp] context ready (fd=%d)\n", t->utp_fd);
}

/* Reopen the shared uTP UDP socket after Switch Wi-Fi/sleep invalidation
   (EPIPE / ENETDOWN / POLLERR). libutp holds no fd directly, so replacing
   t->utp_fd transparently restores the context. */
static void utp_recover_socket(torrent_t *t, uint64_t now) {
    if (!t->utp) return;
    if (t->last_utp_reopen_ms && now >= t->last_utp_reopen_ms &&
        now - t->last_utp_reopen_ms < 1000)
        return;
    t->last_utp_reopen_ms = now;
    socket_t new_fd = net_udp_socket(t->listen_port);
    if (new_fd == INVALID_SOCK && t->listen_port)
        new_fd = net_udp_socket(0);
    if (new_fd == INVALID_SOCK)
        return;
    net_set_udp_buffers(new_fd);
    if (t->utp_fd != INVALID_SOCK)
        net_close(t->utp_fd);
    t->utp_fd = new_fd;
    t->utp_fd_dead = 0;
    log_msg("[utp] UDP socket recovered (fd=%d)\n", t->utp_fd);
}

static void listen_recover_socket(torrent_t *t, uint64_t now) {
    if (t->listen_fd != INVALID_SOCK || !t->listen_port)
        return;
    if (t->last_listen_reopen_ms && now >= t->last_listen_reopen_ms &&
        now - t->last_listen_reopen_ms < 1000)
        return;
    t->last_listen_reopen_ms = now;
    socket_t new_fd = net_tcp_listen(t->listen_port, LISTEN_BACKLOG);
    if (new_fd == INVALID_SOCK)
        return;
    t->listen_fd = new_fd;
    log_msg("[torrent] listen socket recovered (port=%u)\n",
            (unsigned)t->listen_port);
}

/* The dedicated μTP socket does not carry DHT traffic. */
static void utp_drain_socket(torrent_t *t) {
    if (!t->utp || t->utp_fd == INVALID_SOCK) return;
    uint8_t buf[2048];
    struct sockaddr_in from;
    for (;;) {
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(t->utp_fd, buf, sizeof(buf), 0,
                             (struct sockaddr*)&from, &flen);
        if (n < 0) {
            if (torrent_is_fatal_sock_errno(errno))
                t->utp_fd_dead = 1;
            break; /* EAGAIN/EWOULDBLOCK: socket drained */
        }
        utp_process_udp(t->utp, buf, (size_t)n,
                        (struct sockaddr*)&from, flen);
    }
    utp_issue_deferred_acks(t->utp);
}

/* A failed early dial (TCP connect/handshake) is retried once over μTP: μTP
   reaches the μTP-only / CGNAT / DPI-reset peers TCP cannot. One-shot — the
   resulting μTP peer is blocklisted normally if it also fails, so the ladder is
   bounded TCP → μTP → blocklist. want_utp is computed from the dying peer
   before it leaves its slot; the endpoint is requeued at the front. Returns 1
   if a μTP retry was queued, 0 if the caller should blocklist. */
static int requeue_utp(torrent_t *t, uint32_t ip, uint16_t port) {
    if (!t->utp) return 0;
    /* Keep MSE on for the μTP retry — μTP+MSE is the DPI-evasion case. */
    if (!queue_insert(t, ip, port, /*front*/1, /*no_mse*/0, /*use_utp*/1))
        return 0;
    log_msg("[torrent] TCP dial failed -> falling back to uTP\n");
    return 1;
}

/* True when a failed TCP SYN never connected. Handshake/MSE timeouts already
   completed TCP — retrying those over LEDBAT μTP filled the GTA5 swarm with
   slow peers that then held the sequential head. Must be read before destroy. */
static int should_retry_utp(const torrent_t *t, const peer_t *p) {
    return t->utp && !p->incoming && p->transport == TRANSPORT_TCP &&
           p->state == PS_CONNECTING;
}

static int count_utp_peers(const torrent_t *t) {
    int n = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (p && p->state != PS_DEAD && p->transport == TRANSPORT_UTP)
            n++;
    }
    return n;
}

static int count_unchoked_tcp(const torrent_t *t) {
    int n = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (p && p->state == PS_ACTIVE && !p->am_choked &&
            p->transport == TRANSPORT_TCP)
            n++;
    }
    return n;
}

/* Unified dial-failure fallback across both axes (crypto × transport). Inputs
   are captured from the peer before it is destroyed. Precedence:
     1. MSE refused mid-handshake (mse_hs) → retry plaintext on the SAME
        transport — the peer likely just does not speak encryption.
     2. Early TCP dial failure (can_utp) → retry over μTP+MSE — reaches the
        μTP-only / CGNAT / DPI-reset peers TCP cannot.
     3. Otherwise → blocklist.
   Each branch flips a queue flag (no_mse or use_utp), so the ladder is bounded
   TCP+MSE → TCP-plaintext / μTP+MSE → μTP-plaintext → blocklist. */
static void handle_dial_failure(torrent_t *t, uint32_t ip, uint16_t port,
                                int mse_hs, int can_utp, uint8_t use_utp,
                                uint64_t now) {
    if (mse_hs && queue_insert(t, ip, port, 1, /*no_mse*/1, use_utp))
        return;
    if (can_utp) {
        request_holepunch(t, ip, port, now);
        if (requeue_utp(t, ip, port)) return;
    }
    blocklist_add(t, ip, port, now);
}

/* ---- connect next peer from queue ----
   Returns 1 if a queue entry was consumed (whether or not the connect
   succeeded), 0 when there is nothing to do (slots full or queue empty) so the
   burst caller can stop. */
static int try_connect(torrent_t *t) {
    if (t->num_peers >= MAX_ACTIVE_PEERS) return 0;
    uint32_t ip; uint16_t port; uint8_t no_mse = 0, use_utp = 0;

    int utp_allowed = count_utp_peers(t) < MAX_UTP_PEERS;
    int utp_front_hp = 0;
    if (t->utp_qsize > 0) {
        const struct peer_addr *front = &t->utp_queue[t->utp_qhead];
        utp_front_hp = holepunch_pending(t, front->ip, front->port, now_ms());
    }

    if (t->utp_qsize > 0 && utp_front_hp && (utp_allowed || t->upload_only)) {
        queue_pop_utp(t, &ip, &port, &no_mse);
        use_utp = 1;
    } else if (t->qsize > 0 &&
               !(utp_allowed && t->utp_qsize > 0 && ((t->connect_rr++ & 3u) == 3u))) {
        queue_pop_tcp(t, &ip, &port, &no_mse);
        use_utp = 0;
    } else if (utp_allowed && t->utp_qsize > 0) {
        queue_pop_utp(t, &ip, &port, &no_mse);
        use_utp = 1;
    } else if (t->qsize > 0) {
        queue_pop_tcp(t, &ip, &port, &no_mse);
        use_utp = 0;
    } else {
        return 0;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ip;
    addr.sin_port = port;

    peer_ctx_t ctx; fill_ctx(t, &ctx);
    peer_t *p;

    if (use_utp) {
        /* μTP-fallback dial. If μTP is unavailable the endpoint has already
           exhausted TCP, so blocklist rather than loop back to TCP. */
        if (!t->utp) {
            blocklist_add(t, ip, port, now_ms());
            return 1;
        }
        struct UTPSocket *us = utp_create_socket(t->utp);
        if (!us) {
            blocklist_add(t, ip, port, now_ms());
            return 1;
        }
        p = peer_create_utp(us, addr, &ctx);
        if (!p) {
            utp_close(us);
            blocklist_add(t, ip, port, now_ms());
            return 1;
        }
        /* Bind the peer before connecting so the first callback resolves it. */
        utp_set_userdata(us, p);
        utp_connect(us, (struct sockaddr*)&addr, sizeof(addr));
    } else {
        socket_t fd = net_tcp_connect(&addr);
        if (fd == INVALID_SOCK) {
            /* Local dial setup failed outright — try μTP before giving up. */
            if (!requeue_utp(t, ip, port))
                blocklist_add(t, ip, port, now_ms());
            return 1;
        }
        p = peer_create(fd, addr, &ctx);
        if (!p) {
            net_close(fd);
            blocklist_add(t, ip, port, now_ms());
            return 1;
        }
    }

    p->dl_rate_bps = PIPELINE_BOOTSTRAP_BPS;
    if (no_mse)
        p->mse_enabled = 0; /* plaintext fallback retry after MSE was refused */

    /* Find free slot */
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        if (!t->peers[i]) {
            t->peers[i] = p;
            t->num_peers++;
            /* No per-dial log: the burst dialer fires up to 16 dials every
               50 ms, and failures/timeouts are already logged. */
            return 1;
        }
    }
    blocklist_add(t, ip, port, now_ms());
    peer_destroy(p);
    return 1;
}

/* ---- schedule block requests ---- */
static uint32_t peer_pipeline_limit(const torrent_t *t, const peer_t *p) {
    /* Bandwidth-delay heuristic (PERF_PLAN 5.2): size the in-flight window to
       ~PIPELINE_TARGET_MS of the peer's measured download rate, so a fast peer
       gets a deep queue up to the ceiling while a slow peer holds only what it
       can service. Replaces the flat per-peer constant that pinned every peer
       at request_pipeline_limit regardless of speed. */
    /* Zero-delivery peers stay on a probe window until the first block
       arrives, no matter what the bootstrap rate says. */
    if (!p->last_piece_ms)
        return BOOTSTRAP_PIPELINE;
    uint64_t want = p->dl_rate_bps * PIPELINE_TARGET_MS / 1000 / BLOCK_SIZE;
    uint32_t ceiling = t->request_pipeline_limit; /* per-peer max in flight */
    if (want > ceiling)
        want = ceiling;
    /* Back off geometrically for peers that keep timing out. */
    uint32_t shifts = p->timeout_strikes > 2 ? 2 : p->timeout_strikes;
    want >>= shifts;
    return want < MIN_REQUEST_PIPELINE ? MIN_REQUEST_PIPELINE : (uint32_t)want;
}

static int peer_has_piece(const peer_t *peer, uint32_t piece) {
    return peer && piece / 8 < peer->bf_bytes &&
           bf_has(peer->bitfield, piece);
}

static int peer_has_request(const peer_t *peer, uint32_t piece,
                            uint32_t offset) {
    for (int i = 0; peer && i < peer->pipeline_len; ++i) {
        if (peer->pipeline[i].index == (int)piece &&
            peer->pipeline[i].offset == (int)offset)
            return 1;
    }
    return 0;
}

static void schedule_requests(torrent_t *t, peer_t *p, uint64_t now) {
    if (p->am_choked || p->state != PS_ACTIVE ||
        p->request_cooldown_until_ms > now)
        return;
    uint32_t limit = peer_pipeline_limit(t, p);
    uint32_t stalled = (uint32_t)-1;
    uint32_t exclude = UINT32_MAX;
    /* While any TCP peer is unchoked, keep μTP off the sequential head so
       LEDBAT cannot hold last blocks of a 16 MiB piece. μTP still fills the
       lookahead tail; if TCP goes silent, exclude stays unset. */
    if (p->transport == TRANSPORT_UTP && count_unchoked_tcp(t) > 0) {
        uint32_t head = piece_mgr_head_piece(t->pm);
        if (head != UINT32_MAX)
            exclude = head;
    }
    peer_cork(p);
    while ((uint32_t)p->pipeline_len < limit) {
        uint32_t pidx = piece_mgr_pick_excluding(
            t->pm, p->bitfield, p->bf_bytes, exclude);
        if (pidx == (uint32_t)-1) break;
        if (pidx == stalled) break;
        piece_mgr_mark_pending(t->pm, pidx);

        piece_slot_t *sl = &t->pm->slots[pidx];
        int64_t plen = piece_len(t->pm, pidx);
        uint32_t nb   = sl->num_blocks;
        int queued = 0;

        uint32_t b = sl->first_requestable_block;
        for (; b < nb && (uint32_t)p->pipeline_len < limit; b++) {
            /* Skip blocks already received or requested by any peer */
            if (piece_mgr_has_block(t->pm, pidx, b)) continue;
            if (piece_mgr_block_requested(t->pm, pidx, b)) continue;
            uint32_t off  = b * BLOCK_SIZE;
            uint32_t blen = ((int64_t)off + BLOCK_SIZE <= plen)
                            ? BLOCK_SIZE : (uint32_t)(plen - off);
            if (peer_request_block(p, pidx, off, blen)) {
                piece_mgr_mark_block_requested(t->pm, pidx, b);
                queued++;
            } else {
                break;
            }
        }
        if (b > sl->first_requestable_block)
            sl->first_requestable_block = b;
        if (!queued) {
            stalled = pidx;
            continue;
        }
        stalled = (uint32_t)-1;
    }
    peer_uncork(p);
}

static void schedule_all_peers(torrent_t *t, uint64_t now) {
    uint32_t start = t->schedule_cursor++ % MAX_ACTIVE_PEERS;
    for (uint32_t n = 0; n < MAX_ACTIVE_PEERS; ++n) {
        uint32_t index = (start + n) % MAX_ACTIVE_PEERS;
        peer_t *peer = t->peers[index];
        if (peer)
            schedule_requests(t, peer, now);
    }
}

static uint32_t current_head_piece(const torrent_t *t) {
    return piece_mgr_head_piece(t->pm);
}

static int hedge_peer_better(const peer_t *peer, const peer_t *best) {
    if (!best)
        return 1;
    if (peer->timeout_strikes != best->timeout_strikes)
        return peer->timeout_strikes < best->timeout_strikes;
    if (peer->last_piece_ms != best->last_piece_ms)
        return peer->last_piece_ms > best->last_piece_ms;
    return peer->pipeline_len < best->pipeline_len;
}

static peer_t *pick_hedge_peer(torrent_t *t, const peer_t *primary,
                               uint32_t piece, uint32_t offset,
                               uint64_t now) {
    peer_t *best_tcp = NULL;
    peer_t *best_other = NULL;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *peer = t->peers[i];
        if (!peer || peer == primary || peer->state != PS_ACTIVE ||
            peer->am_choked || peer->request_cooldown_until_ms > now ||
            !peer_has_piece(peer, piece) ||
            peer_has_request(peer, piece, offset) ||
            (uint32_t)peer->pipeline_len >= peer_pipeline_limit(t, peer))
            continue;
        if (peer->transport == TRANSPORT_TCP) {
            if (hedge_peer_better(peer, best_tcp))
                best_tcp = peer;
        } else if (hedge_peer_better(peer, best_other)) {
            best_other = peer;
        }
    }
    return best_tcp ? best_tcp : best_other;
}

static uint32_t head_blocks_remaining(const piece_mgr_t *pm, uint32_t head) {
    if (!pm || head >= pm->num_pieces)
        return 0;
    const piece_slot_t *sl = &pm->slots[head];
    if (!sl->num_blocks || sl->num_blocks_done >= sl->num_blocks)
        return 0;
    return sl->num_blocks - sl->num_blocks_done;
}

static int head_in_endgame(uint32_t remaining) {
    return remaining > 0 && remaining <= HEDGE_ENDGAME_REMAINING;
}

/* PERF_PLAN 5.1: hedge threshold derived from the swarm's measured block
   latency — median of per-peer latency EMAs times HEDGE_LATENCY_MULT, clamped
   to [HEDGE_ADAPTIVE_MIN_MS, hedge_after_ms]. */
static uint32_t adaptive_hedge_after_ms(const torrent_t *t) {
    uint32_t latencies[MAX_ACTIVE_PEERS];
    uint32_t count = 0;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        const peer_t *peer = t->peers[i];
        if (peer && peer->state == PS_ACTIVE && peer->block_lat_ema_ms)
            latencies[count++] = peer->block_lat_ema_ms;
    }
    if (count < HEDGE_MIN_LATENCY_PEERS)
        return t->hedge_after_ms;
    /* Insertion sort — count <= MAX_ACTIVE_PEERS, runs at most 1/HEDGE_INTERVAL. */
    for (uint32_t i = 1; i < count; ++i) {
        uint32_t value = latencies[i];
        uint32_t j = i;
        while (j > 0 && latencies[j - 1] > value) {
            latencies[j] = latencies[j - 1];
            j--;
        }
        latencies[j] = value;
    }
    uint64_t threshold = (uint64_t)latencies[count / 2] * HEDGE_LATENCY_MULT;
    if (threshold < HEDGE_ADAPTIVE_MIN_MS)
        threshold = HEDGE_ADAPTIVE_MIN_MS;
    if (threshold > t->hedge_after_ms)
        threshold = t->hedge_after_ms;
    return (uint32_t)threshold;
}

static uint32_t hedge_after_ms_for(const torrent_t *t, int endgame) {
    uint32_t adaptive = adaptive_hedge_after_ms(t);
    if (!endgame)
        return adaptive;
    return adaptive < HEDGE_ENDGAME_AFTER_MS ? adaptive
                                             : HEDGE_ENDGAME_AFTER_MS;
}

static void schedule_hedged_requests(torrent_t *t, uint64_t now) {
    if (!t->hedge_after_ms)
        return;
    if (t->last_hedge_ms <= now &&
        now - t->last_hedge_ms < HEDGE_INTERVAL_MS)
        return;
    t->last_hedge_ms = now;
    uint32_t head = current_head_piece(t);
    if (head == UINT32_MAX)
        return;
    uint32_t remaining = head_blocks_remaining(t->pm, head);
    int endgame = head_in_endgame(remaining);
    uint32_t hedge_after_ms = hedge_after_ms_for(t, endgame);
    t->hedge_effective_ms = hedge_after_ms;
    uint32_t wanted = endgame ? HEDGE_ENDGAME_COPIES : 2;
    uint32_t tick_cap = endgame ? MAX_ENDGAME_HEDGES_PER_TICK
                                : MAX_HEDGES_PER_TICK;

    uint32_t outstanding = 0;
    piece_slot_t *headSlot = &t->pm->slots[head];
    for (uint32_t block = 0; block < headSlot->num_blocks; ++block) {
        if (piece_mgr_block_request_count(t->pm, head, block) > 1)
            outstanding++;
    }
    if (outstanding >= MAX_HEDGED_BLOCKS)
        return;
    uint32_t budget = MAX_HEDGED_BLOCKS - outstanding;
    if (budget > tick_cap)
        budget = tick_cap;
    uint32_t hedged = 0;
    uint8_t corked[MAX_ACTIVE_PEERS] = {0};
    for (int i = 0; i < MAX_ACTIVE_PEERS && hedged < budget; ++i) {
        peer_t *primary = t->peers[i];
        if (!primary || primary->state != PS_ACTIVE)
            continue;
        /* If this peer is actively delivering pieces at a healthy rate, allow
         * its queued pipeline time to drain before duplicating requests. */
        uint64_t peer_grace_ms = hedge_after_ms;
        if (!endgame && primary->dl_rate_bps > 0 &&
            primary->last_piece_ms > 0 && primary->last_piece_ms <= now &&
            (now - primary->last_piece_ms) < hedge_after_ms) {
            uint64_t drain_ms = ((uint64_t)primary->pipeline_len * BLOCK_SIZE * 1000ULL) /
                                primary->dl_rate_bps;
            uint64_t on_schedule_ms = drain_ms + (drain_ms / 2) + 500ULL;
            if (on_schedule_ms > peer_grace_ms)
                peer_grace_ms = on_schedule_ms;
        }
        for (int j = 0; j < primary->pipeline_len && hedged < budget; ++j) {
            block_req_t request = primary->pipeline[j];
            if (request.index != (int)head || request.offset < 0 ||
                request.requested_ms > now ||
                now - request.requested_ms < peer_grace_ms)
                continue;
            uint32_t block = (uint32_t)request.offset / BLOCK_SIZE;
            if (piece_mgr_has_block(t->pm, head, block))
                continue;
            while (hedged < budget &&
                   piece_mgr_block_request_count(t->pm, head, block) <
                       wanted) {
                peer_t *candidate = pick_hedge_peer(
                    t, primary, head, (uint32_t)request.offset, now);
                if (!candidate)
                    break;
                for (int k = 0; k < MAX_ACTIVE_PEERS; ++k) {
                    if (t->peers[k] == candidate) {
                        if (!corked[k]) {
                            peer_cork(candidate);
                            corked[k] = 1;
                        }
                        break;
                    }
                }
                if (!peer_request_block(candidate, head,
                                        (uint32_t)request.offset,
                                        (uint32_t)request.length))
                    break;
                piece_mgr_mark_block_requested(t->pm, head, block);
                candidate->telemetry_hedged_requests++;
                t->telemetry_hedged_requests++;
                hedged++;
            }
        }
    }
    for (int k = 0; k < MAX_ACTIVE_PEERS; ++k)
        if (corked[k] && t->peers[k]) peer_uncork(t->peers[k]);
}

static int check_completion(torrent_t *t) {
    if (t->pm->num_done != t->pm->num_pieces) {
        if (t->final_verifying)
            piece_mgr_release_verify_buf(t->pm);
        t->final_verifying = 0;
        t->final_verify_index = 0;
        /* Downloading resumed after all — any later completion must go
           through the real final verification below. */
        t->startup_verified_all = 0;
        return 1;
    }

    /* Resume of an already-complete torrent: startup verification just read
       and hashed every piece from disk, so the final pass would produce the
       same answer at the cost of a second full disk scan. */
    if (t->startup_verified_all) {
        storage_finalize(t->store);
        return 0;
    }

    /* Fresh (or hash-scanned) download: every kept piece was SHA-1'd in RAM
       before the write. Flush stdio buffers and skip a second disk pass.
       Fast-resume bitfields were not hashed — those still need the pass. */
    if (!t->fast_resume_preset) {
        if (!storage_flush(t->store)) {
            log_msg("[torrent] final storage flush failed\n");
            return 1;
        }
        log_msg("[torrent] final verification skipped (live hashes)\n");
        storage_finalize(t->store);
        return 0;
    }

    if (!t->final_verifying) {
        if (!storage_flush(t->store)) {
            log_msg("[torrent] final storage flush failed\n");
            return 1;
        }
        t->final_verifying = 1;
        t->final_verify_index = 0;
        log_msg("[torrent] final verification started\n");
    }

    if (t->final_verify_index < t->pm->num_pieces) {
        uint32_t idx = t->final_verify_index;
        if (!piece_mgr_verify_piece(t->pm, idx)) {
            t->final_verifying = 0;
            t->final_verify_index = 0;
            piece_mgr_release_verify_buf(t->pm);
            return 1;
        }
        t->final_verify_index++;
        return 1;
    }

    piece_mgr_release_verify_buf(t->pm);
    storage_finalize(t->store);
    return 0;
}

/* ---- async tracker announce ---- */
static void announce_push_results(torrent_t *t, const uint8_t *compact,
                                  uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        uint32_t ip;
        uint16_t port;
        memcpy(&ip, compact + (size_t)i * 6, sizeof(ip));
        memcpy(&port, compact + (size_t)i * 6 + 4, sizeof(port));
        queue_push(t, ip, port);
    }
}

static int announce_cancelled(void *user) {
    return atomic_load(&((torrent_t*)user)->announce_stop);
}

static void *announce_worker(void *arg) {
    torrent_t *t = (torrent_t*)arg;
    /* mi/peer_id/listen_port are immutable for the torrent's life;
       downloaded/left were snapshotted before the thread was launched. */
    uint8_t compact[200*6];
    uint32_t n = tracker_announce_stats(
        &t->mi, t->peer_id, t->listen_port, t->announce_downloaded,
        t->announce_left, t->announce_uploaded, compact, 200, t->announce_event,
        announce_cancelled, t);
    pthread_mutex_lock(&t->announce_mutex);
    memcpy(t->announce_compact, compact, (size_t)n*6);
    t->announce_count = n;
    t->announce_done  = 1;
    pthread_mutex_unlock(&t->announce_mutex);
    return NULL;
}

static void torrent_announce_totals(const torrent_t *t, int64_t *downloaded,
                                    int64_t *left) {
    int64_t total = t->mi.total_length;
    int64_t done = t->pm ? (int64_t)t->pm->completed_bytes : 0;
    if (done < 0)
        done = 0;
    if (done > total)
        done = total;
    *downloaded = (int64_t)t->downloaded;
    if (t->upload_only || t->upload_enabled || t->defer_completed) {
        done = 0;
        for (uint32_t i = 0; i < t->pm->num_pieces; ++i)
            if (bf_has(t->pm->available_bf, i)) done += piece_len(t->pm, i);
    }
    *left = total - done;
    if (t->defer_completed && !t->install_committed && *left == 0 && total > 0)
        *left = 1;
}

/* Kick off an announce. No-op if one is already in flight. Falls back to a
   synchronous announce if threading is unavailable or spawn fails.
   event TRACKER_EVENT_NONE becomes STARTED on the first announce. */
static void announce_start(torrent_t *t, int64_t downloaded, int64_t left,
                           int event) {
    if (t->announce_active)
        return;
    t->announce_downloaded = downloaded;
    t->announce_uploaded   = (int64_t)t->uploaded;
    t->announce_left       = left;
    if (event == TRACKER_EVENT_NONE && !t->tracker_started_event_sent)
        event = TRACKER_EVENT_STARTED;
    if (event == TRACKER_EVENT_STARTED)
        t->tracker_started_event_sent = 1;
    if (event == TRACKER_EVENT_NONE && t->upload_only && left > 0)
        event = TRACKER_EVENT_PAUSED;
    t->announce_event = event;
    if (t->async_ok) {
        t->announce_done  = 0;
        t->announce_count = 0;
        if (pthread_create(&t->announce_thread, NULL, announce_worker, t) == 0) {
            t->announce_active = 1;
            return;
        }
        log_msg("[torrent] announce thread spawn failed, running inline\n");
    }
    uint8_t compact[200*6];
    uint32_t n = tracker_announce_stats(
        &t->mi, t->peer_id, t->listen_port, downloaded, left,
        t->announce_uploaded, compact, 200,
        t->announce_event, announce_cancelled, t);
    announce_push_results(t, compact, n);
    log_msg("[torrent] announce (sync): %u peers\n", n);
}

struct stopped_announce {
    char url[512];
    uint8_t info_hash[20];
    uint8_t peer_id[20];
    uint16_t listen_port;
    int64_t downloaded;
    int64_t uploaded;
    int64_t left;
};

static atomic_uint g_stopped_announces = 0;
static atomic_int  g_stopped_announce_cancel = 0;
static pthread_once_t g_stopped_atexit_once = PTHREAD_ONCE_INIT;

static int stopped_announce_cancelled(void *user) {
    (void)user;
    return atomic_load(&g_stopped_announce_cancel);
}

static void *stopped_announce_worker(void *arg) {
    struct stopped_announce *job = arg;
    uint8_t compact[6];
    tracker_announce_url_stats(
        job->url, job->info_hash, job->peer_id, job->listen_port,
        job->downloaded, job->left, job->uploaded, compact, 1, NULL,
        TRACKER_EVENT_STOPPED, stopped_announce_cancelled, NULL);
    free(job);
    atomic_fetch_sub(&g_stopped_announces, 1);
    return NULL;
}

void torrent_wait_stopped_announces(void) {
    atomic_store(&g_stopped_announce_cancel, 1);
    while (atomic_load(&g_stopped_announces) != 0) {
        struct timespec ts = {0, 1000000L}; /* 1 ms */
        nanosleep(&ts, NULL);
    }
    atomic_store(&g_stopped_announce_cancel, 0);
}

static void register_stopped_shutdown(void) {
    dht_engine_set_shutdown_hook(torrent_wait_stopped_announces);
    atexit(torrent_wait_stopped_announces);
}

/* Best-effort event=stopped: destroy must not wait on a dead tracker,
   but active workers are tracked so process shutdown can drain them before
   curl_global_cleanup()/socketExit(). */
static void announce_stopped_async(torrent_t *t) {
    if (t->mi.num_trackers == 0)
        return;
    if (atomic_load(&g_stopped_announce_cancel))
        return;
    struct stopped_announce *job = calloc(1, sizeof(*job));
    if (!job)
        return;
    snprintf(job->url, sizeof(job->url), "%s", t->mi.trackers[0]);
    memcpy(job->info_hash, t->mi.info_hash, 20);
    memcpy(job->peer_id, t->peer_id, 20);
    job->listen_port = t->listen_port;
    job->uploaded = (int64_t)t->uploaded;
    torrent_announce_totals(t, &job->downloaded, &job->left);
    pthread_once(&g_stopped_atexit_once, register_stopped_shutdown);
    atomic_fetch_add(&g_stopped_announces, 1);
    if (atomic_load(&g_stopped_announce_cancel)) {
        atomic_fetch_sub(&g_stopped_announces, 1);
        free(job);
        return;
    }
    pthread_t thread;
    if (pthread_create(&thread, NULL, stopped_announce_worker, job) != 0) {
        atomic_fetch_sub(&g_stopped_announces, 1);
        free(job);
        return;
    }
    pthread_detach(thread);
}

/* Drain a finished async announce into the peer queue. Called every tick. */
static void announce_collect(torrent_t *t) {
    if (!t->announce_active)
        return;
    pthread_mutex_lock(&t->announce_mutex);
    int done = t->announce_done;
    pthread_mutex_unlock(&t->announce_mutex);
    if (!done)
        return;
    pthread_join(t->announce_thread, NULL); /* publishes worker's writes */
    t->announce_active = 0;
    announce_push_results(t, t->announce_compact, t->announce_count);
    log_msg("[torrent] announce (async): %u peers\n", t->announce_count);
}

#ifdef __SWITCH__
/* UPnP discover + port mapping blocks ~2 s; run it once in the background at
   start so torrent_create_ex returns immediately. Joined in torrent_destroy. */
static void *upnp_worker(void *arg) {
    torrent_t *t = (torrent_t*)arg;
    int upnp_err = 0;
    struct UPNPDev *devlist = upnpDiscover(2000, NULL, NULL, 0, 0, 2, &upnp_err);
    if (devlist) {
        int ret = UPNP_GetValidIGD(devlist, &t->upnp_urls, &t->upnp_data,
                                   t->upnp_lanaddr, sizeof(t->upnp_lanaddr));
        if (ret == 1) {
            snprintf(t->upnp_port_str, sizeof(t->upnp_port_str), "%u",
                     (unsigned)t->listen_port);
            int r1 = UPNP_AddPortMapping(t->upnp_urls.controlURL,
                t->upnp_data.first.servicetype,
                t->upnp_port_str, t->upnp_port_str,
                t->upnp_lanaddr, "pipensx", "TCP", NULL, "0");
            int r2 = UPNP_AddPortMapping(t->upnp_urls.controlURL,
                t->upnp_data.first.servicetype,
                t->upnp_port_str, t->upnp_port_str,
                t->upnp_lanaddr, "pipensx", "UDP", NULL, "0");
            t->upnp_mapped = (r1 == UPNPCOMMAND_SUCCESS || r2 == UPNPCOMMAND_SUCCESS);
            log_msg("[upnp] port %u: TCP=%s UDP=%s\n", (unsigned)t->listen_port,
                    r1 == UPNPCOMMAND_SUCCESS ? "ok" : "fail",
                    r2 == UPNPCOMMAND_SUCCESS ? "ok" : "fail");
            if (t->upnp_mapped)
                t->upnp_urls_valid = 1;
            else
                FreeUPNPUrls(&t->upnp_urls);
        } else {
            if (ret > 0)
                FreeUPNPUrls(&t->upnp_urls);
            log_msg("[upnp] no IGD found (ret=%d)\n", ret);
        }
        freeUPNPDevlist(devlist);
    } else {
        log_msg("[upnp] discover failed (err=%d)\n", upnp_err);
    }
    return NULL;
}
#endif

/* ---- create ---- */

/* Sum of piece lengths lying entirely in skipped storage ranges. Storage
   configs are immutable for the torrent's life, so this is constant once the
   startup scan (or fast-resume preset) has pre-marked skipped pieces done. */
static void refresh_skipped_bytes(torrent_t *t) {
    uint64_t skipped = 0;
    const piece_mgr_t *pm = t->pm;
    for (uint32_t idx = 0; idx < pm->num_pieces; idx++) {
        int64_t plen = piece_len(pm, idx);
        int64_t abs_off = (int64_t)idx * pm->mi->piece_length;
        if (storage_range_skipped(pm->store, abs_off, (size_t)plen))
            skipped += (uint64_t)plen;
    }
    t->skipped_bytes = skipped;
}

torrent_t *torrent_create_ex(const metainfo_t *mi,
                             uint16_t listen_port,
                             const char *outdir,
                             const torrent_options_t *options) {
    torrent_t *t = (torrent_t*)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->listen_fd = INVALID_SOCK;
    t->utp_fd = INVALID_SOCK;
    memcpy(&t->mi, mi, sizeof(*mi));
    t->listen_port = listen_port;
    t->startup_verifying = 1;
    t->upload_enabled = options && options->upload_enabled;
    t->disable_mse = options && options->disable_mse;
    t->defer_completed = options && options->defer_completed;
    t->request_pipeline_limit = options && options->request_pipeline_limit
                              ? options->request_pipeline_limit
                              : MAX_PIPELINE;
    if (t->request_pipeline_limit > MAX_PIPELINE)
        t->request_pipeline_limit = MAX_PIPELINE;
    if (t->request_pipeline_limit < MIN_REQUEST_PIPELINE)
        t->request_pipeline_limit = MIN_REQUEST_PIPELINE;
    t->hedge_after_ms = (options && options->hedge_after_ms)
                      ? options->hedge_after_ms : DEFAULT_HEDGE_AFTER_MS;
    t->hedge_effective_ms = t->hedge_after_ms;
    if (options && options->telemetry_tag)
        snprintf(t->telemetry_tag, sizeof(t->telemetry_tag), "%s",
                 options->telemetry_tag);
    else
        snprintf(t->telemetry_tag, sizeof(t->telemetry_tag), "-");
    reset_telemetry_window(t, now_ms());

    pipensx_peer_prefix(t->peer_id);
    rand_bytes(t->peer_id + 8, 12);

    t->store = storage_open_ex(mi, outdir,
                               options ? options->files : NULL);
    if (!t->store) { free(t); return NULL; }

    t->pm = piece_mgr_create_ex(mi, t->store,
                                options ? options->strict_piece_order : 0,
                                options ? options->piece_order : NULL,
                                options ? options->piece_order_count : 0);
    if (!t->pm) { storage_close(t->store); free(t); return NULL; }
    t->pm->hash_result_cb = cb_hash_result;
    t->pm->hash_result_user = t;
    t->pm->verified_data_cb = cache_verified;
    t->pm->verified_data_user = t;
    if (t->upload_enabled && options->seed_cache_bytes)
        torrent_set_seed_cache_limit(t, options->seed_cache_bytes);
    if (options) {
        t->pm->request_allowed = options->request_allowed;
        t->pm->request_allowed_user = options->request_allowed_user;
        piece_mgr_set_strict_policy(t->pm,
                                    options->strict_order_lookahead,
                                    options->strict_fill_pending_first);
        if (options->max_inflight_pieces)
            piece_mgr_set_buf_limit(t->pm, options->max_inflight_pieces);
        if (options->have_bitfield &&
            options->have_bitfield_len == (mi->num_pieces + 7) / 8) {
            /* Fast resume: trust the bitfield saved at the last orderly
               teardown and skip the startup hash scan. startup_verified_all
               stays 0, so the final verification pass at completion still
               re-hashes everything. */
            piece_mgr_preset_have(t->pm, options->have_bitfield,
                                  options->have_bitfield_len);
            t->startup_verifying = 0;
            t->fast_resume_preset = t->pm->num_done > 0;
            log_msg("[torrent] fast-resume: %u/%u pieces preset\n",
                    t->pm->num_done, t->pm->num_pieces);
        }
    }

    refresh_skipped_bytes(t);

    t->listen_fd = net_tcp_listen(listen_port, LISTEN_BACKLOG);
    if (t->listen_fd == INVALID_SOCK) {
        t->listen_port = 0;
        log_msg("[torrent] TCP listen on %u failed; incoming disabled\n",
                (unsigned)listen_port);
    } else {
        if (listen_port == 0)
            t->listen_port = net_local_port(t->listen_fd);
        log_msg("[torrent] listening on TCP %u\n", (unsigned)t->listen_port);
    }

    /* DHT: attach to the shared engine; the announce carries this
       torrent's TCP listen port even though the DHT UDP port is shared. */
    t->dht = mi->is_private ? NULL : dht_attach(mi->info_hash, t->listen_port);

    /* Shared μTP transport for the TCP→μTP dial fallback. */
    t->utp_fd = INVALID_SOCK;
    utp_setup(t);

    t->async_ok = (pthread_mutex_init(&t->announce_mutex, NULL) == 0);
    if (!t->async_ok)
        log_msg("[torrent] announce mutex init failed, announces run inline\n");

#ifdef __SWITCH__
    /* UPnP port mapping — best-effort, one-shot in the background so it does
       not block startup. Joined in torrent_destroy. */
    if (pthread_create(&t->upnp_thread, NULL, upnp_worker, t) == 0)
        t->upnp_thread_active = 1;
    else
        log_msg("[upnp] worker spawn failed\n");
#endif

    /* Kick off the first tracker announce off-thread; peers are drained by
       announce_collect on an upcoming torrent_tick. */
    t->last_tracker_ms  = now_ms();
    t->speed_time_ms    = now_ms();
    t->last_health_ms   = t->speed_time_ms;
    {
        int64_t downloaded = 0, left = 0;
        torrent_announce_totals(t, &downloaded, &left);
        announce_start(t, downloaded, left, TRACKER_EVENT_NONE);
    }

    log_msg("[torrent] started: tracker announce dispatched\n");
    telemetry_log("torrent", t->telemetry_tag,
                  "event=start pieces=%u piece_bytes=%lld trackers=%u "
                  "tracker_peers=%u "
                  "request_limit=%u lookahead=%u pending_first=%d "
                  "hedge_after_ms=%u",
                  mi->num_pieces, (long long)mi->piece_length,
                  mi->num_trackers, 0u, t->request_pipeline_limit,
                  t->pm->strict_order_lookahead,
                  t->pm->strict_fill_pending_first, t->hedge_after_ms);
    return t;
}

torrent_t *torrent_create(const metainfo_t *mi,
                          uint16_t listen_port,
                          const char *outdir) {
    return torrent_create_ex(mi, listen_port, outdir, NULL);
}

void torrent_destroy(torrent_t *t) {
    if (!t) return;
    log_msg("[torrent] destroy begin\n");
    /* Join any in-flight announce before tearing down state it reads. Tell it
       to give up first: otherwise the join waits out CURLOPT_TIMEOUT for every
       remaining tracker in the list, and a pause on a torrent with dead
       trackers hangs the UI for as long as that takes. */
    if (t->announce_active) {
        atomic_store(&t->announce_stop, 1);
        pthread_join(t->announce_thread, NULL);
        t->announce_active = 0;
    }
    announce_stopped_async(t);
    if (t->async_ok) {
        pthread_mutex_destroy(&t->announce_mutex);
        t->async_ok = 0;
    }
#ifdef __SWITCH__
    /* Join the UPnP worker so upnp_mapped/urls are fully written before use. */
    if (t->upnp_thread_active) {
        pthread_join(t->upnp_thread, NULL);
        t->upnp_thread_active = 0;
    }
    if (t->upnp_mapped) {
        log_msg("[torrent] removing UPnP mapping\n");
        UPNP_DeletePortMapping(t->upnp_urls.controlURL,
            t->upnp_data.first.servicetype,
            t->upnp_port_str, "TCP", NULL);
        UPNP_DeletePortMapping(t->upnp_urls.controlURL,
            t->upnp_data.first.servicetype,
            t->upnp_port_str, "UDP", NULL);
        t->upnp_mapped = 0;
    }
    if (t->upnp_urls_valid) {
        FreeUPNPUrls(&t->upnp_urls);
        t->upnp_urls_valid = 0;
    }
#endif
    if (t->dht) {
        log_msg("[torrent] detaching DHT\n");
        dht_detach(t->dht);
        t->dht = NULL;
        log_msg("[torrent] DHT detached\n");
    }
    log_msg("[torrent] destroying peers\n");
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++)
        if (t->peers[i]) {
            peer_destroy(t->peers[i]);
            t->peers[i] = NULL;
        }
    log_msg("[torrent] peers destroyed\n");
    /* Tear down μTP after its peers: peer_destroy issued utp_close on each
       socket; utp_destroy force-frees whatever remains, then the UDP fd. */
    if (t->utp) {
        utp_destroy(t->utp);
        t->utp = NULL;
    }
    if (t->utp_fd != INVALID_SOCK) {
        net_close(t->utp_fd);
        t->utp_fd = INVALID_SOCK;
    }
    if (t->listen_fd != INVALID_SOCK) {
        net_close(t->listen_fd);
        t->listen_fd = INVALID_SOCK;
    }
    piece_mgr_destroy(t->pm);
    seed_cache_destroy(t->seed_cache);
    t->pm = NULL;
    log_msg("[torrent] piece manager destroyed\n");
    storage_close(t->store);
    t->store = NULL;
    log_msg("[torrent] storage closed\n");
    /* NOTE: t->mi is a shallow copy of the caller's metainfo_t — the caller
     * owns the heap members (piece_hashes, files) and must call metainfo_free()
     * on its own copy. Freeing here would cause a double-free on exit. */
    free(t);
    log_msg("[torrent] destroy complete\n");
}

/* Per-peer download-rate EMA feeds the adaptive request pipeline
   (PERF_PLAN 5.2). Sampled from the monotonic `downloaded` counter, so it
   needs no telemetry to be enabled. While the install gate curtails
   requests (rate_freeze, PERF_PLAN 7.2) a peer's low throughput says
   nothing about the peer: keep the EMA and discard the interval, so
   pipelines regain their pre-gate depth immediately on resume. The first
   interval after a lift is still refill (the gate re-anchored its edge and
   the pipelines are filling back up), so it is discarded too — sampling a
   half-empty pipeline would ratchet the EMA and the pipeline depth down on
   every throttle cycle until the swarm crawled to a stop (F1). */
static void sample_peer_rates(torrent_t *t, uint64_t elapsed_ms, uint64_t now) {
    int discard = 0;
    if (t->rate_freeze) {
        t->rate_resume_guard_ms = 0;
        discard = 1;
    } else if (t->rate_resume_guard_ms) {
        uint64_t consumed = elapsed_ms > t->rate_resume_guard_ms
                          ? t->rate_resume_guard_ms : elapsed_ms;
        t->rate_resume_guard_ms -= consumed;
        discard = 1;
    }
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (!p) continue;
        if (discard) {
            p->rate_last_downloaded = p->downloaded;
            continue;
        }
        uint64_t sample = (p->downloaded - p->rate_last_downloaded) * 1000 /
                          (elapsed_ms + 1);
        uint64_t next = ema_update(p->dl_rate_bps, sample);
        /* The EMA has a fixed point: pipeline is sized from the rate, so a
           peer whose window stays full can never measure faster than the
           window allows. When the window is the binding constraint — kept
           full, delivering, no strikes, no recent expiries, below the
           ceiling — grow the estimate multiplicatively so a healthy peer
           ramps instead of plateauing at its first measured rate. */
        uint32_t limit = peer_pipeline_limit(t, p);
        if (sample > 0 && p->timeout_strikes == 0 &&
            limit < t->request_pipeline_limit &&
            (uint32_t)p->pipeline_len * 4 >= limit * 3 &&
            (p->last_expiry_ms == 0 ||
             now - p->last_expiry_ms >= STRIKE_GRACE_MS)) {
            uint64_t grown = p->dl_rate_bps * 3 / 2;
            if (next < grown)
                next = grown;
        }
        p->dl_rate_bps = next;
        p->rate_last_downloaded = p->downloaded;
    }
}

/* Penalty for a peer whose requests just expired: strike + request
   cooldown (TIMEOUT_DISCONNECT_STRIKES then drops the peer). Skipped when
   the expiry says nothing about the peer: while the install gate curtails
   admission (rate_freeze) a drained pipeline times out on gate pacing, not
   peer health — punishing it here ratcheted slow-WiFi swarms into
   cooldown cycles and a dead download (F1). Same for a peer that is
   actively delivering: the expired requests were just queued too deep.
   Expired blocks always return to the pool either way; only the penalty
   is skipped.

   While the peer is already in an active cooldown (request_cooldown_until_ms > now),
   subsequent expiries belong to the same stalled in-flight pipeline window.
   We maintain the cooldown so no new requests are admitted while the stall
   persists, but avoid stacking multiple strikes for the same timeout episode
   (#95). */
static uint64_t request_expiry_penalty(torrent_t *t, peer_t *p, uint64_t now) {
    if (t->rate_freeze)
        return 0;
    if (p->last_piece_ms && p->last_piece_ms <= now &&
        now - p->last_piece_ms < STRIKE_GRACE_MS)
        return 0;
    if (p->request_cooldown_until_ms <= now && p->timeout_strikes != UINT32_MAX)
        p->timeout_strikes++;
    uint32_t strikes = p->timeout_strikes > 0 ? p->timeout_strikes : 1;
    uint64_t cooldown = TIMEOUT_COOLDOWN_BASE_MS *
                        (uint64_t)strikes;
    return cooldown > TIMEOUT_COOLDOWN_MAX_MS ? TIMEOUT_COOLDOWN_MAX_MS
                                              : cooldown;
}

int torrent_tick(torrent_t *t) {
    if (t->fatal_error)
        return -1;
    if (t->startup_verifying) {
        uint64_t verify_start = now_ms();
        while (t->startup_verify_index < t->pm->num_pieces) {
            piece_mgr_check_existing(t->pm, t->startup_verify_index);
            t->startup_verify_index++;
            if (now_ms() - verify_start >= STARTUP_VERIFY_BUDGET_MS)
                break;
        }
        if (t->startup_verify_index >= t->pm->num_pieces) {
            t->startup_verifying = 0;
            t->startup_verified_all =
                t->pm->num_done == t->pm->num_pieces;
            piece_mgr_release_verify_buf(t->pm);
            log_msg("[torrent] startup verification complete: %u/%u pieces\n",
                    t->pm->num_done, t->pm->num_pieces);
        }
    }

    /* Apply finished off-thread piece hashes (write + mark done) before the
       completion check so the last piece completes in the same tick. */
    piece_mgr_drain_hash_results(t->pm);
    if (t->upload_only && t->install_committed &&
        !t->tracker_completed_event_sent) {
        announce_collect(t);
        if (!t->announce_active) {
            int64_t downloaded, left;
            torrent_announce_totals(t, &downloaded, &left);
            announce_start(t, downloaded, left,
                left == 0 ? TRACKER_EVENT_COMPLETED : TRACKER_EVENT_NONE);
            t->tracker_completed_event_sent = 1;
        }
    }

    if (!t->upload_only && t->pm->num_done == t->pm->num_pieces) {
        int result = check_completion(t);
        if (result) return result;
        if (!t->defer_completed && !t->tracker_completed_event_sent) {
            announce_collect(t);
            if (t->announce_active)
                return 1;
            int64_t downloaded = 0, left = 0;
            torrent_announce_totals(t, &downloaded, &left);
            announce_start(t, downloaded, left,
                left == 0 ? TRACKER_EVENT_COMPLETED : TRACKER_EVENT_NONE);
            t->tracker_completed_event_sent = 1;
        }
        return result;
    }

    uint64_t now = now_ms();

    /* Speed update every 1 second */
    if (now - t->speed_time_ms >= 1000) {
        uint64_t elapsed_ms = now - t->speed_time_ms;
        uint64_t sample_bps = t->speed_bytes * 1000 / (elapsed_ms + 1);
        t->speed_bps      = ema_update(t->speed_bps, sample_bps);
        t->speed_bytes    = 0;
        sample_peer_rates(t, elapsed_ms, now);
        t->speed_time_ms  = now;
        t->upload_bps = (t->uploaded - t->last_uploaded) * 1000 / (elapsed_ms + 1);
        t->last_uploaded = t->uploaded;
        {
            uint32_t avail = 0;
            uint32_t full_bytes = t->pm->num_pieces / 8;
            for (uint32_t i = 0; i < full_bytes; ++i)
                avail += (uint32_t)__builtin_popcount((unsigned)t->pm->available_bf[i]);
            for (uint32_t i = full_bytes * 8; i < t->pm->num_pieces; ++i)
                if (bf_has(t->pm->available_bf, i)) ++avail;
            t->available_pieces = avail;
        }
        if (t->dht) {
            int good = 0, dubious = 0;
            dht_shared_nodes(&good, &dubious);
            t->dht_good    = (uint32_t)good;
            t->dht_dubious = (uint32_t)dubious;
        }
    }
    emit_telemetry(t, now);
    if (now - t->last_health_ms >= 10000) {
        int active = 0;
        int unchoked = 0;
        int inflight = 0;
        int utp_active = 0;
        int cooldown_peers = 0, penalized_peers = 0;
        int upload_interested = 0, upload_slots = 0, upload_queued = 0;
        int peer_seeders = 0, upload_candidates = 0, holepunch_peers = 0;
        uint64_t peer_upload_requests = 0, peer_upload_rejected = 0;
        for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
            peer_t *p = t->peers[i];
            if (!p || p->state != PS_ACTIVE)
                continue;
            active++;
            if (p->transport == TRANSPORT_UTP)
                utp_active++;
            if (!p->am_choked)
                unchoked++;
            inflight += p->pipeline_len;
            upload_interested += !!p->peer_interested;
            upload_slots += !p->peer_choked;
            holepunch_peers += p->holepunch_enabled && p->peer_ext_holepunch;
            upload_queued += (int)p->upload_count;
            int complete = 1, needs_available = 0;
            for (uint32_t byte = 0; byte < p->bf_bytes; ++byte) {
                uint8_t mask = 255;
                if (byte + 1 == p->bf_bytes && t->pm->num_pieces % 8)
                    mask = (uint8_t)(255u << (8 - t->pm->num_pieces % 8));
                if ((p->bitfield[byte] & mask) != mask) complete = 0;
                if (t->pm->available_bf[byte] & ~p->bitfield[byte] & mask)
                    needs_available = 1;
                if (!complete && needs_available) break;
            }
            peer_seeders += complete;
            upload_candidates += needs_available;
            peer_upload_requests += p->upload_requests;
            peer_upload_rejected += p->upload_rejected;
            if (p->request_cooldown_until_ms > now) cooldown_peers++;
            if (p->timeout_strikes > 0) penalized_peers++;
        }
        /* frozen/cooldown/penalized name the usual suspects behind a speed
           collapse to zero (F1): frozen=1 means the install request gate is
           pacing admission (throttle or emergency pause), high
           cooldown/penalized counts mean timeout strikes are starving the
           swarm — both visible in a plain QR log grep. */
        log_msg("[torrent] health active=%d utp=%d unchoked=%d inflight=%d "
                "expired=%u speed=%llu frozen=%d cooldown=%d penalized=%d "
                "upload_enabled=%d upload_interested=%d upload_slots=%d "
                "upload_queued=%d peer_upload_requests=%llu peer_upload_rejected=%llu "
                "uploaded=%llu available_pieces=%u peer_seeders=%d "
                "upload_candidates=%d holepunch_peers=%d\n",
                active, utp_active, unchoked, inflight, t->expired_requests,
                (unsigned long long)t->speed_bps, t->rate_freeze,
                cooldown_peers, penalized_peers, t->upload_enabled,
                upload_interested, upload_slots, upload_queued,
                (unsigned long long)peer_upload_requests,
                (unsigned long long)peer_upload_rejected,
                (unsigned long long)t->uploaded, t->available_pieces,
                peer_seeders, upload_candidates, holepunch_peers);
        t->expired_requests = 0;
        t->last_health_ms = now;
    }

    /* Drain DHT-found peers from this torrent's mailbox on the shared
       engine — a mutex-guarded memcpy, cheap enough for every tick.
       queue_push stays on this (the torrent's own) thread. */
    if (t->dht) {
        uint8_t found[32][6];
        int nfound = dht_session_poll(t->dht, found, 32);
        for (int i = 0; i < nfound; i++) {
            uint32_t ip_be;
            uint16_t port_be;
            memcpy(&ip_be, found[i], 4);
            memcpy(&port_be, found[i] + 4, 2);
            if (ip_be == 0 || ip_be == INADDR_NONE || ntohs(port_be) < 2)
                continue;
            queue_push(t, ip_be, port_be);
        }
    }

    /* μTP timers (LEDBAT congestion control, retransmit) run on their own
       cadence — they must fire regardless of whether any datagram arrived. */
    if (t->utp && now - t->last_utp_ms >= UTP_TIMEOUT_INTERVAL_MS) {
        utp_check_timeouts(t->utp);
        t->last_utp_ms = now;
    }

    /* Re-announce tracker off-thread. Drain a finished run, then start the
       next one if due and none is in flight — never block the event loop. */
    announce_collect(t);
    if (!t->announce_active) {
        uint64_t since = now - t->last_tracker_ms;
        int due = since >= TRACKER_REANNOUNCE_MS;
        /* Not yet due on the normal 30-min interval, but past the starved
           window: re-announce early if we are short on active peers. The
           starved-window gate both rate-limits the tracker and keeps this
           active-peer count off the per-tick hot path. */
        if (!due && since >= TRACKER_STARVED_REANNOUNCE_MS) {
            int active = 0;
            for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
                peer_t *p = t->peers[i];
                if (p && p->state == PS_ACTIVE &&
                    ++active >= TRACKER_STARVED_ACTIVE_PEERS)
                    break;
            }
            if (active < TRACKER_STARVED_ACTIVE_PEERS) {
                due = 1;
                log_msg("[torrent] peer-starved (active=%d), re-announcing "
                        "early\n", active);
            }
        }
        if (due) {
            int64_t downloaded = 0, left = 0;
            torrent_announce_totals(t, &downloaded, &left);
            announce_start(t, downloaded, left, TRACKER_EVENT_NONE);
            t->last_tracker_ms = now;
        }
    }

    /* Connect new peers — dial in a burst up to CONNECT_IN_FLIGHT sockets so a
       large announce is worked through in ~one pass instead of one peer per
       interval. Stops early when the queue drains or all slots are full. */
    if (t->upload_only &&
        (!t->last_seed_drop_ms ||
         (now >= t->last_seed_drop_ms &&
          now - t->last_seed_drop_ms >= SEED_DROP_INTERVAL_MS))) {
        drop_seed_only_peers(t, now);
        t->last_seed_drop_ms = now;
    }
    if (now - t->last_connect_ms >= CONNECT_INTERVAL_MS) {
        int budget = CONNECT_IN_FLIGHT - count_connecting(t);
        for (int k = 0; k < budget; k++) {
            if (!try_connect(t))
                break;
        }
        t->last_connect_ms = now;
    }

    /* Recover dead UDP/listen sockets after Switch Wi-Fi bounce or sleep. */
    if (t->utp && (t->utp_fd == INVALID_SOCK || t->utp_fd_dead))
        utp_recover_socket(t, now);
    if (t->listen_fd == INVALID_SOCK && t->listen_port)
        listen_recover_socket(t, now);

    /* Build poll set. The shared DHT engine polls its own socket on its
       own thread — no DHT fd here. */
    struct pollfd pfds[MAX_ACTIVE_PEERS + 2];
    int           pfd_peer[MAX_ACTIVE_PEERS + 2];
    int npfd = 0;

    /* μTP fd — one shared UDP socket for the whole libutp context. */
    int utp_pfd_idx = -1;
    if (t->utp && t->utp_fd != INVALID_SOCK) {
        pfds[npfd].fd      = t->utp_fd;
        pfds[npfd].events  = POLLIN;
        pfds[npfd].revents = 0;
        utp_pfd_idx = npfd++;
    }

    int listen_pfd_idx = -1;
    if (t->listen_fd != INVALID_SOCK) {
        pfds[npfd].fd      = t->listen_fd;
        pfds[npfd].events  = POLLIN;
        pfds[npfd].revents = 0;
        listen_pfd_idx = npfd++;
    }

    /* Peer fds — TCP only. μTP peers carry no pollable fd; libutp drives them
       through the shared context, so they must be excluded here (peer_recv
       would getsockopt/recv on an invalid fd). */
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (!p || p->state == PS_DEAD) continue;
        if (p->transport == TRANSPORT_UTP) continue;
        pfds[npfd].fd     = p->fd;
        pfds[npfd].events = POLLIN |
            ((p->state == PS_CONNECTING || p->sbuf_len > 0) ? POLLOUT : 0);
        pfds[npfd].revents = 0;
        pfd_peer[npfd] = i;
        npfd++;
    }

#ifdef __SWITCH__
    {
        /* Pace poll() on Horizon OS to at most ~500 Hz when no outgoing writes
         * are queued so trickle sockets do not saturate the bsd sysmodule. */
        int has_pending_tx = 0;
        for (int pi = 0; pi < npfd; pi++) {
            if (pfds[pi].events & POLLOUT) {
                has_pending_tx = 1;
                break;
            }
        }
        if (!has_pending_tx) {
            uint64_t cur_us = now_us();
            if (t->last_poll_us && cur_us > t->last_poll_us &&
                cur_us - t->last_poll_us < 2000ULL) {
                svcSleepThread((s64)(2000ULL - (cur_us - t->last_poll_us)) * 1000LL);
            }
            t->last_poll_us = now_us();
        }
    }
#endif
    int r = poll(pfds, npfd, 10);
    if (r < 0) return 1;

    /* μTP socket events: recover on POLLERR|POLLHUP|POLLNVAL instead of
       leaving t->utp_fd permanently dead after Switch network bounce. */
    if (utp_pfd_idx >= 0) {
        short rev = pfds[utp_pfd_idx].revents;
        if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
            log_msg("[utp] UDP socket error revents=0x%x, reopening\n",
                    (unsigned)rev);
            net_close(t->utp_fd);
            t->utp_fd = INVALID_SOCK;
            t->utp_fd_dead = 1;
            utp_recover_socket(t, now);
        } else if (rev & POLLIN) {
            utp_drain_socket(t);
        }
    }
    if (listen_pfd_idx >= 0) {
        short rev = pfds[listen_pfd_idx].revents;
        if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
            log_msg("[torrent] listen socket error revents=0x%x, will re-listen\n",
                    (unsigned)rev);
            net_close(t->listen_fd);
            t->listen_fd = INVALID_SOCK;
        } else if (rev & POLLIN) {
            try_accept(t);
        }
    }

    peer_ctx_t ctx; fill_ctx(t, &ctx);

    /* Peer events (TCP peers only; the non-peer prefix fds are handled above) */
    for (int pi = 0; pi < npfd; pi++) {
        if (pi == utp_pfd_idx || pi == listen_pfd_idx) continue;
        if (!(pfds[pi].revents & (POLLIN|POLLOUT|POLLERR|POLLHUP))) continue;
        int slot = pfd_peer[pi];
        peer_t *p = t->peers[slot];
        if (!p) continue;

        int err = 0;
        if (p->state != PS_CONNECTING && (pfds[pi].revents & POLLOUT) &&
            !peer_flush(p))
            err = -1;
        if (err == 0 &&
            (p->state == PS_CONNECTING ||
             (pfds[pi].revents & (POLLIN | POLLERR | POLLHUP))))
            err = peer_recv(p, &ctx, cb_block, cb_have, cb_peers, t);
        if (err < 0) {
            log_msg("[torrent] peer connection closed\n");
            uint32_t ip = p->addr.sin_addr.s_addr;
            uint16_t port = p->addr.sin_port;
            int mse_hs = (p->state == PS_MSE);
            int can_utp = should_retry_utp(t, p);
            uint8_t use_utp = (p->transport == TRANSPORT_UTP) ? 1 : 0;
            clear_peer_requests(t, p);
            peer_destroy(p);
            t->peers[slot] = NULL;
            t->num_peers--;
            handle_dial_failure(t, ip, port, mse_hs, can_utp, use_utp, now);
            continue;
        }
        release_choked_requests(t, p, now_ms());
    }

    /* Timeout sweep — separate pass after poll so last_recv_ms is fully updated */
    uint64_t now2 = now_ms();
    int run_expire = !t->last_expire_ms ||
                     (now2 >= t->last_expire_ms &&
                      now2 - t->last_expire_ms >= EXPIRE_INTERVAL_MS);
    if (run_expire)
        t->last_expire_ms = now2;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        peer_t *p = t->peers[i];
        if (!p) continue;
        /* Reclaim peers a libutp callback flagged dead (μTP error/EOF/destroy).
           Inline destruction from the callback is unsafe, so it deferred to
           here. Preserve dead_during_mse so μTP+MSE rejection/EOF triggers the
           μTP-plaintext fallback via handle_dial_failure(). */
        if (p->state == PS_DEAD) {
            uint32_t ip = p->addr.sin_addr.s_addr;
            uint16_t port = p->addr.sin_port;
            int mse_hs = p->dead_during_mse;
            uint8_t use_utp = (p->transport == TRANSPORT_UTP) ? 1 : 0;
            clear_peer_requests(t, p);
            peer_destroy(p);
            t->peers[i] = NULL;
            t->num_peers--;
            handle_dial_failure(t, ip, port, mse_hs, 0, use_utp, now2);
            continue;
        }
        /* Replace unreachable peers quickly so they do not occupy every slot. */
        if (p->state == PS_CONNECTING || p->state == PS_MSE ||
            p->state == PS_HANDSHAKE) {
            uint64_t dial_limit = p->state == PS_CONNECTING
                ? (p->transport == TRANSPORT_UTP
                       ? UTP_CONNECT_TIMEOUT_MS
                       : CONNECT_TIMEOUT_MS)
                : HANDSHAKE_TIMEOUT_MS;
            if (p->connect_time_ms <= now2 &&
                now2 - p->connect_time_ms > dial_limit) {
                log_msg("[torrent] peer connect/handshake timeout\n");
                uint32_t ip = p->addr.sin_addr.s_addr;
                uint16_t port = p->addr.sin_port;
                int mse_hs = (p->state == PS_MSE);
                int can_utp = should_retry_utp(t, p);
                uint8_t use_utp = (p->transport == TRANSPORT_UTP) ? 1 : 0;
                peer_destroy(p);
                t->peers[i] = NULL;
                t->num_peers--;
                handle_dial_failure(t, ip, port, mse_hs, can_utp, use_utp, now2);
            }
            continue;
        }
        if (p->state != PS_ACTIVE) continue;
        release_choked_requests(t, p, now2);
        /* Only evict a choking peer under slot pressure when replacement peers
           are waiting, measuring from choked_since_ms (not last_piece_ms).
           Never evict or 60s-blocklist a sole seeder when free peer slots
           remain (BUG-110). */
        if (!t->upload_only && p->am_choked &&
            t->num_peers >= (MAX_ACTIVE_PEERS * 3) / 4 &&
            (t->qsize > 0 || t->utp_qsize > 0)) {
            uint64_t choked_ref = p->choked_since_ms ? p->choked_since_ms
                                                     : p->connect_time_ms;
            if (choked_ref <= now2 && now2 - choked_ref >= PEER_CHOKE_GIVEUP_MS) {
                log_msg("[torrent] peer evicted: choking us %llums under slot pressure\n",
                        (unsigned long long)(now2 - choked_ref));
                if (p->downloaded == 0)
                    blocklist_add(t, p->addr.sin_addr.s_addr,
                                  p->addr.sin_port, now2);
                clear_peer_requests(t, p);
                peer_destroy(p);
                t->peers[i] = NULL;
                t->num_peers--;
                continue;
            }
        }
        if (run_expire && p->pipeline_len > 0) {
            uint64_t req_timeout = p->last_piece_ms ? REQUEST_TIMEOUT_MS
                                                    : FIRST_BLOCK_TIMEOUT_MS;
            int expired = peer_expire_requests(p, now2, req_timeout,
                                               clear_request, t);
            if (expired > 0) {
                t->expired_requests += (uint32_t)expired;
                t->telemetry_expired_requests += (uint32_t)expired;
                p->telemetry_expired_requests += (uint32_t)expired;
                uint64_t cooldown = request_expiry_penalty(t, p, now2);
                int graced = cooldown == 0;
                if (cooldown)
                    p->request_cooldown_until_ms = now2 + cooldown;
                telemetry_log("peer", t->telemetry_tag,
                    "event=request_timeout expired=%d strikes=%u "
                    "cooldown_ms=%llu pipeline=%d graced=%d",
                    expired, p->timeout_strikes,
                    (unsigned long long)cooldown, p->pipeline_len, graced);

                uint64_t progress_ms = p->last_piece_ms
                                     ? p->last_piece_ms : p->connect_time_ms;
                if (p->timeout_strikes >= TIMEOUT_DISCONNECT_STRIKES &&
                    progress_ms <= now2 &&
                    now2 - progress_ms >= TIMEOUT_DISCONNECT_IDLE_MS) {
                    log_msg("[torrent] peer dropped after %u request "
                            "timeout strikes\n", p->timeout_strikes);
                    blocklist_add(t, p->addr.sin_addr.s_addr,
                                  p->addr.sin_port, now2);
                    clear_peer_requests(t, p);
                    peer_destroy(p);
                    t->peers[i] = NULL;
                    t->num_peers--;
                    continue;
                }
            }
        }
        /* Guard against unsigned underflow: only check if last_recv_ms <= now2 */
        if (p->last_recv_ms <= now2 && now2 - p->last_recv_ms > PEER_TIMEOUT_MS) {
            log_msg("[torrent] peer timeout\n");
            blocklist_add(t, p->addr.sin_addr.s_addr,
                          p->addr.sin_port, now2);
            clear_peer_requests(t, p);
            peer_destroy(p);
            t->peers[i] = NULL;
            t->num_peers--;
        }
    }

    /* Hedging runs before refill so old critical blocks get first choice.
       Gated during startup verification: unchecked pieces look empty to the
       picker but may already be valid on disk. */
    upload_tick(t, now2);
    if (!t->startup_verifying && !t->upload_only) {
        schedule_hedged_requests(t, now2);
        schedule_all_peers(t, now2);
    }
    if (!t->startup_verifying) {
        send_keepalives(t, now2);
        flush_pex(t, now2);
    }

    return t->upload_only ? 1 : check_completion(t);
}

void torrent_enter_upload_only(torrent_t *t, int committed) {
    t->upload_only = 1;
    t->last_seed_drop_ms = 0;
    if (committed) t->install_committed = 1;
    t->speed_bps = 0;
    t->pm->request_allowed = NULL;
    t->pm->request_allowed_user = NULL;
    piece_mgr_enter_upload_only(t->pm);
    t->available_pieces = 0;
    for (uint32_t i = 0; i < t->pm->num_pieces; ++i)
        if (bf_has(t->pm->available_bf, i)) ++t->available_pieces;
    for (int i = 0; i < MAX_ACTIVE_PEERS; ++i) {
        peer_t *p = t->peers[i];
        if (!p) continue;
        peer_cork(p);
        while (p->pipeline_len) {
            block_req_t req = p->pipeline[p->pipeline_len - 1];
            if (!peer_cancel_block(p, (uint32_t)req.index, (uint32_t)req.offset,
                                   (uint32_t)req.length)) {
                clear_peer_requests(t, p);
                break;
            }
            clear_request(t, &req);
        }
        p->upload_only = 1;
        if (p->state == PS_ACTIVE) {
            peer_set_interested(p, 0);
            if (p->supports_ext) peer_send_ext_handshake(p, t->listen_port);
        }
        peer_uncork(p);
    }
}

const char *torrent_last_error(const torrent_t *t) {
    return t && t->error[0] ? t->error : "";
}

void torrent_set_strict_lookahead(torrent_t *t, uint32_t lookahead) {
    if (!t || !t->pm || !t->pm->strict_order || !lookahead)
        return;
    if (t->pm->strict_order_lookahead == lookahead)
        return;
    piece_mgr_set_strict_policy(t->pm, lookahead,
                                t->pm->strict_fill_pending_first);
}

void torrent_set_piece_buf_limit(torrent_t *t, uint32_t max_inflight) {
    if (!t || !t->pm)
        return;
    if (t->pm->max_inflight_pieces == max_inflight)
        return;
    piece_mgr_set_buf_limit(t->pm, max_inflight);
}

void torrent_set_rate_freeze(torrent_t *t, int freeze) {
    if (!t)
        return;
    freeze = freeze ? 1 : 0;
    if (t->rate_freeze != freeze) {
        log_msg("[torrent] peer rate sampling %s\n",
                freeze ? "frozen (request gate)" : "resumed");
        /* The first post-resume interval is pipeline refill, not peer
           throughput — discard it before sampling again (F1). */
        if (!freeze)
            t->rate_resume_guard_ms = RATE_FREEZE_RESUME_GUARD_MS;
    }
    t->rate_freeze = freeze;
}

uint32_t torrent_copy_have_bitfield(torrent_t *t, uint8_t *out,
                                    uint32_t out_len) {
    if (!t || !t->pm)
        return 0;
    uint32_t need = (t->pm->num_pieces + 7) / 8;
    if (!out)
        return t->startup_verifying ? 0 : need;
    /* Finish and apply in-flight background hashes so a verified piece is
       never dropped from the snapshot at pause/teardown. */
    piece_mgr_hash_flush(t->pm);
    if (t->startup_verifying)
        return 0;
    /* Best-effort durability for the pieces the bitfield claims we have.
       Not an fsync — enough that a pause+resume in the same session does not
       rediscover missing bytes that were still sitting in stdio buffers. */
    if (t->store)
        storage_flush(t->store);
    if (out_len < need)
        return 0;
    memcpy(out, t->pm->have_bf, need);
    return need;
}

void torrent_stat(const torrent_t *t, torrent_stat_t *s) {
    memset(s, 0, sizeof(*s));
    s->num_pieces_done = t->pm->num_done;
    s->num_pieces      = t->pm->num_pieces;
    s->num_peers       = (uint32_t)t->num_peers;
    for (int i = 0; i < MAX_ACTIVE_PEERS; i++) {
        if (t->peers[i] && t->peers[i]->state == PS_ACTIVE)
            s->num_active_peers++;
    }
    s->dht_good    = t->dht_good;
    s->dht_dubious = t->dht_dubious;
    s->downloaded = t->downloaded;
    s->uploaded = t->uploaded;
    s->upload_bps = t->upload_bps;
    if (t->seed_cache)
        s->seed_cache_bytes = (uint64_t)t->seed_cache->slots * t->seed_cache->piece_length;
    s->available_pieces = t->available_pieces;
    s->total_bytes = (uint64_t)t->mi.total_length;
    s->completed_bytes = t->pm->completed_bytes;
    s->skipped_bytes = t->skipped_bytes;
    s->speed_bps  = t->speed_bps;
    s->last_payload_ms = t->last_payload_ms;
    s->num_pieces_verified = t->startup_verifying
                           ? t->startup_verify_index
                           : t->final_verify_index;
    s->verifying = t->startup_verifying || t->final_verifying;
    s->complete = t->final_verifying &&
                  t->final_verify_index == t->pm->num_pieces &&
                  t->pm->num_done == t->pm->num_pieces;
}
