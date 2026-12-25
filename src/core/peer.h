#pragma once
#include "net.h"
#include "mse.h"
#include <stdint.h>
#include <stddef.h>

#define MAX_PIPELINE     256     /* one 4 MiB piece in flight per peer */
#define MAX_UPLOAD_QUEUE 256     /* incoming peer block requests without choking bursts */
#define MAX_PEERS        96
/* Disconnect after this many unsolicited / wrong-length PIECE frames. */
#define MAX_UNSOLICITED_PIECES 8
/* Remember recently expired/cancelled requests so their late PIECE frames
   are dropped without a strike. Sized to MAX_PIPELINE so a mass-expire of a
   full in-flight window still matches late answers (a 16-slot ring wrapped
   and disconnected the only peer). */
#define RECENT_DROPPED_REQUESTS MAX_PIPELINE
/* After we expire requests, unmatched PIECE is assumed late — not probing —
   for this long. Keep equal to REQUEST_TIMEOUT_MS in torrent.c. */
#define LATE_PIECE_GRACE_MS 15000
#define BT_HANDSHAKE_LEN 68
#define PEER_BUF_SIZE (4 + 1 + (1<<14) + 9)  /* enough for one piece msg */
#define PEER_RECV_INITIAL_SIZE (16 * 1024)        /* handshake / choked / upload-only */
#define PEER_RECV_BUFFER_SIZE  ((256 * 1024) + 4) /* max payload + length */
#define PEER_SBUF_INLINE_SIZE  (4 * 1024)         /* inline control/request send buf */
#define PEER_SBUF_MAX_SIZE     (64 * 1024)        /* max queued send buffer */

/* BT message IDs */
#define MSG_CHOKE        0
#define MSG_UNCHOKE      1
#define MSG_INTERESTED   2
#define MSG_NOT_INTEREST 3
#define MSG_HAVE         4
#define MSG_BITFIELD     5
#define MSG_REQUEST      6
#define MSG_PIECE        7
#define MSG_CANCEL       8
#define MSG_PORT         9
#define MSG_REJECT_REQUEST 16
#define MSG_EXTENDED    20

/* BEP10 extension IDs (local mapping) */
#define EXT_HANDSHAKE_ID  0
#define EXT_PEX_ID        1   /* we assign this to ut_pex */
#define EXT_HOLEPUNCH_ID  2

typedef enum {
    PS_CONNECTING = 0,
    PS_MSE,        /* MSE/PE encryption handshake in progress */
    PS_HANDSHAKE,
    PS_EXTENSION,
    PS_ACTIVE,
    PS_DEAD
} peer_state_t;

/* Peer transport (BEP-29). TCP dials directly; UTP peers are the μTP-fallback
   for TCP-unreachable (μTP-only / CGNAT / firewalled) peers, carried over the
   torrent's shared libutp context. The MSE/BT wire logic above is identical
   for both — μTP just delivers the same ordered byte stream. */
#define TRANSPORT_TCP 0
#define TRANSPORT_UTP 1

/* libutp socket, opaque here (real definition in vendor/libutp/utp.h). Kept as
   an incomplete type so peer.h need not pull the C++ library's headers. */
struct UTPSocket;

typedef struct {
    int          index;   /* piece */
    int          offset;  /* byte offset within piece */
    int          length;  /* block size */
    uint64_t     requested_ms;
} block_req_t;

