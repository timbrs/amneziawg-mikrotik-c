#include "fallback_priv.h"
#include "blake2s.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>

static void fb_port_note(awg_fb_t *fb, uint16_t port, uint64_t now);

static uint64_t fb_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint32_t fb_hash(const cliaddr_t *a) {
    uint32_t w[4], h;
    uint16_t port;
    if (a->sa.sa_family == AF_INET6) {
        memcpy(w, &a->v6.sin6_addr, sizeof(w));
        port = a->v6.sin6_port;
    } else {
        w[0] = (uint32_t)a->v4.sin_addr.s_addr;
        w[1] = w[2] = w[3] = 0;
        port = a->v4.sin_port;
    }
    h = w[0] * 0x9E3779B1u;
    h = (h ^ (h >> 15)) + w[1]; h *= 0x85EBCA6Bu;
    h = (h ^ (h >> 13)) + w[2]; h *= 0xC2B2AE35u;
    h = (h ^ (h >> 16)) + w[3]; h *= 0x27D4EB2Fu;
    h = (h ^ (h >> 15)) + port; h *= 0x9E3779B1u;
    return h ^ (h >> 16);
}

/* "1.2.3.4:5" or "[::1]:5". */
static const char *fb_addr_str(const cliaddr_t *a, char *buf, size_t len) {
    char ab[INET6_ADDRSTRLEN];
    int v6 = a->sa.sa_family == AF_INET6;
    if (!inet_ntop(a->sa.sa_family, v6 ? (const void *)&a->v6.sin6_addr : (const void *)&a->v4.sin_addr,
                   ab, sizeof(ab)))
        strcpy(ab, "?");
    snprintf(buf, len, v6 ? "[%s]:%u" : "%s:%u", ab, (unsigned)ntohs(cliaddr_port(a)));
    return buf;
}

int fb_quic_initial(const uint8_t *b, int n) {
    return n >= 7 && (b[0] & 0xF0) == 0xC0 && b[1] == 0 && b[2] == 0 && b[3] == 0 && b[4] == 1;
}

/* The header of a QUIC long header packet of version 1 or 2, as every version
 * writes it (RFC 8999): the first bit set, the version, then the destination and
 * source connection IDs. Version 0 is Version Negotiation, whose source ID is
 * the client's own destination ID echoed back: no secret, never taken. A
 * random datagram passes this with a chance of about 2^-31. */
static int quic_long_ids(const uint8_t *b, int n, const uint8_t **dcid, int *dlen,
                         const uint8_t **scid, int *slen) {
    if (n < 7 || !(b[0] & 0x80)) return 0;
    const uint32_t ver = ((uint32_t)b[1] << 24) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 8) | b[4];
    if (ver != 0x00000001u && ver != 0x6b3343cfu) return 0;
    const int dl = b[5];
    if (dl > FB_CID_MAX || 7 + dl > n) return 0;
    const int sl = b[6 + dl];
    if (sl > FB_CID_MAX || 7 + dl + sl > n) return 0;
    *dcid = b + 6;
    *dlen = dl;
    *scid = b + 7 + dl;
    *slen = sl;
    return 1;
}

/* A clock value that is never 0, which marks "none yet". It must not be moved:
 * `now | 1` is a millisecond ahead of the clock on every even one, and the age
 * `now - at` of a stamp from the same millisecond then wraps around to a huge
 * number, so the limiter below let every line of such a turn through (a flood,
 * which the thread takes in batches of hundreds, wrote them by the thousand) and
 * a name that failed to resolve was looked up again at once. */
static uint64_t fb_nz(uint64_t t) {
    return t ? t : 1;
}

/* The lines a limiter lets through are one gap apart: a second at first. When
 * what came in the gap was more than one a second, the next gap is four times as
 * long, up to FB_LOG_GAP_MAX (a flood must not scroll the log of a small
 * router's memory away in minutes); when it was less, the gap shrinks to a
 * quarter, down to a second, and every source gets its line again. What was
 * held is counted and told with the next line, or on its own when the gap is
 * up (fb_tick). */
static uint64_t fb_rl_gap(const fb_rl_t *r) {
    return r->gap ? r->gap : FB_LOG_GAP_MS;
}

static int fb_rl_ok(fb_rl_t *r, uint64_t now, uint32_t *held) {
    const uint64_t gap = fb_rl_gap(r);
    if (r->at && now - r->at < gap) {
        r->suppressed++;
        return 0;
    }
    *held = r->suppressed;
    r->suppressed = 0;
    r->at = fb_nz(now);
    if ((uint64_t)*held + 1 > gap / FB_LOG_GAP_MS)
        r->gap = (uint32_t)(gap * 4 > FB_LOG_GAP_MAX ? FB_LOG_GAP_MAX : gap * 4);
    else
        r->gap = (uint32_t)(gap / 4 < FB_LOG_GAP_MS ? FB_LOG_GAP_MS : gap / 4);
    return 1;
}

static void fb_rl_flush(fb_rl_t *r, uint64_t now, const char *what) {
    if (!r->suppressed || now - r->at < fb_rl_gap(r)) return;
    char line[96];
    snprintf(line, sizeof(line), "fallback: %u %s", (unsigned)r->suppressed, what);
    log_info(line);
    r->suppressed = 0;
    r->at = fb_nz(now);
}

/* ---- sources that are clients (c2s thread) ---- */

int fb_known(const proxy_t *p, const cliaddr_t *a) {
    const awg_fb_t *fb = p->fb;
    uint32_t h = fb_hash(a);
    for (uint32_t w = 0; w < FB_KNOWN_WAYS; w++) {
        const fb_known_t *k = &fb->known[(h + w) & (FB_KNOWN_SIZE - 1)];
        if (!k->slot1 || k->hash != h) continue;
        const session_entry_t *s = &p->sessions[k->slot1 - 1];
        if (atomic_load_explicit(&s->valid, memory_order_acquire) && cliaddr_eq(&s->addr, a))
            return 1;
    }
    return 0;
}

static void fb_push_client(awg_fb_t *fb, const cliaddr_t *src) {
    uint32_t head = atomic_load_explicit(&fb->head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&fb->tail, memory_order_acquire);
    /* Full to the last slot: the flow, if there is one, lingers until it goes quiet. */
    if (head - tail >= FB_RING_SLOTS) return;
    fb_msg_t *m = &fb->ring[head & FB_RING_MASK];
    m->kind = FB_MSG_CLIENT;
    m->len = 0;
    m->src = *src;
    atomic_store_explicit(&fb->head, head + 1, memory_order_release);
    fb->kick = 1;
}

void fb_known_note(proxy_t *p, const cliaddr_t *a, const session_entry_t *e) {
    /* The session can be gone by now: a pointer made from nothing would send
     * the next lookup of this address far past the table. */
    if (!e) return;
    awg_fb_t *fb = p->fb;
    uint32_t h = fb_hash(a);
    int was = fb_known(p, a);
    fb_known_t *put = NULL;
    for (uint32_t w = 0; w < FB_KNOWN_WAYS && !put; w++) {
        fb_known_t *k = &fb->known[(h + w) & (FB_KNOWN_SIZE - 1)];
        if (!k->slot1 || k->hash == h) {
            put = k;
        } else {
            /* Another address, if its session still holds it. */
            const session_entry_t *s = &p->sessions[k->slot1 - 1];
            if (!atomic_load_explicit(&s->valid, memory_order_acquire) || fb_hash(&s->addr) != k->hash)
                put = k;
        }
    }
    if (!put) put = &fb->known[h & (FB_KNOWN_SIZE - 1)];
    put->hash = h;
    put->slot1 = (uint16_t)((e - p->sessions) + 1);
    if (!was) fb_push_client(fb, a);
}

