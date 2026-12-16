/* Server fallback (AWG_FALLBACK): what counts as ours, and the flows that carry
 * the rest to a backend. The flows run on real loopback sockets, driven turn by
 * turn through fb_step() instead of the thread, so every outcome is exact. What
 * depends on time (the list a flow sits on, the meter on new flows, what goes
 * quiet) is driven through fb_step_at() with a clock the test moves itself. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "test.h"
#include "transform.h"
#include "blake2s.h"
#include "chacha20.h"
#include "proxy.h"
#include "fallback_priv.h"
#include "log.h"

static void write32_le(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* ---- classification ---- */

/* A hub: wide H ranges, so a stranger's bytes land in them by chance, and every
 * S odd on purpose. */
static void hub_config(awg_config_t *cfg, int hp, int rt) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = AWG_MODE_SERVER;
    cfg->s1 = 113; cfg->s2 = 57; cfg->s3 = 33; cfg->s4 = 23;
    cfg->h1 = (hrange_t){1000000000u, 1500000000u};
    cfg->h2 = (hrange_t){1600000000u, 2100000000u};
    cfg->h3 = (hrange_t){2200000000u, 2700000000u};
    cfg->h4 = (hrange_t){2800000000u, 4000000000u};
    for (int i = 0; i < 32; i++) cfg->server_pub[i] = (uint8_t)(i * 3 + 5);
    if (hp) {
        for (int i = 0; i < 32; i++) cfg->hp_key[i] = (uint8_t)(i * 7 + 1);
        cfg->hp_on = 1;
    }
    cfg->rt = rt;
    config_compute(cfg);
}

/* What a client's proxy puts on the wire for one WireGuard message. */
static int client_wire(const awg_config_t *cfg, uint8_t *out_buf, uint32_t type, int size,
                       uint32_t recv_at4, uint32_t recv_at8) {
    uint8_t buf[AWG_PACKET_HEADROOM + AWG_PACKET_BUF_SIZE];
    uint8_t *data = buf + AWG_PACKET_HEADROOM;
    memset(buf, 0, sizeof(buf));
    for (int i = 0; i < size; i++) data[i] = (uint8_t)(i * 31 + 7);
    write32_le(data, type);
    write32_le(data + 4, recv_at4);
    if (size >= 12) write32_le(data + 8, recv_at8);
    int out_len, junk;
    uint8_t *out = transform_outbound_with_mac1(buf, AWG_PACKET_HEADROOM, size, cfg,
                                                cfg->mac1key_server, 0xC0FFEE, &out_len, &junk);
    memcpy(out_buf, out, (size_t)out_len);
    return out_len;
}

static void test_probe_accepts_a_valid_initiation(void) {
    for (int hp = 0; hp < 2; hp++) {
        for (int rt = 0; rt < 2; rt++) {
            awg_config_t cfg;
            hub_config(&cfg, hp, rt);
            awg_window_note(&cfg, 1200);
            uint8_t pkt[AWG_PACKET_BUF_SIZE];
            int n = client_wire(&cfg, pkt, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x1234, 0);
            awg_probe_t pb;
            awg_probe_inbound(&cfg, &cfg.profiles[0], pkt, n, NULL, &pb);
            ASSERT_EQ(pb.init, 1);
            ASSERT_EQ(pb.sidx, 0x1234u);   /* the index the session is filed under */
        }
    }
}

/* The MAC1 is what makes it a valid initiation: with wide ranges the size and
 * the type pass by chance, and a client's datagrams are never given away. */
static void test_probe_rejects_what_only_looks_like_one(void) {
    for (int hp = 0; hp < 2; hp++) {
        awg_config_t cfg;
        hub_config(&cfg, hp, 1);
        awg_window_note(&cfg, 1200);
        uint8_t pkt[AWG_PACKET_BUF_SIZE];
        int n = client_wire(&cfg, pkt, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x1234, 0);
        awg_probe_t pb;
        pkt[cfg.s1 + 120] ^= 0x01;   /* a bit of MAC1 */
        awg_probe_inbound(&cfg, &cfg.profiles[0], pkt, n, NULL, &pb);
        ASSERT_EQ(pb.init, 0);

        /* Random datagrams of every length that could be an initiation. */
        uint32_t seed = 0x9E3779B9u;
        int looked = 0;
        for (int i = 0; i < 4000; i++) {
            int len = cfg.init_total + (int)((seed = seed * 1664525u + 1013904223u) >> 24) % 600;
            for (int k = 0; k < len; k++) pkt[k] = (uint8_t)((seed = seed * 1664525u + 1013904223u) >> 24);
            awg_probe_inbound(&cfg, &cfg.profiles[0], pkt, len, NULL, &pb);
            ASSERT_EQ(pb.init, 0);
            looked += pb.nridx > 0;
        }
        ASSERT(looked > 0);   /* the ranges do catch them as transport: only the index can tell */
    }
}

static void test_probe_reads_the_receiver_index(void) {
    for (int hp = 0; hp < 2; hp++) {
        awg_config_t cfg;
        hub_config(&cfg, hp, 1);
        awg_window_note(&cfg, 1200);
        uint8_t pkt[AWG_PACKET_BUF_SIZE];
        awg_probe_t pb;

        int n = client_wire(&cfg, pkt, WG_TRANSPORT_DATA, 96, 0xAABBCCDDu, 0);
        awg_probe_inbound(&cfg, &cfg.profiles[0], pkt, n, NULL, &pb);
        ASSERT(pb.nridx >= 1);
        ASSERT_EQ(pb.ridx[0], 0xAABBCCDDu);

        /* A response carries it after the sender index, a cookie reply right there. */
        n = client_wire(&cfg, pkt, WG_HANDSHAKE_RESPONSE, WG_RESP_SIZE, 0x1111, 0x55667788u);
        awg_probe_inbound(&cfg, &cfg.profiles[0], pkt, n, NULL, &pb);
        int found = 0;
        for (int i = 0; i < pb.nridx; i++) found |= pb.ridx[i] == 0x55667788u;
        ASSERT(found);

        n = client_wire(&cfg, pkt, WG_COOKIE_REPLY, WG_COOKIE_SIZE, 0x99AABBCCu, 0);
        awg_probe_inbound(&cfg, &cfg.profiles[0], pkt, n, NULL, &pb);
        found = 0;
        for (int i = 0; i < pb.nridx; i++) found |= pb.ridx[i] == 0x99AABBCCu;
        ASSERT(found);
    }
}

static void test_probe_leaves_the_datagram_alone(void) {
    awg_config_t cfg;
    hub_config(&cfg, 1, 1);
    awg_window_note(&cfg, 1200);
    uint8_t pkt[AWG_PACKET_BUF_SIZE], copy[AWG_PACKET_BUF_SIZE];
    int n = client_wire(&cfg, pkt, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x1234, 0);
    memcpy(copy, pkt, (size_t)n);
    awg_probe_t pb;
    awg_probe_inbound(&cfg, &cfg.profiles[0], pkt, n, NULL, &pb);
    ASSERT_MEM_EQ(pkt, copy, n);
}

static void test_quic_initial_detection(void) {
    uint8_t initial[1200] = { 0xC3, 0x00, 0x00, 0x00, 0x01, 0x08 };
    ASSERT(fb_quic_initial(initial, sizeof(initial)));
    uint8_t handshake[64] = { 0xE3, 0x00, 0x00, 0x00, 0x01 };   /* long header, type Handshake */
    ASSERT(!fb_quic_initial(handshake, sizeof(handshake)));
    uint8_t v2[64] = { 0xC3, 0x6b, 0x33, 0x43, 0xcf };
    ASSERT(!fb_quic_initial(v2, sizeof(v2)));
    uint8_t shortHdr[64] = { 0x43, 0x00, 0x00, 0x00, 0x01 };
    ASSERT(!fb_quic_initial(shortHdr, sizeof(shortHdr)));
    ASSERT(!fb_quic_initial(initial, 4));
}

/* ---- the table of clients ---- */

typedef struct {
    proxy_t *p;
    awg_config_t cfg;
    int listen_fd, backend_fd;
    cliaddr_t listen_addr;
    char target[48];
    uint64_t now;              /* the clock of the *_at helpers, ms */
} rig_t;

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static cliaddr_t addr_of(int fd) {
    cliaddr_t a;
    memset(&a, 0, sizeof(a));
    socklen_t l = sizeof(a.v4);
    getsockname(fd, &a.sa, &l);
    return a;
}

static cliaddr_t fake_ip(uint32_t ip, uint16_t port) {
    cliaddr_t a;
    memset(&a, 0, sizeof(a));
    a.v4.sin_family = AF_INET;
    a.v4.sin_port = htons(port);
    a.v4.sin_addr.s_addr = htonl(ip);
    return a;
}

static cliaddr_t fake_addr(uint16_t port) {
    return fake_ip(0x0A000001u, port);
}

static int udp_bound(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) return -1;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* A backend on ::1, which is not 127.0.0.0/8: -1 when this host has no IPv6 loopback. */
static int udp_bound6(void) {
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof(a));
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_loopback;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(fd);
        return -1;
    }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* The sockets and the config, no fb_init yet. */
static int rig_open(rig_t *r, int max, int idle, int v6backend) {
    memset(r, 0, sizeof(*r));
    g_log_level = LOG_NONE;
    r->p = (proxy_t *)calloc(1, sizeof(proxy_t));
    r->backend_fd = v6backend ? udp_bound6() : udp_bound();
    r->listen_fd = udp_bound();
    if (!r->p || r->backend_fd < 0 || r->listen_fd < 0) return -1;
    if (v6backend) {
        struct sockaddr_in6 be;
        socklen_t l = sizeof(be);
        getsockname(r->backend_fd, (struct sockaddr *)&be, &l);
        snprintf(r->target, sizeof(r->target), "[::1]:%u", (unsigned)ntohs(be.sin6_port));
    } else {
        cliaddr_t be = addr_of(r->backend_fd);
        snprintf(r->target, sizeof(r->target), "127.0.0.1:%u", (unsigned)ntohs(be.v4.sin_port));
    }
    r->listen_addr = addr_of(r->listen_fd);
    r->cfg.mode = AWG_MODE_SERVER;
    r->cfg.fallback = r->target;
    r->cfg.fallback_max = max;
    r->cfg.fallback_idle = idle;
    r->p->cfg = &r->cfg;
    r->p->listen_fd = r->listen_fd;
    r->p->listen_family = AF_INET;
    r->p->listen_addr = r->listen_addr;
    r->p->cli_len = sizeof(struct sockaddr_in);
    return 0;
}

static int rig_start(rig_t *r, int max, int idle) {
    if (rig_open(r, max, idle, 0) < 0) return -1;
    int rc = fb_init(r->p);
    r->now = mono_ms();
    return rc;
}

/* A backend that cannot be told from the others by its address; hub: it is the
 * next hub of a chain (AWG_FALLBACK_HUB). */
static int rig_start6h(rig_t *r, int max, int idle, int hub) {
    if (rig_open(r, max, idle, 1) < 0) return -1;
    r->cfg.fallback_hub = hub;
    int rc = fb_init(r->p);
    r->now = mono_ms();
    return rc;
}

static int rig_start6(rig_t *r, int max, int idle) {
    return rig_start6h(r, max, idle, 0);
}

/* A hub as in the classification tests, with a fallback behind it. */
static int rig_start_hub(rig_t *r, int hp, int rt) {
    if (rig_open(r, 8, 60, 0) < 0) return -1;
    hub_config(&r->cfg, hp, rt);
    r->cfg.fallback = r->target;
    r->cfg.fallback_max = 8;
    r->cfg.fallback_idle = 60;
    int rc = fb_init(r->p);
    r->now = mono_ms();
    return rc;
}

