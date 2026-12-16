#include <assert.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define UDP_RETRY_TIMEOUT_MS 100
#include "../src/core/tracker.c"

static uint32_t rd32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t rd64be(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v = (v << 8) | p[i];
    return v;
}

static void test_http_started_event_only_when_requested(void) {
    uint8_t info_hash[20];
    uint8_t peer_id[20];
    memset(info_hash, 0x11, sizeof(info_hash));
    memset(peer_id, 0x22, sizeof(peer_id));

    char url[1024];
    assert(http_build_announce_url(url, sizeof(url),
                                   "http://tracker.example/announce",
                                   info_hash, peer_id, 51413, 123, 456, 789,
                                   TRACKER_EVENT_STARTED));
    assert(strstr(url, "&event=started") != NULL);
    assert(strstr(url, "&uploaded=789&downloaded=123&left=456") != NULL);
    assert(strstr(url, "event=completed") == NULL);

    assert(http_build_announce_url(url, sizeof(url),
                                   "http://tracker.example/announce",
                                   info_hash, peer_id, 51413, 123, 456, 789,
                                   TRACKER_EVENT_NONE));
    assert(strstr(url, "event=") == NULL);
    assert(strstr(url, "&numwant=200") != NULL);

    assert(http_build_announce_url(url, sizeof(url),
                                   "http://tracker.example/announce",
                                   info_hash, peer_id, 51413, 123, 456, 789,
                                   TRACKER_EVENT_COMPLETED));
    assert(strstr(url, "&event=completed") != NULL);

    assert(http_build_announce_url(url, sizeof(url),
                                   "http://tracker.example/announce",
                                   info_hash, peer_id, 51413, 123, 456, 789,
                                   TRACKER_EVENT_STOPPED));
    assert(strstr(url, "&event=stopped") != NULL);
}

static void test_udp_started_event_only_when_requested(void) {
    uint8_t info_hash[20];
    uint8_t peer_id[20];
    uint8_t ann[98];
    memset(info_hash, 0x33, sizeof(info_hash));
    memset(peer_id, 0x44, sizeof(peer_id));

    udp_build_announce_packet(ann, 0x0102030405060708ULL, 0x0a0b0c0d,
                              info_hash, peer_id, 51413, 123, 456, 789,
                              TRACKER_EVENT_STARTED);
    assert(rd32be(ann + 80) == TRACKER_EVENT_STARTED);
    assert(rd64be(ann + 56) == 123);
    assert(rd64be(ann + 64) == 456);
    assert(rd64be(ann + 72) == 789);

    udp_build_announce_packet(ann, 0x0102030405060708ULL, 0x0a0b0c0d,
                              info_hash, peer_id, 51413, 123, 456, 789,
                              TRACKER_EVENT_NONE);
    assert(rd32be(ann + 80) == TRACKER_EVENT_NONE);

    udp_build_announce_packet(ann, 0x0102030405060708ULL, 0x0a0b0c0d,
                              info_hash, peer_id, 51413, 123, 456, 789,
                              TRACKER_EVENT_COMPLETED);
    assert(rd32be(ann + 80) == TRACKER_EVENT_COMPLETED);

    udp_build_announce_packet(ann, 0x0102030405060708ULL, 0x0a0b0c0d,
                              info_hash, peer_id, 51413, 123, 456, 789,
                              TRACKER_EVENT_STOPPED);
    assert(rd32be(ann + 80) == TRACKER_EVENT_STOPPED);
}

struct retry_udp_tracker {
    int fd;
    uint16_t port;
    int drop_connect;
    int drop_announce;
    int connect_requests;
    int announce_requests;
};

static void *retry_udp_tracker_run(void *arg) {
    struct retry_udp_tracker *s = arg;
    uint8_t req[128], resp[26];
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);

    for (;;) {
        ssize_t n = recvfrom(s->fd, req, sizeof(req), 0,
                             (struct sockaddr *)&peer, &plen);
        if (n < 16)
            return NULL;
        assert(rd32be(req + 8) == UDP_CONNECT);
        s->connect_requests++;
        if (s->connect_requests <= s->drop_connect)
            continue;
        memset(resp, 0, sizeof(resp));
        wr32be(resp, UDP_CONNECT);
        wr32be(resp + 4, rd32be(req + 12));
        memset(resp + 8, 0xAB, 8);
        sendto(s->fd, resp, 16, 0, (struct sockaddr *)&peer, plen);
        break;
    }

    for (;;) {
        plen = sizeof(peer);
        ssize_t n = recvfrom(s->fd, req, sizeof(req), 0,
                             (struct sockaddr *)&peer, &plen);
        if (n < 16)
            return NULL;
        assert(rd32be(req + 8) == UDP_ANNOUNCE);
        s->announce_requests++;
        if (s->announce_requests <= s->drop_announce)
            continue;
        memset(resp, 0, sizeof(resp));
        wr32be(resp, UDP_ANNOUNCE);
        wr32be(resp + 4, rd32be(req + 12));
        resp[20] = 1; resp[21] = 2; resp[22] = 3; resp[23] = 4;
        resp[24] = 0x16; resp[25] = 0x2E;
        sendto(s->fd, resp, 26, 0, (struct sockaddr *)&peer, plen);
        return NULL;
    }
}

