#include "peer.h"
#include "client_identity.h"
#include "bencode.h"
#include "util.h"
#include "utp.h"
/* bf_set/bf_has come from util.h */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

/* --- transport write ---
 * The single primitive that differs between TCP and μTP. Both are nonblocking
 * and may accept fewer bytes than offered (kernel socket buffer full / libutp
 * send window full); the caller queues the unsent tail in p->sbuf. Returns
 * bytes accepted (>= 0) or -1 on a hard error. */
static ssize_t transport_write(peer_t *p, const uint8_t *data, uint32_t len) {
    if (p->transport == TRANSPORT_UTP) {
        if (!p->us) return -1;
        return utp_write(p->us, (void*)(uintptr_t)data, len);
    }
    return net_send(p->fd, data, len);
}

static inline uint8_t *peer_sbuf_data(peer_t *p) {
    return p->sbuf_heap ? p->sbuf_heap : p->sbuf_inline;
}

static inline size_t peer_sbuf_cap(const peer_t *p) {
    return p->sbuf_heap ? (size_t)p->sbuf_cap : sizeof(p->sbuf_inline);
}

static int peer_sbuf_reserve(peer_t *p, size_t need) {
    if (need > PEER_SBUF_MAX_SIZE)
        return 0;
    if (need <= peer_sbuf_cap(p))
        return 1;
    size_t new_cap = p->sbuf_heap ? (size_t)p->sbuf_cap : (16u * 1024u);
    while (new_cap < need) {
        if (new_cap >= PEER_SBUF_MAX_SIZE / 2u) {
            new_cap = PEER_SBUF_MAX_SIZE;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap > PEER_SBUF_MAX_SIZE)
        new_cap = PEER_SBUF_MAX_SIZE;
    if (!p->sbuf_heap) {
        uint8_t *nb = (uint8_t*)malloc(new_cap);
        if (!nb) return 0;
        if (p->sbuf_len > 0)
            memcpy(nb, p->sbuf_inline, p->sbuf_len);
        p->sbuf_heap = nb;
        p->sbuf_cap = (uint32_t)new_cap;
    } else {
        uint8_t *nb = (uint8_t*)realloc(p->sbuf_heap, new_cap);
        if (!nb) return 0;
        p->sbuf_heap = nb;
        p->sbuf_cap = (uint32_t)new_cap;
    }
    return 1;
}

/* --- buffered send ---
 * Whatever the transport does not accept immediately is queued in p->sbuf and
 * drained by peer_flush() — on POLLOUT for TCP, on UTP_STATE_WRITABLE for μTP.
 * MSE encryption is layered above this by peer_send_raw. */
static int peer_send_plain(peer_t *p, const uint8_t *data, uint32_t len) {
    if (p->sbuf_len == 0 && !p->sbuf_corked && len > 0) {
        ssize_t n = transport_write(p, data, len);
        if (n < 0) return 0;
        data += (size_t)n;
        len  -= (uint32_t)n;
    }
    if (len == 0) return 1;
    if ((size_t)p->sbuf_len + len > PEER_SBUF_MAX_SIZE) {
        if (!peer_flush(p) || (size_t)p->sbuf_len + len > PEER_SBUF_MAX_SIZE) {
            log_msg("[peer] send queue overflow (%u+%u)\n", p->sbuf_len, len);
            return 0;
        }
    }
    if (!peer_sbuf_reserve(p, (size_t)p->sbuf_len + len)) {
        if (!peer_flush(p) || !peer_sbuf_reserve(p, (size_t)p->sbuf_len + len)) {
            log_msg("[peer] send queue alloc failed (%u+%u)\n", p->sbuf_len, len);
            return 0;
        }
    }
    memcpy(peer_sbuf_data(p) + p->sbuf_len, data, len);
    p->sbuf_len += len;
    return 1;
}

/* Once the MSE handshake completes, every byte we send is RC4-encrypted. The
   handshake bytes themselves go out before mse_active is set, so they are sent
   in the clear (the request's encrypted region is already ciphertext). */
static int peer_send_raw(peer_t *p, const uint8_t *data, uint32_t len) {
    if (len > 0)
        p->last_send_ms = now_ms();
    if (!p->mse_active || len == 0)
        return peer_send_plain(p, data, len);
    uint8_t enc[4096];
    while (len > 0) {
        uint32_t chunk = len > sizeof(enc) ? (uint32_t)sizeof(enc) : len;
        rc4_crypt(&p->mse.send_rc4, data, enc, chunk);
        if (!peer_send_plain(p, enc, chunk))
            return 0;
        data += chunk;
        len  -= chunk;
    }
    return 1;
}

int peer_flush(peer_t *p) {
    if (p->sbuf_len == 0) return 1;
    uint8_t *buf = peer_sbuf_data(p);
    ssize_t n = transport_write(p, buf, p->sbuf_len);
    if (n < 0) return 0;
    if (n > 0) {
        uint32_t sent = (uint32_t)n;
        if (p->upload_end) {
            uint32_t end = sent < p->upload_end ? sent : p->upload_end;
            if (end > p->upload_start) {
                uint32_t payload = end - p->upload_start;
                p->uploaded += payload;
                if (p->uploaded_total) *p->uploaded_total += payload;
            }
            p->upload_start = sent < p->upload_start ? p->upload_start - sent : 0;
            p->upload_end = sent < p->upload_end ? p->upload_end - sent : 0;
        }
        if (sent < p->sbuf_len) {
            memmove(buf, buf + sent, p->sbuf_len - sent);
            p->sbuf_len -= sent;
        } else {
            p->sbuf_len = 0;
            if (p->sbuf_heap && !p->sbuf_corked && !p->upload_only &&
                p->upload_count == 0) {
                free(p->sbuf_heap);
                p->sbuf_heap = NULL;
                p->sbuf_cap = 0;
            }
        }
    }
    return 1;
}

void peer_cork(peer_t *p) {
    p->sbuf_corked++;
}

int peer_uncork(peer_t *p) {
    if (p->sbuf_corked > 0)
        p->sbuf_corked--;
    if (p->sbuf_corked == 0 && p->sbuf_len > 0)
        return peer_flush(p);
    return 1;
}

/* --- message framing --- */
static int send_msg(peer_t *p, const uint8_t *payload, uint32_t plen) {
    uint8_t hdr[4];
    hdr[0] = (plen>>24)&0xFF;
    hdr[1] = (plen>>16)&0xFF;
    hdr[2] = (plen>> 8)&0xFF;
    hdr[3] = (plen    )&0xFF;
    /* Reserve room for the whole frame up front: several callers ignore
       failures, so a partially queued frame must never reach the wire. */
    if ((size_t)p->sbuf_len + 4 + plen > PEER_SBUF_MAX_SIZE) {
        if (!peer_flush(p) ||
            (size_t)p->sbuf_len + 4 + plen > PEER_SBUF_MAX_SIZE) {
            log_msg("[peer] send queue full, dropping frame (%u+%u)\n",
                    p->sbuf_len, 4 + plen);
            p->state = PS_DEAD;
            return 0;
        }
    }
    /* Queue header + payload together so a single send() syscall covers both. */
    peer_cork(p);
    int ok = peer_send_raw(p, hdr, 4);
    if (ok && plen > 0)
        ok = peer_send_raw(p, payload, plen);
    if (!peer_uncork(p))
        return 0;
    return ok;
}

static int send_byte_msg(peer_t *p, uint8_t id) {
    return send_msg(p, &id, 1);
}

/* --- handshake --- */
static void build_handshake(uint8_t hs[BT_HANDSHAKE_LEN], const peer_ctx_t *ctx) {
    hs[0] = 19;
    memcpy(hs+1, "BitTorrent protocol", 19);
    memset(hs+20, 0, 8);
    /* Set extension bit (byte 5, bit 4 from right = 0x10) and DHT bit (byte 7, bit 0) */
    hs[25] = 0x10;  /* extension protocol (BEP10) */
    hs[27] = (ctx->private_torrent ? 0 : 0x01) | 0x04;
    memcpy(hs+28, ctx->info_hash, 20);
    memcpy(hs+48, ctx->peer_id,   20);
}

int peer_send_handshake(peer_t *p, const peer_ctx_t *ctx) {
    uint8_t hs[BT_HANDSHAKE_LEN];
    build_handshake(hs, ctx);
    p->state = PS_HANDSHAKE;
    return peer_send_raw(p, hs, BT_HANDSHAKE_LEN);
}

/* --- allocate --- */
static peer_t *peer_alloc(struct sockaddr_in addr, const peer_ctx_t *ctx) {
    peer_t *p = (peer_t*)calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->fd       = INVALID_SOCK;
    p->addr     = addr;
    p->state    = PS_CONNECTING;
    p->am_choked    = 1;
    p->peer_choked  = 1;
    p->bf_bytes = ctx->bf_bytes;
    p->bitfield = (uint8_t*)calloc(1, ctx->bf_bytes);
    p->connect_time_ms = now_ms();
    p->choked_since_ms = p->connect_time_ms;
    p->last_recv_ms    = p->connect_time_ms;
    p->last_send_ms    = p->connect_time_ms;
    p->mse_enabled     = ctx->use_mse;
    p->private_torrent = ctx->private_torrent;
    p->upload_only = ctx->upload_only;
    p->holepunch_enabled = ctx->on_holepunch != NULL && !ctx->private_torrent;
    p->uploaded_total = ctx->uploaded_total;
    return p;
}

peer_t *peer_create(socket_t fd, struct sockaddr_in addr, const peer_ctx_t *ctx) {
    peer_t *p = peer_alloc(addr, ctx);
    if (!p) return NULL;
    p->transport = TRANSPORT_TCP;
    p->fd        = fd;
    return p;
}

peer_t *peer_create_utp(struct UTPSocket *us, struct sockaddr_in addr,
                        const peer_ctx_t *ctx) {
    peer_t *p = peer_alloc(addr, ctx);
    if (!p) return NULL;
    p->transport = TRANSPORT_UTP;
    p->us        = us;
    return p;
}

/* Grow rbuf up to PEER_RECV_BUFFER_SIZE on demand. Starts small
   (PEER_RECV_INITIAL_SIZE = 16 KiB) for handshake/choked/upload-only peers
   and expands to PEER_RECV_BUFFER_SIZE when unchoked in download mode or
   when an oversized frame (e.g., large bitfield) arrives. */
static int peer_rbuf_grow(peer_t *p, uint32_t min_cap) {
    if (min_cap > PEER_RECV_BUFFER_SIZE)
        return 0;
    if (p->rbuf && p->rbuf_cap >= min_cap)
        return 1;
    uint32_t target = p->rbuf_cap ? p->rbuf_cap : PEER_RECV_INITIAL_SIZE;
    while (target < min_cap) {
        if (target >= PEER_RECV_BUFFER_SIZE / 2u) {
            target = PEER_RECV_BUFFER_SIZE;
            break;
        }
        target *= 2u;
    }
    if (target > PEER_RECV_BUFFER_SIZE)
        target = PEER_RECV_BUFFER_SIZE;
    uint8_t *nb = (uint8_t*)realloc(p->rbuf, target);
    if (!nb) return 0;
    p->rbuf = nb;
    p->rbuf_cap = target;
    return 1;
}

static int peer_rbuf_ensure(peer_t *p) {
    if (p->rbuf && p->rbuf_cap > 0)
        return 1;
    return peer_rbuf_grow(p, PEER_RECV_INITIAL_SIZE);
}

void peer_destroy(peer_t *p) {
    if (!p) return;
    if (p->state == PS_ACTIVE || p->upload_requests || p->uploaded) {
        uint32_t ip = ntohl(p->addr.sin_addr.s_addr);
        log_msg("[seed] peer_closed ip=%u.%u.%u.%u port=%u incoming=%d "
                "transport=%d interested=%d choked=%d requests=%llu "
                "rejected=%llu queued=%u uploaded=%llu\n",
                ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                (unsigned)ntohs(p->addr.sin_port), p->incoming, p->transport,
                p->peer_interested, p->peer_choked,
                (unsigned long long)p->upload_requests,
                (unsigned long long)p->upload_rejected, p->upload_count,
                (unsigned long long)p->uploaded);
    }
    if (p->transport == TRANSPORT_UTP) {
        /* libutp owns the socket: detach our back-reference so no late callback
           touches this freed peer, then ask for a graceful close. The socket is
           released by libutp on UTP_STATE_DESTROYING (never freed here). If it
           already reached DESTROYING, torrent.c cleared p->us and we skip. */
        if (p->us) {
            utp_set_userdata(p->us, NULL);
            utp_close(p->us);
        }
    } else {
        net_close(p->fd);
    }
    free(p->rbuf);
    free(p->sbuf_heap);
    free(p->bitfield);
    free(p->pex_buf);
    free(p);
}

/* --- BEP10 extension handshake --- */
int peer_send_ext_handshake(peer_t *p, uint16_t listen_port) {
    uint8_t buf[256];
    size_t off = 0;
    buf[off++] = MSG_EXTENDED; /* 20 */
    buf[off++] = EXT_HANDSHAKE_ID; /* 0 = handshake */
    /* bencode dict */
    buf[off++] = 'd';
    /* m dict */
    off += snprintf((char*)buf+off, sizeof(buf)-off, "1:md");
    if (!p->private_torrent && p->holepunch_enabled)
        off += snprintf((char*)buf+off, sizeof(buf)-off, "12:ut_holepunchi%de", EXT_HOLEPUNCH_ID);
    if (!p->private_torrent)
        off += snprintf((char*)buf+off, sizeof(buf)-off, "6:ut_pexi%de", EXT_PEX_ID);
    buf[off++] = 'e'; /* end m */
    off += snprintf((char*)buf+off, sizeof(buf)-off, "1:pi%ue", (unsigned)listen_port);
    off += snprintf((char*)buf+off, sizeof(buf)-off, "11:upload_onlyi%de", p->upload_only);
    off += snprintf((char*)buf+off, sizeof(buf)-off, "1:v%zu:%s",
                    sizeof(PIPENSX_CLIENT_NAME) - 1, PIPENSX_CLIENT_NAME);
    buf[off++] = 'e'; /* end outer dict */
    int r = send_msg(p, buf, (uint32_t)off);
    p->ext_handshake_sent = 1;
    return r;
}

/* --- parse extension handshake --- */
static void parse_ext_handshake(peer_t *p, const uint8_t *data, uint32_t len) {
    const char *d = (const char*)data;
    const char *end = d + len;
    if (d >= end || *d != 'd') return;
    be_node_t upload_only;
    if (be_dict_get(d, end, "upload_only", 11, &upload_only) &&
        upload_only.type == BE_INT &&
        (upload_only.ival == 0 || upload_only.ival == 1))
        p->remote_upload_only = (int)upload_only.ival;

    be_node_t m_node;
    if (be_dict_get(d, end, "m", 1, &m_node) && m_node.type == BE_DICT) {
        be_node_t holepunch;
        if (be_dict_get(m_node.buf, m_node.buf + m_node.raw_len,
                        "ut_holepunch", 12, &holepunch) &&
            holepunch.type == BE_INT && holepunch.ival >= 0 && holepunch.ival <= 255)
            p->peer_ext_holepunch = (uint8_t)holepunch.ival;
        be_node_t pex_id;
        if (be_dict_get(m_node.buf, m_node.buf + m_node.raw_len, "ut_pex", 6, &pex_id)
            && pex_id.type == BE_INT) {
            p->peer_ext_pex = (uint8_t)pex_id.ival;
        }
    }
}

/* --- parse ut_pex --- */
static void parse_pex(peer_t *p, const peer_ctx_t *ctx, const uint8_t *data, uint32_t len,
                      void (*on_peers)(void *ud, const uint8_t *compact, uint32_t cnt),
                      void *ud) {
    const char *d = (const char*)data;
    const char *end = d + len;
    be_node_t added;
    if (be_dict_get(d, end, "added", 5, &added) && added.type == BE_STR) {
        uint32_t cnt = (uint32_t)(added.slen / 6);
        be_node_t flags;
        const uint8_t *flag_data = NULL;
        if (be_dict_get(d, end, "added.f", 7, &flags) && flags.type == BE_STR &&
            flags.slen == cnt) flag_data = (const uint8_t*)flags.sval;
        if (cnt > 0 && ctx->on_pex)
            ctx->on_pex(ctx->pex_user, p, (const uint8_t*)added.sval, flag_data, cnt);
        if (cnt > 0 && on_peers)
            on_peers(ud, (const uint8_t*)added.sval, cnt);
    }
}

/* --- send ut_pex --- */
int peer_send_pex(peer_t *p, const uint8_t *compact6, uint32_t cnt) {
    if (p->private_torrent || !p->peer_ext_pex || cnt == 0) return 1;
    /* Build extended msg: [MSG_EXTENDED][peer_ext_pex id][bencode] */
    uint8_t buf[512];
    if (!compact6 || cnt > sizeof(buf) / 7u) return 0;
    size_t off = 0;
    buf[off++] = MSG_EXTENDED;
    buf[off++] = p->peer_ext_pex;
    /* d5:added<6*cnt>:...7:added.f<cnt>:...e */
    size_t added_bytes = (size_t)cnt * 6u;
    int n = snprintf((char*)buf + off, sizeof(buf) - off, "d5:added%zu:", added_bytes);
    if (n < 0 || (size_t)n >= sizeof(buf) - off) return 0;
    off += (size_t)n;
    if (off + (size_t)cnt * 7u + 16u > sizeof(buf)) return 0;
    memcpy(buf + off, compact6, added_bytes);
    off += added_bytes;
    /* added.f — flags bytes, all 0 */
    n = snprintf((char*)buf + off, sizeof(buf) - off, "7:added.f%u:", cnt);
    if (n < 0 || (size_t)n >= sizeof(buf) - off) return 0;
    off += (size_t)n;
    if (off + (size_t)cnt + 1u > sizeof(buf)) return 0;
    memset(buf + off, 0, cnt);
    off += cnt;
    buf[off++] = 'e';
    return send_msg(p, buf, (uint32_t)off);
}

/* --- bitfield / interested --- */
int peer_send_bitfield(peer_t *p, const uint8_t *bf, uint32_t bf_bytes) {
    uint32_t plen = 1 + bf_bytes;
    if ((size_t)p->sbuf_len + 4 + plen > PEER_SBUF_MAX_SIZE) {
        if (!peer_flush(p) ||
            (size_t)p->sbuf_len + 4 + plen > PEER_SBUF_MAX_SIZE) {
            log_msg("[peer] send queue full, dropping bitfield (%u+%u)\n",
                    p->sbuf_len, 4 + plen);
            p->state = PS_DEAD;
            return 0;
        }
    }
    uint8_t hdr[5];
    hdr[0] = (plen >> 24) & 0xFF;
    hdr[1] = (plen >> 16) & 0xFF;
    hdr[2] = (plen >>  8) & 0xFF;
    hdr[3] = (plen      ) & 0xFF;
    hdr[4] = MSG_BITFIELD;
    peer_cork(p);
    int ok = peer_send_raw(p, hdr, 5);
    if (ok && bf_bytes > 0)
        ok = peer_send_raw(p, bf, bf_bytes);
    if (!peer_uncork(p))
        return 0;
    return ok;
}

int peer_send_interested(peer_t *p) {
    p->am_interested = 1;
    return send_byte_msg(p, MSG_INTERESTED);
}

int peer_set_interested(peer_t *p, int interested) {
    interested = !!interested;
    if (p->am_interested == interested) return 1;
    if (!send_byte_msg(p, interested ? MSG_INTERESTED : MSG_NOT_INTEREST)) return 0;
    p->am_interested = interested;
    return 1;
}

static int reject_upload(peer_t *p, uint32_t index, uint32_t offset, uint32_t length);

int peer_set_choked(peer_t *p, int choked) {
    choked = !!choked;
    if (p->peer_choked == choked) return 1;
    peer_cork(p);
    if (!send_byte_msg(p, choked ? MSG_CHOKE : MSG_UNCHOKE)) {
        peer_uncork(p);
        return 0;
    }
    p->peer_choked = choked;
    int ok = 1;
    if (choked) {
        if (p->supports_fast) {
            for (uint32_t i = 0; i < p->upload_count; ++i) {
                block_req_t *r = &p->uploads[i];
                if (!reject_upload(p, (uint32_t)r->index, (uint32_t)r->offset,
                                   (uint32_t)r->length)) {
                    ok = 0;
                    break;
                }
            }
        }
        p->upload_count = 0;
    }
    if (!peer_uncork(p)) return 0;
    return ok;
}

static uint32_t read_u32(const uint8_t *b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | b[3];
}

static void write_u32(uint8_t *b, uint32_t value) {
    b[0] = (uint8_t)(value >> 24); b[1] = (uint8_t)(value >> 16);
    b[2] = (uint8_t)(value >> 8); b[3] = (uint8_t)value;
}

int peer_send_holepunch(peer_t *p, uint8_t type, uint32_t ip,
                        uint16_t port, uint32_t error) {
    if (!p->holepunch_enabled || !p->peer_ext_holepunch ||
        p->private_torrent || type > 2 || (type != 2 && error)) return 0;
    uint8_t message[14] = {MSG_EXTENDED, p->peer_ext_holepunch, type, 0};
    memcpy(message + 4, &ip, 4);
    memcpy(message + 8, &port, 2);
    if (type == 2) write_u32(message + 10, error);
    return send_msg(p, message, type == 2 ? sizeof(message) : 10);
}

static int reject_upload(peer_t *p, uint32_t index, uint32_t offset, uint32_t length) {
    ++p->upload_rejected;
    if (!p->supports_fast)
        return peer_set_choked(p, 1) && peer_set_choked(p, 0);
    uint8_t msg[13] = {MSG_REJECT_REQUEST};
    write_u32(msg + 1, index); write_u32(msg + 5, offset); write_u32(msg + 9, length);
    return send_msg(p, msg, sizeof(msg));
}

int peer_upload(peer_t *p, const peer_ctx_t *ctx,
                int (*read_block)(void *, uint32_t, uint32_t, uint8_t *, uint32_t),
                void *user, uint32_t *budget) {
    if (p->peer_choked || !p->upload_count || p->upload_end || p->sbuf_len)
        return 1;
    block_req_t req = p->uploads[0];
    if ((uint32_t)req.length > *budget) return 1;
    memmove(p->uploads, p->uploads + 1, (--p->upload_count) * sizeof(req));
    uint32_t size = 13 + (uint32_t)req.length;
    if (!ctx->our_bf || !bf_has(ctx->our_bf, (uint32_t)req.index) ||
        !peer_sbuf_reserve(p, size))
        return reject_upload(p, (uint32_t)req.index, (uint32_t)req.offset,
                              (uint32_t)req.length);
    uint8_t *dst = peer_sbuf_data(p);
    if (!read_block(user, (uint32_t)req.index, (uint32_t)req.offset,
                    dst + 13, (uint32_t)req.length))
        return reject_upload(p, (uint32_t)req.index, (uint32_t)req.offset,
                              (uint32_t)req.length);
    write_u32(dst, 9 + (uint32_t)req.length);
    dst[4] = MSG_PIECE;
    write_u32(dst + 5, (uint32_t)req.index);
    write_u32(dst + 9, (uint32_t)req.offset);
    /* Own the frame before eviction; RC4 and control messages share one stream. */
    if (p->mse_active) rc4_crypt(&p->mse.send_rc4, dst, dst, size);
    p->sbuf_len = size;
    p->upload_start = 13;
    p->upload_end = size;
    p->last_send_ms = now_ms();
    *budget -= (uint32_t)req.length;
    return peer_flush(p);
}

int peer_send_have(peer_t *p, uint32_t index) {
    uint8_t buf[5];
    buf[0] = MSG_HAVE;
    buf[1] = (uint8_t)((index >> 24) & 0xFF);
    buf[2] = (uint8_t)((index >> 16) & 0xFF);
    buf[3] = (uint8_t)((index >> 8) & 0xFF);
    buf[4] = (uint8_t)(index & 0xFF);
    return send_msg(p, buf, sizeof(buf));
}

int peer_send_keepalive(peer_t *p) {
    return send_msg(p, NULL, 0);
}

/* --- request block --- */
int peer_request_block(peer_t *p, uint32_t piece, uint32_t offset, uint32_t len) {
    if (p->pipeline_len >= MAX_PIPELINE) return 0;
    uint8_t buf[13];
    buf[0] = MSG_REQUEST;
    buf[1] = (piece>>24)&0xFF; buf[2]=(piece>>16)&0xFF;
    buf[3] = (piece>> 8)&0xFF; buf[4]=(piece    )&0xFF;
    buf[5] = (offset>>24)&0xFF; buf[6]=(offset>>16)&0xFF;
    buf[7] = (offset>> 8)&0xFF; buf[8]=(offset    )&0xFF;
    buf[9] = (len>>24)&0xFF; buf[10]=(len>>16)&0xFF;
    buf[11]= (len>> 8)&0xFF; buf[12]=(len    )&0xFF;
    if (!send_msg(p, buf, 13)) return 0;
    block_req_t *req = &p->pipeline[p->pipeline_len++];
    req->index  = (int)piece;
    req->offset = (int)offset;
    req->length = (int)len;
    req->requested_ms = now_ms();
    return 1;
}

static void remember_dropped(peer_t *p, int index, int offset, int length) {
    int slot = p->recent_dropped_next % RECENT_DROPPED_REQUESTS;
    p->recent_dropped[slot].index = index;
    p->recent_dropped[slot].offset = offset;
    p->recent_dropped[slot].length = length;
    p->recent_dropped[slot].requested_ms = 0;
    p->recent_dropped_next++;
    if (p->recent_dropped_count < RECENT_DROPPED_REQUESTS)
        p->recent_dropped_count++;
}

static int was_recently_dropped(const peer_t *p, int index, int offset,
                                int length) {
    int n = p->recent_dropped_count;
    for (int i = 0; i < n; i++) {
        if (p->recent_dropped[i].index == index &&
            p->recent_dropped[i].offset == offset &&
            p->recent_dropped[i].length == length)
            return 1;
    }
    return 0;
}

int peer_expire_requests(peer_t *p, uint64_t now, uint64_t timeout_ms,
                         void (*on_expired)(void*, const block_req_t*),
                         void *ud) {
    int kept = 0;
    int expired = 0;
    for (int i = 0; i < p->pipeline_len; i++) {
        const block_req_t *slot = &p->pipeline[i];
        if (slot->requested_ms <= now &&
            now - slot->requested_ms >= timeout_ms) {
            block_req_t req = *slot;
            remember_dropped(p, req.index, req.offset, req.length);
            if (on_expired)
                on_expired(ud, &req);
            expired++;
            continue;
        }
        if (kept != i)
            p->pipeline[kept] = p->pipeline[i];
        kept++;
    }
    if (expired > 0) {
        p->pipeline_len = kept;
        p->last_expiry_ms = now;
    }
    return expired;
}

/* --- recv/dispatch --- */
static int process_handshake(peer_t *p, const peer_ctx_t *ctx) {
    if (p->rbuf_len - p->rbuf_head < BT_HANDSHAKE_LEN) return 0; /* wait */
    uint8_t *hs = p->rbuf + p->rbuf_head;
    if (hs[0] != 19 || memcmp(hs+1, "BitTorrent protocol", 19) != 0) {
        log_msg("[peer] bad handshake\n");
        return -1;
    }
    if (memcmp(hs+28, ctx->info_hash, 20) != 0) {
        log_msg("[peer] info_hash mismatch\n");
        return -1;
    }
    /* Check extension bit (byte 25 of reserved = hs[25], bit 4) */
    p->supports_ext = (hs[25] & 0x10) != 0;
    p->supports_fast = (hs[27] & 0x04) != 0;
    /* Consume handshake */
    p->rbuf_head += BT_HANDSHAKE_LEN;
    p->state = PS_ACTIVE;
    p->last_recv_ms = now_ms();
    log_msg("[peer] handshake ok ext=%d\n", p->supports_ext);
    return 1; /* keep processing */
}

/* Returns the removed request's requested_ms, or 0 if it was not found.
   Used by cancel: length is already known from the cancel call site. */
static uint64_t remove_pipeline(peer_t *p, int piece, int offset) {
    for (int i = 0; i < p->pipeline_len; i++) {
        if (p->pipeline[i].index == piece && p->pipeline[i].offset == offset) {
            uint64_t requested_ms = p->pipeline[i].requested_ms;
            p->pipeline[i] = p->pipeline[--p->pipeline_len];
            return requested_ms;
        }
    }
    return 0;
}

/* Exact pipeline admission for MSG_PIECE: index, offset, and length must
   match an outstanding request. Removes the entry in FIFO order so peers that
   reply sequentially hit slot 0 instead of scrambling the pipeline. */
static int take_pipeline_request(peer_t *p, int piece, int offset, int length,
                                 uint64_t *requested_ms) {
    for (int i = 0; i < p->pipeline_len; i++) {
        if (p->pipeline[i].index == piece &&
            p->pipeline[i].offset == offset &&
            p->pipeline[i].length == length) {
            *requested_ms = p->pipeline[i].requested_ms;
            p->pipeline_len--;
            if (i < p->pipeline_len) {
                memmove(&p->pipeline[i], &p->pipeline[i + 1],
                        (size_t)(p->pipeline_len - i) * sizeof(p->pipeline[0]));
            }
            return 1;
        }
    }
    return 0;
}

int peer_cancel_block(peer_t *p, uint32_t piece, uint32_t offset,
                      uint32_t len) {
    int idx = -1;
    for (int i = 0; i < p->pipeline_len; ++i) {
        if (p->pipeline[i].index == (int)piece &&
            p->pipeline[i].offset == (int)offset) {
            idx = i;
            break;
        }
    }
    if (idx < 0)
        return 0;

    uint8_t buf[13];
    buf[0] = MSG_CANCEL;
    buf[1] = (piece>>24)&0xFF; buf[2]=(piece>>16)&0xFF;
    buf[3] = (piece>> 8)&0xFF; buf[4]=(piece    )&0xFF;
    buf[5] = (offset>>24)&0xFF; buf[6]=(offset>>16)&0xFF;
    buf[7] = (offset>> 8)&0xFF; buf[8]=(offset    )&0xFF;
    buf[9] = (len>>24)&0xFF; buf[10]=(len>>16)&0xFF;
    buf[11]= (len>> 8)&0xFF; buf[12]=(len    )&0xFF;
    if (!send_msg(p, buf, sizeof(buf)))
        return 0;
    remember_dropped(p, (int)piece, (int)offset, (int)len);
    p->pipeline_len--;
    if (idx < p->pipeline_len) {
        memmove(&p->pipeline[idx], &p->pipeline[idx + 1],
                (size_t)(p->pipeline_len - idx) * sizeof(p->pipeline[0]));
    }
    return 1;
}

static int process_message(peer_t *p, const peer_ctx_t *ctx,
                           void (*on_block)(void*, uint32_t, uint32_t, const uint8_t*, uint32_t),
                           void (*on_have)(void*, uint32_t),
                           void (*on_peers)(void*, const uint8_t*, uint32_t),
                           void *ud) {
    uint32_t avail = p->rbuf_len - p->rbuf_head;
    if (avail < 4) return 0;
    const uint8_t *base = p->rbuf + p->rbuf_head;
    uint32_t msg_len = ((uint32_t)base[0]<<24)|((uint32_t)base[1]<<16)|
                       ((uint32_t)base[2]<<8 )| (uint32_t)base[3];
    if (msg_len > 1<<18) { /* 256KB max message */
        log_msg("[peer] oversized message %u\n", msg_len);
        return -1;
    }
    if (avail < 4 + msg_len) {
        if (4 + msg_len > p->rbuf_cap && !peer_rbuf_grow(p, 4 + msg_len)) {
            log_msg("[peer] recv buffer grow failed for %u\n", 4 + msg_len);
            return -1;
        }
        return 0; /* wait */
    }

    const uint8_t *msg = base + 4;
    if (msg_len == 0) {
        /* keepalive */
        p->rbuf_head += 4;
        return 1;
    }
    uint8_t id = msg[0];
    const uint8_t *payload = msg + 1;
    uint32_t plen = msg_len - 1;

    switch (id) {
    case 14:
    case 15:
        if (!p->supports_fast || plen != 0) return -1;
        memset(p->bitfield, id == 14 ? 255 : 0, p->bf_bytes);
        break;
    case 13:
    case 17:
        if (!p->supports_fast || plen != 4 || read_u32(payload) >= ctx->num_pieces)
            return -1;
        break;
    case MSG_REQUEST:
    case MSG_CANCEL: {
        if (plen != 12) return -1;
        uint32_t index = read_u32(payload), offset = read_u32(payload + 4);
        uint32_t length = read_u32(payload + 8);
        if (index >= ctx->num_pieces || !ctx->piece_length || !length ||
            length > (1u << 14) || offset >= ctx->piece_length ||
            length > ctx->piece_length - offset ||
            (uint64_t)index * ctx->piece_length + offset + length > ctx->total_length)
            return -1;
        if (id == MSG_REQUEST && !p->upload_requests) {
            uint32_t ip = ntohl(p->addr.sin_addr.s_addr);
            log_msg("[seed] first_request ip=%u.%u.%u.%u port=%u "
                    "piece=%u offset=%u length=%u choked=%d available=%d\n",
                    ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                    (unsigned)ntohs(p->addr.sin_port), index, offset, length,
                    p->peer_choked, ctx->our_bf && bf_has(ctx->our_bf, index));
        }
        if (id == MSG_CANCEL) {
            for (uint32_t i = 0; i < p->upload_count; ++i) {
                block_req_t *r = &p->uploads[i];
                if ((uint32_t)r->index == index && (uint32_t)r->offset == offset &&
                    (uint32_t)r->length == length) {
                    if (p->supports_fast && !reject_upload(p, index, offset, length))
                        return -1;
                    memmove(r, r + 1, (--p->upload_count - i) * sizeof(*r));
                    break;
                }
            }
        } else if (p->peer_choked) {
            ++p->upload_requests;
            if (p->supports_fast && !reject_upload(p, index, offset, length)) return -1;
        } else {
            ++p->upload_requests;
            if (!ctx->our_bf || !bf_has(ctx->our_bf, index)) {
                /* In StreamInstall, pieces verified earlier may be evicted from
                   the finite seed_cache ring after HAVE was advertised. Reject
                   cleanly without counting strikes or disconnecting the peer. */
                int evicted_from_cache = ctx->have_bf && bf_has(ctx->have_bf, index);
                if (evicted_from_cache) {
                    if (p->supports_fast) {
                        if (!reject_upload(p, index, offset, length)) return -1;
                    } else {
                        ++p->upload_rejected;
                    }
                } else if (++p->missing_uploads > 16 ||
                           !reject_upload(p, index, offset, length)) {
                    return -1;
                }
            } else if (p->upload_count >= MAX_UPLOAD_QUEUE) {
                /* Do not auto-choke on pipelined bursts (qBittorrent/libtorrent
                   routinely pipeline 250+ blocks); reject excess cleanly while
                   continuing to serve the queued requests. */
                if (p->supports_fast) {
                    if (!reject_upload(p, index, offset, length)) return -1;
                } else {
                    ++p->upload_rejected;
                }
            } else {
                p->missing_uploads = 0;
                p->uploads[p->upload_count++] = (block_req_t){
                    (int)index, (int)offset, (int)length, 0};
            }
        }
        break;
    }
    case MSG_REJECT_REQUEST:
        if (!p->supports_fast || plen != 12) return -1;
        /* The scheduler expires the request and releases its piece block. */
        for (int i = 0; i < p->pipeline_len; ++i)
            if (p->pipeline[i].index == (int)read_u32(payload) &&
                p->pipeline[i].offset == (int)read_u32(payload + 4) &&
                p->pipeline[i].length == (int)read_u32(payload + 8))
                p->pipeline[i].requested_ms = 0;
        break;
    case MSG_CHOKE:
        if (!p->am_choked)
            p->choked_since_ms = now_ms();
        p->am_choked = 1;
        break;
    case MSG_UNCHOKE:
        if (p->am_choked)
            log_msg("[peer] unchoked\n");
        p->am_choked = 0;
        p->choked_since_ms = 0;
        if (!ctx->upload_only && !p->upload_only) {
            if (p->transport == TRANSPORT_TCP && !p->rx_buf_enlarged) {
                net_set_tcp_receive_buffer(p->fd);
                p->rx_buf_enlarged = 1;
            }
            peer_rbuf_grow(p, PEER_RECV_BUFFER_SIZE);
        }
        break;
    case MSG_INTERESTED:
        p->peer_interested = 1;
        break;
    case MSG_NOT_INTEREST:
        p->peer_interested = 0;
        break;
    case MSG_HAVE:
        if (plen >= 4) {
            uint32_t idx = ((uint32_t)payload[0]<<24)|((uint32_t)payload[1]<<16)|
                           ((uint32_t)payload[2]<<8 )| (uint32_t)payload[3];
            if (idx < ctx->num_pieces && idx/8 < p->bf_bytes)
                bf_set(p->bitfield, idx);
            if (on_have) on_have(ud, idx);
        }
        break;
    case MSG_BITFIELD:
        /* BEP3: bitfield may only be sent right after handshake. We already
           sent ours (+ interested) in peer_recv on handshake completion. Just
           record what pieces the peer has. */
        if (plen <= p->bf_bytes) {
            memcpy(p->bitfield, payload, plen);
        }
        break;
    case MSG_PIECE:
        if (plen >= 8) {
            uint32_t idx = ((uint32_t)payload[0]<<24)|((uint32_t)payload[1]<<16)|
                           ((uint32_t)payload[2]<<8 )| (uint32_t)payload[3];
            uint32_t off = ((uint32_t)payload[4]<<24)|((uint32_t)payload[5]<<16)|
                           ((uint32_t)payload[6]<<8 )| (uint32_t)payload[7];
            uint32_t blen = plen - 8;
            uint64_t requested_ms = 0;
            /* Only an exact outstanding request reaches accounting and storage.
               Unsolicited or wrong-length PIECE must not allocate piece buffers.
               Late answers to requests we expired or CANCEL'd ourselves are
               dropped silently — striking those would blocklist honest peers. */
            if (!take_pipeline_request(p, (int)idx, (int)off, (int)blen,
                                       &requested_ms)) {
                if (was_recently_dropped(p, (int)idx, (int)off, (int)blen))
                    break;
                /* Mass-expire can still overflow the ring if we refill and
                   drop more than MAX_PIPELINE unique blocks; skip strikes
                   while that flush is in flight. */
                uint64_t now = now_ms();
                if (p->last_expiry_ms && now >= p->last_expiry_ms &&
                    now - p->last_expiry_ms < LATE_PIECE_GRACE_MS)
                    break;
                if (++p->unsolicited_piece_strikes >= MAX_UNSOLICITED_PIECES) {
                    log_msg("[peer] too many unsolicited PIECE frames\n");
                    return -1;
                }
                break;
            }
            p->downloaded += blen;
            p->telemetry_piece_bytes += blen;
            p->last_piece_ms = now_ms();
            /* Latency sample for the matched request. Clamped to >= 1 ms so a
               populated EMA is distinguishable from "no sample yet". */
            if (requested_ms && requested_ms <= p->last_piece_ms) {
                uint32_t latency = (uint32_t)(p->last_piece_ms - requested_ms);
                if (latency == 0)
                    latency = 1;
                p->block_lat_ema_ms = p->block_lat_ema_ms
                    ? (uint32_t)((int32_t)p->block_lat_ema_ms +
                                 ((int32_t)latency -
                                  (int32_t)p->block_lat_ema_ms) * 3 / 10)
                    : latency;
            }
            if (p->timeout_strikes > 0)
                p->timeout_strikes--;
            if (on_block) on_block(ud, idx, off, payload+8, blen);
        }
        break;
    case MSG_EXTENDED:
        if (plen >= 1) {
            uint8_t ext_id = payload[0];
            if (ext_id == EXT_HANDSHAKE_ID) {
                parse_ext_handshake(p, payload+1, plen-1);
            } else if (!p->private_torrent && ext_id == EXT_PEX_ID) {
                parse_pex(p, ctx, payload+1, plen-1, on_peers, ud);
            } else if (!p->private_torrent && p->holepunch_enabled &&
                       p->peer_ext_holepunch && ext_id == EXT_HOLEPUNCH_ID &&
                       (plen == 9 || plen == 13) && payload[1] <= 2 && payload[2] == 0 &&
                       ctx->on_holepunch) {
                uint32_t ip, error = plen == 13 ? read_u32(payload + 9) : 0;
                uint16_t port;
                memcpy(&ip, payload + 3, 4);
                memcpy(&port, payload + 7, 2);
                if ((payload[1] == 2 && plen == 13) ||
                    (payload[1] != 2 && error == 0))
                    ctx->on_holepunch(ctx->holepunch_user, p, payload[1], ip, port, error);
            }
        }
        break;
    case MSG_PORT:
        /* DHT port announcement — could seed DHT, we ignore for now */
        break;
    default:
        break;
    }

    p->last_recv_ms = now_ms();
    p->rbuf_head += 4 + msg_len;
    return 1;
}

int peer_connected(peer_t *p, const peer_ctx_t *ctx) {
    if (p->mse_enabled) {
        /* Begin MSE: send pubA (padA=0) and piggyback the BT handshake as IA so
           it rides inside the encrypted request. Transport-agnostic — the same
           path runs for a TCP connect and a μTP UTP_ON_CONNECT (μTP+MSE is the
           DPI-evasion case). */
        uint8_t priv[MSE_DH_LEN];
        mse_dh_private(priv);
        uint8_t ia[BT_HANDSHAKE_LEN];
        build_handshake(ia, ctx);
        uint8_t out[MSE_DH_LEN];
        size_t produced = 0;
        if (mse_client_start(&p->mse, ctx->info_hash, priv, NULL, 0,
                             ia, BT_HANDSHAKE_LEN, out, sizeof(out),
                             &produced) != MSE_CONTINUE)
            return 0;
        p->state = PS_MSE;
        return peer_send_raw(p, out, (uint32_t)produced);
    }
    p->state = PS_HANDSHAKE;
    return peer_send_handshake(p, ctx);
}

int peer_process(peer_t *p, const peer_ctx_t *ctx,
                 peer_on_block_fn on_block, peer_on_have_fn on_have,
                 peer_on_peers_fn on_peers, void *ud) {
    if (p->state == PS_MSE) {
        uint8_t out[256];
        size_t consumed = 0, produced = 0;
        mse_status_t s = mse_client_feed(
            &p->mse, p->rbuf + p->rbuf_head,
            p->rbuf_len - p->rbuf_head, &consumed, out, sizeof(out),
            &produced);
        p->rbuf_head += (uint32_t)consumed;
        if (produced && !peer_send_raw(p, out, (uint32_t)produced))
            return -1;
        if (s == MSE_FAIL) {
            log_msg("[peer] mse handshake failed\n");
            return -1;
        }
        if (s == MSE_DONE) {
            p->mse_active = 1;
            /* Bytes buffered past the handshake are the peer's encrypted BT
               handshake; decrypt them now so process_handshake sees plaintext,
               then decrypt-on-arrival handles the rest. */
            uint32_t rem = p->rbuf_len - p->rbuf_head;
            if (rem)
                rc4_crypt(&p->mse.recv_rc4, p->rbuf + p->rbuf_head,
                          p->rbuf + p->rbuf_head, rem);
            p->state = PS_HANDSHAKE;
            log_msg("[peer] mse handshake ok\n");
        }
    }

    if (p->state == PS_HANDSHAKE) {
        int r = process_handshake(p, ctx);
        if (r < 0) return -1;
        if (r > 0) {
            peer_cork(p);
            int ok = peer_send_bitfield(p, ctx->our_bf, ctx->bf_bytes);
            if (ok && p->supports_ext)
                ok = peer_send_ext_handshake(p, ctx->listen_port);
            if (ok)
                ok = peer_set_interested(p, !ctx->upload_only);
            if (!peer_uncork(p) || !ok)
                return -1;
        }
    }

    while (p->state == PS_ACTIVE) {
        int r = process_message(p, ctx, on_block, on_have, on_peers, ud);
        if (r < 0) return -1;
        if (r == 0) break;
    }

    /* Fully drained: reset the cursor to the front for free (no copy). */
    if (p->rbuf_head == p->rbuf_len) {
        p->rbuf_head = 0;
        p->rbuf_len  = 0;
    }
    return 0;
}

uint32_t peer_rbuf_space(const peer_t *p) {
    /* Unconsumed bytes are rbuf[rbuf_head..rbuf_len); everything else can be
       reclaimed by compaction, so report the full free capacity. */
    return (uint32_t)(PEER_RECV_BUFFER_SIZE - (p->rbuf_len - p->rbuf_head));
}

int peer_rbuf_append(peer_t *p, const uint8_t *data, uint32_t len) {
    if (len == 0) return 0;
    if (p->rbuf_head == p->rbuf_len) {
        p->rbuf_head = 0;
        p->rbuf_len  = 0;
    }
    uint32_t active = p->rbuf_len - p->rbuf_head;
    if ((size_t)active + len > PEER_RECV_BUFFER_SIZE) {
        log_msg("[peer] recv buffer full\n");
        return -1;
    }
    uint32_t need = active + len;
    if (need < PEER_RECV_INITIAL_SIZE)
        need = PEER_RECV_INITIAL_SIZE;
    if (!peer_rbuf_grow(p, need))
        return -1;
    size_t tail = p->rbuf_cap - p->rbuf_len;
    if (tail < len && p->rbuf_head > 0) {
        /* Reclaim the consumed prefix so the tail can hold the new bytes. */
        memmove(p->rbuf, p->rbuf + p->rbuf_head, active);
        p->rbuf_len = active;
        p->rbuf_head = 0;
        tail = p->rbuf_cap - p->rbuf_len;
    }
    if (len > tail) {
        log_msg("[peer] recv buffer full\n");
        return -1;
    }
    memcpy(p->rbuf + p->rbuf_len, data, len);
    /* Decrypt freshly-arrived bytes in place, mirroring the TCP path. Skipped
       during PS_MSE (mse_active still 0): those bytes are the raw MSE handshake,
       fed to mse_client_feed by peer_process. */
    if (p->mse_active)
        rc4_crypt(&p->mse.recv_rc4, p->rbuf + p->rbuf_len,
                  p->rbuf + p->rbuf_len, len);
    p->rbuf_len += len;
    return 0;
}

#define PEER_RECV_MAX_DRAIN_PER_TICK (512u * 1024u)
#define PEER_RECV_COMPACT_THRESHOLD  (32u * 1024u)

int peer_recv(peer_t *p, const peer_ctx_t *ctx,
              peer_on_block_fn on_block, peer_on_have_fn on_have,
              peer_on_peers_fn on_peers, void *ud) {
    /* Check connect completion */
    if (p->state == PS_CONNECTING) {
        int err = 0;
        socklen_t elen = sizeof(err);
        getsockopt(p->fd, SOL_SOCKET, SO_ERROR, &err, &elen);
        if (err) {
            log_msg("[peer] connect failed: %s\n", strerror(err));
            return -1;
        }
        if (!peer_connected(p, ctx)) return -1;
        /* Don't try to read yet */
        return 0;
    }

    if (!peer_rbuf_ensure(p)) return -1;

    size_t drained = 0;
    for (;;) {
        if (peer_process(p, ctx, on_block, on_have, on_peers, ud) < 0)
            return -1;
        if (drained >= PEER_RECV_MAX_DRAIN_PER_TICK)
            return 0;

        size_t space = p->rbuf_cap - p->rbuf_len;
        size_t compact_thresh = p->rbuf_cap > PEER_RECV_COMPACT_THRESHOLD
                              ? PEER_RECV_COMPACT_THRESHOLD : 1u;
        if (space < compact_thresh && p->rbuf_head > 0) {
            /* Reclaim consumed prefix before tail room drops below 32 KiB
               on the 256 KiB download buffer (or at space == 0 on the 16 KiB
               initial buffer) so net_recv avoids tiny trailing reads. */
            uint32_t active = p->rbuf_len - p->rbuf_head;
            if (active > 0)
                memmove(p->rbuf, p->rbuf + p->rbuf_head, active);
            p->rbuf_len = active;
            p->rbuf_head = 0;
            space = p->rbuf_cap - p->rbuf_len;
        }
        if (space == 0) {
            if (p->rbuf_cap < PEER_RECV_BUFFER_SIZE) {
                if (!peer_rbuf_grow(p, p->rbuf_cap + 1u)) {
                    log_msg("[peer] recv buffer full\n");
                    return -1;
                }
                space = p->rbuf_cap - p->rbuf_len;
            }
            if (space == 0) {
                log_msg("[peer] recv buffer full\n");
                return -1;
            }
        }
        size_t budget = PEER_RECV_MAX_DRAIN_PER_TICK - drained;
        size_t want = space < budget ? space : budget;
        int n = net_recv(p->fd, p->rbuf + p->rbuf_len, want);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -1;
        }
        if (n == 0) return -1; /* EOF */
        /* Decrypt freshly-arrived bytes once, in place, before any parsing.
           Skipped during PS_MSE, where the handshake does its own crypto. */
        if (p->mse_active)
            rc4_crypt(&p->mse.recv_rc4, p->rbuf + p->rbuf_len,
                      p->rbuf + p->rbuf_len, (uint32_t)n);
        p->rbuf_len += (uint32_t)n;
        drained += (size_t)n;
    }
}