static void rig_stop(rig_t *r) {
    fb_free(r->p);
    close(r->listen_fd);
    close(r->backend_fd);
    free(r->p);
}

/* One datagram from src, through the ring and one turn of the thread. */
static void relay(rig_t *r, const cliaddr_t *src, const char *msg) {
    fb_relay(r->p, src, (const uint8_t *)msg, (int)strlen(msg));
    fb_kick(r->p);
    fb_step(r->p, 200);
}

/* The same on the test's own clock: ms later, and nothing waits for it. */
static void relay_at(rig_t *r, const cliaddr_t *src, const char *msg, uint64_t later_ms) {
    r->now += later_ms;
    fb_relay(r->p, src, (const uint8_t *)msg, (int)strlen(msg));
    fb_kick(r->p);
    fb_step_at(r->p, 0, r->now);
}

/* Time passes, with nothing said. */
static void idle_for(rig_t *r, uint64_t ms) {
    r->now += ms;
    fb_step_at(r->p, 0, r->now);
}

/* Datagrams the backend gets within 20 ms, and where the last came from. */
static int backend_drain(rig_t *r, struct sockaddr_storage *last_from) {
    int n = 0;
    char buf[2048];
    struct pollfd pfd = { .fd = r->backend_fd, .events = POLLIN };
    poll(&pfd, 1, 20);
    for (;;) {
        struct sockaddr_storage from;
        socklen_t fl = sizeof(from);
        if (recvfrom(r->backend_fd, buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr *)&from, &fl) < 0) break;
        if (last_from) *last_from = from;
        n++;
    }
    return n;
}

static const fb_flow_t *find_flow(rig_t *r, const cliaddr_t *src) {
    const awg_fb_t *fb = r->p->fb;
    for (int i = 0; i < fb->max; i++)
        if (fb->flows[i].state != FB_FREE && cliaddr_eq(&fb->flows[i].src, src)) return &fb->flows[i];
    return NULL;
}

/* The source turns into a client (a handshake was accepted from it). */
static void make_client_at(rig_t *r, const cliaddr_t *src, uint64_t later_ms) {
    r->now += later_ms;
    fb_known_note(r->p, src, session_put_prof(r->p, 1000u + ntohs(cliaddr_port(src)), src, 0));
    fb_kick(r->p);
    fb_step_at(r->p, 0, r->now);
}

static void rig_abort(rig_t *r) {
    if (r->backend_fd >= 0) close(r->backend_fd);
    if (r->listen_fd >= 0) close(r->listen_fd);
    free(r->p);
}

static void test_known_follows_the_session(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    cliaddr_t a = fake_addr(4000), b = fake_addr(4001);
    ASSERT(!fb_known(r.p, &a));
    session_entry_t *e = session_put_prof(r.p, 77, &a, 0);
    fb_known_note(r.p, &a, e);
    ASSERT(fb_known(r.p, &a));
    ASSERT(!fb_known(r.p, &b));

    /* The client moved: the session carries the new address, the old one is not a client. */
    e->addr = b;
    ASSERT(!fb_known(r.p, &a));
    ASSERT(!fb_known(r.p, &b));      /* until the move is noted */
    fb_known_note(r.p, &b, e);
    ASSERT(fb_known(r.p, &b));

    /* The session went away. */
    atomic_store(&e->valid, 0);
    ASSERT(!fb_known(r.p, &b));
    rig_stop(&r);
}

static void test_many_clients_stay_known(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    for (int i = 0; i < 300; i++) {
        cliaddr_t a = fake_addr((uint16_t)(5000 + i));
        fb_known_note(r.p, &a, session_put_prof(r.p, (uint32_t)(1000 + i * 7), &a, 0));
    }
    for (int i = 0; i < 300; i++) {
        cliaddr_t a = fake_addr((uint16_t)(5000 + i));
        ASSERT(fb_known(r.p, &a));
    }
    rig_stop(&r);
}

/* ---- the flows ---- */

static void test_strangers_get_the_backend_and_its_answers(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    relay(&r, &src, "client hello");

    char buf[2048];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ssize_t n = recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
    ASSERT_EQ(n, 12);
    ASSERT_MEM_EQ(buf, "client hello", 12);

    /* Whatever the backend says to that flow reaches the stranger from the listening port. */
    const char *reply = "server hello";
    sendto(r.backend_fd, reply, strlen(reply), 0, (struct sockaddr *)&from, fl);
    fb_step(r.p, 200);
    struct sockaddr_in via;
    socklen_t vl = sizeof(via);
    n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&via, &vl);
    ASSERT_EQ(n, 12);
    ASSERT_MEM_EQ(buf, "server hello", 12);
    ASSERT_EQ(via.sin_port, r.listen_addr.v4.sin_port);

    /* A second datagram of the same source reuses the flow: same backend-side port. */
    relay(&r, &src, "more");
    struct sockaddr_in from2;
    fl = sizeof(from2);
    n = recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from2, &fl);
    ASSERT_EQ(n, 4);
    ASSERT_EQ(from2.sin_port, from.sin_port);

    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 1u);
    ASSERT_EQ(st.open, 1u);
    ASSERT_EQ(st.to_dgrams, 2u);
    ASSERT_EQ(st.from_dgrams, 1u);
    ASSERT_EQ(st.from_bytes, 12u);
    close(s);
    rig_stop(&r);
}

static void test_flows_stay_within_the_limit(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 4, 60), 0);
    for (int i = 0; i < 10; i++) {
        cliaddr_t a = fake_addr((uint16_t)(6000 + i));
        relay(&r, &a, "x");
    }
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 10u);
    ASSERT_EQ(st.evicted, 6u);
    ASSERT_EQ(st.open, 4u);

    /* The newest are still there, the oldest were pushed out. */
    cliaddr_t newest = fake_addr(6009), oldest = fake_addr(6000);
    relay(&r, &newest, "x");
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 10u);
    relay(&r, &oldest, "x");
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 11u);
    ASSERT_EQ(st.open, 4u);
    rig_stop(&r);
}

/* A flow that was used is the one that stays: the least recently active goes. */
static void test_eviction_takes_the_least_recent(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 3, 60), 0);
    cliaddr_t a = fake_addr(7000), b = fake_addr(7001), c = fake_addr(7002), d = fake_addr(7003);
    relay(&r, &a, "x");
    relay(&r, &b, "x");
    relay(&r, &c, "x");
    relay(&r, &a, "x");           /* a is warm again, b is the oldest */
    relay(&r, &d, "x");           /* pushes b out */
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 4u);
    relay(&r, &a, "x");
    relay(&r, &c, "x");
    relay(&r, &d, "x");
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 4u);     /* a, c, d kept their flows */
    relay(&r, &b, "x");
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 5u);     /* b did not */
    rig_stop(&r);
}

static void test_quiet_flows_close(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 1), 0);
    cliaddr_t a = fake_addr(7100);
    relay(&r, &a, "x");
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.open, 1u);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    fb_step(r.p, 3000);           /* returns when the flow is due to close */
    clock_gettime(CLOCK_MONOTONIC, &t1);
    fb_stats(r.p, &st);
    ASSERT_EQ(st.open, 0u);
    ASSERT_EQ(st.expired, 1u);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    ASSERT(ms >= 600 && ms <= 1500);
    rig_stop(&r);
}

/* Traffic in either direction keeps the flow: answers are traffic too. */
static void test_answers_keep_a_flow_open(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 1), 0);
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    relay(&r, &src, "ping");
    char buf[64];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ASSERT(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl) == 4);
    for (int i = 0; i < 4; i++) {
        usleep(400000);
        sendto(r.backend_fd, "pong", 4, 0, (struct sockaddr *)&from, fl);
        fb_step(r.p, 100);
    }
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.open, 1u);       /* 1.6 s of answers, a 1 s limit */
    ASSERT_EQ(st.expired, 0u);
    close(s);
    rig_stop(&r);
}

/* The source turns into a client: nothing more of it goes to the backend, but
 * the answers to what went before still arrive for a moment. */
static void test_a_new_client_still_hears_the_answers_to_its_decoys(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    relay(&r, &src, "decoy");
    char buf[64];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ASSERT(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl) == 5);

    session_entry_t *e = session_put_prof(r.p, 4242, &src, 0);
    fb_known_note(r.p, &src, e);
    fb_kick(r.p);
    fb_step(r.p, 100);
    ASSERT(fb_known(r.p, &src));

    sendto(r.backend_fd, "answer to the decoy", 19, 0, (struct sockaddr *)&from, fl);
    fb_step(r.p, 200);
    ssize_t n = recv(s, buf, sizeof(buf), 0);
    ASSERT_EQ(n, 19);

    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.open, 1u);       /* still draining */
    fb_step(r.p, 2000);           /* ...until its second is up */
    fb_stats(r.p, &st);
    ASSERT_EQ(st.open, 0u);
    ASSERT_EQ(st.handed, 1u);
    ASSERT_EQ(st.expired, 0u);
    close(s);
    rig_stop(&r);
}

/* A full ring costs the newest strangers, never the client turning up. */
static void test_a_flood_cannot_fill_the_ring_for_a_client(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    cliaddr_t a = fake_addr(8000);
    for (int i = 0; i < 2000; i++) fb_relay(r.p, &a, (const uint8_t *)"flood", 5);
    cliaddr_t c = fake_addr(8001);
    fb_known_note(r.p, &c, session_put_prof(r.p, 9, &c, 0));
    fb_kick(r.p);
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT(st.dropped >= 2000 - 512);
    fb_step(r.p, 200);
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 1u);
    rig_stop(&r);
}

/* A v6 listening socket: sources are v6 (a v4 client would arrive v4-mapped), the backend is v4. */
static void test_ipv6_sources(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    int s = socket(AF_INET6, SOCK_DGRAM, 0), l6 = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 a6;
    memset(&a6, 0, sizeof(a6));
    a6.sin6_family = AF_INET6;
    a6.sin6_addr = in6addr_loopback;
    if (s < 0 || l6 < 0 || bind(s, (struct sockaddr *)&a6, sizeof(a6)) < 0 ||
        bind(l6, (struct sockaddr *)&a6, sizeof(a6)) < 0) {   /* no IPv6 loopback here */
        if (s >= 0) close(s);
        if (l6 >= 0) close(l6);
        rig_stop(&r);
        return;
    }
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    cliaddr_t src, lis;
    memset(&src, 0, sizeof(src));
    memset(&lis, 0, sizeof(lis));
    socklen_t sl = sizeof(src.v6), ll = sizeof(lis.v6);
    getsockname(s, &src.sa, &sl);
    getsockname(l6, &lis.sa, &ll);
    r.p->listen_fd = l6;
    r.p->listen_family = AF_INET6;
    r.p->listen_addr = lis;
    r.p->cli_len = sizeof(struct sockaddr_in6);

    relay(&r, &src, "v6 hello");
    char buf[64];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 8);
    sendto(r.backend_fd, "v6 answer", 9, 0, (struct sockaddr *)&from, fl);
    fb_step(r.p, 200);
    struct sockaddr_in6 via;
    socklen_t vl = sizeof(via);
    ASSERT_EQ(recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&via, &vl), 9);
    ASSERT_EQ(via.sin6_port, lis.v6.sin6_port);

    ASSERT(!fb_known(r.p, &src));
    session_entry_t *e = session_put_prof(r.p, 31, &src, 0);
    fb_known_note(r.p, &src, e);
    ASSERT(fb_known(r.p, &src));
    close(s);
    close(l6);
    r.p->listen_fd = r.listen_fd;
    rig_stop(&r);
}

static void test_server_init_indexes_are_remembered(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    ASSERT(!fb_server_init_pending(r.p, 0x1234567u));
    fb_note_server_init(r.p, 0x1234567u);
    ASSERT(fb_server_init_pending(r.p, 0x1234567u));
    ASSERT(!fb_server_init_pending(r.p, 0x1234568u));
    ASSERT(!fb_server_init_pending(r.p, 0));
    rig_stop(&r);
}