/* ---- initiations already accepted (c2s thread) ----
 *
 * A valid initiation is no proof of anything but a copy of one that was
 * captured: whoever sends it from a new address is not a client, and must not
 * become one — that would aim the session at the sender, and make a website
 * that answered it a moment ago fall silent for it. Each real initiation has a
 * MAC1 of its own (a fresh ephemeral key and timestamp), so the last few
 * thousand are kept, a ring with a hash chain over it. */

static uint64_t seen_key(const uint8_t *mac1) {
    uint64_t k;
    memcpy(&k, mac1, sizeof(k));
    return k ? k : 1;   /* 0 marks a free slot */
}

/* The slot + 1 holding this MAC1, 0 when it is not remembered. */
static uint32_t seen_find(const awg_fb_t *fb, uint64_t k) {
    for (uint32_t i = fb->seen_head[k & FB_SEEN_MASK]; i; i = fb->seen_next[i - 1])
        if (fb->seen_key[i - 1] == k) return i;
    return 0;
}

int fb_init_seen(const proxy_t *p, const uint8_t *mac1) {
    return seen_find(p->fb, seen_key(mac1)) != 0;
}

int fb_init_note_at(proxy_t *p, const uint8_t *mac1, uint32_t sidx, uint64_t now) {
    awg_fb_t *fb = p->fb;
    const uint64_t k = seen_key(mac1);
    if (seen_find(fb, k)) return 0;
    const uint32_t slot = fb->seen_pos++ & FB_SEEN_MASK;
    if (fb->seen_key[slot]) {   /* the oldest leaves its chain */
        uint16_t *at = &fb->seen_head[fb->seen_key[slot] & FB_SEEN_MASK];
        while (*at && *at != slot + 1) at = &fb->seen_next[*at - 1];
        if (*at) *at = fb->seen_next[slot];
    }
    fb->seen_key[slot] = k;
    fb->seen_sidx[slot] = sidx;
    fb->seen_at[slot] = (uint32_t)now;
    fb->seen_next[slot] = fb->seen_head[k & FB_SEEN_MASK];
    fb->seen_head[k & FB_SEEN_MASK] = (uint16_t)(slot + 1);
    return 1;
}

int fb_init_note(proxy_t *p, const uint8_t *mac1, uint32_t sidx) {
    return fb_init_note_at(p, mac1, sidx, fb_now());
}

/* A copy of an accepted initiation is a stranger's — except the client's own.
 * Its proxy sends the first initiation on both address families when the
 * server has both (Happy Eyeballs, proxy.c he_probe), the same bytes, again and
 * again until one family answers: on a hub that listens on both, the second
 * copy comes from an address that holds no session while our WireGuard has not
 * answered the first. Taken for a stranger's it would go to the website, and
 * what the site says to it (Version Negotiation to a datagram of that size)
 * can come back before WireGuard's response, and make the client leave the
 * family that works. So within FB_HE_WINDOW_MS of the original, and while the
 * session it made has no WireGuard index of ours yet (server_index 0), the copy
 * is the client's: the session moves to it, as it did before the fallback. */
static int fb_he_replay(proxy_t *p, uint32_t slot1, uint64_t now) {
    const awg_fb_t *fb = p->fb;
    if (!now) now = fb_now();
    if ((uint32_t)now - fb->seen_at[slot1 - 1] >= FB_HE_WINDOW_MS) return 0;
    const session_entry_t *e = session_get_entry(p, fb->seen_sidx[slot1 - 1]);
    return e && atomic_load_explicit(&e->server_index, memory_order_relaxed) == 0;
}

int fb_ours_at(proxy_t *p, const uint8_t *pkt, int n, uint64_t now) {
    const awg_config_t *cfg = p->cfg;
    awg_hp_ks_t ks = { .valid = 0 };
    awg_probe_t pb;
    for (int k = 0; k < cfg->profile_count; k++) {
        awg_probe_inbound(cfg, &cfg->profiles[k], pkt, n, &ks, &pb);
        if (pb.init) {
            const uint32_t seen = seen_find(p->fb, seen_key(pb.mac1));
            return !seen || fb_he_replay(p, seen, now);
        }
        for (int j = 0; j < pb.nridx; j++)
            if (session_get_by_server_index(p, pb.ridx[j]) ||
                fb_server_init_pending(p, pb.ridx[j]))
                return 1;
    }
    return 0;
}

int fb_ours(proxy_t *p, const uint8_t *pkt, int n) {
    return fb_ours_at(p, pkt, n, 0);
}

void fb_known_note_session(proxy_t *p, const cliaddr_t *a, uint32_t sidx) {
    session_entry_t *e = session_get_by_server_index(p, sidx);
    if (e && cliaddr_eq(&e->addr, a)) fb_known_note(p, a, e);
}

void fb_relay(proxy_t *p, const cliaddr_t *src, const uint8_t *pkt, int n) {
    awg_fb_t *fb = p->fb;
    uint32_t head = atomic_load_explicit(&fb->head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&fb->tail, memory_order_acquire);
    if (head - tail >= FB_RING_SLOTS - FB_RING_RESERVE) {
        atomic_fetch_add_explicit(&fb->ring_full, 1, memory_order_relaxed);
        return;
    }
    fb_msg_t *m = &fb->ring[head & FB_RING_MASK];
    m->kind = FB_MSG_DATA;
    m->len = (uint16_t)n;
    m->src = *src;
    memcpy(m->data, pkt, (size_t)n);
    atomic_store_explicit(&fb->head, head + 1, memory_order_release);
    fb->kick = 1;
}

void fb_kick(proxy_t *p) {
    awg_fb_t *fb = p->fb;
    if (!fb->kick) return;
    fb->kick = 0;
    uint64_t one = 1;
    if (write(fb->efd, &one, sizeof(one)) < 0) { /* the thread polls its timeouts anyway */ }
}

void fb_note_server_init(proxy_t *p, uint32_t index) {
    atomic_store_explicit(&p->fb->srv_init[index % FB_SRV_INIT_N], index, memory_order_relaxed);
}

int fb_server_init_pending(const proxy_t *p, uint32_t index) {
    return index && atomic_load_explicit(&p->fb->srv_init[index % FB_SRV_INIT_N],
                                         memory_order_relaxed) == index;
}

/* ---- the backend ---- */

