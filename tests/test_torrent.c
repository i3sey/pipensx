#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/core/bencode.h"
#include "../src/core/sha1.h"
#include "../src/core/torrent.c"

/* Minimal multi-file torrent whose single file has the given "path" list. */
static int parse_with_path(const char *const *parts, size_t nparts,
                           metainfo_t *mi) {
    static uint8_t buf[8192];
    size_t n = 0;
#define PUT(...) \
    n += (size_t)snprintf((char *)buf + n, sizeof(buf) - n, __VA_ARGS__)
    PUT("d4:infod5:filesld6:lengthi100e4:pathl");
    for (size_t i = 0; i < nparts; i++)
        PUT("%zu:%s", strlen(parts[i]), parts[i]);
    PUT("eee4:name4:test12:piece lengthi16384e6:pieces20:");
#undef PUT
    memcpy(buf + n, "HHHHHHHHHHHHHHHHHHHH", 20);
    n += 20;
    memcpy(buf + n, "ee", 2);
    n += 2;
    return metainfo_parse(buf, n, mi);
}

/* A peer's extension handshake goes straight into be_dict_get (peer.c). A
   few thousand 'l' bytes used to recurse once per byte and take the thread
   stack with it; the parse must fail instead of crashing. */
static void test_bencode_rejects_deep_nesting(void) {
    enum { kDepth = 100000 };
    char *b = malloc(4 + kDepth * 2 + 1);
    assert(b);
    size_t n = 0;
    memcpy(b + n, "d1:x", 4);
    n += 4;
    memset(b + n, 'l', kDepth);
    n += kDepth;
    memset(b + n, 'e', kDepth);
    n += kDepth;
    b[n++] = 'e';
    be_node_t v;
    assert(!be_dict_get(b, b + n, "m", 1, &v));
    free(b);
}

/* A fake BEP-15 tracker on loopback. It answers the connect handshake
   honestly and then echoes `announce_txid_delta` added to the transaction id
   the client sent, so a reply that does not match can be simulated. */
struct fake_udp_tracker {
    int fd;
    uint16_t port;
    uint32_t announce_txid_delta;
};

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static void *fake_udp_tracker_run(void *arg) {
    struct fake_udp_tracker *s = arg;
    uint8_t req[128], resp[26];
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);

    /* connect: action 0, echo the transaction id, hand out a connection id */
    ssize_t n = recvfrom(s->fd, req, sizeof(req), 0, (struct sockaddr *)&peer,
                         &plen);
    if (n < 16) return NULL;
    memset(resp, 0, sizeof(resp));
    wr32(resp, 0);
    wr32(resp + 4, rd32(req + 12));
    memset(resp + 8, 0xAB, 8);
    sendto(s->fd, resp, 16, 0, (struct sockaddr *)&peer, plen);

    /* announce: action 1, one compact peer at 1.2.3.4:5678 */
    plen = sizeof(peer);
    n = recvfrom(s->fd, req, sizeof(req), 0, (struct sockaddr *)&peer, &plen);
    if (n < 16) return NULL;
    memset(resp, 0, sizeof(resp));
    wr32(resp, 1);
    wr32(resp + 4, rd32(req + 12) + s->announce_txid_delta);
    resp[20] = 1; resp[21] = 2; resp[22] = 3; resp[23] = 4;
    resp[24] = 0x16; resp[25] = 0x2E;
    sendto(s->fd, resp, 26, 0, (struct sockaddr *)&peer, plen);
    return NULL;
}