/* ---- what the proxy refuses to start with ---- */

/* A loop is the same address AND the same port. A hub on :39418 whose site is
 * on 127.0.0.1:443 is no loop, and neither is another address on the same port. */
static void test_a_loop_is_the_same_address_and_the_same_port(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    unsigned lp = ntohs(r.listen_addr.v4.sin_port);
    cliaddr_t be = addr_of(r.backend_fd);
    unsigned bp = ntohs(be.v4.sin_port);
    ASSERT(lp != bp);
    fb_free(r.p);

    /* Listening on every address, the site on this host at that very port: this proxy. */
    r.p->listen_addr.v4.sin_addr.s_addr = INADDR_ANY;
    snprintf(r.target, sizeof(r.target), "127.0.0.1:%u", lp);
    ASSERT_EQ(fb_init(r.p), -1);
    ASSERT(r.p->fb == NULL);
    /* The same hub, its site on another port of the host: it starts. */
    snprintf(r.target, sizeof(r.target), "127.0.0.1:%u", bp);
    ASSERT_EQ(fb_init(r.p), 0);
    fb_free(r.p);
    /* The same port on another host is the point of a fallback, not a loop. */
    snprintf(r.target, sizeof(r.target), "192.0.2.7:%u", lp);
    ASSERT_EQ(fb_init(r.p), 0);
    fb_free(r.p);

    /* Listening on one address: that address and port is a loop, another address is not. */
    r.p->listen_addr.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    snprintf(r.target, sizeof(r.target), "127.0.0.1:%u", lp);
    ASSERT_EQ(fb_init(r.p), -1);
    snprintf(r.target, sizeof(r.target), "127.0.0.2:%u", lp);
    ASSERT_EQ(fb_init(r.p), 0);
    fb_free(r.p);
    close(r.listen_fd);
    close(r.backend_fd);
    free(r.p);
}

/* A name that did not resolve at start (DNS not up on a booting router) can
 * point back at this proxy when it does. Nothing is relayed to it then — that
 * would feed every stranger's datagram back as a new stranger, forever. */
static void test_a_name_that_comes_to_point_here_later_is_not_relayed_to(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    awg_fb_t *fb = r.p->fb;
    cliaddr_t be = addr_of(r.backend_fd);
    fb->be_ok = 0;              /* the name did not resolve at start */
    fb->be_try_ms = 0;
    fb->be_port = ntohs(r.listen_addr.v4.sin_port);   /* ...and now it says: here */

    cliaddr_t a = fake_addr(14000), b = fake_addr(14001), c = fake_addr(14002);
    relay_at(&r, &a, "x", 0);
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 0u);
    ASSERT_EQ(st.dropped, 1u);
    ASSERT_EQ(fb->loop_said, 1);
    ASSERT_EQ(backend_drain(&r, NULL), 0);
    char buf[64];
    ASSERT(recv(r.listen_fd, buf, sizeof(buf), MSG_DONTWAIT) < 0);   /* nothing came back to this proxy either */

    /* It is not looked up again at once, and a name that comes right is used. */
    fb->be_port = ntohs(be.v4.sin_port);
    relay_at(&r, &b, "x", 1000);
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 0u);
    relay_at(&r, &c, "x", 6000);
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 1u);
    ASSERT_EQ(backend_drain(&r, NULL), 1);
    rig_stop(&r);
}

/* A flow is a socket on an ephemeral port: the flows take a quarter of the range at most. */
static void test_the_flows_may_hold_a_quarter_of_the_ephemeral_ports(void) {
    ASSERT_EQ(fb_clamp_max(65535, 28232), 7058);
    ASSERT_EQ(fb_clamp_max(7058, 28232), 7058);
    ASSERT_EQ(fb_clamp_max(7059, 28232), 7058);
    ASSERT_EQ(fb_clamp_max(256, 28232), 256);
    ASSERT_EQ(fb_clamp_max(100, 2), 1);        /* a range that small still lets one flow be */

    rig_t r;
    ASSERT_EQ(rig_start(&r, FB_MAX_LIMIT, 60), 0);
    ASSERT(r.p->fb->max <= FB_MAX_LIMIT / FB_PORT_SHARE);   /* no range is wider than 65535 ports */
    rig_stop(&r);
}

/* The session can be gone by the time a move is noted: nothing is recorded. */
static void test_a_session_that_vanished_is_not_recorded(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    cliaddr_t a = fake_addr(4100), b = fake_addr(4101);
    fb_known_note(r.p, &a, NULL);
    ASSERT(!fb_known(r.p, &a));
    for (uint32_t i = 0; i < FB_KNOWN_SIZE; i++) ASSERT_EQ(r.p->fb->known[i].slot1, 0);   /* nothing was entered */
    fb_known_note(r.p, &b, session_put_prof(r.p, 9, &b, 0));
    ASSERT(fb_known(r.p, &b));
    ASSERT(!fb_known(r.p, &a));
    rig_stop(&r);
}

/* ---- a copy of an initiation is a stranger's ---- */

/* What the c2s thread remembers once it has accepted an initiation (the MAC1 of
 * the decoded message) is what the probe reads off the wire of a copy of it. */
static void test_probe_reads_the_mac1_a_copy_shares(void) {
    for (int hp = 0; hp < 2; hp++) {
        for (int rt = 0; rt < 2; rt++) {
            awg_config_t cfg;
            hub_config(&cfg, hp, rt);
            awg_window_note(&cfg, 1200);
            uint8_t wire[AWG_PACKET_BUF_SIZE], copy[AWG_PACKET_BUF_SIZE];
            int n = client_wire(&cfg, wire, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x1234, 0);
            awg_probe_t pb;
            awg_probe_inbound(&cfg, &cfg.profiles[0], wire, n, NULL, &pb);
            ASSERT_EQ(pb.init, 1);
            memcpy(copy, wire, (size_t)n);
            int out_len;
            uint8_t *out = transform_inbound_profile(copy, n, &cfg, &cfg.profiles[0], NULL, 0, &out_len);
            ASSERT(out != NULL);
            ASSERT_EQ(out_len, WG_INIT_SIZE);
            ASSERT_MEM_EQ(pb.mac1, out + 116, 16);

            /* Another initiation has a MAC1 of its own. */
            n = client_wire(&cfg, wire, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x1235, 0);
            awg_probe_t pb2;
            awg_probe_inbound(&cfg, &cfg.profiles[0], wire, n, NULL, &pb2);
            ASSERT_EQ(pb2.init, 1);
            ASSERT(memcmp(pb.mac1, pb2.mac1, 16) != 0);
        }
    }
}

/* Probe: whoever replays a captured initiation from a new address is not a
 * client: it must reach the website, change nothing and be remembered nowhere. */
static void test_a_copy_of_an_accepted_initiation_is_a_strangers(void) {
    for (int hp = 0; hp < 2; hp++) {
        for (int rt = 0; rt < 2; rt++) {
            rig_t r;
            ASSERT_EQ(rig_start_hub(&r, hp, rt), 0);
            awg_window_note(&r.cfg, 1200);
            uint8_t wire[AWG_PACKET_BUF_SIZE], again[AWG_PACKET_BUF_SIZE], copy[AWG_PACKET_BUF_SIZE];
            int n = client_wire(&r.cfg, wire, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x1234, 0);
            ASSERT(fb_ours(r.p, wire, n));               /* a new initiation is a client's */

            /* What c2s does with it: decode, record, remember. */
            memcpy(copy, wire, (size_t)n);
            int out_len;
            uint8_t *out = transform_inbound_profile(copy, n, &r.cfg, &r.cfg.profiles[0], NULL, 0, &out_len);
            ASSERT(out != NULL);
            fb_init_note(r.p, out + 116, 0x1234);

            ASSERT(!fb_ours(r.p, wire, n));              /* the same bytes, from anywhere */
            /* Changing what MAC1 does not cover changes nothing: the padding past the nonce... */
            memcpy(again, wire, (size_t)n);
            again[r.cfg.s1 - 1] ^= 0xFF;
            ASSERT(!fb_ours(r.p, again, n));
            if (n > r.cfg.s1 + WG_INIT_SIZE) {           /* ...and a trailer */
                memcpy(again, wire, (size_t)n);
                again[n - 1] ^= 0xFF;
                ASSERT(!fb_ours(r.p, again, n));
            }

            /* A different initiation is a client's. */
            n = client_wire(&r.cfg, wire, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x1235, 0);
            ASSERT(fb_ours(r.p, wire, n));
            rig_stop(&r);
        }
    }
}

/* A transport packet that names a session we hold is a client that moved;
 * what names none, and plain junk, is a stranger's. */
static void test_what_names_a_session_is_ours_and_junk_is_not(void) {
    rig_t r;
    ASSERT_EQ(rig_start_hub(&r, 1, 1), 0);
    awg_window_note(&r.cfg, 1200);
    cliaddr_t c = fake_addr(4200);
    session_entry_t *e = session_put_prof(r.p, 77, &c, 0);
    session_set_server_index(r.p, e, 0xAABB1122u);
    uint8_t pkt[AWG_PACKET_BUF_SIZE];
    int n = client_wire(&r.cfg, pkt, WG_TRANSPORT_DATA, 96, 0xAABB1122u, 0);
    ASSERT(fb_ours(r.p, pkt, n));
    n = client_wire(&r.cfg, pkt, WG_TRANSPORT_DATA, 96, 0xAABB1123u, 0);
    ASSERT(!fb_ours(r.p, pkt, n));
    for (int i = 0; i < 1200; i++) pkt[i] = (uint8_t)(i * 31 + 17);
    ASSERT(!fb_ours(r.p, pkt, 1200));
    rig_stop(&r);
}

static void mac_of(uint8_t mac[16], uint64_t key) {
    memset(mac, 0x5A, 16);
    memcpy(mac, &key, sizeof(key));
}

/* The last FB_SEEN_SLOTS initiations are remembered, exactly. */
static void test_the_replay_cache_keeps_the_last_few_thousand(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    uint8_t mac[16];
    const uint64_t total = 5000;
    for (uint64_t i = 0; i < total; i++) {
        mac_of(mac, i * 0x9E3779B97F4A7C15ULL + 1);
        ASSERT(!fb_init_seen(r.p, mac));
        fb_init_note(r.p, mac, 1);
        ASSERT(fb_init_seen(r.p, mac));
    }
    for (uint64_t i = 0; i < total; i++) {
        mac_of(mac, i * 0x9E3779B97F4A7C15ULL + 1);
        ASSERT_EQ(fb_init_seen(r.p, mac), i >= total - FB_SEEN_SLOTS);
    }
    /* One already there takes no slot: the oldest is kept as long as it was. */
    mac_of(mac, (total - 1) * 0x9E3779B97F4A7C15ULL + 1);
    for (int i = 0; i < 10000; i++) fb_init_note(r.p, mac, 1);
    mac_of(mac, (total - FB_SEEN_SLOTS) * 0x9E3779B97F4A7C15ULL + 1);
    ASSERT(fb_init_seen(r.p, mac));
    rig_stop(&r);
}

/* Keys of one hash bucket leave the chain one by one, the oldest first, from
 * wherever they stand in it. */