typedef struct peer {
    socket_t     fd;             /* valid when transport==TRANSPORT_TCP */
    peer_state_t state;

    int              transport;  /* TRANSPORT_TCP | TRANSPORT_UTP */
    struct UTPSocket *us;        /* libutp socket when transport==TRANSPORT_UTP */

    struct sockaddr_in addr;

    /* Send/recv buffers. rbuf is a linear buffer with a read cursor: valid
       unprocessed bytes are rbuf[rbuf_head .. rbuf_len). Consuming a message
       advances rbuf_head instead of memmoving the tail to the front, so the
       common case costs no copy. The tail is compacted to the front only when
       it runs out of room (see peer_recv).
       rbuf starts small (PEER_RECV_INITIAL_SIZE) on first use and grows up to
       PEER_RECV_BUFFER_SIZE on unchoke in download mode or oversized frames.
       sbuf uses a small inline buffer for control/request traffic and lazily
       allocates sbuf_heap up to PEER_SBUF_MAX_SIZE for large bitfields/uploads. */
    uint8_t *rbuf;
    uint32_t rbuf_head;
    uint32_t rbuf_len;
    uint32_t rbuf_cap;
    int      rx_buf_enlarged;
    uint8_t  sbuf_inline[PEER_SBUF_INLINE_SIZE];
    uint8_t *sbuf_heap;
    uint32_t sbuf_cap;
    uint32_t sbuf_len;
    int      sbuf_corked;
    uint32_t upload_start, upload_end;
    block_req_t uploads[MAX_UPLOAD_QUEUE];
    uint32_t upload_count;
    uint32_t missing_uploads;
    uint64_t uploaded;
    uint64_t upload_requests, upload_rejected;
    uint64_t *uploaded_total;
    int supports_fast;
    int private_torrent;
    int upload_only;
    int remote_upload_only;

    /* BT state */
    int      am_choked;
    int      am_interested;
    int      peer_choked;
    int      peer_interested;

    uint8_t *bitfield;
    uint32_t bf_bytes;

    /* Pending requests */
    block_req_t pipeline[MAX_PIPELINE];
    int         pipeline_len;

    /* Ring of requests we retired ourselves (expire / CANCEL). A matching
       late PIECE is discarded without counting toward unsolicited strikes. */
    block_req_t recent_dropped[RECENT_DROPPED_REQUESTS];
    int         recent_dropped_next;
    int         recent_dropped_count;

    /* BEP10 extensions */
    int      ext_handshake_sent;
    uint8_t  peer_ext_pex;    /* peer's ut_pex extension ID */
    uint8_t  peer_ext_holepunch;
    int      holepunch_enabled;
    uint64_t last_holepunch_ms;
    int      supports_ext;    /* peer set extension bit */

    uint64_t connect_time_ms;
    uint64_t choked_since_ms;
    uint64_t last_recv_ms;
    uint64_t last_send_ms;
    uint64_t last_piece_ms;
    uint64_t downloaded;

    /* Incoming TCP (plaintext responder). Skip MSE and the TCP→μTP retry. */
    int      incoming;

    /* Request scheduler health (single-owner torrent thread). */
    uint64_t request_cooldown_until_ms;
    /* Download-rate estimate driving the adaptive request pipeline
       (PERF_PLAN 5.2). dl_rate_bps is an EMA of bytes/sec sampled once per
       second by the torrent loop from the cumulative `downloaded` counter;
       rate_last_downloaded is the previous sample's snapshot. */
    uint64_t dl_rate_bps;
    uint64_t rate_last_downloaded;
    /* EMA of block round-trip latency (request sent -> piece received), ms.
       Feeds the adaptive hedge threshold (PERF_PLAN 5.1). 0 until the first
       block arrives; never returns to 0 afterwards. */
    uint32_t block_lat_ema_ms;
    uint64_t telemetry_piece_bytes;
    uint32_t timeout_strikes;
    /* PIECE frames that did not match an outstanding request (index, offset,
       length). Excess disconnects the peer so a malicious sender cannot keep
       probing without cost. */
    uint32_t unsolicited_piece_strikes;
    /* Last time any of this peer's requests expired; gates window-binding
       growth in sample_peer_rates and the late-PIECE strike grace. */
    uint64_t last_expiry_ms;
    uint32_t telemetry_expired_requests;
    uint32_t telemetry_hedged_requests;
    uint32_t telemetry_cancelled_requests;
    uint32_t telemetry_released_requests;

    /* PEX data received (raw bencode, owned) */
    uint8_t *pex_buf;
    uint32_t pex_len;

    /* MSE/PE encryption. mse_enabled: attempt the encrypted handshake on
       connect. mse_active: handshake done, wrap all traffic in RC4.
       dead_during_mse: preserves PS_MSE across utp_mark_dead -> PS_DEAD so
       the tick reaper can trigger the μTP plaintext fallback. */
    int          mse_enabled;
    int          mse_active;
    int          dead_during_mse;
    mse_client_t mse;
} peer_t;

typedef struct {
    const uint8_t *info_hash;
    const uint8_t *peer_id;
    uint32_t       num_pieces;
    uint32_t       bf_bytes;   /* (num_pieces+7)/8 */
    const uint8_t *our_bf;    /* our currently readable (available) bitfield */
    const uint8_t *have_bf;   /* verified pieces (incl. evicted seed_cache pieces) */
    uint16_t       listen_port;
    int            use_mse;   /* attempt MSE/PE on outgoing connections */
    uint32_t       piece_length;
    uint64_t       total_length;
    int            private_torrent;
    int            upload_only;
    uint64_t      *uploaded_total;
    void (*on_holepunch)(void *user, peer_t *peer, uint8_t type,
                        uint32_t ip, uint16_t port, uint32_t error);
    void *holepunch_user;
    void (*on_pex)(void *user, peer_t *source, const uint8_t *compact,
                   const uint8_t *flags, uint32_t count);
    void *pex_user;
} peer_ctx_t;