/* An address of this host? Only a local one can be bound. */
static int fb_is_local(const struct sockaddr_storage *a, socklen_t len) {
    int fd = socket(a->ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    struct sockaddr_storage b = *a;
    if (b.ss_family == AF_INET6) ((struct sockaddr_in6 *)&b)->sin6_port = 0;
    else ((struct sockaddr_in *)&b)->sin_port = 0;
    int local = bind(fd, (struct sockaddr *)&b, len) == 0;
    close(fd);
    return local;
}

/* Would a datagram sent to this backend arrive at this very proxy? Every
 * stranger would then be relayed to itself again, a new flow each time. It
 * takes the same address AND the same port: a hub on :39418 with its site on
 * 127.0.0.1:443 is not a loop. */
static int fb_loops_to_listen(const awg_fb_t *fb, const struct sockaddr_storage *be, socklen_t be_len) {
    const proxy_t *p = fb->p;
    if (ntohs(cliaddr_port(&p->listen_addr)) != fb->be_port) return 0;
    const struct sockaddr_in *b4 = (const struct sockaddr_in *)be;
    const struct sockaddr_in6 *b6 = (const struct sockaddr_in6 *)be;
    if (p->listen_family == AF_INET6) {
        if (IN6_IS_ADDR_UNSPECIFIED(&p->listen_addr.v6.sin6_addr))   /* both families come in */
            return fb_is_local(be, be_len);
        return be->ss_family == AF_INET6 &&
               memcmp(&b6->sin6_addr, &p->listen_addr.v6.sin6_addr, sizeof(struct in6_addr)) == 0;
    }
    if (p->listen_addr.v4.sin_addr.s_addr == INADDR_ANY)
        return be->ss_family == AF_INET && fb_is_local(be, be_len);
    return be->ss_family == AF_INET && b4->sin_addr.s_addr == p->listen_addr.v4.sin_addr.s_addr;
}

enum { FB_RES_FAIL = 0, FB_RES_OK = 1, FB_RES_LOOP = 2 };

/* The name, again or for the first time. Every success is checked against the
 * proxy's own address, not just the first: a name that did not resolve at start
 * (DNS not up yet on a booting router) can point back here when it does. */
static int fb_resolve(awg_fb_t *fb, uint64_t now) {
    if (fb->be_try_ms && now - fb->be_try_ms < FB_RESOLVE_GAP_MS) return FB_RES_FAIL;
    fb->be_try_ms = fb_nz(now);
    char ps[12];
    snprintf(ps, sizeof(ps), "%u", fb->be_port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    int rc = getaddrinfo(fb->be_host, ps, &hints, &res);
    if (rc != 0 || !res) {
        log_error3("fallback: cannot resolve ", fb->be_host, ", datagrams from strangers are dropped");
        return FB_RES_FAIL;
    }
    struct sockaddr_storage be;
    memset(&be, 0, sizeof(be));
    memcpy(&be, res->ai_addr, res->ai_addrlen);
    socklen_t len = res->ai_addrlen;
    freeaddrinfo(res);
    if (fb_loops_to_listen(fb, &be, len)) return FB_RES_LOOP;
    fb->be = be;
    fb->be_len = len;
    fb->be_ok = 1;
    fb->perip = be.ss_family == AF_INET &&
                (ntohl(((const struct sockaddr_in *)&be)->sin_addr.s_addr) >> 24) == 127;
    return FB_RES_OK;
}

/* What the backend will see: told once it is known. */
static void fb_say_target(const awg_fb_t *fb) {
    char buf[INET6_ADDRSTRLEN + 8];
    cliaddr_t be;
    memset(&be, 0, sizeof(be));
    memcpy(&be, &fb->be, fb->be_len < sizeof(be) ? fb->be_len : sizeof(be));
    char mx[12], id[12];
    const char *parts[] = { "fallback: strangers go to ", fb_addr_str(&be, buf, sizeof(buf)),
        ", up to ", u32_to_str(mx, (unsigned)fb->max), " flows, closed after ",
        u32_to_str(id, (unsigned)(fb->idle_ms / 1000)), " s of silence" };
    log_infon(parts, 7);
    if (fb->hub)
        log_info("fallback: the target is a hub (AWG_FALLBACK_HUB): its answers go back as they are, "
                 "the 3 times limit is held by the last stage");
    if (fb->perip)
        log_info("fallback: each source reaches it from a loopback address of its own");
    else if (!fb->hub)
        log_info("fallback: it cannot tell the sources apart: its answers to a source are held "
                 "to 3 times what the source sent, until the source shows it hears them");
}

/* How many ephemeral UDP ports the host has. */
static int fb_ephemeral_ports(void) {
    int lo = 0, hi = 0;
    FILE *f = fopen("/proc/sys/net/ipv4/ip_local_port_range", "r");
    if (f) {
        if (fscanf(f, "%d %d", &lo, &hi) != 2) lo = hi = 0;
        fclose(f);
    }
    return hi > lo ? hi - lo + 1 : 28232;   /* Linux's default range when unreadable */
}

int fb_clamp_max(int want, int ports) {
    int cap = ports / FB_PORT_SHARE;
    if (cap < 1) cap = 1;
    return want < cap ? want : cap;
}

/* Key for the per-source loopback address: from urandom, as the proxy's own
 * generators are, and not from anything an outsider could know. */
static void fb_random(uint8_t *buf, size_t len) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    size_t got = 0;
    while (fd >= 0 && got < len) {
        ssize_t r = read(fd, buf + got, len - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    if (fd >= 0) close(fd);
    if (got < len) {   /* no urandom: unguessable enough to differ from process to process */
        uint64_t s = (uint64_t)(uintptr_t)buf ^ (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32);
        for (; got < len; got++) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[got] = (uint8_t)(s >> 56);
        }
    }
}

int fb_init(proxy_t *p) {
    awg_config_t *cfg = p->cfg;
    awg_fb_t *fb = (awg_fb_t *)calloc(1, sizeof(*fb));
    if (!fb) return -1;
    fb->p = p;
    fb->hub = cfg->fallback_hub != 0;
    fb->epfd = fb->efd = -1;
    fb->max = cfg->fallback_max > 0 ? cfg->fallback_max : FB_DEFAULT_MAX;
    fb->idle_ms = (uint64_t)(cfg->fallback_idle > 0 ? cfg->fallback_idle : FB_DEFAULT_IDLE) * 1000u;

    if (parse_host_port(cfg->fallback, fb->be_host, sizeof(fb->be_host), &fb->be_port) < 0 ||
        !fb->be_host[0] || !fb->be_port) {
        log_error("AWG_FALLBACK: expected host:port");
        goto fail;
    }
    if (fb_resolve(fb, fb_now()) == FB_RES_LOOP) {
        log_error("AWG_FALLBACK points at this proxy's own listening address: "
                  "everything relayed would come straight back");
        goto fail;
    }

    /* A flow is a socket on an ephemeral port: the flows take a quarter of
     * the range at most. */
    int cap = fb_clamp_max(fb->max, fb_ephemeral_ports());
    if (cap < fb->max) {
        char a[12];
        const char *parts[] = { "fallback: AWG_FALLBACK_MAX lowered to ", u32_to_str(a, (unsigned)cap),
            ": a quarter of the ephemeral UDP ports is all the flows may hold" };
        log_infon(parts, 3);
        fb->max = cap;
    }

    /* A flow is a socket: make sure the descriptors are there. */
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t need = (rlim_t)fb->max + FB_FD_RESERVE;
        if (rl.rlim_cur < need) {
            struct rlimit up = rl;
            up.rlim_cur = need < rl.rlim_max ? need : rl.rlim_max;
            if (setrlimit(RLIMIT_NOFILE, &up) == 0) rl = up;
        }
        if (rl.rlim_cur < need) {
            int fit = rl.rlim_cur > FB_FD_RESERVE + 1 ? (int)(rl.rlim_cur - FB_FD_RESERVE) : 1;
            char a[12], b[12];
            const char *parts[] = { "fallback: only ", u32_to_str(a, (unsigned)rl.rlim_cur),
                " descriptors allowed, AWG_FALLBACK_MAX lowered to ", u32_to_str(b, (unsigned)fit) };
            log_infon(parts, 4);
            fb->max = fit;
        }
    }

    fb->nbuckets = 16;
    while (fb->nbuckets < (uint32_t)fb->max * 2) fb->nbuckets <<= 1;
    fb->flows = (fb_flow_t *)calloc((size_t)fb->max, sizeof(fb_flow_t));
    fb->buckets = (uint32_t *)calloc(fb->nbuckets, sizeof(uint32_t));
    fb->ring = (fb_msg_t *)calloc(FB_RING_SLOTS, sizeof(fb_msg_t));
    if (!fb->flows || !fb->buckets || !fb->ring) goto fail;
    for (int i = 0; i < fb->max; i++) {
        fb->flows[i].fd = -1;
        fb->flows[i].next = i + 1 < fb->max ? (uint32_t)i + 2 : 0;
    }
    fb->free_head = 1;
    fb->prot_cap = (uint32_t)fb->max * 3 / 4;
    fb->burst = (uint32_t)fb->max / 4 < FB_OPEN_BURST_MIN ? FB_OPEN_BURST_MIN : (uint32_t)fb->max / 4;
    fb->tok = (uint64_t)fb->burst * 1000u;
    fb->ptok = (uint64_t)FB_PROMOTE_BURST * 1000u;
    fb_random(fb->bind_key, sizeof(fb->bind_key));

    fb->epfd = epoll_create1(EPOLL_CLOEXEC);
    fb->efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fb->epfd < 0 || fb->efd < 0) {
        log_error("fallback: epoll or eventfd failed");
        goto fail;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u32 = FB_EV_WAKE;
    epoll_ctl(fb->epfd, EPOLL_CTL_ADD, fb->efd, &ev);

    for (int i = 0; i < FB_BATCH; i++) {
        fb->biov[i].iov_base = NULL;
        fb->bm[i].msg_hdr.msg_iov = &fb->biov[i];
        fb->bm[i].msg_hdr.msg_iovlen = 1;
        fb->riov[i].iov_base = fb->rbuf[i];
        fb->rm[i].msg_hdr.msg_iov = &fb->riov[i];
        fb->rm[i].msg_hdr.msg_iovlen = 1;
    }
    fb->mark_at = fb_now();
    fb->tok_at = fb->ptok_at = fb->mark_at;
    fb->summary_at = fb->mark_at + FB_SUMMARY_MS;
    p->fb = fb;

    if (fb->be_ok) fb_say_target(fb);
    else log_info2("fallback: strangers go to ", cfg->fallback);
    return 0;

fail:
    if (fb->epfd >= 0) close(fb->epfd);
    if (fb->efd >= 0) close(fb->efd);
    free(fb->flows);
    free(fb->buckets);
    free(fb->ring);
    free(fb);
    return -1;
}

/* ---- flows (this thread) ----
 *
 * Two lists of live flows, as in a segmented LRU. A flow starts on probation.
 * It moves to the protected list once its source sends again, a second or more
 * after the flow opened: a spoofed flood never does, a client that keeps a
 * connection up always does. A newer source pushes out the flow quiet for
 * longest ON PROBATION, and only when probation is empty the one quiet for
 * longest among the protected: about eleven spoofed sources a second, enough to
 * empty a plain LRU of 256 flows between two keepalives, cannot reach a flow
 * that has been heard from twice. */

static fb_list_t *list_of(awg_fb_t *fb, const fb_flow_t *f) {
    switch (f->state) {
    case FB_PROBATION: return &fb->probation;
    case FB_PROTECTED: return &fb->protect;
    case FB_DRAINING:  return &fb->draining;
    default:           return NULL;
    }
}

static void list_unlink(awg_fb_t *fb, fb_list_t *l, fb_flow_t *f) {
    if (f->prev) fb->flows[f->prev - 1].next = f->next; else l->head = f->next;
    if (f->next) fb->flows[f->next - 1].prev = f->prev; else l->tail = f->prev;
    f->prev = f->next = 0;
    l->n--;
}

static void list_push_front(awg_fb_t *fb, fb_list_t *l, fb_flow_t *f) {
    uint32_t me = (uint32_t)(f - fb->flows) + 1;
    f->prev = 0;
    f->next = l->head;
    if (l->head) fb->flows[l->head - 1].prev = me; else l->tail = me;
    l->head = me;
    l->n++;
}

static void list_push_back(awg_fb_t *fb, fb_list_t *l, fb_flow_t *f) {
    uint32_t me = (uint32_t)(f - fb->flows) + 1;
    f->next = 0;
    f->prev = l->tail;
    if (l->tail) fb->flows[l->tail - 1].next = me; else l->head = me;
    l->tail = me;
    l->n++;
}

static fb_flow_t *flow_find(awg_fb_t *fb, const cliaddr_t *src, uint32_t h) {
    for (uint32_t i = fb->buckets[h & (fb->nbuckets - 1)]; i; i = fb->flows[i - 1].hnext) {
        fb_flow_t *f = &fb->flows[i - 1];
        if (f->hash == h && cliaddr_eq(&f->src, src)) return f;
    }
    return NULL;
}

static void hash_remove(awg_fb_t *fb, fb_flow_t *f) {
    uint32_t me = (uint32_t)(f - fb->flows) + 1;
    uint32_t *at = &fb->buckets[f->hash & (fb->nbuckets - 1)];
    while (*at && *at != me) at = &fb->flows[*at - 1].hnext;
    if (*at) *at = f->hnext;
    f->hnext = 0;
}

static void flow_close(awg_fb_t *fb, fb_flow_t *f, int why, uint64_t now) {
    fb_list_t *l = list_of(fb, f);
    if (f->state == FB_PROBATION || f->state == FB_PROTECTED) hash_remove(fb, f);
    if (l) list_unlink(fb, l, f);
    if (why == FB_CLOSE_HANDOVER) {
        uint32_t held;
        if (g_log_level >= LOG_INFO && fb_rl_ok(&fb->rl_client, now, &held)) {
            char ab[INET6_ADDRSTRLEN + 8], line[200];
            snprintf(line, sizeof(line),
                     "fallback: %s became a client; the backend answered its %u datagrams (%llu B) "
                     "with %u datagrams, %llu B",
                     fb_addr_str(&f->src, ab, sizeof(ab)), (unsigned)f->to_dgrams,
                     (unsigned long long)f->to_bytes, (unsigned)f->from_dgrams,
                     (unsigned long long)f->from_bytes);
            log_info(line);
        }
        fb->st.handed++;
    } else if (why == FB_CLOSE_EVICT) {
        fb->st.evicted++;
    } else if (why == FB_CLOSE_IDLE) {
        fb->st.expired++;
    }
    if (fb->hub) fb_port_note(fb, f->be_lport, now);
    close(f->fd);
    f->fd = -1;
    f->state = FB_FREE;
    f->next = fb->free_head;
    fb->free_head = (uint32_t)(f - fb->flows) + 1;
    fb->nflows--;
}

/* Promotions are metered like new flows: a token bucket of FB_PROMOTE_BURST
 * that refills at FB_PROMOTE_RATE a second, in thousandths. Sending twice is
 * all it takes a spoofer to ask for one, so the rate is what keeps a flood from
 * turning the protected list over: 192 flows at 4 a second last longer than the
 * 25 s between two keepalives of an idle client. */
static int promote_take(awg_fb_t *fb, uint64_t now) {
    if (now > fb->ptok_at) {
        const uint64_t cap = (uint64_t)FB_PROMOTE_BURST * 1000u;
        uint64_t t = fb->ptok + (now - fb->ptok_at) * FB_PROMOTE_RATE;
        fb->ptok = t > cap ? cap : t;
        fb->ptok_at = now;
    }
    if (fb->ptok < 1000u) return 0;
    fb->ptok -= 1000u;
    return 1;
}

/* A flow sent back to probation takes the place its last datagram gives it, not
 * the front: the lists are ordered by last activity, the clock that closes the
 * quiet ones looks only at the tail, and a flow put ahead of newer ones would
 * outlive AWG_FALLBACK_IDLE. The walk starts at the tail, where it usually ends
 * at once; it happens at most FB_PROMOTE_RATE times a second. */
static void probation_insert(awg_fb_t *fb, fb_flow_t *t) {
    uint32_t at = fb->probation.tail;
    while (at && fb->flows[at - 1].last_ms < t->last_ms) at = fb->flows[at - 1].prev;
    if (!at) {
        list_push_front(fb, &fb->probation, t);
        return;
    }
    /* behind `at`, which is at least as recent */
    fb_flow_t *a = &fb->flows[at - 1];
    const uint32_t me = (uint32_t)(t - fb->flows) + 1;
    t->prev = at;
    t->next = a->next;
    if (a->next) fb->flows[a->next - 1].prev = me; else fb->probation.tail = me;
    a->next = me;
    fb->probation.n++;
}

/* A datagram went through the flow, from its source or from the backend. */
static void flow_touch(awg_fb_t *fb, fb_flow_t *f, uint64_t now, int from_source) {
    f->last_ms = now;
    const uint32_t me = (uint32_t)(f - fb->flows) + 1;
    if (f->state == FB_PROBATION) {
        if (from_source && fb->prot_cap && now - f->born_ms >= FB_PROMOTE_MS && promote_take(fb, now)) {
            list_unlink(fb, &fb->probation, f);
            if (fb->protect.n >= fb->prot_cap) {
                /* Room is made by sending the protected flow quiet for longest
                 * back to probation, where its last datagram puts it: it keeps
                 * a second chance. A flow that is past its idle time is not
                 * worth one. */
                fb_flow_t *t = &fb->flows[fb->protect.tail - 1];
                if (now - t->last_ms >= fb->idle_ms) {
                    flow_close(fb, t, FB_CLOSE_IDLE, now);
                } else {
                    list_unlink(fb, &fb->protect, t);
                    t->state = FB_PROBATION;
                    probation_insert(fb, t);
                }
            }
            f->state = FB_PROTECTED;
            list_push_front(fb, &fb->protect, f);
        } else if (fb->probation.head != me) {
            list_unlink(fb, &fb->probation, f);
            list_push_front(fb, &fb->probation, f);
        }
    } else if (f->state == FB_PROTECTED && fb->protect.head != me) {
        list_unlink(fb, &fb->protect, f);
        list_push_front(fb, &fb->protect, f);
    }
}

/* The slot a newer source takes. A flow that is handing over goes first: its
 * source is a client now, and what the backend still says to it is junk to the
 * client's proxy. Then the flow on probation quiet for longest, and only when
 * there is none the protected one quiet for longest. */
static void flow_evict(awg_fb_t *fb, uint64_t now) {
    uint32_t victim = fb->draining.head ? fb->draining.head
                    : fb->probation.tail ? fb->probation.tail : fb->protect.tail;
    if (victim) flow_close(fb, &fb->flows[victim - 1], FB_CLOSE_EVICT, now);
}

/* New flows are metered: a token bucket of fb->burst flows that refills at
 * FB_OPEN_RATE a second. Tokens are kept in thousandths, so a millisecond adds
 * FB_OPEN_RATE of them. */
static int bucket_take(awg_fb_t *fb, uint64_t now) {
    if (now > fb->tok_at) {
        const uint64_t cap = (uint64_t)fb->burst * 1000u;
        uint64_t t = fb->tok + (now - fb->tok_at) * FB_OPEN_RATE;
        fb->tok = t > cap ? cap : t;
        fb->tok_at = now;
    }
    if (fb->tok < 1000u) return 0;
    fb->tok -= 1000u;
    return 1;
}

/* A backend on 127.0.0.0/8 can tell its sources apart if each comes from an
 * address of its own: 127.x.y.z out of a keyed hash of the source's IP and
 * port. Then what a QUIC server keeps per address — validation tokens, rate
 * limits, logs — is kept per source again, and a token is no good for any other
 * source. The port is in the hash because a chain of hubs on loopback would
 * otherwise give every stranger the address of the hub in front of it, and a
 * token from one would free them all. The key keeps an outsider from picking
 * an address that lands on someone else's. */
static int fb_bind_source(const awg_fb_t *fb, int fd, const cliaddr_t *src) {
    uint8_t in[18], mac[16];
    size_t len;
    if (src->sa.sa_family == AF_INET6) {
        memcpy(in, &src->v6.sin6_addr, 16);
        memcpy(in + 16, &src->v6.sin6_port, 2);
        len = 18;
    } else {
        memcpy(in, &src->v4.sin_addr, 4);
        memcpy(in + 4, &src->v4.sin_port, 2);
        len = 6;
    }
    blake2s_128mac(fb->bind_key, in, len, mac);
    uint32_t v = ((uint32_t)mac[0] << 16) | ((uint32_t)mac[1] << 8) | mac[2];
    if (v == 0) v = 1;                 /* not 127.0.0.0 */
    else if (v == 0xFFFFFFu) v = 0xFFFFFEu;   /* not 127.255.255.255 */
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7F000000u | v);
    return bind(fd, (struct sockaddr *)&a, sizeof(a));
}