static void test_the_replay_cache_forgets_from_the_middle_of_a_chain(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    uint8_t mac[16];
    const uint64_t k[3] = { 0x1000123ull, 0x2000123ull, 0x3000123ull };   /* one bucket */
    for (int i = 0; i < 3; i++) { mac_of(mac, k[i]); fb_init_note(r.p, mac, 1); }
    for (uint64_t i = 0; i < FB_SEEN_SLOTS - 3; i++) { mac_of(mac, ((i + 1) << 12) | 0x400); fb_init_note(r.p, mac, 1); }
    for (int i = 0; i < 3; i++) { mac_of(mac, k[i]); ASSERT(fb_init_seen(r.p, mac)); }   /* the ring is full */
    for (int gone = 0; gone < 3; gone++) {
        mac_of(mac, ((9000ull + (uint64_t)gone) << 12) | 0x400);
        fb_init_note(r.p, mac, 1);
        for (int i = 0; i < 3; i++) {
            mac_of(mac, k[i]);
            ASSERT_EQ(fb_init_seen(r.p, mac), i > gone);
        }
    }
    rig_stop(&r);
}

/* ---- the table: probation and protected ---- */

static int flow_state(rig_t *r, const cliaddr_t *src) {
    const fb_flow_t *f = find_flow(r, src);
    return f ? f->state : 0;
}

/* A source that sends again at least a second after its flow opened is more
 * than a probe, and a flood of new sources then pushes the others out, not it. */
static void test_a_flow_heard_again_is_protected(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 600), 0);
    cliaddr_t keep = fake_addr(9000);
    relay_at(&r, &keep, "hello", 0);
    ASSERT_EQ(flow_state(&r, &keep), FB_PROBATION);
    relay_at(&r, &keep, "again", 500);                 /* not a second yet */
    ASSERT_EQ(flow_state(&r, &keep), FB_PROBATION);
    relay_at(&r, &keep, "still here", 600);            /* 1.1 s after it opened */
    ASSERT_EQ(flow_state(&r, &keep), FB_PROTECTED);
    const uint64_t born = find_flow(&r, &keep)->born_ms;

    for (int i = 0; i < 200; i++) {                    /* 200 sources a second into 7 free slots */
        cliaddr_t a = fake_addr((uint16_t)(10000 + i));
        relay_at(&r, &a, "x", 5);
    }
    ASSERT_EQ(flow_state(&r, &keep), FB_PROTECTED);
    ASSERT_EQ(find_flow(&r, &keep)->born_ms, born);    /* the same flow, never reopened */
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT(st.evicted >= 190);
    ASSERT_EQ(st.open, 8u);
    rig_stop(&r);
}

/* What the backend says does not make a source heard from: a spoofed address
 * never sees the answers, and the answers come either way. */
static void test_the_backends_answers_do_not_protect_a_flow(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 600), 0);
    cliaddr_t a = fake_addr(9100);
    relay_at(&r, &a, "hello", 0);
    struct sockaddr_storage from;
    ASSERT_EQ(backend_drain(&r, &from), 1);
    r.now += 1500;
    sendto(r.backend_fd, "answer", 6, 0, (struct sockaddr *)&from, sizeof(struct sockaddr_in));
    usleep(3000);
    fb_step_at(r.p, 50, r.now);
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.from_dgrams + st.dropped, 1u);        /* it was read */
    ASSERT_EQ(flow_state(&r, &a), FB_PROBATION);
    rig_stop(&r);
}

/* The protected list holds three quarters of the table at most: promoting one
 * more sends the one quiet for longest back to probation. */
static void test_the_protected_list_has_a_ceiling(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 600), 0);
    cliaddr_t a[8];
    for (int i = 0; i < 8; i++) {
        a[i] = fake_addr((uint16_t)(11000 + i));
        relay_at(&r, &a[i], "x", 5);
    }
    r.now += 1100;
    for (int i = 0; i < 8; i++) relay_at(&r, &a[i], "y", 300);   /* promoted in this order, a token each */
    const awg_fb_t *fb = r.p->fb;
    ASSERT_EQ(fb->protect.n, 6u);
    ASSERT_EQ(fb->probation.n, 2u);
    ASSERT_EQ(flow_state(&r, &a[0]), FB_PROBATION);            /* the first two promoted are the ones sent back */
    ASSERT_EQ(flow_state(&r, &a[1]), FB_PROBATION);
    for (int i = 2; i < 8; i++) ASSERT_EQ(flow_state(&r, &a[i]), FB_PROTECTED);
    rig_stop(&r);
}

/* Who makes room: a flow handing over first (its answers are junk to the
 * client anyway), then probation, and a protected flow only when nothing else is left. */
static void test_a_protected_flow_is_the_last_to_go(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 4, 600), 0);          /* three protected at most */
    cliaddr_t a = fake_addr(11100), b = fake_addr(11101), c = fake_addr(11102), d = fake_addr(11103);
    relay_at(&r, &a, "x", 5);
    relay_at(&r, &b, "x", 5);
    relay_at(&r, &c, "x", 5);
    relay_at(&r, &d, "x", 5);
    r.now += 1100;
    relay_at(&r, &a, "y", 0);
    relay_at(&r, &b, "y", 5);
    relay_at(&r, &c, "y", 5);                      /* a, b, c protected; d on probation */
    ASSERT_EQ(flow_state(&r, &c), FB_PROTECTED);
    ASSERT_EQ(flow_state(&r, &d), FB_PROBATION);

    cliaddr_t e = fake_addr(11104);
    relay_at(&r, &e, "x", 5);                      /* d goes */
    ASSERT_EQ(flow_state(&r, &d), 0);
    ASSERT_EQ(flow_state(&r, &e), FB_PROBATION);

    make_client_at(&r, &c, 5);                     /* c's source turns into a client: handing over */
    ASSERT_EQ(flow_state(&r, &c), FB_DRAINING);
    cliaddr_t f = fake_addr(11105);
    relay_at(&r, &f, "x", 5);                      /* c goes before e does */
    ASSERT_EQ(flow_state(&r, &c), 0);
    ASSERT_EQ(flow_state(&r, &e), FB_PROBATION);

    cliaddr_t g = fake_addr(11106);
    relay_at(&r, &g, "x", 5);                      /* then e, the oldest on probation */
    ASSERT_EQ(flow_state(&r, &e), 0);
    ASSERT_EQ(flow_state(&r, &f), FB_PROBATION);
    ASSERT_EQ(flow_state(&r, &a), FB_PROTECTED);
    ASSERT_EQ(flow_state(&r, &b), FB_PROTECTED);
    rig_stop(&r);
}

/* The review's case: a client of a chain has been talking, then goes idle with
 * one keepalive every 25 s, and about eleven spoofed sources a second keep the
 * table turning over. Its flow must never be the one pushed out. */
static void test_a_flood_cannot_evict_a_flow_that_keeps_talking(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 32, 600), 0);
    cliaddr_t chain = fake_addr(12000);
    relay_at(&r, &chain, "client of B", 0);
    relay_at(&r, &chain, "handshake", 1100);           /* heard twice, a second apart: protected */
    ASSERT_EQ(flow_state(&r, &chain), FB_PROTECTED);
    const uint64_t born = find_flow(&r, &chain)->born_ms;
    uint64_t t = 0, next_keepalive = 25000;
    for (int i = 0; i < 1300; i++) {               /* two minutes of it */
        cliaddr_t spoof = fake_ip(0x0B000000u + (uint32_t)i, (uint16_t)(20000 + i));
        relay_at(&r, &spoof, "x", 91);
        t += 91;
        if (t >= next_keepalive) {
            relay_at(&r, &chain, "keepalive", 0);
            next_keepalive += 25000;
        }
    }
    const fb_flow_t *f = find_flow(&r, &chain);
    ASSERT(f != NULL);
    ASSERT_EQ(f->born_ms, born);                   /* opened once, never pushed out */
    ASSERT_EQ(f->state, FB_PROTECTED);
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT(st.evicted > 1000);                     /* and the flood did turn the table over */
    ASSERT_EQ(st.refused, 0u);                     /* eleven a second is nothing to the meter */
    rig_stop(&r);
}

/* Both lists go quiet on their own. */
static void test_both_lists_close_what_goes_quiet(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 10), 0);            /* ten seconds of silence */
    cliaddr_t kept = fake_addr(12100), probe = fake_addr(12101);
    relay_at(&r, &kept, "x", 0);
    relay_at(&r, &probe, "x", 5);
    relay_at(&r, &kept, "y", 1100);
    ASSERT_EQ(flow_state(&r, &kept), FB_PROTECTED);
    relay_at(&r, &kept, "z", 9000);                /* kept is heard from; probe has been quiet for 10.1 s */
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.expired, 1u);
    ASSERT_EQ(flow_state(&r, &probe), 0);
    ASSERT_EQ(flow_state(&r, &kept), FB_PROTECTED);
    idle_for(&r, 10000);
    fb_stats(r.p, &st);
    ASSERT_EQ(st.expired, 2u);
    ASSERT_EQ(st.open, 0u);
    rig_stop(&r);
}

/* ---- the meter on new flows ---- */

/* A burst of a quarter of the table (at least FB_OPEN_BURST_MIN), then nothing
 * until it refills; what is refused is counted, not relayed, and pushes nobody out. */
static void test_new_flows_are_metered(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 64, 600), 0);          /* a burst of 16 */
    for (int i = 0; i < 40; i++) {
        cliaddr_t a = fake_addr((uint16_t)(13000 + i));
        relay_at(&r, &a, "x", 0);
    }
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 16u);
    ASSERT_EQ(st.refused, 24u);
    ASSERT_EQ(st.open, 16u);
    ASSERT(st.dropped >= 24u);
    ASSERT_EQ(backend_drain(&r, NULL), 16);        /* the refused ones went nowhere */

    /* 100 ms is 30 flows' worth, kept to the size of the bucket. */
    idle_for(&r, 100);
    for (int i = 0; i < 40; i++) {
        cliaddr_t a = fake_addr((uint16_t)(13100 + i));
        relay_at(&r, &a, "x", 0);
    }
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 32u);
    ASSERT_EQ(st.refused, 48u);
    rig_stop(&r);
}

static void test_the_meter_refills_at_a_few_hundred_a_second(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 64, 600), 0);
    for (int i = 0; i < 1000; i++) {               /* 500 new sources a second, for two seconds */
        cliaddr_t a = fake_ip(0x0C000000u + (uint32_t)i, 5000);
        relay_at(&r, &a, "x", 2);
    }
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT(st.opened >= 600 && st.opened <= 630);  /* a burst of 16, and 300 a second */
    ASSERT_EQ(st.opened + st.refused, 1000u);
    rig_stop(&r);
}

/* Refusing a flow evicts nobody: a flood past the meter cannot turn the table over faster than it admits. */
static void test_a_refused_flow_pushes_nobody_out(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 16, 600), 0);
    for (int i = 0; i < 16; i++) {
        cliaddr_t a = fake_addr((uint16_t)(13200 + i));
        relay_at(&r, &a, "x", 0);
    }
    for (int i = 0; i < 20; i++) {
        cliaddr_t a = fake_addr((uint16_t)(13300 + i));
        relay_at(&r, &a, "x", 0);
    }
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 16u);
    ASSERT_EQ(st.refused, 20u);
    ASSERT_EQ(st.evicted, 0u);
    idle_for(&r, 10);                              /* three flows' worth */
    for (int i = 0; i < 5; i++) {
        cliaddr_t a = fake_addr((uint16_t)(13400 + i));
        relay_at(&r, &a, "x", 0);
    }
    fb_stats(r.p, &st);
    ASSERT_EQ(st.opened, 19u);
    ASSERT_EQ(st.evicted, 3u);
    rig_stop(&r);
}

/* ---- what the backend sees ---- */

/* On 127.0.0.0/8 each source address (IP and port) reaches the backend from an
 * address of its own, so what it keeps per address (tokens, rate limits, logs)
 * is per source. A chain of hubs on loopback must not give every stranger the
 * address of the hub in front of it. */