static uint32_t announce_against_fake(uint32_t txid_delta) {
    struct fake_udp_tracker s = {-1, 0, txid_delta};
    s.fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(s.fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(s.fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    socklen_t alen = sizeof(a);
    assert(getsockname(s.fd, (struct sockaddr *)&a, &alen) == 0);
    s.port = ntohs(a.sin_port);

    pthread_t th;
    assert(pthread_create(&th, NULL, fake_udp_tracker_run, &s) == 0);

    char url[64];
    snprintf(url, sizeof(url), "udp://127.0.0.1:%u", (unsigned)s.port);
    uint8_t info_hash[20], peer_id[20], compact[6 * 8];
    memset(info_hash, 0x11, sizeof(info_hash));
    memset(peer_id, 0x22, sizeof(peer_id));
    uint32_t got = tracker_announce_url_ex_cancel(
        url, info_hash, peer_id, 51413, 0, 100, compact, 8, NULL, NULL, NULL);

    pthread_join(th, NULL);
    close(s.fd);
    return got;
}

static void test_udp_tracker_checks_transaction_id(void) {
    /* A well-behaved tracker still works. */
    assert(announce_against_fake(0) == 1);
    /* A reply that does not echo the transaction id is not ours. Before the
       check, the peers in it were accepted. */
    assert(announce_against_fake(1) == 0);
}

/* Single-file torrent whose three numbers can be set independently, so the
   metadata can be made deliberately inconsistent. */
static int parse_single(long long pieceLen, long long fileLen, int pieces,
                        metainfo_t *mi) {
    static uint8_t buf[8192];
    size_t n = (size_t)snprintf(
        (char *)buf, sizeof(buf),
        "d4:infod6:lengthi%llde4:name4:test12:piece lengthi%llde6:pieces%d:",
        fileLen, pieceLen, pieces * 20);
    for (int i = 0; i < pieces * 20; i++) buf[n++] = 'H';
    memcpy(buf + n, "ee", 2);
    n += 2;
    return metainfo_parse(buf, n, mi);
}

static void test_metainfo_file_count_cap(void) {
    /* Catalog dumps (Pokemon Sword/Shield + DLC) exceed the old 512 cap
       and used to fail as "none returned torrent metadata". */
    const uint32_t ok_count = 1535;
    const uint32_t lain_count = 8352; /* Serial Experiments Lain port */
    size_t cap = 256 + (size_t)ok_count * 48;
    char *buf = malloc(cap);
    assert(buf);
    size_t n = 0;
#define PUT(...) \
    n += (size_t)snprintf(buf + n, cap - n, __VA_ARGS__)
    PUT("d4:infod5:filesl");
    for (uint32_t i = 0; i < ok_count; i++)
        PUT("d6:lengthi1e4:pathl8:file%04uee", i);
    PUT("e4:name4:test12:piece lengthi16384e6:pieces20:");
#undef PUT
    memcpy(buf + n, "HHHHHHHHHHHHHHHHHHHH", 20);
    n += 20;
    memcpy(buf + n, "ee", 2);
    n += 2;
    metainfo_t mi;
    assert(metainfo_parse((const uint8_t *)buf, n, &mi) == 1);
    assert(mi.num_files == ok_count);
    metainfo_free(&mi);
    free(buf);

    cap = 256 + (size_t)lain_count * 48;
    buf = malloc(cap);
    assert(buf);
    n = 0;
#define PUT(...) \
    n += (size_t)snprintf(buf + n, cap - n, __VA_ARGS__)
    PUT("d4:infod5:filesl");
    for (uint32_t i = 0; i < lain_count; i++)
        PUT("d6:lengthi1e4:pathl8:file%04uee", i);
    PUT("e4:name4:test12:piece lengthi16384e6:pieces20:");
#undef PUT
    memcpy(buf + n, "HHHHHHHHHHHHHHHHHHHH", 20);
    n += 20;
    memcpy(buf + n, "ee", 2);
    n += 2;
    assert(metainfo_parse((const uint8_t *)buf, n, &mi) == 1);
    assert(mi.num_files == lain_count);
    metainfo_free(&mi);
    free(buf);

    const uint32_t too_many = MAX_FILES + 1;
    cap = 256 + (size_t)too_many * 48;
    buf = malloc(cap);
    assert(buf);
    n = 0;
#define PUT(...) \
    n += (size_t)snprintf(buf + n, cap - n, __VA_ARGS__)
    PUT("d4:infod5:filesl");
    for (uint32_t i = 0; i < too_many; i++)
        PUT("d6:lengthi1e4:pathl8:file%04uee", i);
    PUT("e4:name4:test12:piece lengthi16384e6:pieces20:");
#undef PUT
    memcpy(buf + n, "HHHHHHHHHHHHHHHHHHHH", 20);
    n += 20;
    memcpy(buf + n, "ee", 2);
    n += 2;
    assert(metainfo_parse((const uint8_t *)buf, n, &mi) == 0);
    free(buf);
}

static void test_metainfo_rejects_bad_numbers(void) {
    metainfo_t mi;
    assert(parse_single(16384, 100, 1, &mi)); /* ceil(100/16384) == 1 */
    metainfo_free(&mi);
    assert(parse_single(16384, 16385, 2, &mi)); /* one byte into piece 2 */
    metainfo_free(&mi);

    assert(!parse_single(0, 100, 1, &mi));          /* zero piece length */
    assert(!parse_single(-16384, 100, 1, &mi));     /* negative */
    assert(!parse_single(1LL << 40, 1LL << 40, 1, &mi)); /* absurd */
    assert(!parse_single(16384, -5, 1, &mi));       /* negative file length */
    assert(!parse_single(16384, 100, 7, &mi));      /* piece count mismatch */

    /* A 23-digit integer used to wrap into a plausible piece length. */
    const char ovf[] = "d4:infod6:lengthi99999999999999999999999e4:name4:test"
                       "12:piece lengthi99999999999999999999999e6:pieces20:"
                       "HHHHHHHHHHHHHHHHHHHHee";
    assert(!metainfo_parse((const uint8_t *)ovf, sizeof(ovf) - 1, &mi));
}

static void test_metainfo_path_join_bounds(void) {
    metainfo_t mi;
    const char *ok[] = {"dir", "file.nsp"};
    assert(parse_with_path(ok, 2, &mi));
    assert(strcmp(mi.files[0].path, "dir/file.nsp") == 0);
    metainfo_free(&mi);

    /* Each component fits on its own; together they do not. This used to
       walk off the end of a MAX_NAME_LEN stack buffer, one strncat per
       component, before the path was ever checked for safety. */
    char big[201];
    memset(big, 'A', 200);
    big[200] = 0;
    const char *toolong[] = {big, big, big};
    assert(!parse_with_path(toolong, 3, &mi));
}

static void test_ema_update(void) {
    uint64_t value = ema_update(0, 1000);
    assert(value == 300);

    uint64_t previous = value;
    for (int i = 0; i < 8; ++i) {
        value = ema_update(value, 1000);
        assert(value >= previous);
        assert(value <= 1000);
        previous = value;
    }

    value = ema_update(1000, 0);
    assert(value == 700);
    previous = value;
    for (int i = 0; i < 8; ++i) {
        value = ema_update(value, 0);
        assert(value <= previous);
        previous = value;
    }
}

static void test_last_piece_age_marks_missing_sample(void) {
    assert(last_piece_age_ms(10000, 0) == -1);
    assert(last_piece_age_ms(10000, 9500) == 500);
    assert(last_piece_age_ms(10000, 10001) == -1);
}

static void test_adaptive_hedge_follows_median_latency(void) {
    torrent_t torrent = {0};
    torrent.hedge_after_ms = 5000;
    peer_t peers[5] = {0};

    /* No sampled peers: static fallback. */
    assert(adaptive_hedge_after_ms(&torrent) == 5000);

    /* One sampled peer is below HEDGE_MIN_LATENCY_PEERS: still static. */
    peers[0].state = PS_ACTIVE;
    peers[0].block_lat_ema_ms = 200;
    torrent.peers[0] = &peers[0];
    assert(adaptive_hedge_after_ms(&torrent) == 5000);

    /* Median of {200, 300, 400} = 300 -> 4 * 300 = 1200. */
    peers[1].state = PS_ACTIVE;
    peers[1].block_lat_ema_ms = 400;
    peers[2].state = PS_ACTIVE;
    peers[2].block_lat_ema_ms = 300;
    torrent.peers[7] = &peers[1];
    torrent.peers[3] = &peers[2];
    assert(adaptive_hedge_after_ms(&torrent) == 1200);

    /* Peers without a sample or not active are ignored. */
    peers[3].state = PS_ACTIVE; /* no latency sample yet */
    peers[4].state = PS_CONNECTING;
    peers[4].block_lat_ema_ms = 9000;
    torrent.peers[10] = &peers[3];
    torrent.peers[11] = &peers[4];
    assert(adaptive_hedge_after_ms(&torrent) == 1200);

    /* Fast swarm clamps to the floor... */
    peers[0].block_lat_ema_ms = 50;
    peers[1].block_lat_ema_ms = 60;
    peers[2].block_lat_ema_ms = 70;
    assert(adaptive_hedge_after_ms(&torrent) == HEDGE_ADAPTIVE_MIN_MS);

    /* ...and a slow swarm never exceeds the static threshold. */
    peers[0].block_lat_ema_ms = 3000;
    peers[1].block_lat_ema_ms = 4000;
    peers[2].block_lat_ema_ms = 5000;
    assert(adaptive_hedge_after_ms(&torrent) == 5000);
}

static void test_rate_freeze_preserves_peer_dl_rate(void) {
    torrent_t torrent = {0};
    peer_t peer = {0};
    peer.state = PS_ACTIVE;
    peer.dl_rate_bps = 4 * 1024 * 1024;
    torrent.peers[0] = &peer;

    /* Unfrozen idle interval decays the EMA (pre-7.2 behaviour). */
    sample_peer_rates(&torrent, 1000, 0);
    assert(peer.dl_rate_bps < 4 * 1024 * 1024);

    /* Frozen: the EMA holds exactly and the interval's bytes are
       discarded from measurement, however small the trickle. */
    uint64_t held = peer.dl_rate_bps;
    torrent.rate_freeze = 1;
    for (int i = 0; i < 30; ++i) {
        peer.downloaded += 100 * 1024;
        sample_peer_rates(&torrent, 1000, 0);
        assert(peer.dl_rate_bps == held);
        assert(peer.rate_last_downloaded == peer.downloaded);
    }

    /* Resume: only post-resume bytes enter the next sample, so a healthy
       interval moves the EMA up instead of averaging in the gated lull. */
    torrent.rate_freeze = 0;
    peer.downloaded += 8 * 1024 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    assert(peer.dl_rate_bps > held);
    assert(peer.rate_last_downloaded == peer.downloaded);
}

/* F1: lifting the freeze through the setter arms a refill guard — the
   first post-resume intervals measure pipelines still filling from the
   re-anchored gate edge, so they must be discarded instead of ratcheting
   the EMA (and the pipeline depth) down on every throttle cycle. */
static void test_rate_freeze_resume_guard_discards_refill_interval(void) {
    torrent_t torrent = {0};
    peer_t peer = {0};
    peer.state = PS_ACTIVE;
    peer.dl_rate_bps = 4 * 1024 * 1024;
    torrent.peers[0] = &peer;

    torrent_set_rate_freeze(&torrent, 1);
    peer.downloaded += 100 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    uint64_t held = peer.dl_rate_bps;

    torrent_set_rate_freeze(&torrent, 0);
    assert(torrent.rate_resume_guard_ms == RATE_FREEZE_RESUME_GUARD_MS);

    /* Refill trickle right after the lift: discarded, EMA holds. */
    peer.downloaded += 100 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    assert(peer.dl_rate_bps == held);
    assert(torrent.rate_resume_guard_ms < RATE_FREEZE_RESUME_GUARD_MS);

    /* Still inside the guard window (2 s = two 1 s samples). */
    peer.downloaded += 8 * 1024 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    assert(peer.dl_rate_bps == held);
    assert(torrent.rate_resume_guard_ms == 0);

    /* Guard expired: a healthy interval samples normally and grows. */
    peer.downloaded += 8 * 1024 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    assert(peer.dl_rate_bps > held);

    /* Re-freezing clears a stale guard so it cannot eat live samples. */
    torrent_set_rate_freeze(&torrent, 1);
    torrent_set_rate_freeze(&torrent, 0);
    assert(torrent.rate_resume_guard_ms == RATE_FREEZE_RESUME_GUARD_MS);
    torrent_set_rate_freeze(&torrent, 1);
    peer.downloaded += 100 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    assert(torrent.rate_resume_guard_ms == 0);
}

/* F1: while the install gate curtails admission a request timeout says
   nothing about the peer — the penalty (strike + cooldown, then disconnect)
   must be skipped, otherwise slow-WiFi swarms ratchet into cooldown cycles. */
static void test_expiry_penalty_skipped_for_gate_freeze(void) {
    torrent_t torrent = {0};
    peer_t peer = {0};
    peer.state = PS_ACTIVE;

    torrent.rate_freeze = 1;
    assert(request_expiry_penalty(&torrent, &peer, 10000) == 0);
    assert(peer.timeout_strikes == 0);

    torrent.rate_freeze = 0;
    uint64_t cooldown = request_expiry_penalty(&torrent, &peer, 10000);
    assert(peer.timeout_strikes == 1);
    assert(cooldown == TIMEOUT_COOLDOWN_BASE_MS);

    /* A peer that delivered within the grace window stays unpenalised. */
    peer.last_piece_ms = 9500;
    assert(request_expiry_penalty(&torrent, &peer, 10000) == 0);
    assert(peer.timeout_strikes == 1);

    /* Strikes cap the cooldown and saturate the counter. */
    peer.last_piece_ms = 0;
    peer.timeout_strikes = 9;
    cooldown = request_expiry_penalty(&torrent, &peer, 10000);
    assert(peer.timeout_strikes == 10);
    assert(cooldown == TIMEOUT_COOLDOWN_MAX_MS);
}

/* #95: during an active cooldown subsequent expired blocks from the same
   stalled in-flight window must maintain cooldown but not accumulate strikes. */
static void test_expiry_penalty_cooldown_suppresses_cascading_strikes(void) {
    torrent_t torrent = {0};
    peer_t peer = {0};
    peer.state = PS_ACTIVE;

    /* First expiry assigns strike 1 and triggers a 2-second cooldown. */
    uint64_t cooldown = request_expiry_penalty(&torrent, &peer, 10000);
    assert(peer.timeout_strikes == 1);
    assert(cooldown == TIMEOUT_COOLDOWN_BASE_MS);
    peer.request_cooldown_until_ms = 10000 + cooldown;

    /* Further block expiries inside the active cooldown do not increment
       strikes again. */
    cooldown = request_expiry_penalty(&torrent, &peer, 10500);
    assert(peer.timeout_strikes == 1);
    assert(cooldown == TIMEOUT_COOLDOWN_BASE_MS);

    cooldown = request_expiry_penalty(&torrent, &peer, 11500);
    assert(peer.timeout_strikes == 1);
    assert(cooldown == TIMEOUT_COOLDOWN_BASE_MS);

    /* After cooldown expires, a new failure episode increments to strike 2. */
    peer.request_cooldown_until_ms = 12000;
    cooldown = request_expiry_penalty(&torrent, &peer, 12001);
    assert(peer.timeout_strikes == 2);
    assert(cooldown == TIMEOUT_COOLDOWN_BASE_MS * 2);
}

static void test_probe_window_until_first_block(void) {
    torrent_t torrent = {0};
    torrent.request_pipeline_limit = 256;
    peer_t peer = {0};
    peer.state = PS_ACTIVE;
    peer.dl_rate_bps = 8 * 1024 * 1024;

    /* No block delivered yet: shallow probe window regardless of rate. */
    assert(peer_pipeline_limit(&torrent, &peer) == BOOTSTRAP_PIPELINE);

    /* First block arrived: window follows the rate estimate again
       (8 MiB/s wants 1024 in flight, clamped to the per-peer ceiling). */
    peer.last_piece_ms = 1;
    assert(peer_pipeline_limit(&torrent, &peer) ==
           torrent.request_pipeline_limit);
    peer.dl_rate_bps = 1024 * 1024;
    assert(peer_pipeline_limit(&torrent, &peer) ==
           1024ULL * 1024 * PIPELINE_TARGET_MS / 1000 / BLOCK_SIZE);
}

static void test_window_binding_growth(void) {
    torrent_t torrent = {0};
    torrent.request_pipeline_limit = 256;
    peer_t peer = {0};
    peer.state = PS_ACTIVE;
    peer.last_piece_ms = 1;
    peer.dl_rate_bps = 1024 * 1024;
    torrent.peers[0] = &peer;

    /* Window full, delivering, clean: the estimate grows multiplicatively
       past what the EMA alone would settle at. */
    peer.pipeline_len = (int)peer_pipeline_limit(&torrent, &peer);
    peer.downloaded = 1024 * 1024;
    sample_peer_rates(&torrent, 1000, 10000);
    assert(peer.dl_rate_bps == 1024 * 1024 * 3 / 2);

    /* Recent expiry blocks growth: plain EMA applies. */
    peer.pipeline_len = (int)peer_pipeline_limit(&torrent, &peer);
    peer.last_expiry_ms = 10500;
    uint64_t before = peer.dl_rate_bps;
    peer.downloaded += before;
    sample_peer_rates(&torrent, 1000, 11000);
    assert(peer.dl_rate_bps <= before);

    /* Idle window with an empty pipeline decays as before. */
    peer.pipeline_len = 0;
    peer.last_expiry_ms = 0;
    before = peer.dl_rate_bps;
    sample_peer_rates(&torrent, 1000, 12000);
    assert(peer.dl_rate_bps < before);
}

static void test_stat_counts_active_peers(void) {
    torrent_t torrent = {0};
    piece_mgr_t pm = {0};
    peer_t peers[3] = {0};
    torrent.pm = &pm;
    torrent.num_peers = 3;
    peers[0].state = PS_ACTIVE;
    peers[1].state = PS_CONNECTING;
    peers[2].state = PS_ACTIVE;
    torrent.peers[0] = &peers[0];
    torrent.peers[5] = &peers[1];
    torrent.peers[9] = &peers[2];

    torrent_stat_t stat;
    torrent_stat(&torrent, &stat);
    assert(stat.num_peers == 3);
    assert(stat.num_active_peers == 2);
}

static void test_copy_have_bitfield_guards(void) {
    torrent_t torrent = {0};
    piece_mgr_t pm = {0};
    uint8_t have_bf[2] = {0xa5, 0x30};
    pm.num_pieces = 12;
    pm.have_bf = have_bf;
    torrent.pm = &pm;

    assert(torrent_copy_have_bitfield(NULL, NULL, 0) == 0);
    assert(torrent_copy_have_bitfield(&torrent, NULL, 0) == 2);

    uint8_t out[2] = {0};
    assert(torrent_copy_have_bitfield(&torrent, out, sizeof(out)) == 2);
    assert(out[0] == 0xa5 && out[1] == 0x30);

    /* Undersized buffer refused. */
    assert(torrent_copy_have_bitfield(&torrent, out, 1) == 0);

    /* Mid-startup-scan the bitfield is incomplete: refuse both forms. */
    torrent.startup_verifying = 1;
    assert(torrent_copy_have_bitfield(&torrent, NULL, 0) == 0);
    assert(torrent_copy_have_bitfield(&torrent, out, sizeof(out)) == 0);
}

static void test_blocklist_cooldown_and_wrap(void) {
    torrent_t torrent = {0};
    uint32_t ip = htonl(0x5bd4c901u);
    uint16_t port = htons(6881);

    blocklist_add(&torrent, ip, port, 1000);
    assert(blocklist_blocked(&torrent, ip, port, 1000));
    assert(blocklist_blocked(&torrent, ip, port, 60999));
    assert(!blocklist_blocked(&torrent, ip, port, 61000));

    memset(&torrent, 0, sizeof(torrent));
    for (uint32_t i = 0; i <= PEER_BLOCKLIST_SIZE; ++i)
        blocklist_add(&torrent, htonl(0x0b000001u + i), port, 2000 + i);
    assert(!blocklist_blocked(&torrent, htonl(0x0b000001u), port, 3000));
    assert(blocklist_blocked(&torrent, htonl(0x0b000001u + PEER_BLOCKLIST_SIZE), port, 3000));
}

static void test_initial_peers_keep_verified_order(void) {
    torrent_t torrent = {0};
    uint32_t laterIp = htonl(0x08080808u);
    uint16_t laterPort = htons(6881);
    assert(queue_push(&torrent, laterIp, laterPort));
    const uint8_t compact[] = {
        93, 184, 216, 34, 0x1a, 0xe1,
        1, 1, 1, 1, 0xc8, 0xd5,
        93, 184, 216, 34, 0x1a, 0xe1,
    };

    assert(torrent_add_initial_peers(&torrent, compact, 3) == 2);
    assert(torrent.qsize == 3);

    uint32_t ip = 0;
    uint16_t port = 0;
    uint8_t no_mse = 0;
    uint8_t use_utp = 1;
    assert(queue_pop(&torrent, &ip, &port, &no_mse, &use_utp));
    assert(memcmp(&ip, compact, 4) == 0);
    assert(memcmp(&port, compact + 4, 2) == 0);
    assert(no_mse == 0);  /* tracker/DHT peers dial TCP+MSE first */
    assert(use_utp == 0);
    assert(queue_pop(&torrent, &ip, &port, &no_mse, &use_utp));
    assert(memcmp(&ip, compact + 6, 4) == 0);
    assert(memcmp(&port, compact + 10, 2) == 0);
    assert(queue_pop(&torrent, &ip, &port, &no_mse, &use_utp));
    assert(ip == laterIp);
    assert(port == laterPort);
    assert(!queue_pop(&torrent, &ip, &port, &no_mse, &use_utp));

    /* A plaintext-fallback re-queue carries no_mse back out; a μTP-fallback
       re-queue carries use_utp. Both flags survive the queue independently. */
    assert(queue_insert(&torrent, laterIp, laterPort, 1, 1, 0));
    ip = 0; port = 0; no_mse = 0; use_utp = 1;
    assert(queue_pop(&torrent, &ip, &port, &no_mse, &use_utp));
    assert(ip == laterIp && port == laterPort && no_mse == 1 && use_utp == 0);
    assert(queue_insert(&torrent, laterIp, laterPort, 1, 0, 1));
    ip = 0; port = 0; no_mse = 1; use_utp = 0;
    assert(queue_pop(&torrent, &ip, &port, &no_mse, &use_utp));
    assert(ip == laterIp && port == laterPort && no_mse == 0 && use_utp == 1);
}

static void test_started_event_only_on_first_announce(void) {
    torrent_t torrent = {0};

    /* No trackers keeps this lifecycle test local and network-free. */
    announce_start(&torrent, 0, 1, TRACKER_EVENT_NONE);
    assert(torrent.announce_event == TRACKER_EVENT_STARTED);
    assert(torrent.tracker_started_event_sent == 1);

    announce_start(&torrent, 0, 1, TRACKER_EVENT_NONE);
    assert(torrent.announce_event == TRACKER_EVENT_NONE);
    assert(torrent.tracker_started_event_sent == 1);
}

static void test_accept_incoming_plaintext(void) {
    torrent_t t = {0};
    piece_mgr_t pm = {0};
    uint8_t have_bf[1] = {0};
    pm.available_bf = have_bf;
    t.pm = &pm;
    t.mi.num_pieces = 1;
    memcpy(t.peer_id, "-PN0001-testxxxx", 16);

    t.listen_fd = net_tcp_listen(0, 4);
    assert(t.listen_fd != INVALID_SOCK);
    t.listen_port = net_local_port(t.listen_fd);
    assert(t.listen_port != 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(t.listen_port);
    socket_t client = net_tcp_connect(&addr);
    assert(client != INVALID_SOCK);

    struct pollfd pfd = { client, POLLOUT, 0 };
    poll(&pfd, 1, 1000);
    pfd.fd = t.listen_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    assert(poll(&pfd, 1, 1000) > 0);

    assert(try_accept(&t) >= 1);
    assert(t.num_peers == 1);
    assert(t.peers[0] != NULL);
    assert(t.peers[0]->incoming);
    assert(t.peers[0]->mse_enabled == 0);
    assert(t.peers[0]->state == PS_HANDSHAKE);

    uint8_t hs[BT_HANDSHAKE_LEN];
    ssize_t n = recv(client, hs, sizeof(hs), MSG_DONTWAIT);
    if (n < 0) {
        pfd.fd = client;
        pfd.events = POLLIN;
        pfd.revents = 0;
        assert(poll(&pfd, 1, 1000) > 0);
        n = recv(client, hs, sizeof(hs), 0);
    }
    assert(n == BT_HANDSHAKE_LEN);
    assert(hs[0] == 19);
    assert(memcmp(hs + 1, "BitTorrent protocol", 19) == 0);

    peer_destroy(t.peers[0]);
    net_close(client);
    net_close(t.listen_fd);
}

static void test_adopt_stashed_peer(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(net_set_nonblock(sv[0]));
    assert(net_set_nonblock(sv[1]));

    uint8_t hash[20];
    memset(hash, 0xab, 20);

    uint8_t pending[] = {
        0, 0, 0, 1, MSG_UNCHOKE,
        0, 0, 0, 2, MSG_BITFIELD, 0x80,
    };
    torrent_peer_handoff_t handoff;
    memset(&handoff, 0, sizeof(handoff));
    handoff.fd = sv[0];
    handoff.addr.sin_family = AF_INET;
    handoff.addr.sin_addr.s_addr = htonl(0x08080808u);
    handoff.addr.sin_port = htons(6881);
    handoff.pending = pending;
    handoff.pending_len = (uint32_t)sizeof(pending);
    torrent_stash_peer(hash, &handoff);

    torrent_t torrent = {0};
    memcpy(torrent.mi.info_hash, hash, 20);
    torrent.mi.num_pieces = 1;
    piece_mgr_t pm = {0};
    uint8_t our_bf = 0;
    pm.available_bf = &our_bf;
    pm.num_pieces = 1;
    torrent.pm = &pm;
    memset(torrent.peer_id, 0x11, 20);
    torrent.listen_port = 51413;

    assert(torrent_adopt_stashed_peers(&torrent) == 1);
    assert(torrent.num_peers == 1);
    peer_t *p = torrent.peers[0];
    assert(p != NULL);
    assert(p->state == PS_ACTIVE);
    assert(p->am_choked == 0);
    assert(p->am_interested == 1);
    assert(p->bitfield != NULL);
    assert((p->bitfield[0] & 0x80) != 0);
    assert(p->fd == sv[0]);

    /* Duplicate compact IP must not queue a second dial. */
    uint8_t compact[6];
    memcpy(compact, &handoff.addr.sin_addr.s_addr, 4);
    memcpy(compact + 4, &handoff.addr.sin_port, 2);
    assert(torrent_add_initial_peers(&torrent, compact, 1) == 0);

    peer_destroy(p);
    torrent.peers[0] = NULL;
    net_close(sv[1]);
    torrent_drop_stashed_peers(hash);
}

static int accept_sink(void *user, uint32_t file, int64_t offset,
                        const uint8_t *data, size_t len) {
    (void)file; (void)offset; (void)data;
    *(size_t *)user += len;
    return 1;
}

static void test_sink_ring_retains_only_verified_pieces(void) {
    char dir[] = "/tmp/pipensx-seed-ring-XXXXXX";
    assert(mkdtemp(dir));
    uint8_t data[16384], hashes[60];
    memset(data, 42, sizeof(data));
    for (int i = 0; i < 3; ++i) sha1(data, sizeof(data), hashes + 20 * i);
    mi_file_t file = {0};
    strcpy(file.path, "payload.nsp"); file.length = 3 * sizeof(data);
    metainfo_t mi = {0};
    strcpy(mi.name, "payload.nsp");
    mi.piece_length = sizeof(data); mi.total_length = file.length;
    mi.num_pieces = 3; mi.num_files = 1; mi.files = &file; mi.piece_hashes = hashes;
    size_t consumed = 0;
    storage_file_config_t config = {0};
    config.mode = STORAGE_FILE_SINK; config.sink = accept_sink; config.user = &consumed;
    torrent_t t = {0};
    t.mi = mi; t.upload_enabled = 1;
    t.store = storage_open_ex(&mi, dir, &config); assert(t.store);
    t.pm = piece_mgr_create(&mi, t.store); assert(t.pm);
    t.pm->verified_data_cb = cache_verified; t.pm->verified_data_user = &t;
    torrent_set_seed_cache_limit(&t, 2 * sizeof(data));
    data[0] ^= 1;
    assert(piece_mgr_got_block(t.pm, 0, 0, data, sizeof(data)) > 0);
    piece_mgr_hash_flush(t.pm);
    assert(t.pm->num_done == 0 && consumed == 0 && !seed_cache_get(t.seed_cache, 0));
    data[0] ^= 1;
    for (uint32_t i = 0; i < 3; ++i) {
        assert(piece_mgr_got_block(t.pm, i, 0, data, sizeof(data)) > 0);
        piece_mgr_hash_flush(t.pm);
    }
    assert(consumed == 3 * sizeof(data) && t.pm->num_done == 3);
    assert(bf_has(t.pm->have_bf, 0) && !bf_has(t.pm->available_bf, 0));
    assert(bf_has(t.pm->available_bf, 1) && bf_has(t.pm->available_bf, 2));
    uint8_t block[16384];
    assert(!read_upload(&t, 0, 0, block, sizeof(block)));
    assert(read_upload(&t, 1, 0, block, sizeof(block)) && !memcmp(data, block, sizeof(data)));
    torrent_enter_upload_only(&t, 1);
    int64_t downloaded, left;
    t.downloaded = 54321;
    torrent_announce_totals(&t, &downloaded, &left);
    assert(downloaded == 54321 && left == sizeof(data));
    assert(t.upload_only && t.available_pieces == 2);
    torrent_set_seed_cache_limit(&t, 0);
    assert(!t.seed_cache && !t.available_pieces && t.pm->num_done == 3);
    piece_mgr_destroy(t.pm); storage_close(t.store); rmdir(dir);
}

static void test_seeding_releases_utp_slots_held_by_seeds(void) {
    torrent_t t = {0};
    piece_mgr_t pm = {0};
    pm.num_pieces = 10;
    t.pm = &pm;
    peer_ctx_t ctx = {0};
    ctx.num_pieces = 10;
    ctx.bf_bytes = 2;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    for (int i = 0; i < MAX_UTP_PEERS; ++i) {
        addr.sin_addr.s_addr = htonl(0x08080800u + (uint32_t)i);
        addr.sin_port = htons(6881);
        peer_t *p = peer_create_utp(NULL, addr, &ctx);
        assert(p);
        p->state = PS_ACTIVE;
        p->connect_time_ms = 1000;
        p->bitfield[0] = 255;
        p->bitfield[1] = 0xc0;
        t.peers[i] = p;
        ++t.num_peers;
    }
    t.peers[0]->peer_interested = 1;
    t.peers[1]->bitfield[0] = 0x80;
    t.peers[2]->bitfield[0] = 0x80;
    t.peers[2]->remote_upload_only = 1;
    t.peers[3]->connect_time_ms = 9999;
    t.peers[4]->holepunch_enabled = t.peers[5]->holepunch_enabled = 1;
    t.peers[4]->peer_ext_holepunch = t.peers[5]->peer_ext_holepunch = 7;
    drop_seed_only_peers(&t, 10000);
    assert(count_utp_peers(&t) == MAX_UTP_PEERS);
    t.upload_only = 1;
    drop_seed_only_peers(&t, 10000);
    assert(t.num_peers == 4 && count_utp_peers(&t) == 4);
    assert(t.peers[0] && t.peers[1] && t.peers[3]);
    assert(!t.peers[2] && t.peers[4] && !t.peers[5]);
    t.peers[0]->peer_interested = 0;
    drop_seed_only_peers(&t, 20000);
    assert(t.num_peers == 2 && t.peers[1] && t.peers[4]);
    peer_destroy(t.peers[1]);
    peer_destroy(t.peers[4]);
}

static void test_holepunch_promotes_coordinated_endpoint(void) {
    torrent_t t = {0};
    t.utp = (utp_context*)(uintptr_t)1;
    peer_t introducer = {0};
    introducer.holepunch_enabled = 1;
    introducer.peer_ext_holepunch = 7;
    uint32_t first = htonl(0x08080808u), target = htonl(0x09090909u), ip;
    uint16_t port = htons(6881), got_port;
    uint8_t no_mse, use_utp;
    assert(queue_push(&t, first, port));
    assert(queue_push(&t, target, port));
    cb_holepunch(&t, &introducer, 1, target, port, 0);
    assert(queue_pop(&t, &ip, &got_port, &no_mse, &use_utp));
    assert(ip == target && got_port == port && use_utp && !no_mse);
    assert(queue_pop(&t, &ip, &got_port, &no_mse, &use_utp) && ip == first);
    blocklist_add(&t, target, port, now_ms());
    remember_holepunch(&t, target, port, now_ms());
    introducer.last_holepunch_ms = 0;
    cb_holepunch(&t, &introducer, 1, target, port, 0);
    assert(queue_pop(&t, &ip, &got_port, &no_mse, &use_utp) && ip == target && use_utp);
    assert(!blocklist_blocked(&t, target, port, now_ms()));
    introducer.last_holepunch_ms = 0;
    cb_holepunch(&t, &introducer, 1, htonl(0x0a000001u), port, 0);
    assert(!t.qsize);
}

static void test_holepunch_relays_only_connected_peers(void) {
    torrent_t t = {0};
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    peer_t initiator = {0}, target = {0};
    initiator.fd = a[0]; target.fd = b[0];
    initiator.state = target.state = PS_ACTIVE;
    initiator.holepunch_enabled = target.holepunch_enabled = 1;
    initiator.peer_ext_holepunch = 7; target.peer_ext_holepunch = 9;
    initiator.addr.sin_addr.s_addr = htonl(0x08080404u);
    target.addr.sin_addr.s_addr = htonl(0x01010101u);
    initiator.addr.sin_port = target.addr.sin_port = htons(6881);
    t.peers[0] = &initiator; t.peers[1] = &target;
    cb_holepunch(&t, &initiator, 0, target.addr.sin_addr.s_addr,
                 target.addr.sin_port, 0);
    uint8_t frame[18];
    assert(recv(a[1], frame, 14, MSG_WAITALL) == 14);
    assert(frame[5] == 7 && frame[6] == 1);
    assert(!memcmp(frame + 8, &target.addr.sin_addr.s_addr, 4));
    assert(recv(b[1], frame, 14, MSG_WAITALL) == 14);
    assert(frame[5] == 9 && frame[6] == 1);
    assert(!memcmp(frame + 8, &initiator.addr.sin_addr.s_addr, 4));
    initiator.last_holepunch_ms = 0;
    cb_holepunch(&t, &initiator, 0, htonl(0x09090909u), htons(9999), 0);
    assert(recv(a[1], frame, sizeof(frame), MSG_WAITALL) == sizeof(frame));
    assert(frame[5] == 7 && frame[6] == 2 && frame[17] == 2);
    close(a[0]); close(a[1]); close(b[0]); close(b[1]);
}

static void test_accept_incoming_utp_on_advertised_port(void) {
    torrent_t server = {0}, client = {0};
    piece_mgr_t server_pm = {0}, client_pm = {0};
    uint8_t available = 0x80, empty = 0;
    server_pm.num_pieces = client_pm.num_pieces = 1;
    server_pm.available_bf = &available; client_pm.available_bf = &empty;
    server.pm = &server_pm; client.pm = &client_pm;
    server.mi.num_pieces = client.mi.num_pieces = 1;
    server.mi.piece_length = client.mi.piece_length = 16384;
    server.mi.total_length = client.mi.total_length = 16384;
    memset(server.mi.info_hash, 0xab, 20); memset(client.mi.info_hash, 0xab, 20);
    memset(server.peer_id, 1, 20); memset(client.peer_id, 2, 20);
    server.upload_only = 1;
    server.listen_fd = net_tcp_listen(0, 4);
    assert(server.listen_fd != INVALID_SOCK);
    server.listen_port = net_local_port(server.listen_fd);
    utp_setup(&server); utp_setup(&client);
    assert(server.utp && client.utp);
    assert(net_local_port(server.utp_fd) == server.listen_port);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(server.listen_port);
    peer_ctx_t ctx; fill_ctx(&client, &ctx); ctx.use_mse = 0;
    struct UTPSocket *us = utp_create_socket(client.utp);
    assert(us);
    peer_t *outgoing = peer_create_utp(us, addr, &ctx);
    assert(outgoing);
    client.peers[0] = outgoing; client.num_peers = 1;
    utp_set_userdata(us, outgoing);
    assert(utp_connect(us, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    uint64_t deadline = now_ms() + 5000;
    while (now_ms() < deadline) {
        utp_drain_socket(&server); utp_drain_socket(&client);
        utp_check_timeouts(server.utp); utp_check_timeouts(client.utp);
        if (server.num_peers == 1 && server.peers[0]->state == PS_ACTIVE &&
            outgoing->state == PS_ACTIVE && bf_has(outgoing->bitfield, 0) &&
            server.peers[0]->peer_ext_holepunch && outgoing->peer_ext_holepunch) break;
        usleep(1000);
    }
    assert(server.num_peers == 1 && server.peers[0]->incoming);
    assert(server.peers[0]->transport == TRANSPORT_UTP);
    assert(server.peers[0]->state == PS_ACTIVE && outgoing->state == PS_ACTIVE);
    assert(bf_has(outgoing->bitfield, 0));
    assert(server.peers[0]->peer_ext_holepunch == EXT_HOLEPUNCH_ID);
    assert(outgoing->peer_ext_holepunch == EXT_HOLEPUNCH_ID);
    peer_destroy(server.peers[0]); peer_destroy(outgoing);
    utp_destroy(server.utp); utp_destroy(client.utp);
    net_close(server.utp_fd); net_close(client.utp_fd); net_close(server.listen_fd);
}

static void test_pex_routes_holepunch_to_source(void) {
    torrent_t t = {0};
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    peer_t other = {0}, source = {0};
    other.fd = a[0]; source.fd = b[0];
    other.state = source.state = PS_ACTIVE;
    other.holepunch_enabled = source.holepunch_enabled = 1;
    other.peer_ext_holepunch = source.peer_ext_holepunch = 7;
    source.addr.sin_addr.s_addr = htonl(0x01010101u);
    source.addr.sin_port = htons(6881);
    t.utp = (utp_context*)(uintptr_t)1;
    t.peers[0] = &other; t.peers[1] = &source;
    const uint8_t endpoints[] = {8,8,4,4,0x1a,0xe1, 9,9,9,9,0x1a,0xe1};
    const uint8_t flags[] = {0x0e, 0x0c};
    t.upload_only = 1;
    cb_pex(&t, &source, endpoints, flags, 2);
    assert(t.pex_route_next == 1 && t.qsize == 1);
    assert(holepunch_pending(&t, htonl(0x09090909u), htons(6881), now_ms()));
    uint8_t frame[14];
    assert(recv(b[1], frame, sizeof(frame), MSG_WAITALL) == sizeof(frame));
    assert(frame[5] == 7 && frame[6] == 0);
    assert(recv(a[1], frame, sizeof(frame), MSG_DONTWAIT) == -1);
    t.mi.is_private = 1;
    cb_pex(&t, &source, endpoints, flags, 2);
    assert(t.pex_route_next == 1);
    close(a[0]); close(a[1]); close(b[0]); close(b[1]);
}

static void test_utp_bind_failure_preserves_transport(void) {
    int occupied = socket(AF_INET, SOCK_DGRAM, 0);
    assert(occupied >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    assert(bind(occupied, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    torrent_t t = {0};
    t.listen_port = net_local_port(occupied);
    assert(t.listen_port);
    utp_setup(&t);
    assert(t.utp && t.utp_fd != INVALID_SOCK);
    utp_destroy(t.utp);
    net_close(t.utp_fd); net_close(occupied);
}

static void test_metainfo_overflow_and_validation(void) {
    metainfo_t mi;

    /* C1: 64-bit piece-count quotient truncation attack.
       total_length = (1LL << 46) + 16384 + 1 (< MAX_TOTAL_LENGTH = 1LL << 50),
       piece_length = 16384 -> expected_pieces = 0x100000002ULL, which used to
       truncate via (uint32_t) to 2 and match a 40-byte "pieces" string. */
    assert(!parse_single(16384, (1LL << 46) + 16384 + 1, 2, &mi));

    /* Zero pieces / zero total length must be rejected. */
    assert(!parse_single(16384, 0, 0, &mi));
    assert(!parse_single(16384, 0, 1, &mi));
    {
        const char no_len[] =
            "d4:infod4:name4:test12:piece lengthi16384e6:pieces20:"
            "HHHHHHHHHHHHHHHHHHHHee";
        assert(!metainfo_parse((const uint8_t *)no_len, sizeof(no_len) - 1, &mi));
    }
    {
        const char empty_files[] =
            "d4:infod5:filesle4:name4:test12:piece lengthi16384e6:pieces0:ee";
        assert(!metainfo_parse((const uint8_t *)empty_files,
                               sizeof(empty_files) - 1, &mi));
    }
    {
        const char zero_total_multi[] =
            "d4:infod5:filesld6:lengthi0e4:pathl5:a.txteed6:lengthi0e4:pathl5:b.txteee"
            "4:name4:test12:piece lengthi16384e6:pieces0:ee";
        assert(!metainfo_parse((const uint8_t *)zero_total_multi,
                               sizeof(zero_total_multi) - 1, &mi));
    }
    {
        /* Multi-file with a 0-byte file alongside a non-empty file is valid. */
        const char mixed_multi[] =
            "d4:infod5:filesld6:lengthi0e4:pathl5:a.txteed6:lengthi100e4:pathl5:b.txteee"
            "4:name4:test12:piece lengthi16384e6:pieces20:HHHHHHHHHHHHHHHHHHHHee";
        assert(metainfo_parse((const uint8_t *)mixed_multi,
                              sizeof(mixed_multi) - 1, &mi) == 1);
        assert(mi.num_files == 2 && mi.total_length == 100);
        metainfo_free(&mi);
    }

    /* Multi-file running-total overflow past MAX_TOTAL_LENGTH (each file <= cap). */
    {
        char buf[1024];
        long long half_plus = (MAX_TOTAL_LENGTH / 2) + 1;
        size_t n = (size_t)snprintf(
            buf, sizeof(buf),
            "d4:infod5:filesld6:lengthi%llde4:pathl5:a.binee"
            "d6:lengthi%llde4:pathl5:b.bineee"
            "4:name4:test12:piece lengthi%llde6:pieces20:",
            half_plus, half_plus, (long long)MAX_PIECE_LENGTH);
        memcpy(buf + n, "HHHHHHHHHHHHHHHHHHHHee", 22);
        n += 22;
        assert(!metainfo_parse((const uint8_t *)buf, n, &mi));
    }

    /* Non-dict entry in files list must be rejected (not skipped). */
    {
        const char non_dict_file[] =
            "d4:infod5:filesli42ed6:lengthi100e4:pathl5:a.txteee"
            "4:name4:test12:piece lengthi16384e6:pieces20:HHHHHHHHHHHHHHHHHHHHee";
        assert(!metainfo_parse((const uint8_t *)non_dict_file,
                               sizeof(non_dict_file) - 1, &mi));
    }

    /* Multi-file dict missing "length" key must be rejected. */
    {
        const char missing_file_len[] =
            "d4:infod5:filesld4:pathl5:a.txteed6:lengthi100e4:pathl5:b.txteee"
            "4:name4:test12:piece lengthi16384e6:pieces20:HHHHHHHHHHHHHHHHHHHHee";
        assert(!metainfo_parse((const uint8_t *)missing_file_len,
                               sizeof(missing_file_len) - 1, &mi));
    }
}

static void test_peer_handoff_rejects_oversized_pending(void) {
    uint8_t hash[20];
    memset(hash, 0xcd, sizeof(hash));
    torrent_drop_stashed_peers(hash);

    const uint32_t max_pending = (256u * 1024u) + 4u;
    uint8_t *big = malloc(max_pending + 1u);
    assert(big != NULL);
    memset(big, 0x5a, max_pending + 1u);

    /* Oversized pending buffer must be rejected (never truncated) and fd closed. */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    torrent_peer_handoff_t in = {0};
    in.fd = sv[0];
    in.addr.sin_family = AF_INET;
    in.addr.sin_addr.s_addr = htonl(0x01020304u);
    in.addr.sin_port = htons(6881);
    in.pending = big;
    in.pending_len = max_pending + 1u;
    torrent_stash_peer(hash, &in);

    torrent_peer_handoff_t out[PEER_HANDOFF_MAX];
    assert(torrent_take_stashed_peers(hash, out, PEER_HANDOFF_MAX) == 0);
    /* sv[0] must have been closed, so reading sv[1] sees EOF. */
    uint8_t dummy = 0;
    assert(recv(sv[1], &dummy, 1, 0) == 0);
    close(sv[1]);

    /* Non-zero pending_len with NULL pending pointer must also be rejected. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    in.fd = sv[0];
    in.pending = NULL;
    in.pending_len = 16;
    torrent_stash_peer(hash, &in);
    assert(torrent_take_stashed_peers(hash, out, PEER_HANDOFF_MAX) == 0);
    assert(recv(sv[1], &dummy, 1, 0) == 0);
    close(sv[1]);

    /* Exact PEER_HANDOFF_PENDING_MAX is still accepted intact. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    in.fd = sv[0];
    in.pending = big;
    in.pending_len = max_pending;
    torrent_stash_peer(hash, &in);
    assert(torrent_take_stashed_peers(hash, out, PEER_HANDOFF_MAX) == 1);
    assert(out[0].fd == sv[0]);
    assert(out[0].pending_len == max_pending);
    assert(out[0].pending != NULL && memcmp(out[0].pending, big, max_pending) == 0);
    free((void *)out[0].pending);
    close(sv[0]);
    close(sv[1]);
    free(big);
    torrent_drop_stashed_peers(hash);
}

static void test_compact_peer_unaligned_decode(void) {
    torrent_t t = {0};
    /* Offset by +1 to ensure 4-byte/2-byte unaligned source addresses. */
    uint8_t raw[1 + 12] = {
        0xFF,
        8, 8, 4, 4, 0x1A, 0xE1,
        1, 1, 1, 1, 0x1A, 0xE2,
    };
    cb_peers(&t, raw + 1, 1);
    announce_push_results(&t, raw + 7, 1);
    assert(t.qsize == 2);
    assert(t.queue[0].ip == htonl(0x08080404u));
    assert(t.queue[0].port == htons(6881));
    assert(t.queue[1].ip == htonl(0x01010101u));
    assert(t.queue[1].port == htons(6882));
}

static void test_stopped_announce_tracked_drain(void) {
    int silent = socket(AF_INET, SOCK_DGRAM, 0);
    assert(silent >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(silent, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(silent, (struct sockaddr *)&addr, &alen) == 0);

    torrent_t t = {0};
    t.mi.num_trackers = 1;
    snprintf(t.mi.trackers[0], sizeof(t.mi.trackers[0]),
             "udp://127.0.0.1:%u", (unsigned)ntohs(addr.sin_port));
    t.listen_port = 51413;
    announce_stopped_async(&t);
    uint64_t t0 = now_ms();
    torrent_wait_stopped_announces();
    uint64_t dt = now_ms() - t0;
    assert(atomic_load(&g_stopped_announces) == 0);
    assert(dt < 1000);
    close(silent);
}

static void test_rate_freeze_resume_guard_protects_all_peers(void) {
    torrent_t torrent = {0};
    peer_t peers[4];
    memset(peers, 0, sizeof(peers));
    for (int i = 0; i < 4; ++i) {
        peers[i].state = PS_ACTIVE;
        peers[i].dl_rate_bps = 4 * 1024 * 1024;
        torrent.peers[i] = &peers[i];
    }

    torrent_set_rate_freeze(&torrent, 1);
    sample_peer_rates(&torrent, 1000, 0);
    torrent_set_rate_freeze(&torrent, 0);
    assert(torrent.rate_resume_guard_ms == RATE_FREEZE_RESUME_GUARD_MS);

    /* First 1 s post-resume interval: guard decrements ONCE (2000 -> 1000),
       so all 4 peers keep their EMA untouched. */
    for (int i = 0; i < 4; ++i)
        peers[i].downloaded += 16 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    assert(torrent.rate_resume_guard_ms == RATE_FREEZE_RESUME_GUARD_MS - 1000);
    for (int i = 0; i < 4; ++i)
        assert(peers[i].dl_rate_bps == 4 * 1024 * 1024);

    /* Second 1 s post-resume interval: guard expires (1000 -> 0), all 4 still held. */
    for (int i = 0; i < 4; ++i)
        peers[i].downloaded += 16 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    assert(torrent.rate_resume_guard_ms == 0);
    for (int i = 0; i < 4; ++i)
        assert(peers[i].dl_rate_bps == 4 * 1024 * 1024);

    /* Third 1 s interval: guard is 0, all 4 peers sample normally now. */
    for (int i = 0; i < 4; ++i)
        peers[i].downloaded += 8 * 1024 * 1024;
    sample_peer_rates(&torrent, 1000, 0);
    for (int i = 0; i < 4; ++i)
        assert(peers[i].dl_rate_bps > 4 * 1024 * 1024);
}

static void test_utp_mse_fallback_and_choke_release(void) {
    char dir[] = "/tmp/pipensx-utp-fb-XXXXXX";
    assert(mkdtemp(dir));
    uint8_t data[16384], hash[20];
    memset(data, 0x33, sizeof(data));
    sha1(data, sizeof(data), hash);
    mi_file_t file = {0};
    strcpy(file.path, "a.bin");
    file.length = sizeof(data);
    metainfo_t mi = {0};
    strcpy(mi.name, "a.bin");
    mi.piece_length = sizeof(data);
    mi.total_length = sizeof(data);
    mi.num_pieces = 1;
    mi.num_files = 1;
    mi.files = &file;
    mi.piece_hashes = hash;

    size_t consumed = 0;
    storage_file_config_t cfg = {0};
    cfg.mode = STORAGE_FILE_SINK;
    cfg.sink = accept_sink;
    cfg.user = &consumed;

    torrent_t t = {0};
    t.mi = mi;
    t.listen_fd = INVALID_SOCK;
    t.utp_fd = INVALID_SOCK;
    t.store = storage_open_ex(&mi, dir, &cfg);
    assert(t.store);
    t.pm = piece_mgr_create(&mi, t.store);
    assert(t.pm);
    t.startup_verifying = 0;
    t.utp = (utp_context *)(uintptr_t)1;

    /* 1. μTP peer failing during PS_MSE must preserve state across utp_mark_dead
          and requeue as μTP-plaintext (no_mse=1, use_utp=1) instead of blocklisting. */
    peer_ctx_t ctx;
    fill_ctx(&t, &ctx);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x08080404u);
    addr.sin_port = htons(6881);
    peer_t *mse_peer = peer_create_utp(NULL, addr, &ctx);
    assert(mse_peer);
    mse_peer->state = PS_MSE;
    utp_mark_dead(mse_peer);
    assert(mse_peer->state == PS_DEAD && mse_peer->dead_during_mse == 1);
    /* Second utp_mark_dead (e.g. DESTROYING after EOF) must keep dead_during_mse. */
    utp_mark_dead(mse_peer);
    assert(mse_peer->dead_during_mse == 1);

    t.peers[0] = mse_peer;
    t.num_peers = 1;
    t.last_tracker_ms = now_ms();
    t.speed_time_ms = now_ms();
    t.last_connect_ms = now_ms();
    /* Reap PS_DEAD directly through the torrent_tick reaper path (note:
       t.utp_fd == INVALID_SOCK so poll/utp_drain_socket skip the sentinel). */
    t.utp = NULL;
    torrent_tick(&t);
    assert(t.peers[0] == NULL && t.num_peers == 0);
    assert(t.utp_qsize == 1);
    assert(t.utp_queue[t.utp_qhead].ip == addr.sin_addr.s_addr);
    assert(t.utp_queue[t.utp_qhead].port == addr.sin_port);
    assert(t.utp_queue[t.utp_qhead].no_mse == 1 && t.utp_queue[t.utp_qhead].use_utp == 1);
    assert(!blocklist_blocked(&t, addr.sin_addr.s_addr, addr.sin_port, now_ms()));

    /* 2. μTP non-FAST peer sending MSG_CHOKE must release queued requests immediately. */
    peer_t *utp_peer = peer_create_utp(NULL, addr, &ctx);
    assert(utp_peer);
    utp_peer->state = PS_ACTIVE;
    utp_peer->am_choked = 0;
    utp_peer->supports_fast = 0;
    utp_peer->last_recv_ms = now_ms();
    utp_peer->pipeline[0] = (block_req_t){0, 0, BLOCK_SIZE, now_ms()};
    utp_peer->pipeline_len = 1;
    piece_mgr_mark_block_requested(t.pm, 0, 0);
    assert(piece_mgr_block_request_count(t.pm, 0, 0) == 1);

    uint8_t choke_frame[5] = {0, 0, 0, 1, MSG_CHOKE};
    assert(peer_rbuf_append(utp_peer, choke_frame, sizeof(choke_frame)) == 0);
    assert(peer_process(utp_peer, &ctx, cb_block, cb_have, cb_peers, &t) == 0);
    assert(utp_peer->am_choked == 1);
    t.peers[0] = utp_peer;
    t.num_peers = 1;
    torrent_tick(&t);
    assert(utp_peer->pipeline_len == 0);
    assert(piece_mgr_block_request_count(t.pm, 0, 0) == 0);
    assert(utp_peer->telemetry_released_requests == 1);

    peer_destroy(utp_peer);
    t.peers[0] = NULL;
    piece_mgr_destroy(t.pm);
    storage_close(t.store);
    rmdir(dir);
}

static void test_submit_web_piece_hashing_oom_and_cancel(void) {
    char dir[] = "/tmp/pipensx-web-piece-XXXXXX";
    assert(mkdtemp(dir));
    uint8_t p0[32768], p1[32768], hashes[40];
    memset(p0, 0x11, sizeof(p0));
    memset(p1, 0x22, sizeof(p1));
    sha1(p0, sizeof(p0), hashes);
    sha1(p1, sizeof(p1), hashes + 20);

    mi_file_t file = {0};
    strcpy(file.path, "w.bin");
    file.length = sizeof(p0) + sizeof(p1);
    metainfo_t mi = {0};
    strcpy(mi.name, "w.bin");
    mi.piece_length = sizeof(p0);
    mi.total_length = file.length;
    mi.num_pieces = 2;
    mi.num_files = 1;
    mi.files = &file;
    mi.piece_hashes = hashes;

    size_t consumed = 0;
    storage_file_config_t cfg = {0};
    cfg.mode = STORAGE_FILE_SINK;
    cfg.sink = accept_sink;
    cfg.user = &consumed;

    torrent_t t = {0};
    t.mi = mi;
    t.listen_fd = INVALID_SOCK;
    t.utp_fd = INVALID_SOCK;
    t.store = storage_open_ex(&mi, dir, &cfg);
    assert(t.store);
    t.pm = piece_mgr_create(&mi, t.store);
    assert(t.pm);

    /* 1. Piece already in PS_HASHING returns 0 immediately (not 1). */
    t.pm->slots[0].state = PS_HASHING;
    assert(torrent_submit_web_piece(&t, 0, p0, sizeof(p0)) == 0);
    t.pm->slots[0].state = PS_EMPTY;

    /* 2. Attach an active peer with in-flight requests for piece 1's 2 blocks. */
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(net_set_nonblock(fds[0]) && net_set_nonblock(fds[1]));
    peer_ctx_t ctx;
    fill_ctx(&t, &ctx);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x08080404u);
    addr.sin_port = htons(6881);
    peer_t *peer = peer_create(fds[0], addr, &ctx);
    assert(peer);
    peer->state = PS_ACTIVE;
    peer->pipeline[0] = (block_req_t){1, 0, BLOCK_SIZE, now_ms()};
    peer->pipeline[1] = (block_req_t){1, BLOCK_SIZE, BLOCK_SIZE, now_ms()};
    peer->pipeline_len = 2;
    piece_mgr_mark_block_requested(t.pm, 1, 0);
    piece_mgr_mark_block_requested(t.pm, 1, 1);
    t.peers[0] = peer;
    t.num_peers = 1;

    /* 3. Transient piece-buffer OOM returns 0 immediately without marking PS_PENDING
          or cancelling peer requests. piece_mgr_got_block calls piece_buf_get twice
          (once before and once after draining hash results), so fail 2 allocs. */
    piece_mgr_debug_fail_next_allocs(2);
    assert(torrent_submit_web_piece(&t, 1, p1, sizeof(p1)) == 0);
    assert(t.pm->slots[1].state == PS_EMPTY);
    assert(t.downloaded == 0);
    assert(peer->pipeline_len == 2);
    uint8_t wire[64];
    assert(recv(fds[1], wire, sizeof(wire), MSG_DONTWAIT) == -1);

    /* 4. Normal submit stores piece 1 and cancels both in-flight peer requests. */
    int r = torrent_submit_web_piece(&t, 1, p1, sizeof(p1));
    assert(r == 1 || r == 2);
    piece_mgr_hash_flush(t.pm);
    assert(bf_has(t.pm->have_bf, 1));
    assert(peer->pipeline_len == 0);
    assert(peer->telemetry_cancelled_requests == 2);
    ssize_t n = recv(fds[1], wire, sizeof(wire), MSG_DONTWAIT);
    assert(n >= 34); /* 2 x 17-byte MSG_CANCEL (plus optional 9-byte MSG_HAVE) */
    assert(wire[4] == MSG_CANCEL && wire[17 + 4] == MSG_CANCEL);

    peer_destroy(peer);
    t.peers[0] = NULL;
    close(fds[1]);
    piece_mgr_destroy(t.pm);
    storage_close(t.store);
    rmdir(dir);
}

static void test_enter_upload_only_cancel_failure_no_double_decrement(void) {
    char dir[] = "/tmp/pipensx-uo-cancel-XXXXXX";
    assert(mkdtemp(dir));
    uint8_t p0[32768], hash[20];
    memset(p0, 0x44, sizeof(p0));
    sha1(p0, sizeof(p0), hash);
    mi_file_t file = {0};
    strcpy(file.path, "u.bin");
    file.length = sizeof(p0);
    metainfo_t mi = {0};
    strcpy(mi.name, "u.bin");
    mi.piece_length = sizeof(p0);
    mi.total_length = sizeof(p0);
    mi.num_pieces = 1;
    mi.num_files = 1;
    mi.files = &file;
    mi.piece_hashes = hash;

    size_t consumed = 0;
    storage_file_config_t cfg = {0};
    cfg.mode = STORAGE_FILE_SINK;
    cfg.sink = accept_sink;
    cfg.user = &consumed;

    torrent_t t = {0};
    t.mi = mi;
    t.store = storage_open_ex(&mi, dir, &cfg);
    assert(t.store);
    t.pm = piece_mgr_create(&mi, t.store);
    assert(t.pm);

    /* Peer with broken fd + full send buffer so peer_cancel_block fails on first cancel. */
    peer_ctx_t ctx;
    fill_ctx(&t, &ctx);
    struct sockaddr_in addr = {0};
    peer_t *p = peer_create(INVALID_SOCK, addr, &ctx);
    assert(p);
    p->state = PS_ACTIVE;
    p->sbuf_heap = calloc(1, PEER_SBUF_MAX_SIZE);
    assert(p->sbuf_heap);
    p->sbuf_cap = PEER_SBUF_MAX_SIZE;
    p->sbuf_len = PEER_SBUF_MAX_SIZE;
    p->pipeline[0] = (block_req_t){0, 0, BLOCK_SIZE, now_ms()};
    p->pipeline[1] = (block_req_t){0, BLOCK_SIZE, BLOCK_SIZE, now_ms()};
    p->pipeline_len = 2;
    /* Add a second peer's request count on block 1 so a double decrement would
       drop request_counts[1] from 2 -> 0 instead of 2 -> 1. */
    piece_mgr_mark_block_requested(t.pm, 0, 0);
    piece_mgr_mark_block_requested(t.pm, 0, 1);
    piece_mgr_mark_block_requested(t.pm, 0, 1);
    t.peers[0] = p;
    t.num_peers = 1;

    torrent_enter_upload_only(&t, 1);
    assert(p->pipeline_len == 0);
    assert(piece_mgr_block_request_count(t.pm, 0, 0) == 0);
    /* Must be 1 (decremented once), NOT 0 (double-decremented). */
    assert(piece_mgr_block_request_count(t.pm, 0, 1) == 1);

    peer_destroy(p);
    t.peers[0] = NULL;
    piece_mgr_destroy(t.pm);
    storage_close(t.store);
    rmdir(dir);
}

static void test_enter_upload_only_joins_hash_and_frees_buffers(void) {
    char dir[] = "/tmp/pipensx-upload-free-XXXXXX";
    assert(mkdtemp(dir));

    uint8_t piece_data[2 * BLOCK_SIZE];
    memset(piece_data, 0x5A, sizeof(piece_data));
    uint8_t hashes[20];
    sha1(piece_data, sizeof(piece_data), hashes);

    mi_file_t file = {0};
    snprintf(file.path, sizeof(file.path), "a.bin");
    file.length = sizeof(piece_data);
    metainfo_t mi = {0};
    snprintf(mi.name, sizeof(mi.name), "a.bin");
    mi.piece_length = sizeof(piece_data);
    mi.total_length = sizeof(piece_data);
    mi.num_pieces = 1;
    mi.piece_hashes = hashes;
    mi.num_files = 1;
    mi.files = &file;

    torrent_t t = {0};
    t.mi = mi;
    t.store = storage_open(&mi, dir);
    assert(t.store);
    t.pm = piece_mgr_create(&mi, t.store);
    assert(t.pm);

    assert(piece_mgr_got_block(t.pm, 0, 0, piece_data, BLOCK_SIZE) == 1);
    assert(piece_mgr_got_block(t.pm, 0, BLOCK_SIZE,
                               piece_data + BLOCK_SIZE, BLOCK_SIZE) == 1);
    piece_mgr_hash_flush(t.pm);
    assert(t.pm->hash_started == 1);
    assert(t.pm->buf_pool_count == 1);
    assert(piece_mgr_verify_piece(t.pm, 0) == 1);
    assert(t.pm->verify_buf != NULL);

    torrent_enter_upload_only(&t, 1);
    assert(t.pm->hash_started == 0);
    assert(t.pm->buf_pool_count == 0);
    assert(t.pm->verify_buf == NULL);

    piece_mgr_destroy(t.pm);
    storage_close(t.store);
    char path[256];
    snprintf(path, sizeof(path), "%s/a.bin", dir);
    unlink(path);
    rmdir(dir);
}

static void test_schedule_requests_uses_first_requestable_block(void) {
    uint8_t hashes[20] = {0};
    mi_file_t file = {0};
    snprintf(file.path, sizeof(file.path), "sched.bin");
    file.length = 24 * BLOCK_SIZE;
    metainfo_t mi = {0};
    snprintf(mi.name, sizeof(mi.name), "sched.bin");
    mi.piece_length = 24 * BLOCK_SIZE;
    mi.total_length = 24 * BLOCK_SIZE;
    mi.num_pieces = 1;
    mi.piece_hashes = hashes;
    mi.num_files = 1;
    mi.files = &file;

    torrent_t t = {0};
    t.mi = mi;
    t.pm = piece_mgr_create(&mi, NULL);
    t.request_pipeline_limit = 8;
    assert(t.pm);

    int fds1[2], fds2[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds1) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds2) == 0);
    assert(net_set_nonblock(fds1[0]) && net_set_nonblock(fds2[0]));

    peer_ctx_t ctx;
    fill_ctx(&t, &ctx);
    struct sockaddr_in addr = {0};
    peer_t *p1 = peer_create(fds1[0], addr, &ctx);
    peer_t *p2 = peer_create(fds2[0], addr, &ctx);
    assert(p1 && p2);
    p1->state = p2->state = PS_ACTIVE;
    p1->am_choked = p2->am_choked = 0;
    p1->last_piece_ms = p2->last_piece_ms = 1;
    p1->dl_rate_bps = p2->dl_rate_bps = 1024ULL * 1024ULL;
    bf_set(p1->bitfield, 0);
    bf_set(p2->bitfield, 0);

    schedule_requests(&t, p1, 1000);
    assert(p1->pipeline_len == 8);
    assert(t.pm->slots[0].first_requestable_block == 8);

    schedule_requests(&t, p2, 1000);
    assert(p2->pipeline_len == 8);
    assert(p2->pipeline[0].offset == 8 * BLOCK_SIZE);
    assert(t.pm->slots[0].first_requestable_block == 16);

    /* Releasing block 2 rewinds the cursor; next schedule picks block 2 first. */
    piece_mgr_clear_block_requested(t.pm, 0, 2);
    assert(t.pm->slots[0].first_requestable_block == 2);
    t.request_pipeline_limit = 9;
    schedule_requests(&t, p2, 1000);
    assert(p2->pipeline_len == 9);
    assert(p2->pipeline[8].offset == 2 * BLOCK_SIZE);

    peer_destroy(p1);
    peer_destroy(p2);
    close(fds1[1]);
    close(fds2[1]);
    piece_mgr_destroy(t.pm);
}

static void test_prefer_mse_option(void) {
    torrent_t t;
    piece_mgr_t pm;
    memset(&t, 0, sizeof(t));
    memset(&pm, 0, sizeof(pm));
    t.pm = &pm;
    peer_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    fill_ctx(&t, &ctx);
    assert(ctx.use_mse == 1);
    torrent_set_prefer_mse(&t, 0);
    assert(t.disable_mse == 1);
    fill_ctx(&t, &ctx);
    assert(ctx.use_mse == 0);
    torrent_set_prefer_mse(&t, 1);
    assert(t.disable_mse == 0);
    fill_ctx(&t, &ctx);
    assert(ctx.use_mse == 1);
}

/* BUG-110: uTP retries must never starve fresh TCP peers when MAX_UTP_PEERS
   is reached, blind holepunch must not spray when preferred==NULL, and a sole
   choking seeder must not be evicted/blocklisted while free peer slots exist. */
static void test_bug110_queues_holepunch_choke_and_utp_recovery(void) {
    /* 1. Separate TCP and uTP queues: saturate MAX_UTP_PEERS and fill utp_queue,
          then verify try_connect still pops and dials TCP entries. */
    {
        torrent_t t = {0};
        piece_mgr_t pm = {0};
        uint8_t avail = 0, have = 0;
        pm.num_pieces = 1; pm.available_bf = &avail; pm.have_bf = &have;
        t.pm = &pm;
        t.mi.num_pieces = 1; t.mi.piece_length = 16384; t.mi.total_length = 16384;
        t.utp = (utp_context*)(uintptr_t)1;
        peer_ctx_t ctx; fill_ctx(&t, &ctx);
        for (int i = 0; i < MAX_UTP_PEERS; ++i) {
            struct sockaddr_in a = {0};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(0x08080100u + (uint32_t)i);
            a.sin_port = htons(6881);
            t.peers[i] = peer_create_utp(NULL, a, &ctx);
            assert(t.peers[i]);
            t.peers[i]->state = PS_CONNECTING;
            t.num_peers++;
        }
        assert(count_utp_peers(&t) == MAX_UTP_PEERS);
        for (int i = 0; i < 16; ++i)
            assert(queue_insert(&t, htonl(0x08080200u + (uint32_t)i), htons(6881), 1, 0, 1));
        assert(t.utp_qsize == 16 && t.qsize == 0);
        /* With no TCP entries and uTP slots full, try_connect returns 0 cleanly. */
        assert(try_connect(&t) == 0);
        assert(t.utp_qsize == 16);
        /* Adding a TCP peer MUST be consumed immediately despite 16 uTP retries. */
        assert(queue_push(&t, htonl(0x08080808u), htons(6881)));
        assert(t.qsize == 1);
        assert(try_connect(&t) == 1);
        assert(t.qsize == 0);
        assert(t.utp_qsize == 16);
        for (int i = 0; i < MAX_ACTIVE_PEERS; ++i)
            if (t.peers[i]) peer_destroy(t.peers[i]);
    }

    /* 2. Blind holepunch forbidden when preferred == NULL (no PEX route). */
    {
        torrent_t t = {0};
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        peer_t active = {0};
        active.fd = fds[0];
        active.state = PS_ACTIVE;
        active.holepunch_enabled = 1;
        active.peer_ext_holepunch = 7;
        active.addr.sin_addr.s_addr = htonl(0x01010101u);
        active.addr.sin_port = htons(6881);
        t.utp = (utp_context*)(uintptr_t)1;
        t.peers[0] = &active;
        t.num_peers = 1;
        request_holepunch(&t, htonl(0x09090909u), htons(6881), now_ms());
        uint8_t buf[32];
        assert(recv(fds[1], buf, sizeof(buf), MSG_DONTWAIT) == -1);
        assert(!holepunch_pending(&t, htonl(0x09090909u), htons(6881), now_ms()));
        close(fds[0]); close(fds[1]);
    }

    /* 3. Single choking seeder is NOT evicted or blocklisted when free slots exist. */
    {
        torrent_t t = {0};
        piece_mgr_t pm = {0};
        uint8_t avail = 0, have = 0;
        pm.num_pieces = 1; pm.available_bf = &avail; pm.have_bf = &have;
        t.pm = &pm;
        t.listen_fd = INVALID_SOCK;
        t.utp_fd = INVALID_SOCK;
        t.mi.num_pieces = 1; t.mi.piece_length = 16384; t.mi.total_length = 16384;
        t.last_tracker_ms = now_ms();
        t.speed_time_ms = now_ms();
        t.last_connect_ms = now_ms();
        peer_ctx_t ctx; fill_ctx(&t, &ctx);
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(0x08080404u);
        a.sin_port = htons(6881);
        peer_t *seeder = peer_create_utp(NULL, a, &ctx);
        assert(seeder);
        seeder->state = PS_ACTIVE;
        seeder->am_choked = 1;
        seeder->connect_time_ms = now_ms() - 120000ULL;
        seeder->choked_since_ms = now_ms() - 120000ULL;
        seeder->last_recv_ms = now_ms();
        seeder->downloaded = 1024 * 1024;
        t.peers[0] = seeder;
        t.num_peers = 1;
        assert(queue_push(&t, htonl(0x09090909u), htons(6881)));
        torrent_tick(&t);
        assert(t.peers[0] == seeder && t.num_peers == 1);
        assert(!blocklist_blocked(&t, a.sin_addr.s_addr, a.sin_port, now_ms()));
        peer_destroy(seeder);
    }

    /* 4. utp_cb_sendto flags utp_fd_dead on EBADF/EPIPE rather than silently ignoring. */
    {
        torrent_t t = {0};
        utp_context *ctx = utp_init(2);
        assert(ctx);
        utp_context_set_userdata(ctx, &t);
        int tmpfd = socket(AF_INET, SOCK_DGRAM, 0);
        assert(tmpfd >= 0);
        close(tmpfd); /* closed fd forces EBADF */
        t.utp_fd = tmpfd;
        t.utp_fd_dead = 0;
        struct sockaddr_in dst = {0};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(0x7F000001u);
        dst.sin_port = htons(9);
        uint8_t payload[4] = {1, 2, 3, 4};
        utp_callback_arguments a = {0};
        a.context = ctx;
        a.buf = payload;
        a.len = sizeof(payload);
        a.address = (const struct sockaddr*)&dst;
        a.address_len = sizeof(dst);
        utp_cb_sendto(&a);
        assert(t.utp_fd_dead == 1);
        utp_destroy(ctx);
    }
}

int main(void) {
    test_bug110_queues_holepunch_choke_and_utp_recovery();
    test_prefer_mse_option();
    test_pex_routes_holepunch_to_source();
    test_utp_bind_failure_preserves_transport();
    test_metainfo_overflow_and_validation();
    test_peer_handoff_rejects_oversized_pending();
    test_compact_peer_unaligned_decode();
    test_stopped_announce_tracked_drain();
    test_rate_freeze_resume_guard_protects_all_peers();
    test_utp_mse_fallback_and_choke_release();
    test_submit_web_piece_hashing_oom_and_cancel();
    test_enter_upload_only_cancel_failure_no_double_decrement();
    test_enter_upload_only_joins_hash_and_frees_buffers();
    test_schedule_requests_uses_first_requestable_block();
    test_accept_incoming_utp_on_advertised_port();
    test_holepunch_promotes_coordinated_endpoint();
    test_holepunch_relays_only_connected_peers();
    test_seeding_releases_utp_slots_held_by_seeds();
    test_sink_ring_retains_only_verified_pieces();
    test_ema_update();
    test_last_piece_age_marks_missing_sample();
    test_adaptive_hedge_follows_median_latency();
    test_rate_freeze_preserves_peer_dl_rate();
    test_rate_freeze_resume_guard_discards_refill_interval();
    test_expiry_penalty_skipped_for_gate_freeze();
    test_expiry_penalty_cooldown_suppresses_cascading_strikes();
    test_probe_window_until_first_block();
    test_window_binding_growth();
    test_stat_counts_active_peers();
    test_copy_have_bitfield_guards();
    test_blocklist_cooldown_and_wrap();
    test_initial_peers_keep_verified_order();
    test_started_event_only_on_first_announce();
    test_accept_incoming_plaintext();
    test_adopt_stashed_peer();
    test_bencode_rejects_deep_nesting();
    test_metainfo_path_join_bounds();
    test_metainfo_rejects_bad_numbers();
    test_metainfo_file_count_cap();
    test_udp_tracker_checks_transaction_id();
    puts("torrent tests passed");
    return 0;
}