/* The local port of a flow's backend socket, 0 if it cannot be told. */
static uint16_t fb_local_port(int fd) {
    struct sockaddr_storage a;
    socklen_t l = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &l) < 0) return 0;
    if (a.ss_family == AF_INET) return ntohs(((const struct sockaddr_in *)&a)->sin_port);
    if (a.ss_family == AF_INET6) return ntohs(((const struct sockaddr_in6 *)&a)->sin6_port);
    return 0;
}

/* A hub must not take back a local port it has just given up. The next hub
 * keys its flows by the address it sees, and its own flow on that port may
 * still be alive and already confirmed: a stranger who got the port would
 * inherit that confirmation, and the last stage would stop holding him. So a
 * freed port stays quiet for twice the idle time. */
static int fb_port_quiet(const awg_fb_t *fb, uint16_t port, uint64_t now) {
    if (!port) return 0;
    for (uint32_t i = 0; i < FB_QUIET_PORTS; i++) {
        if (fb->quiet_port[i] == port && now >= fb->quiet_at[i] &&
            now - fb->quiet_at[i] < 2 * fb->idle_ms)
            return 1;
    }
    return 0;
}

static void fb_port_note(awg_fb_t *fb, uint16_t port, uint64_t now) {
    if (!port) return;
    uint32_t i = fb->quiet_pos++ % FB_QUIET_PORTS;
    fb->quiet_port[i] = port;
    fb->quiet_at[i] = now;
}