static void test_each_source_reaches_a_loopback_backend_from_its_own_address(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 16, 600), 0);
    uint32_t seen[6];
    for (int i = 0; i < 6; i++) {
        cliaddr_t a = fake_ip(0x0A010000u + (uint32_t)i, 5000);
        relay_at(&r, &a, "hello", 5);
        struct sockaddr_storage from;
        ASSERT_EQ(backend_drain(&r, &from), 1);
        uint32_t ip = ntohl(((const struct sockaddr_in *)&from)->sin_addr.s_addr);
        ASSERT_EQ(ip >> 24, 127u);
        ASSERT(ip != 0x7F000000u && ip != 0x7FFFFFFFu);
        seen[i] = ip;
        for (int j = 0; j < i; j++) ASSERT(seen[j] != ip);
    }
    /* The same IP on another port: another address, another flow. */
    cliaddr_t again = fake_ip(0x0A010000u, 5001);
    relay_at(&r, &again, "hello", 5);
    struct sockaddr_storage from;
    ASSERT_EQ(backend_drain(&r, &from), 1);
    ASSERT(ntohl(((const struct sockaddr_in *)&from)->sin_addr.s_addr) != seen[0]);
    rig_stop(&r);
}

/* The mapping is keyed per process: an outsider cannot work out which address
 * lands on someone else's source. */
static void test_the_loopback_address_of_a_source_is_keyed(void) {
    uint32_t ip[2];
    for (int k = 0; k < 2; k++) {
        rig_t r;
        ASSERT_EQ(rig_start(&r, 8, 600), 0);
        cliaddr_t a = fake_ip(0x0A020001u, 5000);
        relay_at(&r, &a, "hello", 0);
        struct sockaddr_storage from;
        ASSERT_EQ(backend_drain(&r, &from), 1);
        ip[k] = ntohl(((const struct sockaddr_in *)&from)->sin_addr.s_addr);
        rig_stop(&r);
    }
    ASSERT(ip[0] != ip[1]);

    /* Within one process the address is stable for a source and differs between
     * ports of one IP: a token from one is no good for the other. */
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 600), 0);
    uint32_t same[3];
    for (int k = 0; k < 3; k++) {
        cliaddr_t a = fake_ip(0x0A020002u, (uint16_t)(5000 + (k == 2 ? 1 : 0)));
        relay_at(&r, &a, "hello", 0);
        struct sockaddr_storage from;
        ASSERT_EQ(backend_drain(&r, &from), 1);
        same[k] = ntohl(((const struct sockaddr_in *)&from)->sin_addr.s_addr);
    }
    ASSERT_EQ(same[0], same[1]);
    ASSERT(same[0] != same[2]);
    rig_stop(&r);
}

/* A backend the sources cannot be told apart at: what it answers a source that
 * has not shown it hears the answers is held to three times what the source sent. */
static void test_answers_to_a_silent_source_are_held_to_three_times(void) {
    rig_t r;
    if (rig_start6(&r, 8, 600) != 0) {        /* no IPv6 loopback here */
        rig_abort(&r);
        return;
    }
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    char big[1300], buf[2048];
    memset(big, 'q', sizeof(big));
    relay(&r, &src, big);
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 1300);
    for (int i = 0; i < 10; i++) sendto(r.backend_fd, big, sizeof(big), 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    int got = 0;
    while (recv(s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 3);                         /* 3900 bytes for 1300 */
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.capped, 7u);
    ASSERT_EQ(st.from_dgrams, 3u);
    ASSERT(st.dropped >= 7u);

    /* The source speaks again after an answer: what is not QUIC is released. */
    relay(&r, &src, big);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 1300);
    for (int i = 0; i < 10; i++) sendto(r.backend_fd, big, sizeof(big), 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    got = 0;
    while (recv(s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 10);
    fb_stats(r.p, &st);
    ASSERT_EQ(st.capped, 7u);
    close(s);
    rig_stop(&r);
}

/* Everything the source sent before the first answer counts towards the allowance. */
static void test_what_a_source_sent_before_any_answer_counts_for_its_allowance(void) {
    rig_t r;
    if (rig_start6(&r, 8, 600) != 0) {
        rig_abort(&r);
        return;
    }
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    char big[1300], buf[2048];
    memset(big, 'q', sizeof(big));
    relay(&r, &src, big);
    relay(&r, &src, big);                      /* two before the backend says anything */
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 1300);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 1300);
    for (int i = 0; i < 10; i++) sendto(r.backend_fd, big, sizeof(big), 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    int got = 0;
    while (recv(s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 6);                         /* 7800 bytes for 2600 */
    close(s);
    rig_stop(&r);
}

/* On loopback each source has an address of its own, so there is nothing to hold back. */
static void test_a_loopback_backend_is_not_held_back(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 600), 0);
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    char hundred[100], buf[2048];
    memset(hundred, 'q', sizeof(hundred));
    relay(&r, &src, hundred);
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 100);
    for (int i = 0; i < 10; i++) sendto(r.backend_fd, hundred, sizeof(hundred), 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    int got = 0;
    while (recv(s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 10);
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.capped, 0u);
    close(s);
    rig_stop(&r);
}

/* A datagram longer than the buffer would reach the source cut short, and a
 * cut-short datagram is not what the backend sent. */
static void test_an_answer_too_long_to_forward_whole_is_dropped(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 600), 0);
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    relay(&r, &src, "hi");
    char buf[4096];
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 2);
    memset(buf, 'B', sizeof(buf));
    sendto(r.backend_fd, buf, 3000, 0, (struct sockaddr *)&from, fl);
    sendto(r.backend_fd, "ok", 2, 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    ASSERT_EQ(recv(s, buf, sizeof(buf), 0), 2);            /* only the one that fits came through */
    ASSERT(recv(s, buf, sizeof(buf), MSG_DONTWAIT) < 0);
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT_EQ(st.dropped, 1u);
    ASSERT_EQ(st.from_dgrams, 1u);
    close(s);
    rig_stop(&r);
}


/* ---- what a source must show to be heard ---- */

/* A QUIC long header packet as a datagram of n bytes: the version, the
 * destination and source connection IDs, filler after. */
static int quic_pkt(uint8_t *o, int n, uint8_t first, uint32_t ver, const uint8_t *dc, int dl,
                    const uint8_t *sc, int sl) {
    memset(o, 0x5A, (size_t)n);
    o[0] = first;
    o[1] = (uint8_t)(ver >> 24); o[2] = (uint8_t)(ver >> 16); o[3] = (uint8_t)(ver >> 8); o[4] = (uint8_t)ver;
    o[5] = (uint8_t)dl;
    memcpy(o + 6, dc, (size_t)dl);
    o[6 + dl] = (uint8_t)sl;
    memcpy(o + 7 + dl, sc, (size_t)sl);
    return n;
}

static void relay_n(rig_t *r, const cliaddr_t *src, const uint8_t *d, int n) {
    fb_relay(r->p, src, d, n);
    fb_kick(r->p);
    fb_step(r->p, 200);
}

static const uint8_t CID_C[8] = { 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18 };   /* the client's first destination ID */
static const uint8_t CID_C2[4] = { 0x21, 0x22, 0x23, 0x24 };                          /* the client's source ID */
static const uint8_t CID_S[4] = { 0xAA, 0xBB, 0xCC, 0xDD };                           /* the one the server chose */

/* One source that sent a QUIC Initial of 1200 B to a backend on ::1, which
 * cannot tell sources apart: its flow is open and answers are limited. */
typedef struct {
    rig_t r;
    int s;
    cliaddr_t src;
    struct sockaddr_storage from;
    socklen_t fl;
} conv_t;

static int conv_start_as(conv_t *c, int hub) {
    if (rig_start6h(&c->r, 8, 600, hub) != 0) {   /* no IPv6 loopback here */
        rig_abort(&c->r);
        return -1;
    }
    c->s = udp_bound();
    c->src = addr_of(c->s);
    uint8_t pkt[1200], buf[2048];
    quic_pkt(pkt, 1200, 0xC0, 1, CID_C, 8, CID_C2, 4);
    relay_n(&c->r, &c->src, pkt, 1200);
    c->fl = sizeof(c->from);
    if (recvfrom(c->r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&c->from, &c->fl) != 1200) return -2;
    return 0;
}

static int conv_start(conv_t *c) {
    return conv_start_as(c, 0);
}

static void conv_stop(conv_t *c) {
    close(c->s);
    rig_stop(&c->r);
}

/* The backend says d, count times; how many reach the source. */
static int conv_answers(conv_t *c, const uint8_t *d, int len, int count) {
    uint8_t buf[2048];
    for (int i = 0; i < count; i++) sendto(c->r.backend_fd, d, (size_t)len, 0, (struct sockaddr *)&c->from, c->fl);
    usleep(5000);
    fb_step(c->r.p, 200);
    int got = 0;
    while (recv(c->s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    return got;
}

/* The source says d. */
static void conv_says(conv_t *c, const uint8_t *d, int len) {
    relay_n(&c->r, &c->src, d, len);
    backend_drain(&c->r, NULL);
}

/* The first flight of a QUIC server is long header packets with the source ID
 * it chose. A spoofed source never sees it; the first thing a real client does
 * with it is name it as the destination of what it sends next. */
static void test_the_connection_id_of_an_answer_proves_that_a_source_hears_it(void) {
    conv_t c;
    int rc = conv_start(&c);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t flight[1200];
    quic_pkt(flight, 1200, 0xC0, 1, CID_C2, 4, CID_S, 4);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 6), 3);       /* 3600 bytes for the 1200 it sent */
    const fb_flow_t *f = find_flow(&c.r, &c.src);
    ASSERT(f != NULL);
    ASSERT_EQ(f->quic_ok, 0);
    ASSERT_EQ(f->scid_n, 1);

    uint8_t ack[1200];                                     /* its next Initial names the server's ID */
    quic_pkt(ack, 1200, 0xC0, 1, CID_S, 4, CID_C2, 4);
    conv_says(&c, ack, 1200);
    ASSERT_EQ(f->quic_ok, 1);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 6), 6);       /* nothing is held back any more */
    conv_stop(&c);
}

/* Sending again proves nothing for QUIC: a spoofer does that blind, and the
 * long headers a token lets the server send many times over stay held. */
static void test_sending_twice_is_no_proof_for_quic(void) {
    conv_t c;
    int rc = conv_start(&c);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t flight[1200], again[1200];
    quic_pkt(flight, 1200, 0xC0, 1, CID_C2, 4, CID_S, 4);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 6), 3);
    quic_pkt(again, 1200, 0xC0, 1, CID_C, 8, CID_C2, 4);   /* again, with the ID it chose itself */
    conv_says(&c, again, 1200);
    const fb_flow_t *f = find_flow(&c.r, &c.src);
    ASSERT_EQ(f->quic_ok, 0);
    ASSERT_EQ(f->spoke, 1);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 6), 3);       /* 1200 more sent, 3600 more allowed */
    fb_stats_t st;
    fb_stats(c.r.p, &st);
    ASSERT_EQ(st.capped, 6u);

    /* Nor is what is not a long header: once the site's ID went to the source, speaking again (blind) releases
     * nothing, and the allowance is spent (see the tests below for the part of it left, and for flows with no ID). */
    uint8_t other[1000];
    memset(other, 0x33, sizeof(other));
    ASSERT_EQ(conv_answers(&c, other, 1000, 5), 0);
    conv_stop(&c);
}

