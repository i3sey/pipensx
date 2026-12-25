/* White-box tests for the shared DHT engine. Includes dht.c as source (the
   test_torrent precedent) to reach g_dht, dht_callback and the session
   internals directly. */
#include "../src/core/dht.c"

#include <assert.h>
#include <stdio.h>
#include <unistd.h>

/* dht_callback routes by info-hash: peers land only in matching mailboxes,
   and every session attached to the same hash receives them. */
static void test_callback_routing(void) {
    struct dht_session a, b, b2;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    memset(&b2, 0, sizeof(b2));
    memset(a.info_hash, 0xAA, 20);
    memset(b.info_hash, 0xBB, 20);
    memcpy(b2.info_hash, b.info_hash, 20);
    a.next = &b;
    b.next = &b2;
    g_dht.sessions = &a;

    uint8_t peers[12];
    for (int i = 0; i < 12; i++)
        peers[i] = (uint8_t)(i + 1);
    dht_callback(NULL, DHT_EVENT_VALUES, b.info_hash, peers, sizeof(peers));
    assert(a.count == 0);
    assert(b.count == 2);
    assert(b2.count == 2);

    uint8_t out[4][6];
    assert(dht_session_poll(&b, out, 4) == 2);
    assert(memcmp(out[0], peers, 6) == 0);
    assert(memcmp(out[1], peers + 6, 6) == 0);
    assert(b.count == 0);
    assert(dht_session_poll(&b, out, 4) == 0);
    assert(dht_session_poll(&b2, out, 1) == 1);
    assert(memcmp(out[0], peers, 6) == 0);

    g_dht.sessions = NULL;
}

/* A full mailbox drops the newest peers (the re-search refills), and the
   ring wraps cleanly after a drain. */
static void test_mailbox_drop_newest_and_wrap(void) {
    struct dht_session s;
    memset(&s, 0, sizeof(s));
    memset(s.info_hash, 0xCC, 20);
    g_dht.sessions = &s;

    uint8_t peer[6];
    for (int i = 0; i < DHT_SESSION_MAILBOX + 10; i++) {
        memset(peer, (uint8_t)(i + 1), 6);
        dht_callback(NULL, DHT_EVENT_VALUES, s.info_hash, peer, 6);
    }
    assert(s.count == DHT_SESSION_MAILBOX);

    uint8_t out[1][6];
    assert(dht_session_poll(&s, out, 1) == 1);
    assert(out[0][0] == 1); /* oldest survived, overflow was dropped */
    int drained = 1;
    while (dht_session_poll(&s, out, 1) == 1)
        drained++;
    assert(drained == DHT_SESSION_MAILBOX);

    /* head is now mid-ring; a fresh push and pop must still line up */
    memset(peer, 0x7F, 6);
    dht_callback(NULL, DHT_EVENT_VALUES, s.info_hash, peer, 6);
    assert(s.count == 1);
    assert(dht_session_poll(&s, out, 1) == 1);
    assert(out[0][0] == 0x7F);

    g_dht.sessions = NULL;
}

/* Bind probe WITHOUT SO_REUSEADDR: the engine's socket sets it, and two
   UDP sockets that both set it may share a port on Linux — a plain bind
   against an existing REUSEADDR socket still fails with EADDRINUSE. */
static int port_is_free(uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    int bound = bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0;
    close(fd);
    return bound;
}

/* Refcount lifecycle: first attach binds DHT_SHARED_PORT, the port stays
   bound while any session lives, the last detach releases it. */
static void test_lifecycle(void) {
    uint8_t hash_a[20], hash_b[20];
    memset(hash_a, 1, 20);
    memset(hash_b, 2, 20);

    assert(!dht_shared_running());
    dht_session_t *a = dht_attach(hash_a, 51413);
    if (!a) {
        /* Another process owns the shared DHT port; the interesting
           assertions below would test that process, not us. */
        printf("test_lifecycle skipped: UDP %u unavailable\n", DHT_SHARED_PORT);
        return;
    }
    assert(dht_shared_running());
    assert(!port_is_free(DHT_SHARED_PORT));

    dht_session_t *b = dht_attach(hash_b, 51414);
    assert(b != NULL);
    int good = 0, dubious = 0;
    dht_shared_nodes(&good, &dubious); /* must not deadlock with the thread */

    dht_detach(a);
    assert(!port_is_free(DHT_SHARED_PORT)); /* still one session attached */

    dht_detach(b);
    assert(!dht_shared_running());
    assert(port_is_free(DHT_SHARED_PORT)); /* engine stopped, port free */
}

/* Concurrency smoke: parallel attach/poll/detach cycles across threads,
   including engine restarts whenever the refcount touches zero. */
static void *smoke_worker(void *arg) {
    int idx = (int)(intptr_t)arg;
    uint8_t hash[20];
    memset(hash, 0x40 + idx, 20);
    for (int i = 0; i < 10; i++) {
        dht_session_t *s = dht_attach(hash, (uint16_t)(51413 + idx));
        if (!s)
            continue;
        uint8_t out[8][6];
        dht_session_poll(s, out, 8);
        dht_detach(s);
    }
    return NULL;
}