int fb_flow_port_ok(const awg_fb_t *fb, int fd, uint64_t now) {
    return !fb_port_quiet(fb, fb_local_port(fd), now);
}

/* One socket to the backend, with its receive buffer and, on loopback, an
 * address of the source's own. own_addr says whether that address is there. */
static int flow_socket(awg_fb_t *fb, const cliaddr_t *src, int *own_addr, uint64_t now) {
    *own_addr = 0;
    int fd = socket(fb->be.ss_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0 && (errno == EMFILE || errno == ENFILE) && (fb->probation.tail || fb->protect.tail || fb->draining.head)) {
        flow_evict(fb, now);
        fd = socket(fb->be.ss_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    }
    if (fd < 0) return -1;
    int rb = FB_FLOW_RCVBUF;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rb, sizeof(rb)) < 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
    if (fb->perip) {
        if (fb_bind_source(fb, fd, src) == 0) {
            *own_addr = 1;
        } else if (!fb->bind_said) {
            fb->bind_said = 1;
            if (fb->hub)
                log_error2("fallback: cannot give a flow a loopback address of its own, "
                           "the hub behind sees one address for every source: ", strerror(errno));
            else
                log_error2("fallback: cannot give a flow a loopback address of its own, "
                           "its answers are held to 3 times what its source sent: ", strerror(errno));
        }
    }
    if (connect(fd, (struct sockaddr *)&fb->be, fb->be_len) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

static fb_flow_t *flow_open(awg_fb_t *fb, const cliaddr_t *src, uint32_t h,
                            const uint8_t *first, int n, uint64_t now) {
    uint32_t held;
    if (!fb->be_ok) {
        int r = fb_resolve(fb, now);
        if (r == FB_RES_LOOP && !fb->loop_said) {
            fb->loop_said = 1;
            log_error("fallback: the backend's name now points at this proxy's own listening "
                      "address: strangers are dropped");
        }
        if (r != FB_RES_OK) {
            fb->st.dropped++;
            return NULL;
        }
        fb_say_target(fb);
    }
    if (!bucket_take(fb, now)) {
        fb->st.refused++;
        fb->st.dropped++;
        if (g_log_level >= LOG_INFO && fb_rl_ok(&fb->rl_refuse, now, &held)) {
            char ab[INET6_ADDRSTRLEN + 8], line[160];
            int k = snprintf(line, sizeof(line), "fallback: new flow from %s refused: more than %u a second",
                             fb_addr_str(src, ab, sizeof(ab)), (unsigned)FB_OPEN_RATE);
            if (held && k > 0 && (size_t)k < sizeof(line))
                snprintf(line + k, sizeof(line) - (size_t)k, " (+%u more since the last line)", (unsigned)held);
            log_info(line);
        }
        return NULL;
    }
    if (fb->nflows >= (uint32_t)fb->max) flow_evict(fb, now);

    int fd = -1, own_addr = 0;
    uint16_t lport = 0;
    for (int attempt = 0; attempt < FB_PORT_ATTEMPTS; attempt++) {
        fd = flow_socket(fb, src, &own_addr, now);
        if (fd < 0) break;
        lport = fb_local_port(fd);
        /* Last attempt: take what the kernel gives rather than drop the source. */
        if (!fb->hub || attempt == FB_PORT_ATTEMPTS - 1 || fb_flow_port_ok(fb, fd, now))
            break;
        close(fd);
        fd = -1;
    }
    if (fd < 0) {
        fb->st.dropped++;
        if (g_log_level >= LOG_ERROR && fb_rl_ok(&fb->rl_err, now, &held))
            log_error2("fallback: cannot open a flow to the backend: ", strerror(errno));
        return NULL;
    }

    uint32_t idx = fb->free_head;
    fb_flow_t *f = &fb->flows[idx - 1];
    fb->free_head = f->next;
    memset(f, 0, sizeof(*f));
    f->src = *src;
    f->fd = fd;
    f->be_lport = lport;
    f->state = FB_PROBATION;
    /* Held to what a QUIC server would send an unverified address, unless the
     * backend tells the sources apart (a loopback address of each own) or is the
     * next hub of a chain: that one holds the limit for each flow itself, and
     * what a client of it does is not QUIC and has no connection ID to show. */
    f->cap = !own_addr && !fb->hub;
    f->hash = h;
    f->born_ms = f->last_ms = now;
    f->hnext = fb->buckets[h & (fb->nbuckets - 1)];
    fb->buckets[h & (fb->nbuckets - 1)] = idx;
    list_push_front(fb, &fb->probation, f);
    fb->nflows++;
    fb->st.opened++;

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u32 = idx - 1;
    epoll_ctl(fb->epfd, EPOLL_CTL_ADD, fd, &ev);

    if (g_log_level >= LOG_INFO && fb_rl_ok(&fb->rl_new, now, &held)) {
        char ab[INET6_ADDRSTRLEN + 8], line[200];
        int k = snprintf(line, sizeof(line), "fallback: new flow from %s, %d B first datagram, %s",
                         fb_addr_str(src, ab, sizeof(ab)), n,
                         fb_quic_initial(first, n) ? "QUIC v1 Initial" : "not a QUIC Initial");
        if (held && k > 0 && (size_t)k < sizeof(line))
            snprintf(line + k, sizeof(line) - (size_t)k, " (+%u more since the last line)", (unsigned)held);
        log_info(line);
    }
    return f;
}

/* The source is a client now: no more datagrams of its own go to the backend,
 * but the answers to what already went still come back for a moment. */
static void flow_handover(awg_fb_t *fb, const cliaddr_t *src, uint64_t now) {
    fb_flow_t *f = flow_find(fb, src, fb_hash(src));
    if (!f) return;
    hash_remove(fb, f);
    list_unlink(fb, list_of(fb, f), f);
    f->state = FB_DRAINING;
    f->drain_until = now + FB_HANDOVER_MS;
    list_push_back(fb, &fb->draining, f);
}

/* ---- what a source must show to be heard ----
 *
 * A source the backend cannot tell from the others (a site that is not on
 * loopback) is held to what a QUIC server would send an unverified address: 3
 * times what it sent. A spoofed source is held there for good; a real one
 * shows that it hears the answers, and how that is shown depends on what the
 * answers are.
 *
 * QUIC: the answers' long headers carry the source connection ID the server
 * chose. Anything the source sends afterwards names it as the destination, in
 * its long headers and right after the first byte of its short ones, and no
 * blind spoofer can know it. It lifts the limit for the whole flow. Sending
 * again is no proof: a spoofer does that blind.
 *
 * Once such a long header has gone to the source (its ID is learned), the whole
 * flow is a QUIC connection's and everything stays under the limit until the
 * ID has come back, short headers too: a server that takes 0-RTT sends its
 * answer in 1-RTT packets before it has heard a word from the client, and a
 * token can make it do that for a spoofed address. A client names the ID in its
 * next flight, one round trip later, and only what the server sent past the
 * limit before that waits for it.
 *
 * A source with no connection ID to show (no long header with one has gone to
 * it: a server that chooses an ID shorter than FB_SCID_MIN, or none, or
 * answers with something that is not QUIC) is released when it speaks again
 * after an answer, as always. That is the weak rule, and it is safe only where
 * the service cannot amplify: AWG_FALLBACK is a QUIC site or the next hub, not
 * an arbitrary UDP service such as a DNS resolver.
 *
 * The next hub of a chain (AWG_FALLBACK_HUB) is held to nothing here. A client
 * of that hub is a stranger to this one and its tunnel is a flow of this table:
 * its decoys go through, the site behind the hub answers them with QUIC long
 * headers, and the flow would learn a connection ID that an AmneziaWG client
 * never names, so that everything its tunnel carries afterwards would sit under
 * the limit for good (3 times what the client sent: for a download, a few per
 * cent of it). The last stage, the hub that talks to the site, holds the limit
 * for each flow. Every stage keys its flows by the source address it sees, and
 * a hub does not take back a local port it closed less than twice the idle time
 * ago (fb_port_note/fb_flow_port_ok): the next stage's flow on that port may
 * still be alive and confirmed, and a stranger must not inherit it. The stages
 * in front pass the answers back as they are. */

static void flow_learn_scid(fb_flow_t *f, const uint8_t *scid, int slen) {
    if (slen < FB_SCID_MIN) return;
    for (int i = 0; i < f->scid_n; i++)
        if (f->scid_len[i] == slen && memcmp(f->scid[i], scid, (size_t)slen) == 0) return;
    f->scid_len[f->scid_pos] = (uint8_t)slen;
    memcpy(f->scid[f->scid_pos], scid, (size_t)slen);
    f->scid_pos = (uint8_t)((f->scid_pos + 1) % FB_SCID_KEEP);
    if (f->scid_n < FB_SCID_KEEP) f->scid_n++;
}

/* Does a datagram of the source name a connection ID the backend gave it? */
static int flow_dcid_echo(const fb_flow_t *f, const uint8_t *d, int n) {
    if (!f->scid_n || n < 1 + FB_SCID_MIN) return 0;
    if (d[0] & 0x80) {
        const uint8_t *dc, *sc;
        int dl, sl;
        if (!quic_long_ids(d, n, &dc, &dl, &sc, &sl)) return 0;
        for (int i = 0; i < f->scid_n; i++)
            if (f->scid_len[i] == dl && memcmp(f->scid[i], dc, (size_t)dl) == 0) return 1;
        return 0;
    }
    if (!(d[0] & 0x40)) return 0;   /* the fixed bit of a short header */
    for (int i = 0; i < f->scid_n; i++)
        if (n >= 1 + f->scid_len[i] && memcmp(d + 1, f->scid[i], f->scid_len[i]) == 0) return 1;
    return 0;
}

/* ---- source -> backend ---- */

static void fb_flush(awg_fb_t *fb, fb_flow_t *f, int nb) {
    if (!nb || !f) return;
    int sent = sendmmsg(f->fd, fb->bm, (unsigned)nb, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent < 0) sent = 0;
    for (int i = 0; i < sent; i++) {
        f->to_bytes += fb->biov[i].iov_len;
        fb->st.to_bytes += fb->biov[i].iov_len;
    }
    f->to_dgrams += (uint32_t)sent;
    fb->st.to_dgrams += (uint64_t)sent;
    fb->st.dropped += (uint64_t)(nb - sent);
}

static void fb_drain_ring(awg_fb_t *fb, uint64_t now) {
    uint32_t i = atomic_load_explicit(&fb->tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&fb->head, memory_order_acquire);
    int nb = 0;
    fb_flow_t *cur = NULL;
    /* The batch points into ring slots, which stay ours until tail moves. */
    for (; i != head; i++) {
        fb_msg_t *m = &fb->ring[i & FB_RING_MASK];
        if (m->kind == FB_MSG_CLIENT) {
            fb_flush(fb, cur, nb);
            nb = 0;
            cur = NULL;
            flow_handover(fb, &m->src, now);
            continue;
        }
        uint32_t h = fb_hash(&m->src);
        fb_flow_t *f = flow_find(fb, &m->src, h);
        if (!f) {
            fb_flush(fb, cur, nb);
            nb = 0;
            cur = NULL;
            f = flow_open(fb, &m->src, h, m->data, m->len, now);
            if (!f) continue;
        } else if (f != cur) {
            fb_flush(fb, cur, nb);
            nb = 0;
        }
        cur = f;
        flow_touch(fb, f, now, 1);
        /* The source spoke again after an answer went to it, or named the
         * connection ID the answers gave it. */
        if (f->answered) f->spoke = 1;
        if (f->cap && !f->quic_ok && flow_dcid_echo(f, m->data, m->len)) f->quic_ok = 1;
        fb->biov[nb].iov_base = m->data;
        fb->biov[nb].iov_len = m->len;
        if (++nb == FB_BATCH) {
            fb_flush(fb, cur, nb);
            nb = 0;
        }
    }
    fb_flush(fb, cur, nb);
    atomic_store_explicit(&fb->tail, i, memory_order_release);
}

/* ---- backend -> source ---- */

static void fb_flow_read(awg_fb_t *fb, uint32_t idx, uint64_t now) {
    if (idx >= (uint32_t)fb->max) return;
    fb_flow_t *f = &fb->flows[idx];
    if (f->state == FB_FREE) return;
    const int listen_fd = fb->p->listen_fd;
    for (int round = 0; round < FB_READ_ROUNDS; round++) {
        for (int i = 0; i < FB_BATCH; i++) {
            fb->riov[i].iov_len = FB_RX_BUF;
            fb->rm[i].msg_hdr.msg_name = NULL;
            fb->rm[i].msg_hdr.msg_namelen = 0;
        }
        int n = recvmmsg(f->fd, fb->rm, FB_BATCH, MSG_DONTWAIT, NULL);
        if (n <= 0) break;   /* EAGAIN, or the backend's ICMP refusal, which this read cleared */
        int k = 0;
        for (int i = 0; i < n; i++) {
            struct mmsghdr *m = &fb->rm[i];
            /* The flow counts what the backend said, the totals what reached the listening socket. */
            f->from_bytes += m->msg_len;
            f->from_dgrams++;
            /* Longer than the buffer: only its head is here, and a head is not
             * what the backend sent. */
            if (m->msg_hdr.msg_flags & MSG_TRUNC) {
                fb->st.dropped++;
                continue;
            }
            /* A backend that cannot tell this source from the others (one
             * address for all) may have been told, by a token some other source
             * earned, that this one is verified. Until the source shows it hears
             * us, it gets no more than a QUIC server would send itself (see
             * above for what shows it). */
            if (f->cap && !f->quic_ok) {
                const uint8_t *dc, *sc;
                int dl, sl;
                const int quic = quic_long_ids(fb->rbuf[i], (int)m->msg_len, &dc, &dl, &sc, &sl);
                const uint64_t base = f->to_bytes > FB_AMP_BASE ? f->to_bytes : FB_AMP_BASE;
                if ((quic || f->scid_n || !f->spoke) &&
                    f->sent_back + m->msg_len > (uint64_t)FB_AMP_FACTOR * base) {
                    fb->st.capped++;
                    fb->st.dropped++;
                    continue;
                }
                if (quic) flow_learn_scid(f, sc, sl);
            }
            f->sent_back += m->msg_len;
            fb->riov[i].iov_len = m->msg_len;
            m->msg_hdr.msg_name = &f->src;
            m->msg_hdr.msg_namelen = cliaddr_len(&f->src);
            fb->sm[k++] = *m;
        }
        int sent = k ? sendmmsg(listen_fd, fb->sm, (unsigned)k, MSG_DONTWAIT | MSG_NOSIGNAL) : 0;
        if (sent < 0) sent = 0;
        for (int i = 0; i < sent; i++) fb->st.from_bytes += fb->sm[i].msg_len;
        fb->st.from_dgrams += (uint64_t)sent;
        fb->st.dropped += (uint64_t)(k - sent);
        if (sent > 0) f->answered = 1;
        flow_touch(fb, f, now, 0);
        if (n < FB_BATCH) break;
    }
}

/* ---- clock ---- */

static void fb_summary(awg_fb_t *fb, uint64_t now) {
    fb_stats_t cur;
    fb_stats(fb->p, &cur);
    const fb_stats_t *m = &fb->mark;
    if (cur.opened == m->opened && cur.to_dgrams == m->to_dgrams &&
        cur.from_dgrams == m->from_dgrams && cur.dropped == m->dropped && cur.handed == m->handed) {
        fb->mark = cur;
        fb->mark_at = now;
        return;
    }
    /* Short lines: RouterOS cuts a container's log line at 179 characters, name included. */
    if (g_log_level >= LOG_INFO) {
        char line[200];
        snprintf(line, sizeof(line),
                 "fallback: last %llu s: %llu flows opened (%u open, %llu evicted, %llu closed quiet)",
                 (unsigned long long)((now - fb->mark_at + 500) / 1000),
                 (unsigned long long)(cur.opened - m->opened), (unsigned)cur.open,
                 (unsigned long long)(cur.evicted - m->evicted),
                 (unsigned long long)(cur.expired - m->expired));
        log_info(line);
        snprintf(line, sizeof(line),
                 "fallback: to backend %llu datagrams %llu B, from backend %llu datagrams %llu B",
                 (unsigned long long)(cur.to_dgrams - m->to_dgrams),
                 (unsigned long long)(cur.to_bytes - m->to_bytes),
                 (unsigned long long)(cur.from_dgrams - m->from_dgrams),
                 (unsigned long long)(cur.from_bytes - m->from_bytes));
        log_info(line);
        if (cur.dropped != m->dropped) {
            int k = snprintf(line, sizeof(line), "fallback: dropped %llu datagrams",
                             (unsigned long long)(cur.dropped - m->dropped));
            if (cur.refused != m->refused && k > 0 && (size_t)k < sizeof(line))
                k += snprintf(line + k, sizeof(line) - (size_t)k, ", %llu new flows refused (over %u a second)",
                              (unsigned long long)(cur.refused - m->refused), (unsigned)FB_OPEN_RATE);
            if (cur.capped != m->capped && k > 0 && (size_t)k < sizeof(line))
                snprintf(line + k, sizeof(line) - (size_t)k, ", %llu answers held back (3x rule)",
                         (unsigned long long)(cur.capped - m->capped));
            log_info(line);
        }
    }
    fb->mark = cur;
    fb->mark_at = now;
}

static void expire_idle(awg_fb_t *fb, fb_list_t *l, uint64_t now) {
    while (l->tail && now - fb->flows[l->tail - 1].last_ms >= fb->idle_ms)
        flow_close(fb, &fb->flows[l->tail - 1], FB_CLOSE_IDLE, now);
}

static void fb_tick(awg_fb_t *fb, uint64_t now) {
    while (fb->draining.head && fb->flows[fb->draining.head - 1].drain_until <= now)
        flow_close(fb, &fb->flows[fb->draining.head - 1], FB_CLOSE_HANDOVER, now);
    expire_idle(fb, &fb->probation, now);
    expire_idle(fb, &fb->protect, now);

    fb_rl_flush(&fb->rl_new, now, "more new flows since the last line");
    fb_rl_flush(&fb->rl_client, now, "more sources became clients since the last line");
    fb_rl_flush(&fb->rl_refuse, now, "more new flows refused since the last line");
    if (now >= fb->summary_at) {
        fb_summary(fb, now);
        fb->summary_at = now + FB_SUMMARY_MS;
    }
}

/* Milliseconds until something is due. */
static int fb_timeout(const awg_fb_t *fb, uint64_t now) {
    uint64_t at = fb->summary_at;
    if (fb->draining.head && fb->flows[fb->draining.head - 1].drain_until < at)
        at = fb->flows[fb->draining.head - 1].drain_until;
    if (fb->probation.tail && fb->flows[fb->probation.tail - 1].last_ms + fb->idle_ms < at)
        at = fb->flows[fb->probation.tail - 1].last_ms + fb->idle_ms;
    if (fb->protect.tail && fb->flows[fb->protect.tail - 1].last_ms + fb->idle_ms < at)
        at = fb->flows[fb->protect.tail - 1].last_ms + fb->idle_ms;
    const fb_rl_t *rl[] = { &fb->rl_new, &fb->rl_client, &fb->rl_refuse };
    for (int i = 0; i < 3; i++)
        if (rl[i]->suppressed && rl[i]->at + fb_rl_gap(rl[i]) < at) at = rl[i]->at + fb_rl_gap(rl[i]);
    /* +1: the wait is cut to whole milliseconds, and waking a hair early would find nothing due. */
    return at <= now ? 0 : (int)(at - now >= 60000 ? 60000 : at - now + 1);
}

void fb_stats(proxy_t *p, fb_stats_t *out) {
    awg_fb_t *fb = p->fb;
    *out = fb->st;
    out->open = fb->nflows;
    out->dropped += atomic_load_explicit(&fb->ring_full, memory_order_relaxed);
}

/* now_arg is the caller's clock, or 0 for the real one. */
static void fb_turn(awg_fb_t *fb, int timeout_ms, uint64_t now_arg) {
    struct epoll_event evs[32];
    uint64_t now = now_arg ? now_arg : fb_now();
    int t = fb_timeout(fb, now);
    if (timeout_ms >= 0 && timeout_ms < t) t = timeout_ms;
    int nev = epoll_wait(fb->epfd, evs, 32, t);
    if (!now_arg) now = fb_now();
    for (int i = 0; i < nev; i++) {
        if (evs[i].data.u32 == FB_EV_WAKE) {
            uint64_t v;
            if (read(fb->efd, &v, sizeof(v)) < 0) { /* nothing to clear */ }
        }
    }
    /* The ring first: a datagram that opens a flow may already have its answer. */
    fb_drain_ring(fb, now);
    for (int i = 0; i < nev; i++)
        if (evs[i].data.u32 != FB_EV_WAKE) fb_flow_read(fb, evs[i].data.u32, now);
    fb_tick(fb, now);
}

void fb_step(proxy_t *p, int timeout_ms) {
    fb_turn(p->fb, timeout_ms, 0);
}

void fb_step_at(proxy_t *p, int timeout_ms, uint64_t now) {
    fb_turn(p->fb, timeout_ms, now ? now : 1);
}

/* Strangers come after the tunnel: the thread runs at a low priority (no
 * capability needed to lower it) and, where the tunnel's threads are pinned to
 * cores, off those cores. */
static void fb_thread_setup(const awg_fb_t *fb) {
    const awg_config_t *cfg = fb->p->cfg;
    if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), FB_NICE) < 0)
        log_debug("fallback: cannot lower the thread's priority");
    cpu_set_t all, rest;
    if (sched_getaffinity(0, sizeof(all), &all) != 0) return;
    rest = all;
    const int pinned[] = { cfg->cpu_c2s, cfg->cpu_s2c,
                           cfg->tx_on[0] > 0 ? cfg->cpu_tx[0] : -1,
                           cfg->tx_on[1] > 0 ? cfg->cpu_tx[1] : -1 };
    for (size_t i = 0; i < sizeof(pinned) / sizeof(pinned[0]); i++)
        if (pinned[i] >= 0 && pinned[i] < CPU_SETSIZE) CPU_CLR(pinned[i], &rest);
    /* Nothing left (every core is pinned): it shares, at its low priority. */
    if (CPU_COUNT(&rest) > 0 && !CPU_EQUAL(&rest, &all) &&
        sched_setaffinity(0, sizeof(rest), &rest) == 0)
        log_debug("fallback: thread kept off the cores the tunnel is pinned to");
}

void *fb_thread(void *arg) {
    proxy_t *p = (proxy_t *)arg;
    fb_thread_setup(p->fb);
    while (!atomic_load_explicit(&p->stopped, memory_order_relaxed))
        fb_step(p, -1);
    return NULL;
}

void fb_wake(proxy_t *p) {
    uint64_t one = 1;
    if (p->fb && write(p->fb->efd, &one, sizeof(one)) < 0) { /* it polls its timeouts anyway */ }
}

void fb_free(proxy_t *p) {
    awg_fb_t *fb = p->fb;
    if (!fb) return;
    uint64_t now = fb_now();
    fb_summary(fb, now);
    for (int i = 0; i < fb->max; i++)
        if (fb->flows[i].state != FB_FREE) flow_close(fb, &fb->flows[i], FB_CLOSE_SHUTDOWN, now);
    close(fb->epfd);
    close(fb->efd);
    free(fb->flows);
    free(fb->buckets);
    free(fb->ring);
    free(fb);
    p->fb = NULL;
}