/* A short header carries the destination ID right after the first byte. */
static void test_a_short_header_that_names_the_connection_id_proves_it_too(void) {
    conv_t c;
    int rc = conv_start(&c);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t flight[1200], sh[100];
    quic_pkt(flight, 1200, 0xC0, 1, CID_C2, 4, CID_S, 4);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 1), 1);
    memset(sh, 0x77, sizeof(sh));
    sh[0] = 0x43;
    memcpy(sh + 1, CID_C, 4);                              /* not the one it was given */
    conv_says(&c, sh, sizeof(sh));
    ASSERT_EQ(find_flow(&c.r, &c.src)->quic_ok, 0);
    sh[0] = 0x03;                                          /* the right ID, but no fixed bit */
    memcpy(sh + 1, CID_S, 4);
    conv_says(&c, sh, sizeof(sh));
    ASSERT_EQ(find_flow(&c.r, &c.src)->quic_ok, 0);
    sh[0] = 0x43;
    conv_says(&c, sh, sizeof(sh));
    ASSERT_EQ(find_flow(&c.r, &c.src)->quic_ok, 1);
    conv_stop(&c);
}

/* Version Negotiation echoes the client's own ID back as its source ID, and an
 * ID too short to be a secret is no secret: neither is taken for the server's. */
static void test_what_a_spoofer_could_know_is_not_taken_for_a_connection_id(void) {
    conv_t c;
    int rc = conv_start(&c);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    const fb_flow_t *f = find_flow(&c.r, &c.src);
    uint8_t vn[100], shortid[1200], again[1200];
    quic_pkt(vn, 100, 0x80, 0, CID_C2, 4, CID_C, 8);       /* Version Negotiation: source ID = the client's own */
    ASSERT_EQ(conv_answers(&c, vn, 100, 1), 1);            /* it is not held back, it is not learned */
    ASSERT_EQ(f->scid_n, 0);
    quic_pkt(shortid, 1200, 0xC0, 1, CID_C2, 4, CID_S, 3);
    ASSERT_EQ(conv_answers(&c, shortid, 1200, 1), 1);
    ASSERT_EQ(f->scid_n, 0);
    quic_pkt(again, 1200, 0xC0, 1, CID_C, 8, CID_C2, 4);   /* the ID it sent in its own first datagram */
    conv_says(&c, again, 1200);
    ASSERT_EQ(f->quic_ok, 0);
    conv_stop(&c);
}

/* The proof is of what was passed on: an answer the limit held back teaches the
 * source nothing, so its ID is not learned either. */
static void test_only_ids_that_reached_the_source_are_learned(void) {
    conv_t c;
    int rc = conv_start(&c);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t first[1200], second[1200];
    const uint8_t other[4] = { 0xEE, 0xEE, 0xEE, 0xEE };
    quic_pkt(first, 1200, 0xC0, 1, CID_C2, 4, CID_S, 4);
    quic_pkt(second, 1200, 0xC0, 1, CID_C2, 4, other, 4);
    ASSERT_EQ(conv_answers(&c, first, 1200, 3), 3);        /* the whole allowance */
    ASSERT_EQ(conv_answers(&c, second, 1200, 1), 0);       /* held back */
    const fb_flow_t *f = find_flow(&c.r, &c.src);
    ASSERT_EQ(f->scid_n, 1);
    ASSERT_MEM_EQ(f->scid[0], CID_S, 4);
    conv_stop(&c);
}

/* A source that has spoken again is released for what is not QUIC, and only
 * for that: a QUIC server's long headers stay held until its ID comes back, and
 * once one went to the source everything after it does, short headers too. */
static void test_speaking_again_does_not_release_quic_long_headers(void) {
    rig_t r;
    if (rig_start6(&r, 8, 600) != 0) {
        rig_abort(&r);
        return;
    }
    int s = udp_bound(), s2 = udp_bound();
    cliaddr_t src = addr_of(s), src2 = addr_of(s2);
    uint8_t hundred[100], buf[2048], long_hdr[1000], plain[1000];
    memset(hundred, 'q', sizeof(hundred));
    relay_n(&r, &src, hundred, 100);                       /* a small first datagram: no QUIC Initial */
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 100);
    sendto(r.backend_fd, "ten bytes!", 10, 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    ASSERT_EQ(recv(s, buf, sizeof(buf), 0), 10);
    relay_n(&r, &src, hundred, 100);                       /* it spoke again after an answer */
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 100);
    quic_pkt(long_hdr, 1000, 0xC0, 1, CID_C2, 4, CID_S, 4);
    memset(plain, 0x33, sizeof(plain));
    int got = 0;
    for (int i = 0; i < 6; i++) sendto(r.backend_fd, long_hdr, sizeof(long_hdr), 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    while (recv(s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 3);                                     /* 3010 of the 3600 allowed: the fourth does not fit */
    got = 0;
    for (int i = 0; i < 6; i++) sendto(r.backend_fd, plain, sizeof(plain), 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    while (recv(s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 0);                                     /* a long header went there: it is a QUIC flow, still held */

    /* Another source, to which no QUIC long header ever went: speaking again releases what it is sent. */
    relay_n(&r, &src2, hundred, 100);
    struct sockaddr_storage from2;
    socklen_t fl2 = sizeof(from2);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from2, &fl2), 100);
    sendto(r.backend_fd, "ten bytes!", 10, 0, (struct sockaddr *)&from2, fl2);
    usleep(5000);
    fb_step(r.p, 200);
    ASSERT_EQ(recv(s2, buf, sizeof(buf), 0), 10);
    relay_n(&r, &src2, hundred, 100);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from2, &fl2), 100);
    got = 0;
    for (int i = 0; i < 6; i++) sendto(r.backend_fd, plain, sizeof(plain), 0, (struct sockaddr *)&from2, fl2);
    usleep(5000);
    fb_step(r.p, 200);
    while (recv(s2, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 6);                                     /* what is not QUIC goes on */
    got = 0;
    for (int i = 0; i < 3; i++) sendto(r.backend_fd, long_hdr, sizeof(long_hdr), 0, (struct sockaddr *)&from2, fl2);
    usleep(5000);
    fb_step(r.p, 200);
    while (recv(s2, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 0);                                     /* a long header is held even as the first one: the allowance is spent */
    close(s);
    close(s2);
    rig_stop(&r);
}

/* A server that takes 0-RTT answers in 1-RTT packets, short headers, before it
 * has heard a word from the client; with a token from some other source it
 * does so for a spoofed address too, and the spoofer's second datagram, sent
 * blind, is all it takes to release them. Once the site's long header (and its
 * connection ID) went to the source, the short headers stay under the limit
 * until the ID comes back: from a real client in its next flight. */
static void test_short_headers_stay_held_after_a_long_one_until_the_connection_id_comes_back(void) {
    conv_t c;
    int rc = conv_start(&c);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t flight[1200], blind[1200], ack[1200], sh[1000];
    quic_pkt(flight, 1200, 0xC0, 1, CID_C2, 4, CID_S, 4);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 3), 3);       /* 3600 for the 1200 it sent; the ID is learned */
    const fb_flow_t *f = find_flow(&c.r, &c.src);
    ASSERT(f != NULL);
    ASSERT_EQ(f->scid_n, 1);
    quic_pkt(blind, 1200, 0xC0, 1, CID_C, 8, CID_C2, 4);   /* a second datagram, blind: it names no ID of the site */
    conv_says(&c, blind, 1200);
    ASSERT_EQ(f->spoke, 1);
    ASSERT_EQ(f->quic_ok, 0);
    memset(sh, 0x77, sizeof(sh));
    sh[0] = 0x43;                                          /* a short header: fixed bit, then the destination ID */
    memcpy(sh + 1, CID_C2, 4);
    /* 2400 sent, 7200 allowed, 3600 used: three of the five fit, and not one more for the second datagram. */
    ASSERT_EQ(conv_answers(&c, sh, sizeof(sh), 5), 3);
    fb_stats_t st;
    fb_stats(c.r.p, &st);
    ASSERT_EQ(st.capped, 2u);

    quic_pkt(ack, 1200, 0xC0, 1, CID_S, 4, CID_C2, 4);     /* a real client: the next flight names the ID it was given */
    conv_says(&c, ack, 1200);
    ASSERT_EQ(f->quic_ok, 1);
    ASSERT_EQ(conv_answers(&c, sh, sizeof(sh), 5), 5);     /* nothing is held back any more */
    conv_stop(&c);
}

/* What is not a QUIC flow keeps the rule it had: no connection ID was ever given,
 * so the answers are released when the source speaks again, a short-header look
 * included (the traffic of the next stage of a chain starts with any byte). */
static void test_a_flow_with_no_connection_id_is_released_by_speaking_again(void) {
    conv_t c;
    int rc = conv_start(&c);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t other[1000], again[1200];
    memset(other, 0x44, sizeof(other));
    other[0] = 0x43;
    ASSERT_EQ(conv_answers(&c, other, sizeof(other), 5), 3);   /* the first: 3600 allowed, three fit */
    quic_pkt(again, 1200, 0xC0, 1, CID_C, 8, CID_C2, 4);
    conv_says(&c, again, 1200);
    ASSERT_EQ(find_flow(&c.r, &c.src)->scid_n, 0);
    ASSERT_EQ(conv_answers(&c, other, sizeof(other), 5), 5);
    conv_stop(&c);
}

/* A client of the next stage that sends no decoys: its first datagram is an
 * initiation of 148 bytes, and the response that comes back (with a big S2, or
 * a trailer) can be many times that. The allowance has a floor. */
static void test_a_response_bigger_than_three_times_the_initiation_gets_through(void) {
    rig_t r;
    if (rig_start6(&r, 8, 600) != 0) {
        rig_abort(&r);
        return;
    }
    int s = udp_bound();
    cliaddr_t src = addr_of(s);
    uint8_t init[148], resp[1400], buf[2048];
    memset(init, 0x11, sizeof(init));
    memset(resp, 0x22, sizeof(resp));
    relay_n(&r, &src, init, 148);
    struct sockaddr_storage from;
    socklen_t fl = sizeof(from);
    ASSERT_EQ(recvfrom(r.backend_fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl), 148);
    for (int i = 0; i < 4; i++) sendto(r.backend_fd, resp, sizeof(resp), 0, (struct sockaddr *)&from, fl);
    usleep(5000);
    fb_step(r.p, 200);
    int got = 0;
    while (recv(s, buf, sizeof(buf), MSG_DONTWAIT) > 0) got++;
    ASSERT_EQ(got, 2);                                     /* 3 x 1200 B, not 3 x 148 B */
    close(s);
    rig_stop(&r);
}

/* ---- a copy of an initiation, and the client's own replay ---- */

/* What c2s does with an accepted initiation: its session, the replay cache. */
static session_entry_t *accept_init(rig_t *r, const uint8_t *wire, int n, const cliaddr_t *from, uint64_t now,
                                    int *fresh) {
    awg_probe_t pb;
    awg_probe_inbound(&r->cfg, &r->cfg.profiles[0], wire, n, NULL, &pb);
    session_entry_t *e = session_put_prof(r->p, pb.sidx, from, 0);
    *fresh = fb_init_note_at(r->p, pb.mac1, pb.sidx, now);
    if (*fresh) fb_known_note(r->p, from, e);
    return e;
}

/* The client proxy sends its first initiation on both address families of a
 * hub that has both, and again until one of them answers. The copy from the
 * other address is the client's own while WireGuard has not answered; it moves
 * the session there, and does not make that address a client. */