static void test_concurrent_attach_detach(void) {
    pthread_t threads[4];
    for (int i = 0; i < 4; i++)
        assert(pthread_create(&threads[i], NULL, smoke_worker,
                              (void*)(intptr_t)i) == 0);
    for (int i = 0; i < 4; i++)
        assert(pthread_join(threads[i], NULL) == 0);
    socket_t probe = net_udp_socket(DHT_SHARED_PORT);
    if (probe != INVALID_SOCK)
        net_close(probe);
}

/* Last detach keeps the engine (and UDP port) until the grace expires;
   a re-attach in that window reuses it instead of cold-starting. */
static void test_idle_grace(void) {
    dht_engine_set_idle_grace_ms(800);
    uint8_t hash[20];
    memset(hash, 0x51, 20);
    dht_session_t *s = dht_attach(hash, 51413);
    if (!s) {
        dht_engine_set_idle_grace_ms(0);
        printf("test_idle_grace skipped: UDP %u unavailable\n", DHT_SHARED_PORT);
        return;
    }
    dht_detach(s);
    assert(dht_shared_running());
    assert(!port_is_free(DHT_SHARED_PORT));
    usleep(200 * 1000);
    assert(dht_shared_running());
    assert(!port_is_free(DHT_SHARED_PORT));

    s = dht_attach(hash, 51413);
    assert(s != NULL);
    assert(dht_shared_running());
    dht_detach(s);
    usleep(1200 * 1000);
    assert(!dht_shared_running());
    assert(port_is_free(DHT_SHARED_PORT));
    dht_engine_set_idle_grace_ms(0);
}

/* Application teardown must end the shared engine without waiting for its
   production idle grace (90 seconds) and join its idle-stop helper. */
static void test_explicit_engine_shutdown(void) {
    dht_engine_set_idle_grace_ms(90000);
    uint8_t hash[20];
    memset(hash, 0xA6, sizeof(hash));
    dht_session_t *s = dht_attach(hash, 51413);
    if (!s) {
        dht_engine_set_idle_grace_ms(0);
        printf("test_explicit_engine_shutdown skipped: UDP %u unavailable\n", DHT_SHARED_PORT);
        return;
    }
    assert(!dht_engine_shutdown()); /* live sessions are left intact */
    assert(dht_shared_running());
    dht_detach(s);
    assert(dht_shared_running()); /* idle grace normally keeps it alive */
    assert(dht_engine_shutdown());
    assert(!dht_shared_running());
    assert(port_is_free(DHT_SHARED_PORT));
    assert(atomic_load(&g_idle_stoppers) == 0);
    dht_engine_set_idle_grace_ms(0);
}

/* BUG-110: filter invalid/non-unicast IPv4 destinations, clamp AF_INET tolen
   to sizeof(struct sockaddr_in), and flag socket recovery on fatal errno. */
static void test_dht_sendto_validation_and_reopen_flag(void) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(6881);

    /* 0.0.0.0, 127.0.0.1, 169.254.1.1, 224.0.0.1, 255.255.255.255 rejected. */
    const uint32_t bad_ips[] = {
        0x00000000u, 0x00010203u, 0x7F000001u, 0xA9FE0101u,
        0xE0000001u, 0xFFFFFFFFu
    };
    for (size_t i = 0; i < sizeof(bad_ips) / sizeof(bad_ips[0]); ++i) {
        sin.sin_addr.s_addr = htonl(bad_ips[i]);
        assert(dht_blacklisted((const struct sockaddr *)&sin, sizeof(sin)) == 1);
        assert(dht_sendto(-1, "hi", 2, 0, (const struct sockaddr *)&sin, sizeof(sin)) == -1);
    }

    /* Port 0 and port 1 rejected even for valid public IP. */
    sin.sin_addr.s_addr = htonl(0x08080808u);
    sin.sin_port = htons(0);
    assert(dht_blacklisted((const struct sockaddr *)&sin, sizeof(sin)) == 1);
    sin.sin_port = htons(1);
    assert(dht_blacklisted((const struct sockaddr *)&sin, sizeof(sin)) == 1);

    /* Valid public IP + port accepted even when passed sockaddr_storage size. */
    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    sin.sin_port = htons(6881);
    memcpy(&ss, &sin, sizeof(sin));
    assert(dht_blacklisted((const struct sockaddr *)&ss, (int)sizeof(ss)) == 0);

    /* Fatal errno (EBADF on closed fd) triggers need_reopen flag. */
    atomic_store(&g_dht.need_reopen, 0);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    close(fd);
    assert(dht_sendto(fd, "hi", 2, 0, (const struct sockaddr *)&ss, (int)sizeof(ss)) == -1);
    assert(atomic_load(&g_dht.need_reopen) == 1);
    atomic_store(&g_dht.need_reopen, 0);
}

int main(void) {
    /* Production default is 90s; tests that assert a free port after the
       last detach need the engine to stop immediately. */
    dht_engine_set_idle_grace_ms(0);
    test_dht_sendto_validation_and_reopen_flag();
    test_callback_routing();
    test_mailbox_drop_newest_and_wrap();
    test_lifecycle();
    test_idle_grace();
    test_concurrent_attach_detach();
    test_explicit_engine_shutdown();
    puts("test_dht_shared: all tests passed");
    return 0;
}