/* Allocate/free a peer slot. peer_create opens a TCP peer around an already
   connecting socket; peer_create_utp wraps a libutp socket (fd is unused). */
peer_t *peer_create(socket_t fd, struct sockaddr_in addr,
                    const peer_ctx_t *ctx);
peer_t *peer_create_utp(struct UTPSocket *us, struct sockaddr_in addr,
                        const peer_ctx_t *ctx);
void    peer_destroy(peer_t *p);

/* Transport connect completed: advance PS_CONNECTING -> PS_HANDSHAKE and send
   our handshake. Shared by the TCP connect-complete path (peer_recv) and the
   μTP UTP_ON_CONNECT callback. Returns 0 on send failure (peer is dead). */
int peer_connected(peer_t *p, const peer_ctx_t *ctx);

/* callback signature bundle reused by peer_recv / peer_process */
typedef void (*peer_on_block_fn)(void *ud, uint32_t idx, uint32_t off,
                                 const uint8_t *data, uint32_t len);
typedef void (*peer_on_have_fn)(void *ud, uint32_t idx);
typedef void (*peer_on_peers_fn)(void *ud, const uint8_t *compact, uint32_t cnt);

/*
 * Called when a TCP socket is readable: drain the socket and dispatch messages.
 * Returns:
 *   0 = ok
 *  -1 = peer dead (close & destroy)
 */
int peer_recv(peer_t *p, const peer_ctx_t *ctx,
              peer_on_block_fn on_block, peer_on_have_fn on_have,
              peer_on_peers_fn on_peers, void *ud);

/*
 * Run the receive state machine over bytes already sitting in rbuf
 * (transport-agnostic core of peer_recv). The μTP read callback appends bytes
 * with peer_rbuf_append() and then calls this. Returns 0 ok, -1 dead.
 */
int peer_process(peer_t *p, const peer_ctx_t *ctx,
                 peer_on_block_fn on_block, peer_on_have_fn on_have,
                 peer_on_peers_fn on_peers, void *ud);

/*
 * Append transport-delivered bytes into rbuf (μTP ingest path). Compacts the
 * buffer as needed. Returns 0 on success, -1 if the receive buffer is full
 * (peer must be dropped). A short append (fewer than len bytes fit) also
 * returns -1: libutp is told our free space via UTP_GET_READ_BUFFER_SIZE, so
 * this should not happen, and dropping is the safe response if it does.
 */
int peer_rbuf_append(peer_t *p, const uint8_t *data, uint32_t len);

/* Free space remaining in rbuf, for UTP_GET_READ_BUFFER_SIZE flow control. */
uint32_t peer_rbuf_space(const peer_t *p);

/*
 * Send handshake immediately after connect.
 * Returns 0 on failure.
 */
int peer_send_handshake(peer_t *p, const peer_ctx_t *ctx);

/* Batch multiple outgoing messages into sbuf and flush once on uncork. */
void peer_cork(peer_t *p);
int peer_uncork(peer_t *p);

/*
 * Queue a block request.  Returns 0 if pipeline full.
 */
int peer_request_block(peer_t *p, uint32_t piece, uint32_t offset, uint32_t len);
int peer_cancel_block(peer_t *p, uint32_t piece, uint32_t offset, uint32_t len);

/* Drop requests a peer has not answered before the deadline. */
int peer_expire_requests(peer_t *p, uint64_t now, uint64_t timeout_ms,
                         void (*on_expired)(void*, const block_req_t*),
                         void *ud);

/* Flush any queued sends */
int peer_flush(peer_t *p);

/* Send bitfield */
int peer_send_bitfield(peer_t *p, const uint8_t *bf, uint32_t bf_bytes);

/* Send interested */
int peer_send_interested(peer_t *p);
int peer_set_interested(peer_t *p, int interested);
int peer_set_choked(peer_t *p, int choked);
int peer_upload(peer_t *p, const peer_ctx_t *ctx,
                int (*read_block)(void *, uint32_t, uint32_t, uint8_t *, uint32_t),
                void *user, uint32_t *budget);

/* Send HAVE for a newly verified piece */
int peer_send_have(peer_t *p, uint32_t index);

/* BT keepalive (length-prefixed empty message) */
int peer_send_keepalive(peer_t *p);

/* Send BEP10 extension handshake */
int peer_send_ext_handshake(peer_t *p, uint16_t listen_port);
int peer_send_holepunch(peer_t *p, uint8_t type, uint32_t ip,
                        uint16_t port, uint32_t error);

/* Send ut_pex (BEP11) with added peers list */
int peer_send_pex(peer_t *p, const uint8_t *compact6, uint32_t cnt);