static void test_a_copy_of_an_initiation_is_the_clients_own_replay_until_wireguard_answers(void) {
    for (int hp = 0; hp < 2; hp++) {
        rig_t r;
        ASSERT_EQ(rig_start_hub(&r, hp, 1), 0);
        awg_window_note(&r.cfg, 1200);
        uint8_t wire[AWG_PACKET_BUF_SIZE];
        const uint32_t sidx = 0x51515151u;
        int n = client_wire(&r.cfg, wire, WG_HANDSHAKE_INIT, WG_INIT_SIZE, sidx, 0);
        cliaddr_t first = fake_addr(4400), second = fake_ip(0x0A000002u, 4400);
        const uint64_t t0 = 1000000;
        int fresh;

        ASSERT(fb_ours_at(r.p, wire, n, t0));                    /* a new initiation */
        session_entry_t *e = accept_init(&r, wire, n, &first, t0, &fresh);
        ASSERT_EQ(fresh, 1);
        ASSERT(fb_known(r.p, &first));

        /* The same bytes from the other address, before WireGuard has answered. */
        ASSERT(fb_ours_at(r.p, wire, n, t0 + 100));
        accept_init(&r, wire, n, &second, t0 + 100, &fresh);     /* the session moves... */
        ASSERT_EQ(fresh, 0);
        ASSERT(cliaddr_eq(&e->addr, &second));
        ASSERT(!fb_known(r.p, &second));                         /* ...and the copy made no client */
        ASSERT(fb_ours_at(r.p, wire, n, t0 + FB_HE_WINDOW_MS - 1));
        /* Its own transport, naming the session where it sits, does. */
        session_set_server_index(r.p, e, 0x00ABCDEFu);
        fb_known_note_session(r.p, &second, 0x00ABCDEFu);
        ASSERT(fb_known(r.p, &second));

        /* WireGuard has answered: any later copy is a stranger's. */
        ASSERT(!fb_ours_at(r.p, wire, n, t0 + 200));
        rig_stop(&r);
    }
}

/* Only the first minutes of a session: after FB_HE_WINDOW_MS, with no session
 * to move, or when the copy came with a different MAC1, it is a stranger's. */
static void test_the_clients_replay_window_is_short(void) {
    rig_t r;
    ASSERT_EQ(rig_start_hub(&r, 1, 1), 0);
    awg_window_note(&r.cfg, 1200);
    uint8_t wire[AWG_PACKET_BUF_SIZE], other[AWG_PACKET_BUF_SIZE];
    int n = client_wire(&r.cfg, wire, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x6161, 0);
    cliaddr_t first = fake_addr(4500);
    const uint64_t t0 = 2000000;
    int fresh;

    /* No session behind the copy: nothing to move. */
    awg_probe_t pb;
    awg_probe_inbound(&r.cfg, &r.cfg.profiles[0], wire, n, NULL, &pb);
    ASSERT_EQ(fb_init_note_at(r.p, pb.mac1, pb.sidx, t0), 1);
    ASSERT(!fb_ours_at(r.p, wire, n, t0 + 10));

    /* With the session, until the window is up. A copy noted again does not move
     * the clock: the window runs from the original. */
    accept_init(&r, wire, n, &first, t0, &fresh);
    ASSERT_EQ(fresh, 0);
    ASSERT(fb_ours_at(r.p, wire, n, t0 + 10));
    ASSERT_EQ(fb_init_note_at(r.p, pb.mac1, pb.sidx, t0 + FB_HE_WINDOW_MS - 100), 0);
    ASSERT(!fb_ours_at(r.p, wire, n, t0 + FB_HE_WINDOW_MS));

    /* Another initiation is a client's, as ever. */
    n = client_wire(&r.cfg, other, WG_HANDSHAKE_INIT, WG_INIT_SIZE, 0x6162, 0);
    ASSERT(fb_ours_at(r.p, other, n, t0 + 10));
    rig_stop(&r);
}

/* A session moved by a copy is not found by the known table until its source
 * proves itself by a transport that names it: the session must sit there. */
static void test_a_source_is_a_client_when_its_transport_names_the_session_at_its_address(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 60), 0);
    cliaddr_t a = fake_addr(4600), b = fake_addr(4601);
    session_entry_t *e = session_put_prof(r.p, 99, &a, 0);
    session_set_server_index(r.p, e, 0x0A0B0C0Du);
    fb_known_note_session(r.p, &b, 0x0A0B0C0Du);            /* the session is elsewhere */
    ASSERT(!fb_known(r.p, &b));
    fb_known_note_session(r.p, &a, 0x0A0B0C0Eu);            /* no such session */
    ASSERT(!fb_known(r.p, &a));
    fb_known_note_session(r.p, &a, 0x0A0B0C0Du);
    ASSERT(fb_known(r.p, &a));
    rig_stop(&r);
}

/* ---- promotions to the protected list are metered ---- */

/* Sending twice is all it takes a spoofer to ask for a place on the protected
 * list, so places are given FB_PROMOTE_RATE a second, in a burst of FB_PROMOTE_BURST. */
static void test_promotions_are_metered(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 64, 600), 0);                   /* 48 may be protected */
    cliaddr_t a[16];
    for (int i = 0; i < 16; i++) {
        a[i] = fake_addr((uint16_t)(15000 + i));
        relay_at(&r, &a[i], "x", 1);
    }
    r.now += 1100;
    for (int i = 0; i < 16; i++) relay_at(&r, &a[i], "y", 0);   /* all of them speak again at once */
    ASSERT_EQ(r.p->fb->protect.n, (uint32_t)FB_PROMOTE_BURST);
    for (int i = 4; i < 8; i++) relay_at(&r, &a[i], "z", 260);  /* a place a quarter of a second */
    ASSERT_EQ(r.p->fb->protect.n, 8u);
    ASSERT_EQ(r.p->fb->probation.n + r.p->fb->protect.n, 16u);
    rig_stop(&r);
}

/* A flow sent back to probation goes where its last datagram puts it, not
 * ahead of newer ones: the quiet ones are closed from the tail, and it must go
 * AWG_FALLBACK_IDLE after its own last datagram. */
static void test_a_flow_sent_back_to_probation_closes_on_time(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 10), 0);                     /* ten seconds of silence, six may be protected */
    cliaddr_t a[6], b = fake_addr(15100), c = fake_addr(15101);
    for (int i = 0; i < 6; i++) {
        a[i] = fake_addr((uint16_t)(15110 + i));
        relay_at(&r, &a[i], "x", 1);
    }
    relay_at(&r, &c, "x", 1);
    r.now += 1100;
    for (int i = 0; i < 6; i++) relay_at(&r, &a[i], "y", 300);  /* promoted in this order */
    const uint64_t a0_last = find_flow(&r, &a[0])->last_ms;
    relay_at(&r, &b, "x", 1000);                            /* newer than a[0]'s last datagram, still on probation */
    relay_at(&r, &b, "y", 100);
    relay_at(&r, &c, "y", 300);                             /* promoted: a[0], quiet for longest, makes room */
    ASSERT_EQ(flow_state(&r, &c), FB_PROTECTED);
    ASSERT_EQ(flow_state(&r, &a[0]), FB_PROBATION);
    ASSERT_EQ(flow_state(&r, &b), FB_PROBATION);
    const awg_fb_t *fb = r.p->fb;
    ASSERT(cliaddr_eq(&fb->flows[fb->probation.tail - 1].src, &a[0]));   /* behind b */
    ASSERT(cliaddr_eq(&fb->flows[fb->probation.head - 1].src, &b));

    idle_for(&r, a0_last + 10000 + 50 - r.now);             /* ten seconds after ITS last datagram */
    ASSERT_EQ(flow_state(&r, &a[0]), 0);
    ASSERT_EQ(flow_state(&r, &b), FB_PROBATION);
    rig_stop(&r);
}

/* The review's case again, with sources that send twice: about twenty new
 * sources a second, each saying a second thing 1.1 s after its first, against a
 * protected flow that gets a keepalive every 25 s. 192 places at four a second
 * last longer than that, so the flow is never the one quiet for longest. */
static void test_a_flood_that_sends_twice_cannot_turn_the_protected_list_over_between_keepalives(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 256, 600), 0);                  /* 192 may be protected */
    cliaddr_t chain = fake_addr(16000);
    relay_at(&r, &chain, "client of B", 0);
    relay_at(&r, &chain, "handshake", 1100);
    ASSERT_EQ(flow_state(&r, &chain), FB_PROTECTED);
    const uint64_t born = find_flow(&r, &chain)->born_ms;
    uint64_t t = 0, next_keepalive = 25000;
    for (int i = 0; i < 2400; i++) {                        /* two minutes, 50 ms a step */
        cliaddr_t spoof = fake_ip(0x0B000000u + (uint32_t)i, (uint16_t)(20000 + i % 20000));
        relay_at(&r, &spoof, "x", 25);
        if (i >= 22) {                                      /* the one from 22 steps ago speaks again */
            cliaddr_t again = fake_ip(0x0B000000u + (uint32_t)(i - 22), (uint16_t)(20000 + (i - 22) % 20000));
            relay_at(&r, &again, "x", 25);
        } else {
            idle_for(&r, 25);
        }
        t += 50;
        if (t >= next_keepalive) {
            relay_at(&r, &chain, "keepalive", 0);
            next_keepalive += 25000;
        }
    }
    const fb_flow_t *f = find_flow(&r, &chain);
    ASSERT(f != NULL);
    ASSERT_EQ(f->born_ms, born);                            /* opened once, never pushed out */
    ASSERT_EQ(f->state, FB_PROTECTED);
    fb_stats_t st;
    fb_stats(r.p, &st);
    ASSERT(st.evicted > 1000);                              /* and the flood did turn the table over */
    ASSERT(r.p->fb->protect.n > 150);                       /* with places that were given, at four a second */
    rig_stop(&r);
}

/* ---- the journal under a flood ---- */

static int lines_with(FILE *f, const char *needle) {
    char line[512];
    int n = 0;
    rewind(f);
    while (fgets(line, sizeof(line), f))
        if (strstr(line, needle)) n++;
    return n;
}

/* One line a second turns into one every minute while lines keep being held
 * back (the log of a small router is a few hundred lines), and one line for
 * every flow comes back with quiet traffic. */
static void test_a_flood_logs_rarely_and_quiet_traffic_logs_every_flow(void) {
    rig_t r;
    ASSERT_EQ(rig_start(&r, 8, 600), 0);
    FILE *cap = tmpfile();
    ASSERT(cap != NULL);
    const int saved = dup(2);
    fflush(stderr);
    dup2(fileno(cap), 2);
    g_log_level = LOG_INFO;
    for (int i = 0; i < 1800; i++) {                        /* ten minutes, three new sources a second */
        cliaddr_t a = fake_ip(0x0D000000u + (uint32_t)i, 9000);
        relay_at(&r, &a, "x", 333);
    }
    g_log_level = LOG_NONE;
    dup2(saved, 2);
    close(saved);
    const int flood = lines_with(cap, "new flow from");
    ASSERT(flood >= 5 && flood <= 16);                      /* it was 600 */
    ASSERT(lines_with(cap, "more since the last line") >= 1);   /* what was held is counted */

    /* A source every five seconds is no flood: after a few lines to come down
     * from the long gap, a line each. */
    rewind(cap);
    ASSERT_EQ(ftruncate(fileno(cap), 0), 0);
    idle_for(&r, 120000);                                   /* the flood is long gone */
    const int saved2 = dup(2);
    fflush(stderr);
    dup2(fileno(cap), 2);
    g_log_level = LOG_INFO;
    for (int i = 0; i < 40; i++) {
        cliaddr_t a = fake_ip(0x0E000000u + (uint32_t)i, 9000);
        relay_at(&r, &a, "x", 5000);
    }
    const int settling = lines_with(cap, "new flow from");
    ASSERT(settling >= 25);
    rewind(cap);
    ASSERT_EQ(ftruncate(fileno(cap), 0), 0);
    for (int i = 40; i < 100; i++) {
        cliaddr_t a = fake_ip(0x0E000000u + (uint32_t)i, 9000);
        relay_at(&r, &a, "x", 5000);
    }
    g_log_level = LOG_NONE;
    dup2(saved2, 2);
    close(saved2);
    ASSERT_EQ(lines_with(cap, "new flow from"), 60);
    fclose(cap);
    rig_stop(&r);
}