static uint32_t announce_against_retry_fake(int drop_connect,
                                            int drop_announce,
                                            struct retry_udp_tracker *s) {
    memset(s, 0, sizeof(*s));
    s->fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(s->fd >= 0);
    s->drop_connect = drop_connect;
    s->drop_announce = drop_announce;
    struct timeval timeout = {2, 0};
    assert(setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                      sizeof(timeout)) == 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(s->fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(s->fd, (struct sockaddr *)&addr, &alen) == 0);
    s->port = ntohs(addr.sin_port);

    pthread_t th;
    assert(pthread_create(&th, NULL, retry_udp_tracker_run, s) == 0);

    char url[64];
    snprintf(url, sizeof(url), "udp://127.0.0.1:%u", (unsigned)s->port);
    uint8_t info_hash[20], peer_id[20], compact[6 * 8];
    memset(info_hash, 0x11, sizeof(info_hash));
    memset(peer_id, 0x22, sizeof(peer_id));
    uint32_t got = tracker_announce_url_ex_cancel_event(
        url, info_hash, peer_id, 51413, 0, 100, compact, 8, NULL,
        TRACKER_EVENT_STARTED, NULL, NULL);

    pthread_join(th, NULL);
    close(s->fd);
    return got;
}

static void test_udp_retries_dropped_datagrams(void) {
    struct retry_udp_tracker s;
    assert(announce_against_retry_fake(1, 1, &s) == 1);
    assert(s.connect_requests == 2);
    assert(s.announce_requests == 2);
}

static void test_http_response_cap_and_geometric_growth(void) {
    curl_buf_t b = {0};
    uint8_t chunk[4096];
    memset(chunk, 'A', sizeof(chunk));

    /* Exact cap fills cleanly with geometric capacity growth. */
    size_t written = 0;
    while (written < TRACKER_HTTP_MAX_RESPONSE_BYTES) {
        size_t step = sizeof(chunk);
        if (TRACKER_HTTP_MAX_RESPONSE_BYTES - written < step)
            step = TRACKER_HTTP_MAX_RESPONSE_BYTES - written;
        assert(curl_write_cb(chunk, 1, step, &b) == step);
        written += step;
        assert(b.cap >= b.len + 1);
        assert(b.cap <= TRACKER_HTTP_MAX_RESPONSE_BYTES + 1);
    }
    assert(b.len == TRACKER_HTTP_MAX_RESPONSE_BYTES);
    assert(b.data[b.len] == '\0');

    /* One more byte past the cap must abort without freeing or corrupting b.data. */
    uint8_t extra = 'X';
    assert(curl_write_cb(&extra, 1, 1, &b) == 0);
    assert(b.len == TRACKER_HTTP_MAX_RESPONSE_BYTES);
    free(b.data);

    /* Single oversized chunk and size_t multiplication overflow must fail cleanly. */
    curl_buf_t b2 = {0};
    assert(curl_write_cb(chunk, 1, TRACKER_HTTP_MAX_RESPONSE_BYTES + 1, &b2) == 0);
    assert(b2.data == NULL && b2.len == 0);
    assert(curl_write_cb(chunk, (SIZE_MAX / 2u) + 1u, 2u, &b2) == 0);
    assert(b2.data == NULL && b2.len == 0);
}

struct stale_udp_tracker {
    int fd;
    uint16_t port;
    int connect_requests;
    int announce_requests;
};

static void *stale_udp_tracker_run(void *arg) {
    struct stale_udp_tracker *s = arg;
    uint8_t req[128], resp[26];
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);

    ssize_t n = recvfrom(s->fd, req, sizeof(req), 0,
                         (struct sockaddr *)&peer, &plen);
    if (n < 16)
        return NULL;
    assert(rd32be(req + 8) == UDP_CONNECT);
    s->connect_requests++;
    uint32_t con_txid = rd32be(req + 12);

    /* Send a short packet and a mismatched txid packet before the real connect reply. */
    uint8_t short_pkt[8] = {0};
    sendto(s->fd, short_pkt, sizeof(short_pkt), 0, (struct sockaddr *)&peer, plen);

    memset(resp, 0, sizeof(resp));
    wr32be(resp, UDP_CONNECT);
    wr32be(resp + 4, con_txid ^ 0x55555555u);
    sendto(s->fd, resp, 16, 0, (struct sockaddr *)&peer, plen);

    wr32be(resp, UDP_CONNECT);
    wr32be(resp + 4, con_txid);
    memset(resp + 8, 0xAB, 8);
    sendto(s->fd, resp, 16, 0, (struct sockaddr *)&peer, plen);

    /* Now wait for announce; send a stale/retransmitted connect reply first,
       then the real announce reply. */
    plen = sizeof(peer);
    n = recvfrom(s->fd, req, sizeof(req), 0, (struct sockaddr *)&peer, &plen);
    if (n < 16)
        return NULL;
    assert(rd32be(req + 8) == UDP_ANNOUNCE);
    s->announce_requests++;
    uint32_t ann_txid = rd32be(req + 12);

    memset(resp, 0, sizeof(resp));
    wr32be(resp, UDP_CONNECT);
    wr32be(resp + 4, con_txid);
    memset(resp + 8, 0xAB, 8);
    sendto(s->fd, resp, 16, 0, (struct sockaddr *)&peer, plen);

    memset(resp, 0, sizeof(resp));
    wr32be(resp, UDP_ANNOUNCE);
    wr32be(resp + 4, ann_txid);
    resp[20] = 5; resp[21] = 6; resp[22] = 7; resp[23] = 8;
    resp[24] = 0x1A; resp[25] = 0xE1;
    sendto(s->fd, resp, 26, 0, (struct sockaddr *)&peer, plen);
    return NULL;
}