/* The limiter stamps the clock it was given. A stamp a millisecond ahead (the
 * old `now | 1`, on every even millisecond) made the age of a line from the
 * same turn wrap around, and a burst inside one turn wrote a line for every
 * flow: a flood of random sources, which the thread takes in batches of
 * hundreds, wrote thousands of lines a second. */
static void test_a_burst_inside_one_turn_logs_one_line_whatever_the_clock_says(void) {
    for (int parity = 0; parity < 2; parity++) {
        rig_t r;
        ASSERT_EQ(rig_start(&r, 64, 600), 0);
        r.now = (mono_ms() & ~1ull) + 2 + (uint64_t)parity;   /* an even millisecond, then an odd one */
        FILE *cap = tmpfile();
        ASSERT(cap != NULL);
        const int saved = dup(2);
        fflush(stderr);
        dup2(fileno(cap), 2);                               /* nothing is asserted while stderr is the capture */
        g_log_level = LOG_INFO;
        for (int i = 0; i < 40; i++) {                      /* 16 open, 24 are refused, all in one turn */
            cliaddr_t a = fake_ip(0x0F000000u + (uint32_t)i, 9000);
            fb_relay(r.p, &a, (const uint8_t *)"x", 1);
        }
        fb_kick(r.p);
        fb_step_at(r.p, 0, r.now);
        const int opened_lines = lines_with(cap, "first datagram");
        const int refused_lines = lines_with(cap, "refused: more than");

        /* A second later the thread tells what it held back, and a datagram in
         * that very millisecond (turns come faster than that) is held back
         * again: the stamp of the told line is the clock too. */
        idle_for(&r, 1000);
        const int told = lines_with(cap, "more new flows since the last line");
        cliaddr_t late = fake_ip(0x0F100000u, 9000);
        relay_at(&r, &late, "x", 0);
        const int opened_lines_after = lines_with(cap, "first datagram");
        g_log_level = LOG_NONE;
        dup2(saved, 2);
        close(saved);
        fclose(cap);

        fb_stats_t st;
        fb_stats(r.p, &st);
        ASSERT_EQ(st.opened, 17u);
        ASSERT_EQ(st.refused, 24u);
        ASSERT_EQ(opened_lines, 1);
        ASSERT_EQ(refused_lines, 1);
        ASSERT_EQ(told, 1);
        ASSERT_EQ(opened_lines_after, 1);
        rig_stop(&r);
    }
}

/* The same stamp throttles the lookup of a name that did not resolve: it must
 * be the clock itself, never ahead of it, or a turn on an even millisecond looks
 * the name up again for every datagram in it. */
static void test_the_stamp_of_a_failed_lookup_is_the_clock_itself(void) {
    for (int parity = 0; parity < 2; parity++) {
        rig_t r;
        ASSERT_EQ(rig_start(&r, 8, 600), 0);
        awg_fb_t *fb = r.p->fb;
        fb->be_ok = 0;
        fb->be_try_ms = 0;
        fb->be_host[0] = '\0';                              /* a name that does not resolve, at once */
        r.now = 7000000u + (uint64_t)parity;
        cliaddr_t a = fake_addr(14100);
        relay_at(&r, &a, "x", 0);
        ASSERT_EQ(fb->be_try_ms, r.now);
        fb_stats_t st;
        fb_stats(r.p, &st);
        ASSERT_EQ(st.dropped, 1u);
        rig_stop(&r);
    }
}

/* ---- the next hub of a chain (AWG_FALLBACK_HUB) ---- */

/* The review's case. A client of the next hub is a stranger here and its tunnel
 * is a flow: its decoys go through, the site behind the hub answers them with
 * long headers (so the flow learns a connection ID that the client, which
 * speaks AmneziaWG and not QUIC, never names), and then the downstream of its
 * tunnel comes back through the same flow. Without the flag it is held to 3
 * times what the client sent, and nothing of a download gets through. */
static void test_without_the_flag_the_answers_of_a_hub_are_held_like_a_sites(void) {
    conv_t c;
    int rc = conv_start(&c);                               /* the client's decoy, 1200 B */
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t flight[1200], tunnel[1400];
    quic_pkt(flight, 1200, 0xC0, 1, CID_C2, 4, CID_S, 4);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 3), 3);       /* the site's answers to it, through the hub */
    memset(tunnel, 0x33, sizeof(tunnel));
    ASSERT_EQ(conv_answers(&c, tunnel, 1400, 20), 0);      /* the tunnel's downstream: the limit is spent */
    fb_stats_t st;
    fb_stats(c.r.p, &st);
    ASSERT_EQ(st.capped, 20u);
    conv_stop(&c);
}

/* With the flag nothing is held: the hub behind holds the limit for each flow
 * itself, and a stranger has one flow in every stage. */
static void test_a_hub_behind_is_not_held_to_the_limit(void) {
    conv_t c;
    int rc = conv_start_as(&c, 1);
    if (rc == -1) return;
    ASSERT_EQ(rc, 0);
    uint8_t flight[1200], tunnel[1400];
    quic_pkt(flight, 1200, 0xC0, 1, CID_C2, 4, CID_S, 4);
    ASSERT_EQ(conv_answers(&c, flight, 1200, 10), 10);
    memset(tunnel, 0x33, sizeof(tunnel));
    ASSERT_EQ(conv_answers(&c, tunnel, 1400, 50), 50);
    fb_stats_t st;
    fb_stats(c.r.p, &st);
    ASSERT_EQ(st.capped, 0u);
    ASSERT_EQ(st.dropped, 0u);
    const fb_flow_t *f = find_flow(&c.r, &c.src);
    ASSERT(f != NULL);
    ASSERT_EQ(f->cap, 0);
    ASSERT_EQ(f->scid_n, 0);                               /* nothing was learned, nothing is waited for */
    conv_stop(&c);
}

/* A hub does not give a new flow a local port it has just closed: the next hub
 * may still hold that flow, already confirmed, and a stranger would inherit
 * the confirmation. The port becomes usable again after twice the idle time. */
static void test_a_hub_does_not_take_a_freed_port_back_at_once(void) {
    rig_t r;
    if (rig_start6h(&r, 8, 60, 1) != 0) {         /* no IPv6 loopback here */
        rig_abort(&r);
        return;
    }
    cliaddr_t a = fake_addr(7100);
    relay_at(&r, &a, "x", 0);
    const fb_flow_t *f = find_flow(&r, &a);
    ASSERT(f != NULL);
    uint16_t port = f->be_lport;
    ASSERT(port != 0);
    idle_for(&r, 61000);                          /* the flow closes */
    ASSERT(find_flow(&r, &a) == NULL);

    /* A real socket on the very port the hub has just freed. */
    int s = socket(AF_INET6, SOCK_DGRAM, 0);
    ASSERT(s >= 0);
    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_loopback;
    addr.sin6_port = htons(port);
    ASSERT_EQ(bind(s, (struct sockaddr *)&addr, sizeof(addr)), 0);
    ASSERT_EQ(fb_flow_port_ok(r.p->fb, s, r.now), 0);
    idle_for(&r, 121000);                         /* past twice the idle time */
    ASSERT_EQ(fb_flow_port_ok(r.p->fb, s, r.now), 1);
    close(s);
    rig_stop(&r);
}

int main(void) {
    printf("=== fallback tests ===\n");
    RUN_TEST(probe_accepts_a_valid_initiation);
    RUN_TEST(probe_rejects_what_only_looks_like_one);
    RUN_TEST(probe_reads_the_receiver_index);
    RUN_TEST(probe_leaves_the_datagram_alone);
    RUN_TEST(probe_reads_the_mac1_a_copy_shares);
    RUN_TEST(quic_initial_detection);
    RUN_TEST(a_copy_of_an_accepted_initiation_is_a_strangers);
    RUN_TEST(what_names_a_session_is_ours_and_junk_is_not);
    RUN_TEST(the_replay_cache_keeps_the_last_few_thousand);
    RUN_TEST(the_replay_cache_forgets_from_the_middle_of_a_chain);
    RUN_TEST(known_follows_the_session);
    RUN_TEST(many_clients_stay_known);
    RUN_TEST(a_session_that_vanished_is_not_recorded);
    RUN_TEST(strangers_get_the_backend_and_its_answers);
    RUN_TEST(flows_stay_within_the_limit);
    RUN_TEST(eviction_takes_the_least_recent);
    RUN_TEST(quiet_flows_close);
    RUN_TEST(answers_keep_a_flow_open);
    RUN_TEST(a_new_client_still_hears_the_answers_to_its_decoys);
    RUN_TEST(a_flood_cannot_fill_the_ring_for_a_client);
    RUN_TEST(a_flow_heard_again_is_protected);
    RUN_TEST(the_backends_answers_do_not_protect_a_flow);
    RUN_TEST(the_protected_list_has_a_ceiling);
    RUN_TEST(a_protected_flow_is_the_last_to_go);
    RUN_TEST(a_flood_cannot_evict_a_flow_that_keeps_talking);
    RUN_TEST(both_lists_close_what_goes_quiet);
    RUN_TEST(new_flows_are_metered);
    RUN_TEST(the_meter_refills_at_a_few_hundred_a_second);
    RUN_TEST(a_refused_flow_pushes_nobody_out);
    RUN_TEST(each_source_reaches_a_loopback_backend_from_its_own_address);
    RUN_TEST(the_loopback_address_of_a_source_is_keyed);
    RUN_TEST(answers_to_a_silent_source_are_held_to_three_times);
    RUN_TEST(what_a_source_sent_before_any_answer_counts_for_its_allowance);
    RUN_TEST(a_loopback_backend_is_not_held_back);
    RUN_TEST(an_answer_too_long_to_forward_whole_is_dropped);
    RUN_TEST(a_loop_is_the_same_address_and_the_same_port);
    RUN_TEST(a_name_that_comes_to_point_here_later_is_not_relayed_to);
    RUN_TEST(the_flows_may_hold_a_quarter_of_the_ephemeral_ports);
    RUN_TEST(ipv6_sources);
    RUN_TEST(server_init_indexes_are_remembered);
    RUN_TEST(the_connection_id_of_an_answer_proves_that_a_source_hears_it);
    RUN_TEST(sending_twice_is_no_proof_for_quic);
    RUN_TEST(a_short_header_that_names_the_connection_id_proves_it_too);
    RUN_TEST(what_a_spoofer_could_know_is_not_taken_for_a_connection_id);
    RUN_TEST(only_ids_that_reached_the_source_are_learned);
    RUN_TEST(speaking_again_does_not_release_quic_long_headers);
    RUN_TEST(short_headers_stay_held_after_a_long_one_until_the_connection_id_comes_back);
    RUN_TEST(a_flow_with_no_connection_id_is_released_by_speaking_again);
    RUN_TEST(a_response_bigger_than_three_times_the_initiation_gets_through);
    RUN_TEST(a_copy_of_an_initiation_is_the_clients_own_replay_until_wireguard_answers);
    RUN_TEST(the_clients_replay_window_is_short);
    RUN_TEST(a_source_is_a_client_when_its_transport_names_the_session_at_its_address);
    RUN_TEST(promotions_are_metered);
    RUN_TEST(a_flow_sent_back_to_probation_closes_on_time);
    RUN_TEST(a_flood_that_sends_twice_cannot_turn_the_protected_list_over_between_keepalives);
    RUN_TEST(a_flood_logs_rarely_and_quiet_traffic_logs_every_flow);
    RUN_TEST(a_burst_inside_one_turn_logs_one_line_whatever_the_clock_says);
    RUN_TEST(the_stamp_of_a_failed_lookup_is_the_clock_itself);
    RUN_TEST(without_the_flag_the_answers_of_a_hub_are_held_like_a_sites);
    RUN_TEST(a_hub_behind_is_not_held_to_the_limit);
    RUN_TEST(a_hub_does_not_take_a_freed_port_back_at_once);
    TEST_MAIN_END();
}