static void test_udp_ignores_stale_reply_and_succeeds(void) {
    struct stale_udp_tracker s = {0};
    s.fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(s.fd >= 0);
    struct timeval timeout = {2, 0};
    assert(setsockopt(s.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(s.fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(s.fd, (struct sockaddr *)&addr, &alen) == 0);
    s.port = ntohs(addr.sin_port);

    pthread_t th;
    assert(pthread_create(&th, NULL, stale_udp_tracker_run, &s) == 0);

    char url[64];
    snprintf(url, sizeof(url), "udp://127.0.0.1:%u", (unsigned)s.port);
    uint8_t info_hash[20], peer_id[20], compact[6 * 8];
    memset(info_hash, 0x11, sizeof(info_hash));
    memset(peer_id, 0x22, sizeof(peer_id));
    uint32_t got = tracker_announce_url_ex_cancel_event(
        url, info_hash, peer_id, 51413, 0, 100, compact, 8, NULL,
        TRACKER_EVENT_STARTED, NULL, NULL);

    pthread_join(th, NULL);
    close(s.fd);
    assert(got == 1);
    assert(s.connect_requests == 1);
    assert(s.announce_requests == 1);
    assert(compact[0] == 5 && compact[1] == 6 && compact[2] == 7 && compact[3] == 8);
}

struct stopped_udp_counter {
    int fd;
    uint16_t port;
    int answer_connect;
    int connect_requests;
    int announce_requests;
};

static void *stopped_udp_counter_run(void *arg) {
    struct stopped_udp_counter *s = arg;
    uint8_t req[128], resp[16];
    struct sockaddr_in peer;
    for (;;) {
        socklen_t plen = sizeof(peer);
        ssize_t n = recvfrom(s->fd, req, sizeof(req), 0,
                             (struct sockaddr *)&peer, &plen);
        if (n < 16)
            break;
        uint32_t action = rd32be(req + 8);
        if (action == UDP_CONNECT) {
            s->connect_requests++;
            if (s->answer_connect) {
                memset(resp, 0, sizeof(resp));
                wr32be(resp, UDP_CONNECT);
                wr32be(resp + 4, rd32be(req + 12));
                memset(resp + 8, 0xCD, 8);
                sendto(s->fd, resp, 16, 0, (struct sockaddr *)&peer, plen);
            }
        } else if (action == UDP_ANNOUNCE) {
            s->announce_requests++;
        }
    }
    return NULL;
}

static void test_udp_stopped_caps_attempts_to_one(void) {
    for (int answer_connect = 0; answer_connect <= 1; ++answer_connect) {
        struct stopped_udp_counter s = {0};
        s.answer_connect = answer_connect;
        s.fd = socket(AF_INET, SOCK_DGRAM, 0);
        assert(s.fd >= 0);
        struct timeval timeout = {0, 300000}; /* 300 ms > UDP_RETRY_TIMEOUT_MS=100 */
        assert(setsockopt(s.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(bind(s.fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        socklen_t alen = sizeof(addr);
        assert(getsockname(s.fd, (struct sockaddr *)&addr, &alen) == 0);
        s.port = ntohs(addr.sin_port);

        pthread_t th;
        assert(pthread_create(&th, NULL, stopped_udp_counter_run, &s) == 0);

        char url[64];
        snprintf(url, sizeof(url), "udp://127.0.0.1:%u", (unsigned)s.port);
        uint8_t info_hash[20], peer_id[20], compact[6];
        memset(info_hash, 0x11, sizeof(info_hash));
        memset(peer_id, 0x22, sizeof(peer_id));
        uint32_t got = tracker_announce_url_ex_cancel_event(
            url, info_hash, peer_id, 51413, 0, 100, compact, 1, NULL,
            TRACKER_EVENT_STOPPED, NULL, NULL);

        pthread_join(th, NULL);
        close(s.fd);
        assert(got == 0);
        assert(s.connect_requests == 1);
        assert(s.announce_requests == (answer_connect ? 1 : 0));
    }
}

int main(void) {
    test_http_started_event_only_when_requested();
    test_udp_started_event_only_when_requested();
    test_udp_retries_dropped_datagrams();
    test_http_response_cap_and_geometric_growth();
    test_udp_ignores_stale_reply_and_succeeds();
    test_udp_stopped_caps_attempts_to_one();
    puts("tracker tests passed");
    return 0;
}
