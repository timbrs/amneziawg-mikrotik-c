#include "proxy.h"
#include "fallback.h"
#include "cps.h"
#include "log.h"
#include <string.h>
#include <stdlib.h>
#include <limits.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <sched.h>
#include <sys/syscall.h>
#include <dirent.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>

/* ---- Helpers ---- */

/* One H4 ring per profile: server mode picks H4 per client, so the rings must
 * not be rebuilt behind each other's back. */
static void fill_h4_ring(proxy_t *p, int prof) {
    const hrange_t *h4 = &p->cfg->profiles[prof].h4;
    uint32_t *ring = p->h4_ring[prof];

    if (h4->min == h4->max) {
        uint32_t v = h4->min;
        for (int i = 0; i < H4_RING_SIZE; i++)
            ring[i] = v;
        return;
    }
    for (int i = 0; i < H4_RING_SIZE; i++)
        ring[i] = hrange_pick(h4, fastrand_u64(&p->rng));
}

static void fill_h4_rings(proxy_t *p) {
    for (int i = 0; i < p->cfg->profile_count; i++)
        fill_h4_ring(p, i);
}

static inline uint32_t pick_h4_prof(proxy_t *p, int prof) {
    uint16_t idx = p->h4_idx[prof];
    uint32_t v = p->h4_ring[prof][idx];
    idx = (uint16_t)((idx + 1) & (H4_RING_SIZE - 1));
    p->h4_idx[prof] = idx;
    if (idx == 0)
        fill_h4_ring(p, prof);
    return v;
}

static inline uint32_t pick_h4(proxy_t *p) {
    return pick_h4_prof(p, p->cfg->active_profile);
}

/* Switch the active obfuscation profile. Only called while the tunnel is down
 * (initiator) or on a fresh handshake (responder), so no transport is in
 * flight during the swap. Server mode never uses this — it tracks the profile
 * per client instead. */
static void switch_profile(proxy_t *p, int idx) {
    config_apply_profile(p->cfg, idx);
}

/* --- Per-source profile cache (server mode with a fallback chain) --- */

static inline int profile_for_addr(proxy_t *p, const cliaddr_t *a) {
    if (p->cfg->profile_count == 1) return 0;
    uint32_t k = prof_cache_key(a);
    prof_cache_entry_t *e = &p->prof_cache[(k ^ (k >> 16)) & PROF_CACHE_MASK];
    return e->key == k ? e->prof : p->cfg->active_profile;
}

static inline void profile_remember(proxy_t *p, const cliaddr_t *a, int prof) {
    uint32_t k = prof_cache_key(a);
    prof_cache_entry_t *e = &p->prof_cache[(k ^ (k >> 16)) & PROF_CACHE_MASK];
    e->key = k;
    e->prof = (uint8_t)prof;
}

static int checked_mul_size(size_t a, size_t b, size_t *out) {
    if (a != 0 && b > SIZE_MAX / a)
        return -1;
    *out = a * b;
    return 0;
}

static int junk_layout_sizes(const awg_config_t *cfg,
                             size_t *junk_bytes, size_t *junk_sizes_bytes) {
    if (checked_mul_size((size_t)cfg->jc, (size_t)cfg->jmax, junk_bytes) < 0)
        return -1;
    if (checked_mul_size((size_t)cfg->jc, sizeof(int), junk_sizes_bytes) < 0)
        return -1;
    return 0;
}

/* Address bytes only — the port never participates: the caller always
 * overwrites it with the configured one. */
static int sa_addr_eq(const struct sockaddr *a, const struct sockaddr *b) {
    if (a->sa_family != b->sa_family) return 0;
    if (a->sa_family == AF_INET)
        return ((const struct sockaddr_in *)a)->sin_addr.s_addr ==
               ((const struct sockaddr_in *)b)->sin_addr.s_addr;
    if (a->sa_family == AF_INET6)
        return memcmp(&((const struct sockaddr_in6 *)a)->sin6_addr,
                      &((const struct sockaddr_in6 *)b)->sin6_addr,
                      sizeof(struct in6_addr)) == 0;
    return 0;
}

static void sa_set_port(struct sockaddr_storage *ss, uint16_t port) {
    if (ss->ss_family == AF_INET6)
        ((struct sockaddr_in6 *)ss)->sin6_port = htons(port);
    else
        ((struct sockaddr_in *)ss)->sin_port = htons(port);
}

/* Printable address of a resolved endpoint. buf must hold INET6_ADDRSTRLEN. */
static const char *sa_str(const struct sockaddr *sa, char *buf, size_t buflen) {
    const void *src = (sa->sa_family == AF_INET6)
        ? (const void *)&((const struct sockaddr_in6 *)sa)->sin6_addr
        : (const void *)&((const struct sockaddr_in *)sa)->sin_addr;
    const char *r = inet_ntop(sa->sa_family, src, buf, (socklen_t)buflen);
    return r ? r : "?";
}

/* One record of family fam into slot. A name may list several servers
 * (Cloudflare WARP behind a hosts file or static DNS, say): the one in use,
 * cur, stays while it is listed; once it went silent (next) the one after it
 * takes over, round the list; with neither, the first. */
static void pick_rec(awg_addr_t *slot, const struct addrinfo *ai, int fam,
                     const struct sockaddr *cur, int next) {
    const struct addrinfo *first = NULL, *hit = NULL, *after = NULL;
    for (; ai; ai = ai->ai_next) {
        if (ai->ai_family != fam || ai->ai_addrlen > sizeof(slot->sa)) continue;
        if (!first) first = ai;
        if (hit && !after) after = ai;
        if (!hit && cur && sa_addr_eq(ai->ai_addr, cur)) hit = ai;
    }
    const struct addrinfo *c = !hit ? first : !next ? hit : after ? after : first;
    if (!c) return;
    memcpy(&slot->sa, c->ai_addr, c->ai_addrlen);
    slot->len = (socklen_t)c->ai_addrlen;
}

/* Resolve host into one A and one AAAA endpoint. Either may come back empty
 * (len == 0); returns -1 only when neither family produced a record. Both are
 * kept so the caller can run the Happy Eyeballs probe over them. cur and next
 * pick among several records, see pick_rec(). */
static int resolve_addr(const char *host, uint16_t port, awg_addr_t *v4, awg_addr_t *v6,
                        const struct sockaddr *cur, int next) {
    memset(v4, 0, sizeof(*v4));
    memset(v6, 0, sizeof(*v6));

    struct sockaddr_in lit4;
    struct sockaddr_in6 lit6;
    if (inet_pton(AF_INET, host, &lit4.sin_addr) == 1) {
        struct sockaddr_in *sa = (struct sockaddr_in *)&v4->sa;
        sa->sin_family = AF_INET;
        sa->sin_addr = lit4.sin_addr;
        sa->sin_port = htons(port);
        v4->len = sizeof(*sa);
        return 0;
    }
    if (inet_pton(AF_INET6, host, &lit6.sin6_addr) == 1) {
        struct sockaddr_in6 *sa = (struct sockaddr_in6 *)&v6->sa;
        sa->sin6_family = AF_INET6;
        sa->sin6_addr = lit6.sin6_addr;
        sa->sin6_port = htons(port);
        v6->len = sizeof(*sa);
        return 0;
    }

    log_info2("resolving ", host);

    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *res;
    int gai_err = getaddrinfo(host, NULL, &hints, &res);
    if (gai_err != 0) {
        const char *parts[] = {"resolve ", host, ": ", gai_strerror(gai_err)};
        if (g_log_level >= LOG_ERROR) log_msgn("ERROR: ", parts, 4);
        return -1;
    }

    pick_rec(v4, res, AF_INET, cur, next);
    pick_rec(v6, res, AF_INET6, cur, next);
    freeaddrinfo(res);
    if (v4->len) sa_set_port(&v4->sa, port);
    if (v6->len) sa_set_port(&v6->sa, port);

    if (!v4->len && !v6->len) {
        log_error2("resolve produced no usable record for ", host);
        return -1;
    }

    if (g_log_level >= LOG_INFO) {
        char b4[INET6_ADDRSTRLEN], b6[INET6_ADDRSTRLEN];
        const char *parts[] = { "resolved ", host, " -> ",
            v4->len ? sa_str((struct sockaddr *)&v4->sa, b4, sizeof(b4)) : "(no A)",
            " / ",
            v6->len ? sa_str((struct sockaddr *)&v6->sa, b6, sizeof(b6)) : "(no AAAA)" };
        log_infon(parts, 6);
    }
    return 0;
}

int resolve_addr_check(const char *host, const struct sockaddr *cur) {
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0)
        return -1;
    int found = 0;
    for (struct addrinfo *ai = res; ai && !found; ai = ai->ai_next)
        found = sa_addr_eq(ai->ai_addr, cur);
    freeaddrinfo(res);
    return found ? 0 : 1;
}

/* Host half of "host:port" plus a pointer to whatever follows the colon —
 * a single port for AWG_LISTEN, a whole set for AWG_REMOTE. */
static int split_host_port(const char *s, char *host, int hostmax,
                           const char **portstr) {
    const char *hstart = s, *hend = NULL, *colon;

    if (*s == '[') {
        /* [2001:db8::1]:443 — the only unambiguous IPv6 form */
        hstart = s + 1;
        for (const char *q = hstart; *q; q++)
            if (*q == ']') { hend = q; break; }
        if (!hend || hend[1] != ':') return -1;
        colon = hend + 1;
    } else {
        /* A bare IPv6 literal has no room for a port, and splitting it on the
         * last colon would silently produce a wrong host. Reject it outright. */
        struct in6_addr tmp;
        if (inet_pton(AF_INET6, s, &tmp) == 1) return -1;
        for (const char *q = s; *q; q++)
            if (*q == ':') hend = q;
        if (!hend) return -1;
        colon = hend;
    }

    int hlen = (int)(hend - hstart);
    if (hlen >= hostmax) return -1;
    memcpy(host, hstart, (size_t)hlen);
    host[hlen] = '\0';

    if (!colon[1]) return -1;
    *portstr = colon + 1;
    return 0;
}

int parse_host_port(const char *s, char *host, int hostmax, uint16_t *port) {
    const char *pstr;
    if (split_host_port(s, host, hostmax, &pstr) < 0) return -1;

    uint32_t v = 0;
    for (const char *q = pstr; *q; q++) {
        if (*q < '0' || *q > '9') return -1;
        v = v * 10 + (uint32_t)(*q - '0');
        if (v > 65535) return -1;
    }
    *port = (uint16_t)v;
    return 0;
}

/* One token: "443" or "20150-20299". A reversed range is a typo (a swapped
 * pair of digits in a config), and quietly turning it around would hide the
 * mistake instead of reporting it. */
static const char *parse_port_num(const char *q, uint32_t *out) {
    uint32_t v = 0;
    int digits = 0;
    for (; *q >= '0' && *q <= '9'; q++) {
        v = v * 10 + (uint32_t)(*q - '0');
        if (v > 65535) return NULL;
        digits++;
    }
    if (!digits || v == 0) return NULL;
    *out = v;
    return q;
}

static int parse_port_set(const char *s, portset_t *ps) {
    ps->n = 0;
    ps->total = 0;
    for (const char *q = s;;) {
        uint32_t lo, hi;
        if (!(q = parse_port_num(q, &lo))) return -1;
        hi = lo;
        if (*q == '-' && !(q = parse_port_num(q + 1, &hi))) return -1;
        if (hi < lo) return -1;
        if (ps->n >= AWG_MAX_PORT_RANGES) return -1;
        ps->r[ps->n].lo = (uint16_t)lo;
        ps->r[ps->n].hi = (uint16_t)hi;
        ps->n++;
        ps->total += hi - lo + 1;
        if (!*q) return 0;
        if (*q != ',') return -1;
        q++;
    }
}

int parse_host_ports(const char *s, char *host, int hostmax, portset_t *ps) {
    const char *pstr;
    if (split_host_port(s, host, hostmax, &pstr) < 0) return -1;
    return parse_port_set(pstr, ps);
}

/* idx-th port of the set, counting through the ranges in order. */
static uint16_t portset_at(const portset_t *ps, uint32_t idx) {
    for (uint8_t i = 0; i < ps->n; i++) {
        uint32_t sz = (uint32_t)ps->r[i].hi - ps->r[i].lo + 1;
        if (idx < sz) return (uint16_t)(ps->r[i].lo + idx);
        idx -= sz;
    }
    return ps->r[0].lo;   /* unreachable while total matches the ranges */
}

uint16_t portset_pick(const portset_t *ps, fastrand_t *rng, uint16_t avoid) {
    uint16_t port = portset_at(ps, (uint32_t)fastrand_intn(rng, (int)ps->total));
    /* A single redraw, not a loop: on a two-port set the loop would spin, and
     * landing on the dead port twice in a row only costs one more hop. */
    if (port == avoid && ps->total > 1)
        port = portset_at(ps, (uint32_t)fastrand_intn(rng, (int)ps->total));
    return port;
}

static int portset_has(const portset_t *ps, uint16_t port) {
    for (uint8_t i = 0; i < ps->n; i++)
        if (port >= ps->r[i].lo && port <= ps->r[i].hi) return 1;
    return 0;
}

static const char *span_num(const char *s, int time, uint32_t *out) {
    const char *d = s;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9' && v <= 100000000u)
        v = v * 10 + (uint64_t)(*s++ - '0');
    if (s == d) return NULL;
    if (time) {
        if (*s == 'h') { v *= 3600; s++; }
        else if (*s == 'm') { v *= 60; s++; }
        else if (*s == 's') s++;
    } else {
        if (*s == 'G' || *s == 'g') { v *= 1024; s++; }
        else if (*s == 'M' || *s == 'm') s++;
        if (*s == 'B' || *s == 'b') s++;
    }
    if (v == 0 || v > 0xFFFFFFFFu) return NULL;
    *out = (uint32_t)v;
    return s;
}

int rot_parse_span(const char *s, int time, uint32_t *lo, uint32_t *hi) {
    const char *e = span_num(s, time, lo);
    if (e && *e == '-') e = span_num(e + 1, time, hi);
    else if (e) *hi = *lo;
    if (!e || *e || *hi < *lo) {
        *lo = *hi = 0;
        return -1;
    }
    return 0;
}

rot_cfg_t rot_cfg_make(uint32_t t_lo_s, uint32_t t_hi_s, uint32_t mb_lo, uint32_t mb_hi) {
    rot_cfg_t c = { 0, 0, mb_lo, mb_hi, 0, ROT_RETRY_TICKS, 0 };
    uint32_t idle_s = ROT_IDLE_S, force_s = ROT_FORCE_S;
    if (t_lo_s) {
        c.t_lo = (t_lo_s + 4) / 5;
        c.t_hi = (t_hi_s + 4) / 5;
        if (t_lo_s < idle_s) idle_s = t_lo_s;
        if (t_lo_s < force_s) force_s = t_lo_s;
        if (c.t_lo < c.retry) c.retry = c.t_lo;
    }
    c.idle = (idle_s + 4) / 5;
    c.force = (force_s + 4) / 5;
    return c;
}

uint32_t rot_draw(uint32_t lo, uint32_t hi, fastrand_t *rng) {
    return lo + (uint32_t)(fastrand_u64(rng) % ((uint64_t)hi - lo + 1));
}

void rot_sched_reset(rot_sched_t *s, const rot_cfg_t *c, uint32_t now, fastrand_t *rng) {
    s->deadline = c->t_lo ? now + rot_draw(c->t_lo, c->t_hi, rng) : 0;
    s->vol = c->mb_lo ? (uint64_t)rot_draw(c->mb_lo, c->mb_hi, rng) << 20 : 0;
    s->bytes = 0;
    s->retry = now;
}

int rot_is_due(const rot_cfg_t *c, const rot_sched_t *s, uint32_t now) {
    if ((int32_t)(now - s->retry) < 0) return 0;
    return (c->t_lo && (int32_t)(now - s->deadline) >= 0) ||
           (s->vol && s->bytes >= s->vol);
}

/* idle is compared strictly: busy is the tick *during* which traffic was last
 * seen, possibly at its very end, so only idle further ticks guarantee
 * idle * 5 s of quiet. */
int rot_window(const rot_cfg_t *c, uint32_t now, uint32_t busy, uint32_t client, int what) {
    if (now - busy <= c->idle) return 0;
    if (what & ROT_PKT_USER) return 1;
    return (what & ROT_PKT_INIT) && now - client <= ROT_WARM_TICKS;
}

static int create_udp_socket(int family, int blocking) {
    int flags = SOCK_DGRAM | SOCK_CLOEXEC;
    if (!blocking) flags |= SOCK_NONBLOCK;
    return socket(family, flags, 0);
}

/* SO_RCVBUF is silently clamped to net.core.rmem_max, which on a router is
 * usually the 208 KiB default — about 8 ms of traffic at 200 Mbit/s. One
 * scheduling delay longer than that and the kernel drops the overflow before
 * the proxy ever sees it, invisibly: nothing in the container's own counters
 * is exported to the host. SO_RCVBUFFORCE ignores the sysctl ceiling for a
 * caller holding CAP_NET_ADMIN, which is exactly the case in a MikroTik
 * container, so try that first and keep the clamped version as the fallback
 * for unprivileged runs. Returns whether the receive side was forced, i.e.
 * whether resizing it later can do anything at all. */
static int set_socket_buffers(int fd, int rcv, int snd) {
    int forced = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &rcv, sizeof(rcv)) < 0) {
        forced = 0;
        log_debug2("SO_RCVBUFFORCE refused: ", strerror(errno));
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
    }
    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUFFORCE, &snd, sizeof(snd)) < 0) {
        log_debug2("SO_SNDBUFFORCE refused: ", strerror(errno));
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));
    }
    return forced;
}

/* Приёмный буфер по трафику (AWG_SOCKET_BUF не задан, роутер слабый — см.
 * hw_strong).
 *
 * С privileged=yes буфер может быть любым, и 1.4.0 ставил 32 МБ: на hAP ax² это
 * убрало пачки потерь, когда поток на десятки миллисекунд оставался без ядра.
 * Там прокси не узкое место, буфер только гасит всплески, и больше — лучше:
 * 50 мс трафика вместо 32 МБ вернули на ax² тысячи потерь за замер и отняли
 * до 5 % отдачи, поэтому на сильном роутере буфер остаётся 32 МБ.
 * Но буфер — это ещё и очередь. Там, где узкое место сам прокси (два ядра,
 * слабый arm, поток на одном ядре), 32 МБ не теряют ни пакета и копят их на
 * сотни миллисекунд: TCP не видит потерь, видит только растущий RTT, упирается
 * в окно и проседает. На hAP ac², где прокси отдали два ядра из четырёх, а
 * остальные заняли, это отдача 83 -> 62 Мбит/с и ping на приёме 12 -> 62 мс;
 * поток, зажатый на одном ядре, держал очередь на 220 мс (#68).
 *
 * Поэтому буфер держит не больше RB_QUEUE_MS трафика на пиковой скорости,
 * которую этот сокет реально видел: этого с запасом хватает переждать
 * вытеснение потока, а стоячей очереди длиннее не будет. Пик растёт сразу, а к
 * текущей скорости спадает на четверть разницы за тик — спокойная минута не
 * должна отнять запас перед следующим всплеском. Снизу — прежний буфер ядра,
 * сверху — AWG_SOCKET_BUF. */
int rb_for_rate(uint32_t pps, int cap) {
    unsigned long long r = (unsigned long long)pps * RB_QUEUE_MS * RB_TRUESIZE / 2000;
    if (r > (unsigned long long)cap) r = (unsigned long long)cap;
    if (r < RB_FLOOR) r = RB_FLOOR;
    return (int)r;
}

/* Один тик: pkts — счётчик пакетов этого сокета. Возвращает новый запрос,
 * когда он ушёл достаточно далеко, чтобы стоить системного вызова, иначе 0.
 * Восьмая вверх, четверть вниз: скорость, которая колышется, не должна
 * превращаться в setsockopt на каждом тике. */
int rb_step(rb_ctl_t *c, uint32_t pkts, int secs, int cap) {
    uint32_t pps = (pkts - c->pv_pkts) / (uint32_t)(secs > 0 ? secs : 1);
    c->pv_pkts = pkts;
    c->peak_pps = pps >= c->peak_pps ? pps : c->peak_pps - (c->peak_pps - pps) / 4;
    int want = rb_for_rate(c->peak_pps, cap);
    if (want > c->req + c->req / 8 || want < c->req - c->req / 4) {
        c->req = want;
        return want;
    }
    return 0;
}

/* IPv6 has no DF bit — a v6 router never fragments — so there the sockopt only
 * stops the local stack from honouring PMTU replies and from setting
 * IPV6_DONTFRAG on the send path. Kept symmetric so AWG_NO_DF means the same
 * thing on both families. */
static void set_df_off(int fd, int family) {
    int val = (family == AF_INET6) ? IPV6_PMTUDISC_DONT : IP_PMTUDISC_DONT;
    int level = (family == AF_INET6) ? IPPROTO_IPV6 : IPPROTO_IP;
    int opt = (family == AF_INET6) ? IPV6_MTU_DISCOVER : IP_MTU_DISCOVER;
    if (setsockopt(fd, level, opt, &val, sizeof(val)) < 0)
        log_error2("MTU_DISCOVER dont failed: ", strerror(errno));
}

/* Busy polling is what gets a packet out of the NIC ring before the thread
 * would have been woken for it, and on a router that is the difference between
 * catching a burst and losing its tail: the receive buffer is capped at
 * net.core.rmem_max and cannot be raised from inside a container.
 *
 * Three knobs, in order of how early they act:
 *   SO_BUSY_POLL        - the thread polls the NAPI itself instead of sleeping,
 *                         but only while it sits inside recv();
 *   SO_PREFER_BUSY_POLL - tells NAPI to hold back its own softirq and let the
 *                         poller drain the ring, so the two stop fighting over
 *                         the same queue (kernel 5.11+, harmless if refused);
 *   SO_BUSY_POLL_BUDGET - packets one poll pass may take. A full batch is the
 *                         useful unit: the caller drains into a BATCH_SIZE
 *                         array anyway, and a burst is what we are chasing. */
static const char *kernel_release(char *buf, size_t len) {
    int fd = open("/proc/sys/kernel/osrelease", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "?";
    ssize_t n = read(fd, buf, len - 1);
    close(fd);
    if (n <= 0) return "?";
    buf[n] = 0;
    char *nl = strchr(buf, 0x0A);
    if (nl) *nl = 0;
    return buf;
}

static void set_busy_poll(int fd, int usec) {
    if (usec <= 0) return;
    int ll_err = 0, prefer_ok = 0, budget_ok = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &usec, sizeof(usec)) < 0)
        ll_err = errno;
#ifdef SO_PREFER_BUSY_POLL
    int prefer = 1;
    prefer_ok = setsockopt(fd, SOL_SOCKET, SO_PREFER_BUSY_POLL,
                           &prefer, sizeof(prefer)) == 0;
#endif
#ifdef SO_BUSY_POLL_BUDGET
    int budget = BATCH_SIZE * 2;
    budget_ok = setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL_BUDGET,
                           &budget, sizeof(budget)) == 0;
#endif
    /* Say once what the kernel actually did with each of the three, because
     * none of them can be taken for granted here. Raising sk_ll_usec above the
     * sysctl default wants CAP_NET_ADMIN, which a RouterOS container is not
     * given - the same refusal SO_RCVBUFFORCE gets - and the other two landed
     * in 5.11, which is newer than the kernel RouterOS ships. A silent failure
     * here would look exactly like a setting that works and does nothing, and
     * that is a trap worth one log line. */
    static int reported = 0;
    if (!reported) {
        reported = 1;
        char kb[64];
        const char *parts[] = { "busy-poll: kernel ", kernel_release(kb, sizeof(kb)),
                                ", SO_BUSY_POLL=", ll_err ? strerror(ll_err) : "ok",
                                " prefer=", prefer_ok ? "yes" : "no",
                                " budget=", budget_ok ? "yes" : "no" };
        log_infon(parts, 8);
    }
}

/* Ручки производительности против железа, на котором контейнер реально запущен.
 *
 * AWG_CPU_C2S/S2C, AWG_RT и AWG_RPS — набор для роутера с четырьмя ядрами и
 * больше: два ядра под потоки прокси, остальные под приём пакетов и крипто
 * WireGuard. Конфигуратор ставит его только там, но переменные легко переезжают
 * руками — с соседнего роутера, из заметок к релизу, из старой установки. На
 * двух ядрах такой набор отнимает процессор у WireGuard: real-time потоки
 * вытесняют воркеры, которые считают его шифрование, пин на несуществующее ядро
 * молча не срабатывает, а маска RPS схлопывается в одно ядро. Поэтому контейнер
 * сверяет набор с тем, что видит сам, и выбрасывает то, что здесь не к месту.
 *
 * То же и с 32-битным arm, даже четырёхъядерным: на hAP ac² (Cortex-A7) поток,
 * пришпиленный к ядру и поднятый в real-time, не пускает на это ядро воркер
 * WireGuard. Тот шифрует пакеты на всех ядрах по кругу, а отдаёт строго по
 * порядку, так что один застрявший пакет держит весь поток: отдача 100 -> 34
 * Мбит/с при ping 15 -> 454 мс. Замеряли набор только на 64-битных ax²/ax³,
 * и выигрыш там — проценты, а здесь провал в разы.
 *
 * ncpu и allowed — сколько ядер и какие именно доступны процессу, с учётом
 * cpu-list контейнера; wide — 64-битный ли процессор. Возвращает PERF_* того,
 * что пришлось поменять. */
/* Маска RPS в обе стороны. 0 от rps_parse — длиннее восьми hex-цифр (больше 32
 * ядер) или не маска вовсе: такую не трогаем. */
static int rps_parse(const char *mask, uint32_t *out) {
    uint32_t m = 0;
    int n = 0;
    for (const char *c = mask; *c; c++, n++) {
        int d = (*c >= '0' && *c <= '9') ? *c - '0' :
                (*c >= 'a' && *c <= 'f') ? *c - 'a' + 10 :
                (*c >= 'A' && *c <= 'F') ? *c - 'A' + 10 : -1;
        if (d < 0 || n >= 8) return 0;
        m = (m << 4) | (uint32_t)d;
    }
    *out = m;
    return n;
}

static void rps_render(uint32_t m, char *out) {
    static const char hex[] = "0123456789abcdef";
    int k = 0;
    for (int sh = 28; sh >= 0; sh -= 4)
        if (k || (m >> sh) & 0xF) out[k++] = hex[(m >> sh) & 0xF];
    out[k] = 0;
}

int perf_fit_hw(awg_config_t *cfg, int ncpu, uint32_t allowed, int wide) {
    int any = cfg->cpu_c2s >= 0 || cfg->cpu_s2c >= 0 || cfg->rt_prio > 0 || cfg->rps_mask[0] ||
              (cfg->rt_thr[0] | cfg->rt_thr[1] | cfg->rt_thr[2]) ||
              (cfg->tx_on[0] > 0 && cfg->cpu_tx[0] >= 0) || (cfg->tx_on[1] > 0 && cfg->cpu_tx[1] >= 0);
    if (!any) return 0;
    if (!hw_strong(ncpu, wide)) {
        cfg->cpu_c2s = cfg->cpu_s2c = cfg->cpu_tx[0] = cfg->cpu_tx[1] = -1;
        cfg->rt_prio = 0;
        memset(cfg->rt_thr, 0, sizeof(cfg->rt_thr));
        cfg->rps_mask[0] = 0;
        return ncpu < PERF_MIN_CPUS ? PERF_FEW_CPUS : PERF_32BIT;
    }
    for (int d = 0; d < 2; d++)
        if (cfg->cpu_tx[d] >= 32 || (cfg->cpu_tx[d] >= 0 && !((allowed >> cfg->cpu_tx[d]) & 1)))
            cfg->cpu_tx[d] = -1;
    int changed = 0;
    if (cfg->cpu_c2s >= 32 || (cfg->cpu_c2s >= 0 && !((allowed >> cfg->cpu_c2s) & 1))) {
        cfg->cpu_c2s = -1;
        changed |= PERF_NO_C2S_CPU;
    }
    if (cfg->cpu_s2c >= 32 || (cfg->cpu_s2c >= 0 && !((allowed >> cfg->cpu_s2c) & 1))) {
        cfg->cpu_s2c = -1;
        changed |= PERF_NO_S2C_CPU;
    }
    /* RPS на ядрах пришпиленных потоков съедает весь выигрыш: real-time поток
     * вытесняет softirq ровно там, куда RPS его кладёт. */
    uint32_t m = 0;
    if (rps_parse(cfg->rps_mask, &m) > 0) {
        uint32_t busy = perf_rt_cores(cfg);
        if (m & busy) {
            m &= ~busy;
            if (!m) {
                cfg->rps_mask[0] = 0;
                changed |= PERF_RPS_DROPPED;
            } else {
                rps_render(m, cfg->rps_mask);
                changed |= PERF_RPS_TRIMMED;
            }
        }
    }
    return changed;
}

/* Набор по умолчанию для сильного роутера, если ручки никто не трогал: верхние ядра
 * под потоки прокси, остальное приёму и WireGuard. Маска здесь предварительная,
 * окончательную считает perf_avoid_wg_core(), когда станет известно ядро WireGuard.
 *
 * Отдачу пересылает ядро, с которого шла отправка, и одно ядро упирается в ~20 тыс.
 * пакетов в секунду. Поэтому c2s отправляет отдельный поток на своём ядре (hAP ax²:
 * отдача UDP +13..19 %, TCP +1..9 %), а приёму c2s real-time не нужен: он только
 * перекладывает пачки, и RPS садится на его же ядро. Заданное руками не трогаем. */
void perf_auto_defaults(awg_config_t *cfg, uint32_t allowed) {
    if (cfg->tx_on[0] < 0) cfg->tx_on[0] = 1;
    if (cfg->tx_on[0] > 0 && !cfg->rt_thr[0]) cfg->rt_thr[0] = 0 + 1;   /* приём c2s без RT */
    int *pin[PERF_THREADS];
    perf_pins(cfg, pin);
    uint32_t rest = allowed;
    for (int t = 0; t < PERF_THREADS; t++) {
        if (!pin[t]) continue;
        *pin[t] = -1;
        for (int i = 31; i >= 0; i--) {
            if (!((rest >> i) & 1)) continue;
            *pin[t] = i;
            rest &= ~(1u << i);
            break;
        }
    }
    cfg->rt_prio = PERF_AUTO_RT;
    rps_render(allowed & ~perf_rt_cores(cfg), cfg->rps_mask);
}

/* Ядро, с которого WireGuard отдаёт этот туннель, занимать нельзя.
 *
 * Шифрует WireGuard на всех ядрах, а отправляет один воркер строго по порядку, и
 * живёт он на ядре номер peer_id % число_ядер. Поток прокси в real-time на том же
 * ядре его вытесняет: очередь WG (1024 пакета) стоит полной, пинг +100 мс, лишнее
 * выбрасывается. На hAP ax² это отдача 110 Мбит/с с потерями 49 % при свободном
 * процессоре, а тот же поток на соседнем ядре даёт 217 без потерь. Поэтому пин
 * нельзя выбрать заранее: у каждого туннеля ядро своё и после перезагрузки другое.
 *
 * Перевозим только то, что столкнулось; из маски RPS убираем это ядро и ядра потоков.
 * Возвращает PERF_MOVED_*. */
int perf_avoid_wg_core(awg_config_t *cfg, int wg_core, uint32_t allowed) {
    if (wg_core < 0 || wg_core >= 32) return 0;
    int changed = 0;
    int *pin[PERF_THREADS];
    perf_pins(cfg, pin);
    uint32_t taken = 1u << wg_core;
    for (int t = 0; t < PERF_THREADS; t++)
        if (pin[t] && *pin[t] >= 0 && *pin[t] < 32) taken |= 1u << *pin[t];
    for (int t = 0; t < PERF_THREADS; t++) {
        if (!pin[t] || *pin[t] != wg_core) continue;
        for (int i = 31; i >= 0; i--) {
            if (!((allowed >> i) & 1) || ((taken >> i) & 1)) continue;
            *pin[t] = i;
            taken |= 1u << i;
            changed |= perf_moved_flag(t);
            break;
        }
    }
    /* Приёму нельзя на ядро WireGuard и на ядра real-time потоков. */
    uint32_t keep_off = (1u << wg_core) | perf_rt_cores(cfg);
    uint32_t m = 0;
    if (rps_parse(cfg->rps_mask, &m) > 0 && (m & keep_off)) {
        m &= ~keep_off;
        if (m) rps_render(m, cfg->rps_mask);
        else cfg->rps_mask[0] = 0;
        changed |= PERF_MOVED_RPS;
    }
    return changed;
}

/* Даст ли ядро real-time: только привилегированному контейнеру. Без него пины без
 * RT скорее мешают (замер: 136 Мбит/с против 182 у свободных потоков), поэтому набор
 * по умолчанию включается либо целиком, либо никак. */
int perf_rt_possible(void) {
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 1;
    if (syscall(SYS_sched_setscheduler, 0, SCHED_RR, &sp) != 0) return 0;
    sp.sched_priority = 0;
    syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &sp);
    return 1;
}

static void set_thread_affinity(int cpu, const char *name) {
    if (cpu < 0) return;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu, &cpuset);
    if (pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset) == 0) {
        char buf[12];
        const char *parts[] = { name, " pinned to cpu", u32_to_str(buf, cpu) };
        log_infon(parts, 3);
    }
}

/* Real-time приоритет для потока ввода-вывода.
 *
 * С буфером сокета в 32 МБ переполнение очереди перестаёт быть причиной
 * потерь, и оставшиеся дропы приходят не размазанными, а пачкой в одно окно —
 * подпись того, что поток просто не получал процессор десятки миллисекунд.
 * SCHED_RR ставит его выше обычных задач и убирает именно эту задержку.
 *
 * RR, а не FIFO: RR квантуется, поэтому поток, который по ошибке начнёт
 * крутиться, не заберёт ядро целиком. На роутере это важнее пары микросекунд.
 *
 * Требует CAP_NET_ADMIN/CAP_SYS_NICE в init-namespace, то есть контейнера с
 * privileged=yes; без него ядро отвечает EPERM, и это не ошибка, а штатный
 * случай — просто молча работаем как раньше.
 *
 * musl намеренно заглушает sched_setscheduler и возвращает ENOSYS, поэтому
 * зовём ядро напрямую. */
/* RPS на приёмной очереди veth контейнера.
 *
 * Один WG-туннель — это один поток, и ядро держит его приём на одном
 * процессоре. RPS раскидывает обработку по маске, отдавая соседние ядра, если
 * они простаивают. Имя интерфейса не угадываем: в контейнере RouterOS оно
 * совпадает с именем veth на роутере, поэтому перечисляем /sys/class/net и
 * берём единственный не-lo.
 *
 * Запись в /sys доступна только привилегированному контейнеру; без него
 * молча пропускаем. */
static void set_rps_ex(const char *mask, int quiet) {
    if (!mask || !mask[0]) return;
    DIR *d = opendir("/sys/class/net");
    if (!d) { log_info("rps: /sys/class/net unavailable"); return; }
    struct dirent *e;
    char ifn[32];
    ifn[0] = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "lo")) continue;
        size_t n = strlen(e->d_name);
        if (n >= sizeof(ifn)) n = sizeof(ifn) - 1;
        memcpy(ifn, e->d_name, n);
        ifn[n] = 0;
        break;
    }
    closedir(d);
    if (!ifn[0]) { log_info("rps: no interface found"); return; }

    /* "/sys/class/net/" + ifn + "/queues/rx-0/rps_cpus" — собираем вручную,
     * проект намеренно не линкует stdio ради размера бинарника. */
    static const char pre[] = "/sys/class/net/";
    static const char post[] = "/queues/rx-0/rps_cpus";
    char path[sizeof(pre) + sizeof(ifn) + sizeof(post)];
    size_t k = sizeof(pre) - 1;
    memcpy(path, pre, k);
    size_t il = strlen(ifn);
    memcpy(path + k, ifn, il);
    k += il;
    memcpy(path + k, post, sizeof(post));   /* вместе с нулём */

    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        if (!quiet) log_info3("rps: ", ifn, " not writable, skipped");
        return;
    }
    ssize_t n = write(fd, mask, strlen(mask));
    close(fd);
    if (!quiet) log_info3("rps: ", ifn, n > 0 ? " mask applied" : " write failed");
}

static void set_rps(const char *mask) { set_rps_ex(mask, 0); }

/* 0 — ещё не писали, 1 — сообщили об успехе, 2 — об отказе. */
static _Atomic int g_rt_logged = 0;

static void set_thread_rt(int prio, const char *name) {
    if (prio <= 0) return;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    long rc = syscall(SYS_sched_setscheduler, 0, SCHED_RR, &sp);
    /* Оба потока получают одно и то же, поэтому говорим об этом один раз.
     * Вторая строка появится только если они разошлись — вот это уже стоит
     * увидеть, и имя потока в ней подскажет, который именно. */
    int outcome = rc == 0 ? 1 : 2;
    if (atomic_exchange_explicit(&g_rt_logged, outcome, memory_order_relaxed) == outcome)
        return;
    char buf[12];
    if (rc == 0) {
        const char *parts[] = { name, ": realtime SCHED_RR prio ", u32_to_str(buf, prio) };
        log_infon(parts, 3);
    } else {
        const char *parts[] = { name, ": realtime refused (", strerror(errno), ")" };
        log_infon(parts, 4);
    }
}

#ifndef SO_INCOMING_CPU
#define SO_INCOMING_CPU 49
#endif

static uint64_t mono_us(void);

/* Сколько пакетов данных подождать перед замером и сколько пачек подряд должны прийти
 * с одного ядра, чтобы ему поверить. Рукопожатия отправляет другая очередь, поэтому
 * смотрим только на данные. */
#define WG_CORE_SEEN     4
#define WG_CORE_SAMPLES  8
/* Сокет подключён к клиенту дольше этого — туннель затих, главный поток отключает. */
#define WG_CORE_CONNECT_S 30

typedef struct {
    int seen;       /* пакетов данных до замера */
    int connected;  /* сокет сейчас подключён к клиенту */
    int last, same; /* последнее ядро и сколько пачек подряд оно держится */
} wg_watch_t;

static void listen_disconnect(proxy_t *p) {
    struct sockaddr sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_family = AF_UNSPEC;
    connect(p->listen_fd, &sa, sizeof(sa));
}

/* Узнать ядро воркера WireGuard. Пока на veth контейнера нет RPS, ядро доставляет
 * пакет в сокет прямо в контексте отправителя, и сокет запоминает этот процессор.
 * Но UDP запоминает его только у подключённого сокета, поэтому на время замера сокет
 * подключается к клиенту: на отправку это не влияет, а приём и так идёт только от
 * него. Держим недолго: чужой адрес в это время не прочитать. Возвращает, надо ли
 * смотреть дальше. */
static int wg_core_watch_step(proxy_t *p, wg_watch_t *w, const cliaddr_t *from) {
    awg_config_t *cfg = p->cfg;
    if (w->connected && !atomic_load_explicit(&p->wg_probe_since, memory_order_acquire)) {
        /* главный поток отключил: всё это время почти не было трафика */
        w->connected = 0;
        w->seen = 0;
    }
    if (!w->connected) {
        if (++w->seen < WG_CORE_SEEN) return 1;
        if (connect(p->listen_fd, &from->sa, p->cli_len) != 0) {
            set_rps(cfg->rps_mask);
            return 0;
        }
        w->connected = 1;
        w->last = -1;
        w->same = 0;
        atomic_store_explicit(&p->wg_probe_since, (uint32_t)(mono_us() / 1000000) | 1u,
                              memory_order_release);
        return 1;
    }
    int cpu = -1;
    socklen_t len = sizeof(cpu);
    if (getsockopt(p->listen_fd, SOL_SOCKET, SO_INCOMING_CPU, &cpu, &len) != 0) {
        atomic_store_explicit(&p->wg_probe_since, 0, memory_order_release);
        listen_disconnect(p);
        set_rps(cfg->rps_mask);
        return 0;
    }
    if (cpu != w->last) {
        w->last = cpu;
        w->same = 1;
        return 1;
    }
    if (cpu < 0 || ++w->same < WG_CORE_SAMPLES) return 1;

    atomic_store_explicit(&p->wg_probe_since, 0, memory_order_release);
    listen_disconnect(p);
    static const char *const tname[PERF_THREADS] = { "c2s", "s2c", "c2s-tx", "s2c-tx" };
    int *pin[PERF_THREADS], was[PERF_THREADS];
    perf_pins(cfg, pin);
    for (int t = 0; t < PERF_THREADS; t++) was[t] = pin[t] ? *pin[t] : -1;
    int moved = perf_avoid_wg_core(cfg, cpu, cfg->cpus_allowed);
    char wb[12], ob[12], nb[12];
    for (int t = 0; t < PERF_THREADS; t++) {
        if (!(moved & perf_moved_flag(t))) continue;
        const char *parts[] = { "perf: WireGuard sends this tunnel from cpu", u32_to_str(wb, (unsigned)cpu),
                                ", ", tname[t], " moved from cpu", u32_to_str(ob, (unsigned)was[t]),
                                " to cpu", u32_to_str(nb, (unsigned)*pin[t]) };
        log_infon(parts, 8);
        if (t == 0) {
            set_thread_affinity(*pin[t], "c2s");
            continue;
        }
        /* The others are not this thread: move them by handle. A sender
         * already stopping is left alone. */
        if (t > 1 && !atomic_load_explicit(&p->tx_up[t - 2], memory_order_acquire)) continue;
        pthread_t th = t == 1 ? p->t_s2c : p->t_tx[t - 2];
        cpu_set_t cs;
        CPU_ZERO(&cs);
        CPU_SET(*pin[t], &cs);
        pthread_setaffinity_np(th, sizeof(cs), &cs);
    }
    if (!(moved & ~PERF_MOVED_RPS)) {
        const char *parts[] = { "perf: WireGuard sends this tunnel from cpu", u32_to_str(wb, (unsigned)cpu),
                                ", threads already clear of it" };
        log_infon(parts, 3);
    }
    if (cfg->rps_mask[0]) {
        log_info2("perf: rps mask ", cfg->rps_mask);
        set_rps(cfg->rps_mask);
    }
    return 0;
}

static void sock_buf_kb(int fd, unsigned *rd, unsigned *wr) {
    int r = 0, w = 0;
    socklen_t len = sizeof(r);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &r, &len);
    len = sizeof(w);
    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &w, &len);
    *rd = (unsigned)(r / 1024);
    *wr = (unsigned)(w / 1024);
}

/* Оба сокета — одной строкой. RouterOS обрезает сообщение контейнера на 179
 * символах и держит в памяти всего 1000 строк, так что каждая должна себя
 * оправдывать. Просили одинаково для обоих, поэтому запрошенное пишем один раз,
 * а фактическое — по сокету: разойтись они могут только если ядро отказало. */
static void log_socket_buffers(int listen_fd, int remote_fd, const awg_config_t *cfg) {
    unsigned lr, lw, rr, rw;
    sock_buf_kb(listen_fd, &lr, &lw);
    sock_buf_kb(remote_fd, &rr, &rw);
    char b[5][12];
    const char *parts[] = { "socket buf KB: want=",
        cfg->socket_buf_auto ? "auto" : u32_to_str(b[0], (unsigned)(cfg->socket_buf / 1024)),
        " listen=", u32_to_str(b[1], lr), "/", u32_to_str(b[2], lw),
        " remote=", u32_to_str(b[3], rr), "/", u32_to_str(b[4], rw) };
    log_infon(parts, 10);
}

/* Warn once per connection when the tunnel actually runs over IPv6: the 40-byte
 * IPv6 header pushes a full-size WireGuard packet past 1500 at the MTU that is
 * safe over IPv4. The proxy cannot fix this — the MTU belongs to the router's
 * wireguard interface — so it just states the ceiling. RouterOS cuts a
 * container log line at 179 characters, so the number goes first. */
static void log_ipv6_mtu_hint(proxy_t *p, const char *why) {
    if (g_log_level < LOG_ERROR) return;
    if (atomic_exchange_explicit(&p->fe_mtu_hint, 1, memory_order_relaxed)) return;
    char mb[12];
    const char *parts[] = { "set the WireGuard interface MTU to ",
        u32_to_str(mb, (uint32_t)awg_max_wg_mtu(AWG_PATH_MTU, p->cfg->max_s4, 1)),
        " or lower: ", why, " (header 20 bytes longer than IPv4)" };
    log_msgn("WARN: ", parts, 5);
}

/* A data packet bigger than the path MTU leaves in two IP fragments. Nothing
 * in the router's own counters shows it — throughput just halves — so warn on
 * the packet the proxy is actually about to put on the wire, naming the MTU
 * that would fit. The limit starts at 1500, which S4 alone can overflow (at
 * S4=148 even MTU 1380 makes 1588 bytes), and check_path_mtu() lowers it to
 * what the path really takes. c2s_headroom is the S4 the remote leg carries:
 * max_s4 in normal mode, 0 where the remote is plain WireGuard. */
static void log_frag_warn(proxy_t *p, int v6, int outer) {
    int lim = atomic_exchange_explicit(&p->frag_lim, INT_MAX, memory_order_relaxed);
    if (outer <= lim || g_log_level < LOG_ERROR) return;
    char mb[12], ob[12], lb[12];
    const char *parts[] = { "set the WireGuard interface MTU to ",
        u32_to_str(mb, (uint32_t)awg_max_wg_mtu(lim, p->c2s_headroom, v6)),
        " or lower: packets to the server are ", u32_to_str(ob, (uint32_t)outer),
        " bytes, the path takes ", u32_to_str(lb, (uint32_t)lim),
        ", each one is fragmented" };
    log_msgn("WARN: ", parts, 7);
}

/* The path MTU the kernel has learned for the server, reported once per value.
 *
 * An ICMP "fragmentation needed" (IPv6: "packet too big") for a packet sent
 * with DF lowers the route's MTU, and from then on the kernel fragments
 * anything larger itself. The ICMP also lands on the socket as a one-shot
 * EMSGSIZE, but whichever recv or send meets it first takes it, and a send
 * that falls back from GSO or completes a partial sendmmsg drops it unseen.
 * So the main loop just asks: IP_MTU on a connected socket is the learned
 * value. The fragmentation warning is re-armed at it, so the MTU it names is
 * the one this path takes and it fires only if data packets really exceed
 * it — an oversized junk or I1-I5 packet costs nothing worth a warning. The
 * route forgets the value after ten minutes and learns the same one again,
 * hence once per value. */
static void check_path_mtu(proxy_t *p) {
    int fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
    if (fd < 0) return;
    /* The family comes from the socket itself: p->remote is rewritten by a
     * port rotation in the c2s thread and is not this thread's to read. */
    int family = AF_INET;
    socklen_t flen = sizeof(family);
    getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &family, &flen);
    int v6 = (family == AF_INET6);
    int mtu = 0;
    socklen_t len = sizeof(mtu);
    if (getsockopt(fd, v6 ? IPPROTO_IPV6 : IPPROTO_IP, v6 ? IPV6_MTU : IP_MTU,
                   &mtu, &len) < 0 ||
        !awg_path_mtu_usable(mtu) || mtu == p->path_mtu)
        return;
    p->path_mtu = mtu;
    atomic_store_explicit(&p->frag_lim, mtu, memory_order_relaxed);
    char mb[12];
    const char *parts[] = { "remote: path MTU to the server is ",
                            u32_to_str(mb, (uint32_t)mtu),
                            ", larger packets are fragmented" };
    log_infon(parts, 3);
}

/* Is the source the kernel picked for a connected v6 socket any use for this
 * destination? The address of a fresh veth stays tentative for about two
 * seconds (duplicate address detection), and a socket connected in that window
 * gets the link-local one and keeps it. Nothing answers such a packet, so the
 * tunnel stayed silent for the whole AWG_TIMEOUT after every container start. */
int awg_v6_src_usable(const struct in6_addr *src, const struct in6_addr *dst) {
    if (IN6_IS_ADDR_LINKLOCAL(dst) || IN6_IS_ADDR_LOOPBACK(dst)) return 1;
    return !IN6_IS_ADDR_LINKLOCAL(src) && !IN6_IS_ADDR_UNSPECIFIED(src) &&
           !IN6_IS_ADDR_LOOPBACK(src);
}

#define V6_SRC_WAIT_NS 200000000L
#define V6_SRC_TRIES   20    /* 4 s: DAD takes about two */

/* Disconnecting drops the picked source, connecting again picks a new one. */
static void wait_v6_src(int fd, const awg_addr_t *a) {
    const struct in6_addr *dst = &((const struct sockaddr_in6 *)&a->sa)->sin6_addr;
    for (int i = 0; i < V6_SRC_TRIES; i++) {
        struct sockaddr_in6 me;
        socklen_t len = sizeof(me);
        if (getsockname(fd, (struct sockaddr *)&me, &len) < 0 ||
            awg_v6_src_usable(&me.sin6_addr, dst))
            return;
        if (i == 0) log_info("remote: IPv6 address not ready yet, waiting");
        struct timespec ts = { 0, V6_SRC_WAIT_NS };
        nanosleep(&ts, NULL);
        struct sockaddr un;
        memset(&un, 0, sizeof(un));
        un.sa_family = AF_UNSPEC;
        if (connect(fd, &un, sizeof(un)) < 0 ||
            connect(fd, (const struct sockaddr *)&a->sa, a->len) < 0)
            return;
    }
}

/* Open and connect one socket to a resolved endpoint. */
static int dial_one(proxy_t *p, const awg_addr_t *a, int blocking) {
    int family = a->sa.ss_family;
    int fd = create_udp_socket(family, blocking);
    if (fd < 0) return -1;

    /* The probe holds two sockets at once; without V6ONLY the v6 one may also
     * claim the v4 wildcard and collide with its sibling on the same port. */
    if (family == AF_INET6) {
        int on = 1;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
    }

    if (p->local_port > 0) {
        struct sockaddr_storage local;
        socklen_t local_len;
        memset(&local, 0, sizeof(local));
        if (family == AF_INET6) {
            struct sockaddr_in6 *l6 = (struct sockaddr_in6 *)&local;
            l6->sin6_family = AF_INET6;
            l6->sin6_port = htons(p->local_port);
            local_len = sizeof(*l6);
        } else {
            struct sockaddr_in *l4 = (struct sockaddr_in *)&local;
            l4->sin_family = AF_INET;
            l4->sin_port = htons(p->local_port);
            local_len = sizeof(*l4);
        }
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (bind(fd, (struct sockaddr *)&local, local_len) < 0) {
            log_error2("bind failed: ", strerror(errno));
            close(fd);
            return -1;
        }
    } else if (p->rot_on) {
        /* A port rotation binds a second socket to this local port for a few
         * seconds, to keep hearing the port it left. */
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    }

    if (connect(fd, (struct sockaddr *)&a->sa, a->len) < 0) {
        log_error2("connect failed: ", strerror(errno));
        close(fd);
        return -1;
    }
    if (family == AF_INET6)
        wait_v6_src(fd, a);

    if (g_log_level >= LOG_INFO) {
        char ipbuf[INET6_ADDRSTRLEN], pbuf[12];
        const char *parts[] = { "connected to ",
            sa_str((struct sockaddr *)&a->sa, ipbuf, sizeof(ipbuf)), " port ",
            u32_to_str(pbuf, p->remote_port) };
        log_infon(parts, 4);
    }

    set_socket_buffers(fd, atomic_load_explicit(&p->rb_remote, memory_order_relaxed),
                       p->cfg->socket_buf);
    set_busy_poll(fd, p->cfg->busy_poll);
    if (p->cfg->no_df)
        set_df_off(fd, family);
    return fd;
}

/* ---- Learned transport preference ---- */

static int state_read_raw(const char *path, char *buf, int max) {
    if (!path || !path[0]) return 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, (size_t)max);
    close(fd);
    return n > 0 ? (int)n : 0;
}

int state_read_prefer6(const char *path) {
    char c = 0;
    return state_read_raw(path, &c, 1) == 1 && c == '6';
}

void state_read_ep(const char *path, char *ep, int max) {
    char b[STATE_EP_MAX + 2];
    int n = state_read_raw(path, b, (int)sizeof(b)), i = 0;
    if (n > 2 && b[1] == '\n')
        for (int j = 2; j < n && b[j] != '\n' && i < max - 1; j++) ep[i++] = b[j];
    ep[i] = 0;
}

int state_write(const char *path, int prefer6, const char *ep) {
    if (!path || !path[0]) return -1;
    char b[STATE_EP_MAX + 2];
    size_t n = 0;
    b[n++] = prefer6 ? '6' : '4';
    if (ep && ep[0]) {
        size_t l = strlen(ep);
        if (l > STATE_EP_MAX - 1) l = STATE_EP_MAX - 1;
        b[n++] = '\n';
        memcpy(b + n, ep, l);
        n += l;
        b[n++] = '\n';
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    ssize_t w = write(fd, b, n);
    close(fd);
    return w == (ssize_t)n ? 0 : -1;
}

/* Record which family actually carried traffic so the next start dials it
 * first instead of paying the head start on a dead one. Writes at most once
 * per run, and only when the byte on disk is stale: the router's flash is
 * small and a flapping link must never turn into a write loop. A write that
 * fails (read-only root, say) still counts as done — the in-memory preference
 * keeps steering this run, and retrying every reconnect would be the write
 * loop this guards against.
 *
 * Note what the two values mean. '6' is an optimisation — skip the doomed IPv4
 * head start. '4' is NOT "IPv6 is disabled": it only restores the stock order,
 * in which the IPv6 socket is still opened and still probed on every connect
 * and reconnect. So an IPv6 outage is never learned permanently — the moment
 * IPv4 goes silent again, IPv6 gets another chance and can win back.
 *
 * prefer6/state_written are plain ints on purpose, unlike the atomics around
 * them: proxy_init() sets them before any thread exists, and from then on only
 * the s2c thread touches them — it owns he_probe()/he_finish() and is the sole
 * caller of do_reconnect(), hence of dial_remote(). */
static void he_learn(proxy_t *p, int prefer6) {
    if (prefer6 == p->prefer6) return;
    /* The in-memory preference must keep following the latest verdict, even
     * after the one allowed flash write. Gating it on state_written froze the
     * dial order for the whole run: a peer that moved to the other family (a
     * CGNAT IPv4 that stopped accepting inbound while its AAAA stayed valid,
     * say) had every later reconnect start on the dead family again and lean
     * on the probe to rescue it. Only the disk write stays once-per-run. */
    p->prefer6 = prefer6;
    if (p->state_written) return;
    p->state_written = 1;
    if (state_write(p->cfg->state_file, prefer6, p->ep_disk) == 0) {
        p->disk6 = prefer6;
        log_info(prefer6 ? "remembered: dial IPv6 first from now on"
                         : "remembered: dial IPv4 first from now on");
    }
}

/* Resolve and connect. When the name carries both an A and an AAAA record the
 * second socket is opened too and left for he_probe() to arbitrate; the primary
 * (returned) socket is the IPv4 one, matching what every previous release did —
 * IPv6 only takes over once it demonstrably answers. The one exception is a
 * preference learned by an earlier run, which flips the order so a site whose
 * IPv4 is dead stops paying the probe delay on every single reconnect. */
static int dial_remote(proxy_t *p, int blocking) {
    /* A fresh port for every dial. Both callers — the startup dial, before the
     * threads exist, and do_reconnect() from the s2c thread — are serialised
     * by construction, so rng_s2c needs no locking, and every reconnect there
     * is (timeout, socket error, a new IP from DNS, a fallback stage, the
     * rebind of AWG_SRC_PORT=auto) moves off the port that just failed. With a
     * single-port AWG_REMOTE this is a no-op. Cloudflare WARP is the exception:
     * a port that answered is kept until it goes silent (warp_keep()). The
     * address is kept either way, and a silent one hands over to the next
     * record of the name. */
    int dead = atomic_exchange_explicit(&p->remote_dead, 0, memory_order_relaxed);
    if (dead) p->port_keep = 0;
    if (!p->port_keep)
        p->remote_port = portset_pick(&p->remote_ports, &p->rng_s2c, p->remote_port);

    awg_addr_t v4, v6;
    if (resolve_addr(p->remote_host, p->remote_port, &v4, &v6,
                     p->remote.len ? (const struct sockaddr *)&p->remote.sa : NULL, dead) < 0)
        return -1;

    /* A long outage invalidates whatever an earlier probe concluded: the family
     * that used to answer may be exactly the one that died. The watchdog only
     * raises the flag; consuming it here keeps prefer6 written by the s2c thread
     * alone. Back to the neutral order, and let the probe decide again — the
     * flash copy is left alone, it is written at most once per run. */
    if (atomic_exchange_explicit(&p->he_reset, 0, memory_order_relaxed)) {
        p->prefer6 = 0;
        log_info("connection lost for too long: trying IPv4 and IPv6 afresh");
    }

    const awg_addr_t *primary, *alt;
    if (p->prefer6 && v6.len) {
        primary = &v6;
        alt     = v4.len ? &v4 : NULL;
    } else {
        primary = v4.len ? &v4 : &v6;
        alt     = v4.len ? (v6.len ? &v6 : NULL) : NULL;
    }

    int fd = dial_one(p, primary, blocking);
    if (fd < 0) {
        /* A dead route on one family must not hide a working other one. */
        if (!alt) return -1;
        fd = dial_one(p, alt, blocking);
        if (fd < 0) return -1;
        primary = alt;
        alt = NULL;
        /* connect() on UDP fails when there is no route, so this is a real
         * verdict on the family, not just a slow path. */
        he_learn(p, primary->sa.ss_family == AF_INET6);
    }
    p->remote = *primary;
    atomic_store_explicit(&p->remote_v6, primary->sa.ss_family == AF_INET6,
                          memory_order_relaxed);

    atomic_store_explicit(&p->he_sent, 0, memory_order_relaxed);
    p->he_pkt_len = 0;
    p->remote_alt.len = 0;

    int fd2 = -1;
    if (alt) {
        fd2 = dial_one(p, alt, blocking);
        if (fd2 >= 0)
            p->remote_alt = *alt;
    }
    atomic_store_explicit(&p->remote_fd2, fd2, memory_order_release);

    if (fd2 < 0 && p->remote.sa.ss_family == AF_INET6)
        log_ipv6_mtu_hint(p, "remote is IPv6");
    return fd;
}

/* ---- Happy Eyeballs (RFC 8305), adapted to UDP ---- */

/* One probe window. Three WireGuard handshake retries (5 s apart) fit inside
 * it, so a family that can answer at all has had several chances before the
 * window closes. Closing it does not end the probe when both stayed silent —
 * it only slows the replay down (see he_probe). */
#define HE_PROBE_MAX_MS 15000u
/* Ceiling for that slow-down. A path that answers nothing then costs one
 * datagram every few seconds, the same order as WireGuard's own retry. */
#define HE_PROBE_SLOW_MS 5000

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- Cloudflare WARP ---- */

/* WARP's server key, the same in every WARP config. */
static const uint8_t warp_pub[32] = {
    0x6e, 0x65, 0xce, 0x0b, 0xe1, 0x75, 0x17, 0x11, 0x0c, 0x17, 0xd7, 0x72, 0x88, 0xad, 0x87, 0xe7,
    0xfd, 0x52, 0x52, 0xdc, 0xc7, 0xd0, 0x9b, 0x95, 0xa3, 0x9d, 0x61, 0xdb, 0x03, 0xdf, 0x83, 0x2a };

/* "port address" of the endpoint in use. */
static void ep_str(const proxy_t *p, char *ep) {
    char ab[INET6_ADDRSTRLEN], pb[12];
    const char *ps = u32_to_str(pb, p->remote_port);
    const char *as = sa_str((const struct sockaddr *)&p->remote.sa, ab, sizeof(ab));
    size_t lp = strlen(ps), la = strlen(as);
    memcpy(ep, ps, lp);
    ep[lp] = ' ';
    memcpy(ep + lp + 1, as, la + 1);
}

/* s2c, at the first packet of a connection. WARP keeps a session on the port
 * it began on, so the endpoint that answers is the one to stay on: through
 * every reconnect that is not its own silence, and into the next run. The
 * file is written only when the endpoint changed, and after the first time
 * at most once an hour: the router's flash must not pay for a flapping link. */
static void warp_keep(proxy_t *p) {
    p->port_keep = 1;
    char ep[STATE_EP_MAX];
    ep_str(p, ep);
    if (strcmp(ep, p->ep_disk) == 0) return;
    uint64_t now = mono_ms();
    if (p->ep_saved_ms && now - p->ep_saved_ms < WARP_SAVE_GAP_MS) return;
    p->ep_saved_ms = now | 1;
    memcpy(p->ep_disk, ep, sizeof(ep));
    if (state_write(p->cfg->state_file, p->disk6, ep) == 0)
        log_info2("WARP: remembered endpoint ", ep);
}

/* proxy_init: start where the last run was answered, if the config still
 * allows that port. The address only steers the pick among the records. */
static void warp_restore(proxy_t *p) {
    char ep[STATE_EP_MAX];
    state_read_ep(p->cfg->state_file, ep, sizeof(ep));
    uint32_t port = 0;
    const char *s = ep;
    while (*s >= '0' && *s <= '9' && port <= 65535) port = port * 10 + (uint32_t)(*s++ - '0');
    if (*s++ != ' ' || !port || port > 65535 || !portset_has(&p->remote_ports, (uint16_t)port))
        return;
    struct sockaddr_in *a4 = (struct sockaddr_in *)&p->remote.sa;
    struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&p->remote.sa;
    if (inet_pton(AF_INET, s, &a4->sin_addr) == 1) {
        a4->sin_family = AF_INET;
        p->remote.len = sizeof(*a4);
    } else if (inet_pton(AF_INET6, s, &a6->sin6_addr) == 1) {
        a6->sin6_family = AF_INET6;
        p->remote.len = sizeof(*a6);
    } else {
        return;
    }
    p->remote_port = (uint16_t)port;
    p->port_keep = 1;
    memcpy(p->ep_disk, ep, sizeof(ep));
    log_info2("WARP: starting on the endpoint that answered last time: ", ep);
}

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/* Дать пачке дозреть. На 200+ Мбит/с поток просыпается на каждые два-три пакета: много
 * системных вызовов, серии GSO короткие, а firewall и NAT идут на каждую серию, поэтому
 * процессор уходит на пересылку, а не на данные. Заодно поток в real-time наконец отдаёт
 * ядро softirq: без этого очередь veth переполняется и теряет тысячи пакетов за секунды.
 * Один пакет не ждёт, значит пинг и редкий трафик ничего не платят. */
static inline int batch_ripen(const proxy_t *p, int fd, struct mmsghdr *msgs, int n) {
    int us = p->cfg->batch_wait_us;
    if (us <= 0 || n < 2 || n >= BATCH_SIZE) return n;   /* 0 = выключено */
    struct timespec ts = { .tv_sec = 0, .tv_nsec = us * 1000L };
    nanosleep(&ts, NULL);
    int m = recvmmsg(fd, msgs + n, (unsigned)(BATCH_SIZE - n), MSG_DONTWAIT, NULL);
    return m > 0 ? n + m : n;
}

/* ---- Spin-drain ---------------------------------------------------------
 *
 * SO_BUSY_POLL is the kernel's own answer to "take the packet before the thread
 * would have been woken for it", and inside a RouterOS container it is not
 * available: raising sk_ll_usec past the sysctl default needs CAP_NET_ADMIN,
 * which the router does not hand out - the same refusal SO_RCVBUFFORCE gets.
 *
 * What is left is to not fall asleep in the first place. When a read comes up
 * empty, keep retrying without blocking for a short budget before letting the
 * thread be parked: a burst arriving inside that budget is picked up with no
 * wakeup in the path at all, and anything slower falls through to an ordinary
 * blocking read, so an idle tunnel still costs nothing.
 *
 * Both helpers end on a blocking call and never return EAGAIN - their callers
 * read a negative return as "go round again", and would spin a core flat. */
/* A retry costs a syscall, and a syscall on a UDP socket takes the same lock
 * the softirq needs to put the next packet in. Hammering it flat out fights
 * the delivery it is waiting for, so back off a hair between attempts: a few
 * hundred nanoseconds of yield keeps the thread on its core and awake while
 * leaving the lock alone. */
#define SPIN_PAUSE_SPINS 64

static inline void spin_pause(void) {
    for (int i = 0; i < SPIN_PAUSE_SPINS; i++) {
        /* YIELD is ARMv6K and up; on ARMv5 (the armv5 build target) the
         * assembler rejects it outright, so the hint has to be version-gated
         * rather than architecture-gated. Where there is no hint instruction
         * the compiler barrier alone still keeps the loop from being hoisted. */
#if defined(__aarch64__) || (defined(__ARM_ARCH) && __ARM_ARCH >= 7)
        __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("pause" ::: "memory");
#else
        __asm__ __volatile__("" ::: "memory");
#endif
    }
}

static int spin_recvmsg(proxy_t *p, int fd, struct msghdr *h) {
    int spin = atomic_load_explicit(&p->spin_us, memory_order_relaxed);
    size_t clen = h->msg_controllen;
    if (spin > 0) {
        uint64_t deadline = mono_us() + (uint64_t)spin;
        do {
            ssize_t n = recvmsg(fd, h, MSG_DONTWAIT);
            if (n >= 0) return (int)n;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return (int)n;
            h->msg_controllen = clen;
            h->msg_flags = 0;
            spin_pause();
        } while (mono_us() < deadline);
    }
    h->msg_controllen = clen;
    h->msg_flags = 0;
    return (int)recvmsg(fd, h, 0);
}

static int spin_recvmmsg(proxy_t *p, int fd, struct mmsghdr *msgs, int vlen) {
    int spin = atomic_load_explicit(&p->spin_us, memory_order_relaxed);
    if (spin > 0) {
        uint64_t deadline = mono_us() + (uint64_t)spin;
        do {
            int n = recvmmsg(fd, msgs, vlen, MSG_DONTWAIT, NULL);
            if (n > 0) return n;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return n;
            spin_pause();
        } while (mono_us() < deadline);
    }
    return recvmmsg(fd, msgs, vlen, MSG_WAITFORONE, NULL);
}

/* c2s: keep a copy of the first packet sent after a (re)connect so the probe
 * has something to replay. Cheap enough for the hot path — the probe socket is
 * -1 in every single-family config, so this is one predicted branch on a
 * relaxed load. A handshake init passes replace=1: it is the only packet a
 * server ever answers, so it displaces whatever transport frame happened to go
 * out first and restarts the clock. */
static inline void he_stash(proxy_t *p, const void *data, int len, int replace) {
    if (atomic_load_explicit(&p->remote_fd2, memory_order_relaxed) < 0) return;
    if (!replace && atomic_load_explicit(&p->he_sent, memory_order_relaxed)) return;
    if (len <= 0 || len > (int)sizeof(p->he_pkt)) return;
    atomic_store_explicit(&p->he_sent, 0, memory_order_relaxed);
    memcpy(p->he_pkt, data, (size_t)len);
    p->he_pkt_len = len;
    p->he_sent_ms = mono_ms();
    atomic_store_explicit(&p->he_sent, 1, memory_order_release);
    if (p->he_evfd >= 0) {
        uint64_t one = 1;
        (void)!write(p->he_evfd, &one, sizeof(one));
    }
}

/* Settle on one family and drop the loser. Runs in the s2c thread before it
 * starts reading, so remote_fd is swapped while nothing is mid-recv on it. */
static void he_finish(proxy_t *p, int use_alt, int learn) {
    pthread_mutex_lock(&p->remote_mu);
    int fd2 = atomic_load_explicit(&p->remote_fd2, memory_order_acquire);
    if (fd2 < 0) {
        pthread_mutex_unlock(&p->remote_mu);
        return;
    }
    atomic_store_explicit(&p->remote_fd2, -1, memory_order_release);

    if (use_alt) {
        int old = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
        p->remote = p->remote_alt;
        atomic_store_explicit(&p->remote_v6, p->remote.sa.ss_family == AF_INET6,
                              memory_order_relaxed);
        atomic_store_explicit(&p->remote_fd, fd2, memory_order_release);
        if (old >= 0) close(old);
        log_info(p->remote.sa.ss_family == AF_INET6
                     ? "happy eyeballs: IPv6 answered first, using it"
                     : "happy eyeballs: IPv4 answered first, using it");
    } else {
        close(fd2);
    }
    p->remote_alt.len = 0;
    pthread_mutex_unlock(&p->remote_mu);

    if (p->remote.sa.ss_family == AF_INET6)
        log_ipv6_mtu_hint(p, "remote is IPv6");

    /* Both families were on the table and one of them demonstrably answered.
     * A probe that merely timed out passes learn=0: nothing answered, so there
     * is no verdict to remember — switching families there is a retry, not a
     * measurement. */
    if (learn)
        he_learn(p, p->remote.sa.ss_family == AF_INET6);
}

/* UDP has no handshake, so the only liveness signal is a packet coming back.
 * Both sockets are watched with poll(), which merely peeks — the winning
 * datagram stays queued for the normal read path. IPv4 gets a head start of
 * he_delay ms; after that the first outbound packet is replayed over IPv6.
 * Replaying is safe: both copies carry the same TAI64N, so a server that
 * received both rejects the second as a replay and answers exactly once. */
static void he_probe(proxy_t *p) {
    int fd  = atomic_load_explicit(&p->remote_fd,  memory_order_acquire);
    int fd2 = atomic_load_explicit(&p->remote_fd2, memory_order_acquire);
    if (fd < 0 || fd2 < 0) return;

    struct pollfd pfd[3] = {
        { fd, POLLIN, 0 }, { fd2, POLLIN, 0 }, { p->he_evfd, POLLIN, 0 }
    };
    nfds_t nfds = (p->he_evfd >= 0) ? 3 : 2;
    int use_alt = 0, dup_logged = 0, answered = 0;

    /* The replay is a single UDP datagram, so it can be lost like any other.
     * Replaying only once meant one drop cost the whole probe: the alt family
     * was never sounded again and the run stayed pinned to a primary that had
     * stopped answering until the 180 s silence watchdog forced a reconnect —
     * which dialled the same dead primary first and repeated the cycle. Keep
     * re-sending every he_delay, and give the whole probe a deadline. */
    uint64_t probe_start = mono_ms();
    /* The first replay honours he_delay exactly, including 0 — "duplicate the
     * first packet immediately" is what the knob documents. The repeats need a
     * floor, because he_delay=0 would otherwise spin the loop resending as fast
     * as poll() returns. */
    const int dup_first = p->cfg->he_delay > 0 ? p->cfg->he_delay : 0;
    int dup_every = p->cfg->he_delay > 0 ? p->cfg->he_delay : 250;
    uint64_t last_dup_ms = 0;
    int replayed = 0;
    int quiet_logged = 0;

    while (!atomic_load_explicit(&p->stopped, memory_order_relaxed) &&
           !atomic_load_explicit(&p->reconnect_needed, memory_order_relaxed)) {
        uint64_t now = mono_ms();
        if (now - probe_start >= HE_PROBE_MAX_MS) {
            /* Nothing was stashed, so the client has sent nothing at all — an
             * idle tunnel right after a reconnect looks exactly like this. With
             * no packet to replay there is nothing to probe with, and holding
             * the second socket open buys nothing. */
            if (!atomic_load_explicit(&p->he_sent, memory_order_acquire)) {
                log_info("happy eyeballs: nothing to probe with, keeping current");
                he_finish(p, 0, 0);
                return;
            }
            /* Both families stayed mute for the whole window. That is not a
             * verdict — silence never is — so the primary stays and the dial
             * order learns nothing. But closing the alt socket here would also
             * make the run deaf: whichever family comes back first, nothing
             * would notice until the silence watchdog forced a reconnect a
             * whole timeout later. That is the gap that made recovery take the
             * best part of a minute after an outage.
             *
             * So keep both sockets and keep sounding them, just slower. The
             * replay interval doubles up to HE_PROBE_SLOW_MS, which turns a
             * dead address from four packets a second into one every few
             * seconds, and the moment either family answers the probe commits
             * to it. The loop still ends on shutdown or on the watchdog's
             * reconnect, so it cannot run away. */
            if (!quiet_logged) {
                quiet_logged = 1;
                log_info("happy eyeballs: both silent, keeping current, "
                         "still listening on both");
            }
            probe_start = now;
            if (dup_every < HE_PROBE_SLOW_MS) {
                dup_every *= 2;
                if (dup_every > HE_PROBE_SLOW_MS) dup_every = HE_PROBE_SLOW_MS;
            }
            continue;
        }

        /* Without the eventfd there is nothing to wake us when c2s sends, so
         * fall back to re-checking every he_delay. */
        int wait = (nfds == 3) ? 1000 : dup_every;
        if (atomic_load_explicit(&p->he_sent, memory_order_acquire)) {
            /* First replay is due he_delay after the stash, every repeat
             * dup_every after the previous replay. */
            uint64_t since = replayed ? (now - last_dup_ms)
                                      : (now - p->he_sent_ms);
            int64_t left = (int64_t)(replayed ? dup_every : dup_first) -
                           (int64_t)since;
            if (left < wait) wait = left > 0 ? (int)left : 0;
        }
        {   /* Never sleep past the probe deadline. */
            int64_t to_deadline = (int64_t)HE_PROBE_MAX_MS -
                                  (int64_t)(now - probe_start);
            if (to_deadline < wait) wait = to_deadline > 0 ? (int)to_deadline : 0;
        }

        int r = poll(pfd, nfds, wait);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r > 0 && pfd[2].revents) {
            /* c2s just stashed a packet — drain and recompute the deadline
             * from its timestamp rather than treating this as a winner. */
            uint64_t v;
            (void)!read(p->he_evfd, &v, sizeof(v));
            pfd[2].revents = 0;
            r--;
        }
        if (r > 0) {
            /* A readable socket wins outright; a bare POLLERR (ICMP
             * unreachable) only proves the other family should be preferred. */
            if (pfd[0].revents & POLLIN)      use_alt = 0;
            else if (pfd[1].revents & POLLIN) use_alt = 1;
            else                              use_alt = (pfd[0].revents != 0);
            answered = 1;
            break;
        }
        if (atomic_load_explicit(&p->he_sent, memory_order_acquire) &&
            p->he_pkt_len > 0) {
            now = mono_ms();
            uint64_t since = replayed ? (now - last_dup_ms)
                                      : (now - p->he_sent_ms);
            if ((int64_t)since >= (int64_t)(replayed ? dup_every : dup_first)) {
                send(fd2, p->he_pkt, (size_t)p->he_pkt_len,
                     MSG_DONTWAIT | MSG_NOSIGNAL);
                last_dup_ms = now;
                replayed = 1;
                /* One line per probe, not one per retry — the retries are a
                 * loop now and the log lives in the router's RAM. */
                if (!dup_logged) {
                    dup_logged = 1;
                    log_info(p->remote.sa.ss_family == AF_INET6
                                 ? "happy eyeballs: IPv6 silent, probing IPv4"
                                 : "happy eyeballs: IPv4 silent, probing IPv6");
                }
            }
        }
    }

    /* Only a socket that actually spoke (or reported an ICMP error, which is
     * evidence too) is a verdict. A loop cut short by shutdown or reconnect
     * measured nothing, so it must not teach the dial order anything. */
    he_finish(p, use_alt, answered);
}

/* ---- GRO/GSO ---- */

static int enable_gro(int fd) {
    int val = 1;
    return setsockopt(fd, IPPROTO_UDP, UDP_GRO, &val, sizeof(val)) == 0;
}

/* Reads to wait through before offering GRO another chance, doubling on each
 * refusal up to the cap. The give-up rule below counts single-segment reads,
 * which an idle tunnel produces by the dozen — one keepalive every 25 s is
 * enough to retire GRO for the whole session. Coalescing matters most under
 * load: without it the socket is drained one datagram per syscall, and the
 * receive queue overflows well before the CPU runs out. */
#define GRO_REARM_MIN   512
#define GRO_REARM_MAX   32768

/* Giving up on GRO has to clear the sockopt too: the kernel keeps coalescing
 * while UDP_GRO is set, and the recvmmsg fallback has no way to split a merged
 * buffer, so it would forward several packets glued into one. */
static void disable_gro(int fd) {
    int val = 0;
    setsockopt(fd, IPPROTO_UDP, UDP_GRO, &val, sizeof(val));
}

/* Segment size of a coalesced read, 0 when the kernel did not coalesce.
 * On receive the kernel reports it as UDP_GRO holding an int
 * (udp_cmsg_recv()); UDP_SEGMENT is the send-side GSO type and never appears
 * here. */
int gro_seg_size(const struct msghdr *hdr) {
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(hdr); cm; cm = CMSG_NXTHDR((struct msghdr *)hdr, cm)) {
        if (cm->cmsg_level == IPPROTO_UDP && cm->cmsg_type == UDP_GRO) {
            int ss;
            memcpy(&ss, CMSG_DATA(cm), sizeof(ss));
            return ss;
        }
    }
    return 0;
}

static void init_gro_state(proxy_t *p) {
    /* s2c GRO (remote → client) */
    p->gro_iov.iov_base = p->gro_buf;
    p->gro_iov.iov_len = GRO_BUF_SIZE;
    memset(&p->gro_hdr, 0, sizeof(p->gro_hdr));
    p->gro_hdr.msg_iov = &p->gro_iov;
    p->gro_hdr.msg_iovlen = 1;
    p->gro_hdr.msg_control = p->gro_cmsg;
    p->gro_hdr.msg_controllen = sizeof(p->gro_cmsg);

    /* c2s GRO (client → remote) */
    p->gro_iov_c2s.iov_base = p->gro_buf_c2s;
    p->gro_iov_c2s.iov_len = GRO_BUF_SIZE;
    memset(&p->gro_hdr_c2s, 0, sizeof(p->gro_hdr_c2s));
    p->gro_hdr_c2s.msg_iov = &p->gro_iov_c2s;
    p->gro_hdr_c2s.msg_iovlen = 1;
    p->gro_hdr_c2s.msg_control = p->gro_cmsg_c2s;
    p->gro_hdr_c2s.msg_controllen = sizeof(p->gro_cmsg_c2s);
    p->gro_hdr_c2s.msg_name = &p->gro_addr_c2s;
    p->gro_hdr_c2s.msg_namelen = p->cli_len;
}

/* recv_gro: blocking recvmsg with GRO. Returns total bytes, sets *seg_size.
 * seg_size=0 means no coalescing (single packet). */
static int recv_gro(proxy_t *p, int fd, int *seg_size) {
    p->gro_hdr.msg_controllen = sizeof(p->gro_cmsg);
    p->gro_hdr.msg_flags = 0;

    ssize_t n = spin_recvmsg(p, fd, &p->gro_hdr);
    if (n <= 0) {
        *seg_size = 0;
        return (int)n;
    }

    *seg_size = gro_seg_size(&p->gro_hdr);

    return (int)n;
}

/* gso_run_len: how many packets from the head of a batch one UDP_SEGMENT
 * sendmsg can carry.
 *
 * The kernel slices the buffer into fixed gso_size chunks, so a run is a
 * prefix of equal-length packets plus — optionally — one shorter packet at
 * the end, which is what the last chunk of a segmented buffer looks like. A
 * *longer* packet ends the run: it cannot be expressed as a chunk of gso_size.
 *
 * addrs non-NULL means the socket is unconnected and every segment of the run
 * lands at addrs[0], so a change of destination ends the run too. That is what
 * lets server mode — many clients on one listening socket — use GSO at all.
 *
 * Returns 0 when nothing can be coalesced; the caller then sends normally.
 * Non-static: the corner cases here (64-segment cap, 64 KiB cap, tail rules)
 * are the whole point of test_gso.c. */
int gso_run_len(const struct iovec *iov, const cliaddr_t *addrs, int count) {
    if (count <= 1) return 0;

    size_t seg = iov[0].iov_len;
    /* gso_size 0 is rejected by the kernel, and a segment that already fills a
     * datagram on its own has nothing to be joined with. */
    if (seg == 0 || seg > GSO_MAX_BYTES) return 0;

    size_t total = seg;
    int run = 1;
    while (run < count && run < GSO_MAX_SEGMENTS &&
           iov[run].iov_len == seg && total + seg <= GSO_MAX_BYTES &&
           (!addrs || cliaddr_eq(&addrs[run], &addrs[0]))) {
        total += seg;
        run++;
    }
    /* One shorter packet may ride along as the final chunk. */
    if (run < count && run < GSO_MAX_SEGMENTS &&
        iov[run].iov_len < seg && total + iov[run].iov_len <= GSO_MAX_BYTES &&
        (!addrs || cliaddr_eq(&addrs[run], &addrs[0])))
        run++;

    return run > 1 ? run : 0;
}

/* send_gso: send exactly `run` packets as one segmented datagram. `run` comes
 * from gso_run_len, which has already checked every limit the kernel enforces.
 * Returns the number of packets that went out, or negative errno on error. */
static int send_gso(int fd, struct iovec *iovecs, int run, cliaddr_t *addr) {
    size_t seg_size = iovecs[0].iov_len;
    size_t total = 0;
    for (int i = 0; i < run; i++) total += iovecs[i].iov_len;

    /* Build cmsg with UDP_SEGMENT */
    union {
        char buf[CMSG_SPACE(sizeof(uint16_t))];
        struct cmsghdr align;
    } cmsg_u;
    memset(&cmsg_u, 0, sizeof(cmsg_u));

    struct msghdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.msg_iov = iovecs;
    hdr.msg_iovlen = run;
    hdr.msg_control = cmsg_u.buf;
    hdr.msg_controllen = sizeof(cmsg_u.buf);

    struct cmsghdr *cm = CMSG_FIRSTHDR(&hdr);
    cm->cmsg_level = IPPROTO_UDP;
    cm->cmsg_type = UDP_SEGMENT;
    cm->cmsg_len = CMSG_LEN(sizeof(uint16_t));
    uint16_t ss = (uint16_t)seg_size;
    memcpy(CMSG_DATA(cm), &ss, sizeof(ss));

    if (addr) {
        hdr.msg_name = addr;
        hdr.msg_namelen = cliaddr_len(addr);
    }

    ssize_t ret = sendmsg(fd, &hdr, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (ret < 0) return -errno;
    /* A short write is not a thing UDP does, but counting bytes rather than
     * trusting the request keeps tx/drop honest if it ever becomes one. */
    if ((size_t)ret >= total) return run;
    return (int)((size_t)ret / seg_size);
}

/* ---- Init ---- */

/* Invariant fields of the batch structures, set once (NULL skips one). In
 * normal mode the client leg names only the first packet of a batch: there is
 * one client. Reverse and server mode route every packet by its own address. */
static void batch_setup(proxy_t *p, batch_in_t *rc, batch_out_t *sc,
                        batch_in_t *rs, batch_out_t *ss) {
    int every = p->cfg->mode != AWG_MODE_NORMAL;
    for (int i = 0; i < BATCH_SIZE; i++) {
        if (rc) {   /* listen socket */
            rc->iovecs[i].iov_base = rc->bufs[i] + p->c2s_headroom;
            rc->iovecs[i].iov_len = BUF_SIZE;
            rc->msgs[i].msg_hdr.msg_iov = &rc->iovecs[i];
            rc->msgs[i].msg_hdr.msg_iovlen = 1;
            if (every || i == 0) {
                rc->msgs[i].msg_hdr.msg_name = &rc->addrs[i];
                rc->msgs[i].msg_hdr.msg_namelen = p->cli_len;
            }
        }
        if (sc) {   /* remote, connected: no address */
            sc->msgs[i].msg_hdr.msg_iov = &sc->iovecs[i];
            sc->msgs[i].msg_hdr.msg_iovlen = 1;
        }
        if (rs) {   /* remote, connected */
            rs->iovecs[i].iov_base = rs->bufs[i] + p->s2c_headroom;
            rs->iovecs[i].iov_len = BUF_SIZE + AWG_PACKET_HEADROOM - p->s2c_headroom;
            rs->msgs[i].msg_hdr.msg_iov = &rs->iovecs[i];
            rs->msgs[i].msg_hdr.msg_iovlen = 1;
        }
        if (ss) {   /* listen socket, to the client */
            ss->msgs[i].msg_hdr.msg_iov = &ss->iovecs[i];
            ss->msgs[i].msg_hdr.msg_iovlen = 1;
            ss->msgs[i].msg_hdr.msg_name = &ss->addrs[i];
            ss->msgs[i].msg_hdr.msg_namelen = p->cli_len;
        }
    }
}

int proxy_init(proxy_t *p, awg_config_t *cfg,
               const char *listen_str, const char *remote_str, int src_port) {
    const char *cfg_err = NULL;
    memset(p, 0, sizeof(*p));
    p->cfg = cfg;
    p->listen_fd = -1;
    atomic_store_explicit(&p->remote_fd, -1, memory_order_relaxed);
    atomic_store_explicit(&p->remote_fd2, -1, memory_order_relaxed);
    /* Only ever used by the Happy Eyeballs probe; a failure here just costs
     * timing precision, so it is not fatal. */
    p->he_evfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    p->signal_fd = -1;
    p->timer_fd = -1;
    p->gso_ok = !cfg->no_gso;
    atomic_store_explicit(&p->frag_lim, AWG_PATH_MTU, memory_order_relaxed);
    atomic_store_explicit(&p->rb_remote, cfg->socket_buf_auto ? RB_FLOOR : cfg->socket_buf,
                          memory_order_relaxed);

    if (config_validate(cfg, &cfg_err) < 0) {
        log_error2("invalid config: ", cfg_err);
        return -1;
    }

    /* Which family an earlier run settled on, if any (see he_learn). */
    p->prefer6 = state_read_prefer6(cfg->state_file);
    p->disk6 = p->prefer6;
    if (p->prefer6)
        log_info("learned preference: dialing IPv6 first");

    /* Parse listen address */
    char host[256];
    uint16_t port;
    if (parse_host_port(listen_str, host, sizeof(host), &port) < 0)
        return -1;
    /* Family of the client-facing leg. IPv4 unless AWG_LISTEN names an IPv6
     * host: ":51820" and "0.0.0.0:51820" keep the socket exactly as it always
     * was, "[::]:51820" opens it to both families, "[2a00:..]:51820" pins it
     * to one address. parse_host_port has already stripped the brackets. */
    memset(&p->listen_addr, 0, sizeof(p->listen_addr));
    if (host[0] && inet_pton(AF_INET6, host, &p->listen_addr.v6.sin6_addr) == 1) {
        p->listen_family = AF_INET6;
        p->listen_addr.v6.sin6_family = AF_INET6;
        p->listen_addr.v6.sin6_port = htons(port);
    } else {
        p->listen_family = AF_INET;
        p->listen_addr.v4.sin_family = AF_INET;
        p->listen_addr.v4.sin_port = htons(port);
        if (host[0] && inet_pton(AF_INET, host, &p->listen_addr.v4.sin_addr) != 1)
            p->listen_addr.v4.sin_addr.s_addr = INADDR_ANY;
    }
    p->cli_len = cliaddr_len(&p->listen_addr);

    /* Parse remote address. The port half may be a set — dial_remote() draws
     * from it on every connect; until then the first port stands. */
    if (parse_host_ports(remote_str, p->remote_host, sizeof(p->remote_host),
                         &p->remote_ports) < 0) {
        log_error("AWG_REMOTE: bad host or port list");
        return -1;
    }
    p->remote_port = p->remote_ports.r[0].lo;
    p->warp = cfg->mode == AWG_MODE_NORMAL && memcmp(cfg->server_pub, warp_pub, 32) == 0;
    if (p->warp) {
        log_info("Cloudflare WARP: the port and address that answer are kept until "
                 "they go silent, no port rotation");
        warp_restore(p);
    } else if (p->remote_ports.total > 1) {
        char nb[12];
        const char *parts[] = { "remote port is picked per connection out of ",
                                u32_to_str(nb, p->remote_ports.total), " ports" };
        log_infon(parts, 3);
    }

    pthread_mutex_init(&p->remote_mu, NULL);
    atomic_store_explicit(&p->rot_old_fd, -1, memory_order_relaxed);
    p->main_epfd = -1;
    if ((cfg->rot_t_lo || cfg->rot_mb_lo) && !p->warp) {
        if (cfg->mode != AWG_MODE_NORMAL) {
            log_info("port rotation ignored: only the client side dials a server port");
        } else if (p->remote_ports.total < 2) {
            log_info("port rotation ignored: AWG_REMOTE names a single port");
        } else {
            p->rot_on = 1;
            p->rot_soft_on = cfg->rot_soft > 0;
            p->rot = rot_cfg_make(cfg->rot_t_lo, cfg->rot_t_hi, cfg->rot_mb_lo, cfg->rot_mb_hi);
            char b[5][12];
            const char *parts[] = { "port rotation: timer ",
                cfg->rot_t_lo ? u32_to_str(b[0], cfg->rot_t_lo) : "off",
                cfg->rot_t_lo ? "-" : "", cfg->rot_t_lo ? u32_to_str(b[1], cfg->rot_t_hi) : "",
                cfg->rot_t_lo ? " s" : "", ", volume ",
                cfg->rot_mb_lo ? u32_to_str(b[2], cfg->rot_mb_lo) : "off",
                cfg->rot_mb_lo ? "-" : "", cfg->rot_mb_lo ? u32_to_str(b[3], cfg->rot_mb_hi) : "",
                cfg->rot_mb_lo ? " MB" : "", ", moves once quiet for ",
                u32_to_str(b[4], p->rot.idle * 5), " s",
                p->rot_soft_on ? ", or under load" : ", never under load" };
            log_infon(parts, 14);
            for (int i = 0; i < BATCH_SIZE; i++) {
                p->rot_drain.in_iov[i].iov_base = p->rot_drain.bufs[i];
                p->rot_drain.in_iov[i].iov_len = sizeof(p->rot_drain.bufs[i]);
                p->rot_drain.in[i].msg_hdr.msg_iov = &p->rot_drain.in_iov[i];
                p->rot_drain.in[i].msg_hdr.msg_iovlen = 1;
                p->rot_drain.out[i].msg_hdr.msg_iov = &p->rot_drain.out_iov[i];
                p->rot_drain.out[i].msg_hdr.msg_iovlen = 1;
                p->rot_drain.out[i].msg_hdr.msg_name = &p->rot_drain.addrs[i];
                p->rot_drain.out[i].msg_hdr.msg_namelen = p->cli_len;
            }
        }
    }

    if (src_port > 0) {
        p->local_port = src_port;
    } else if (src_port == 0) {
        p->auto_src_port = 1;
    }
    /* src_port < 0 ("random", the default): local_port stays 0, no bind — the
     * kernel picks a fresh ephemeral port on every connect. Note that reverse
     * and server modes never reach the auto_src_port branch below anyway: it
     * lives in c2s_thread_normal(), so for them local_port has always been 0. */

    /* Init PRNG: 8 bytes of seed, then the 32-byte key for the I-packet and
     * junk bytes. */
    struct { uint64_t seed; uint8_t key[32]; } rnd;
    int ufd = open("/dev/urandom", O_RDONLY);
    int got = ufd >= 0 ? (int)read(ufd, &rnd, sizeof(rnd)) : -1;
    if (ufd >= 0) close(ufd);
    if (got != (int)sizeof(rnd)) {
        fastrand_t fb;
        fastrand_init(&fb, (uint64_t)(uintptr_t)p ^ 0xDEADBEEFCAFEULL ^ (uint64_t)time(NULL));
        fastrand_fill(&fb, &rnd, sizeof(rnd));
    }
    uint64_t seed = rnd.seed;
    fastrand_init(&p->rng, seed);
    /* The two directions must never emit the same padding bytes at the same
     * time, so they run independent streams from independent seeds. */
    fastrand_init(&p->rng_c2s, seed ^ 0x9E3779B97F4A7C15ULL);
    fastrand_init(&p->rng_s2c, seed ^ 0xBF58476D1CE4E5B9ULL);
    csprng_init(&p->cs_c2s, rnd.key, 1);
    csprng_init(&p->cs_s2c, rnd.key, 2);

    /* Pre-allocate junk buffers */
    if (cfg->jc > 0 && cfg->jmax > 0) {
        size_t junk_bytes;
        size_t junk_sizes_bytes;
        if (junk_layout_sizes(cfg, &junk_bytes, &junk_sizes_bytes) < 0)
            return -1;
        p->junk_buf = (uint8_t *)malloc(junk_bytes);
        p->junk_sizes = (int *)malloc(junk_sizes_bytes);
        if (!p->junk_buf || !p->junk_sizes) return -1;
    }

    /* Init H4 rings */
    fill_h4_rings(p);

    /* Init batch I/O structures — invariant fields set once.
     * Headroom is sized from the largest S4 in the fallback chain, so a
     * profile switch never changes the buffer layout: transform_outbound
     * returns buf + headroom - s4 and simply leaves the surplus unused. */
    int c2s_headroom = (cfg->mode == AWG_MODE_NORMAL) ? cfg->max_s4 : 0;
    int s2c_headroom = (cfg->mode == AWG_MODE_NORMAL) ? 0 : cfg->max_s4;
    p->c2s_headroom = c2s_headroom;
    p->s2c_headroom = s2c_headroom;
    batch_setup(p, &p->recv_c2s, &p->send_c2s, &p->recv_s2c, &p->send_s2c);

    /* S4 padding is generated fresh for every packet in the send paths. A
     * pre-filled pool would give a DPI only BATCH_SIZE distinct prefixes for
     * the container's whole lifetime, and under v3 the first 12 bytes are the
     * ChaCha20 nonce — reuse there is a far stronger signal than the one it
     * would save. Two xorshift64 calls per packet is ~20 cycles. */

    /* Init GRO state */
    init_gro_state(p);

    if (cfg->fallback) {
        if (cfg->mode != AWG_MODE_SERVER)
            log_info("AWG_FALLBACK ignored: only AWG_MODE=server has strangers to serve");
        else if (fb_init(p) < 0)
            return -1;
    } else if (cfg->fallback_hub) {
        log_info("AWG_FALLBACK_HUB ignored: AWG_FALLBACK is not set");
    }

    return 0;
}

/* ---- Stats ---- */

/* One relaxed add per batch, so the accounting costs nothing measurable even
 * with stats switched off. nsend - sent is what the proxy itself threw away:
 * send_batch_gso stops at the first sendmmsg failure and abandons the tail. */
static inline void stats_add_tx(_Atomic uint32_t *tx, _Atomic uint32_t *drop,
                                int nsend, int sent) {
    if (sent > 0)
        atomic_fetch_add_explicit(tx, (uint32_t)sent, memory_order_relaxed);
    if (nsend > sent)
        atomic_fetch_add_explicit(drop, (uint32_t)(nsend - sent),
                                  memory_order_relaxed);
}

static inline void stats_add_rx(_Atomic uint32_t *rx, int n) {
    if (n > 0)
        atomic_fetch_add_explicit(rx, (uint32_t)n, memory_order_relaxed);
}

/* /proc/net/softnet_stat: a row of hex columns per CPU, the second the packets
 * the backlog had to drop, the third the times softirq ran out of budget. It
 * is not per network namespace, so a container reads the router's own: the
 * one place where a packet lost after the proxy sent it shows up. RouterOS
 * forwards what the container sends in the backlog of the sending core, and a
 * real-time thread that never sleeps keeps ksoftirqd off that core; neither
 * the proxy's counters nor RouterOS's see those drops. */
int softnet_parse(const char *buf, int len, softnet_t *out) {
    int row = 0, col = 0;
    uint32_t v = 0;
    int in = 0;
    for (int i = 0; i < len && row < SN_MAX; i++) {   /* a row counts once its newline is in */
        char c = buf[i];
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d >= 0) {
            v = (v << 4) | (uint32_t)d;
            in = 1;
            continue;
        }
        if (in) {
            if (col == 1) out->drop[row] = v;
            else if (col == 2) out->sq[row] = v;
            col++;
            v = 0;
            in = 0;
        }
        if (c == '\n') {
            if (col >= 3) row++;
            col = 0;
        }
    }
    out->n = row;
    return row;
}

static int softnet_read(softnet_t *s) {
    char buf[6144];
    int fd = open("/proc/net/softnet_stat", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int len = 0;
    for (;;) {
        ssize_t r = read(fd, buf + len, sizeof(buf) - (size_t)len);
        if (r <= 0) break;
        len += (int)r;
        if (len == (int)sizeof(buf)) break;
    }
    close(fd);
    return softnet_parse(buf, len, s);
}

/* One line, only the cores that moved since the last one: the drops of the
 * backlog and the budget squeezes. Silent when nothing moved. */
static void softnet_log(softnet_t *pv) {
    softnet_t cur;
    if (!softnet_read(&cur) || cur.n != pv->n) {
        *pv = cur;
        return;
    }
    const char *parts[1 + 7 * SN_LOG_CPUS];
    char b[SN_LOG_CPUS][3][12];
    int np = 0, k = 0;
    parts[np++] = "softnet:";
    for (int i = 0; i < cur.n && k < SN_LOG_CPUS; i++) {
        uint32_t d = cur.drop[i] - pv->drop[i], q = cur.sq[i] - pv->sq[i];
        if (!d && !q) continue;
        parts[np++] = " cpu";
        parts[np++] = u32_to_str(b[k][0], (unsigned)i);
        parts[np++] = " drop=";
        parts[np++] = u32_to_str(b[k][1], d);
        parts[np++] = " sq=";
        parts[np++] = u32_to_str(b[k][2], q);
        k++;
    }
    *pv = cur;
    if (k) log_infon(parts, np);
}

/* The kernel's own UDP drop counters for this network namespace. In a MikroTik
 * container these are invisible from RouterOS, so without reading them here
 * there is no way to tell a receive-queue overflow from a send failure. */
typedef struct {
    unsigned long long in_errors;
    unsigned long long rcvbuf_errors;
    unsigned long long sndbuf_errors;
} udp_kstats_t;

static int read_udp_kstats(udp_kstats_t *out) {
    int fd = open("/proc/net/snmp", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;

    /* Two "Udp:" lines: names then values, in the same column order. */
    char *names = strstr(buf, "Udp:");
    if (!names) return -1;
    char *vals = strstr(names + 4, "Udp:");
    if (!vals) return -1;
    char *names_end = strchr(names, 0x0A);
    if (!names_end || names_end > vals) return -1;

    out->in_errors = out->rcvbuf_errors = out->sndbuf_errors = 0;
    char *np = names + 4, *vp = vals + 4;
    while (np < names_end) {
        while (np < names_end && *np == ' ') np++;
        while (*vp == ' ') vp++;
        if (np >= names_end || *vp == 0 || *vp == 0x0A) break;
        unsigned long long v = 0;
        char *vstart = vp;
        while (*vp >= '0' && *vp <= '9') { v = v * 10 + (unsigned)(*vp - '0'); vp++; }
        if (vp == vstart) break;
        if (!strncmp(np, "InErrors", 8))          out->in_errors = v;
        else if (!strncmp(np, "RcvbufErrors", 12)) out->rcvbuf_errors = v;
        else if (!strncmp(np, "SndbufErrors", 12)) out->sndbuf_errors = v;
        while (np < names_end && *np != ' ') np++;
    }
    return 0;
}

/* Per-socket receive-queue drops, straight from /proc/net/udp[6].
 *
 * The netns-wide UdpRcvbufErrors says that something overflowed but not what:
 * during an upload the listen socket carries the data and the remote socket
 * only carries ACKs, and the two lead to opposite conclusions. The kernel
 * exports a per-socket counter in the last column of /proc/net/udp, keyed by
 * the local port, so read it for exactly the two sockets this proxy owns. */
static unsigned long long udp_socket_drops(int fd) {
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    if (getsockname(fd, (struct sockaddr *)&ss, &slen) < 0) return 0;
    int port = ntohs(ss.ss_family == AF_INET6
                     ? ((struct sockaddr_in6 *)&ss)->sin6_port
                     : ((struct sockaddr_in *)&ss)->sin_port);
    if (port <= 0) return 0;

    /* The local address field ends with ":PORT" in uppercase hex. */
    static const char hex[] = "0123456789ABCDEF";
    char want[6];
    want[0] = ':';
    want[1] = hex[(port >> 12) & 0xF];
    want[2] = hex[(port >> 8) & 0xF];
    want[3] = hex[(port >> 4) & 0xF];
    want[4] = hex[port & 0xF];
    want[5] = 0;

    unsigned long long total = 0;
    const char *paths[2] = { "/proc/net/udp", "/proc/net/udp6" };
    for (int f = 0; f < 2; f++) {
        int fdp = open(paths[f], O_RDONLY | O_CLOEXEC);
        if (fdp < 0) continue;
        /* 64 KiB holds far more sockets than a container ever has; a truncated
         * read only costs the tail lines, never correctness. */
        static char buf[65536];
        ssize_t n = read(fdp, buf, sizeof(buf) - 1);
        close(fdp);
        if (n <= 0) continue;
        buf[n] = 0;

        for (char *line = buf; line && *line; ) {
            char *end = strchr(line, 0x0A);
            if (end) *end = 0;

            /* Walk the whitespace-separated fields: [1] is local_address,
             * the last one is the drop counter. */
            char *fields[16];
            int nf = 0;
            for (char *q = line; *q && nf < 16; ) {
                while (*q == ' ') q++;
                if (!*q) break;
                fields[nf++] = q;
                while (*q && *q != ' ') q++;
                if (*q) *q++ = 0;
            }
            if (nf >= 3) {
                char *local = fields[1];
                int llen = (int)strlen(local);
                if (llen > 5 && !strcmp(local + llen - 5, want)) {
                    unsigned long long v = 0;
                    for (char *c = fields[nf - 1]; *c >= '0' && *c <= '9'; c++)
                        v = v * 10 + (unsigned)(*c - '0');
                    total += v;
                }
            }
            line = end ? end + 1 : NULL;
        }
    }
    return total;
}
/* ---- Send helpers ---- */

/* A connected UDP socket reports a dead path synchronously, so the send itself
 * already knows what the silence watchdog would take 180 s to infer. Two cases
 * matter on a router: the source address the socket was bound to disappeared
 * (EADDRNOTAVAIL — a DHCPv6 lease that renewed into a different address, which
 * on this link expires every few minutes), and the route to the peer went away
 * (ENETUNREACH/EHOSTUNREACH/ENETDOWN). Both are permanent for this socket: no
 * later send on it can succeed, so every packet until the watchdog fires is
 * dropped on the floor. ECONNREFUSED/EPERM arrive from ICMP and mean the same
 * for a peer that is gone. EAGAIN/ENOBUFS/EMSGSIZE are deliberately absent —
 * they are per-packet and the socket stays usable. */
static int send_err_is_fatal(int err) {
    switch (err) {
    case EADDRNOTAVAIL:
    case ENETUNREACH:
    case EHOSTUNREACH:
    case ENETDOWN:
    case ECONNREFUSED:
    case EPERM:
        return 1;
    default:
        return 0;
    }
}

/* An ICMP "port unreachable" while a port move is pending is the new port
 * saying no, not the server going away: the old port is still there, so the
 * move goes back (rot_main_poll) instead of the whole socket being redialled
 * onto some other random port. */
static int rot_refused_now(proxy_t *p, int err) {
    if (err != ECONNREFUSED) return 0;
    if (atomic_load_explicit(&p->rot_state, memory_order_acquire) == ROT_PENDING) {
        atomic_store_explicit(&p->rot_refused, 1, memory_order_relaxed);
        return 1;
    }
    /* Gone back already, but an ICMP for a packet sent there before that can
     * still be pending on the socket: the move's tail, not the server's end. */
    return atomic_load_explicit(&p->rot_old_fd, memory_order_acquire) >= 0;
}

/* Ask for a reconnect once per broken socket. shutdown() is what makes it
 * prompt: the s2c thread is parked in a blocking recv on that fd and would not
 * look at reconnect_needed until something woke it. */
static void note_remote_send_err(proxy_t *p, int err) {
    if (!send_err_is_fatal(err) || rot_refused_now(p, err)) return;
    if (atomic_exchange_explicit(&p->reconnect_needed, 1, memory_order_relaxed))
        return;
    log_info3("remote: send failed (", strerror(err), "), reconnecting");
    int rfd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
    if (rfd >= 0) shutdown(rfd, SHUT_RDWR);
}

/* A read on the remote socket brought nothing. Two outcomes say nothing bad
 * about the socket and must not cost a reconnect — a second of silence, a new
 * source port and, with a port list, a new server port:
 *   n == 0    a shutdown() woke this thread (whoever did it has already set
 *             reconnect_needed or stopped and said why), or the peer sent an
 *             empty datagram. errno is stale either way; printing it used to
 *             put an unrelated error into the log.
 *   EMSGSIZE  an ICMP "fragmentation needed" for a packet we sent. The kernel
 *             has lowered the path MTU and fragments from now on;
 *             check_path_mtu() reports the number.
 * Anything else — ICMP port or host unreachable, a vanished address — ends
 * the socket. */
static void note_remote_read_err(proxy_t *p, int n, int err) {
    if (n == 0 || err == EAGAIN || err == EWOULDBLOCK || err == EINTR) return;
    if (err == EMSGSIZE) {
        log_debug("remote: a router on the way rejected a packet as too big");
        return;
    }
    if (atomic_load_explicit(&p->stopped, memory_order_relaxed)) return;
    if (rot_refused_now(p, err)) return;
    if (atomic_exchange_explicit(&p->reconnect_needed, 1, memory_order_relaxed))
        return;
    log_info3("remote: receive failed (", strerror(err), "), reconnecting");
}

/* Callers classify the failure with note_remote_send_err(p, errno), so errno
 * has to survive the logging in between: strerror() and write() are both
 * allowed to clobber it, and the debug level is exactly the one someone turns
 * on to diagnose these errors. */
static int send_packet(int fd, const void *data, int len) {
    int r = (int)send(fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (r < 0) {
        int err = errno;
        log_debug2("send_packet failed: ", strerror(err));
        errno = err;
    }
    return r;
}

static int send_packet_to(int fd, const void *data, int len, cliaddr_t *addr) {
    int r = (int)sendto(fd, data, len, MSG_DONTWAIT | MSG_NOSIGNAL,
                        &addr->sa, cliaddr_len(addr));
    if (r < 0) {
        int err = errno;
        log_debug2("send_packet_to failed: ", strerror(err));
        errno = err;
    }
    return r;
}

static void send_junk_and_cps_to(proxy_t *p, int fd, cliaddr_t *addr) {
    awg_config_t *cfg = p->cfg;

    int ncps = cps_generate_all(cfg->cps, &p->cps_counter, &p->cs_s2c,
                                 p->cps_bufs, p->cps_lens);
    for (int i = 0; i < ncps; i++)
        send_packet_to(fd, p->cps_bufs[i], p->cps_lens[i], addr);

    if (cfg->jc > 0 && cfg->jmax > 0) {
        size_t junk_bytes;
        size_t junk_sizes_bytes;
        uint64_t seed;
        if (junk_layout_sizes(cfg, &junk_bytes, &junk_sizes_bytes) < 0)
            return;
        (void)junk_sizes_bytes;
        csprng_fill(&p->cs_s2c, &seed, sizeof(seed));
        csprng_fill(&p->cs_s2c, p->junk_buf, junk_bytes);
        int njunk = generate_junk(cfg, seed, p->junk_sizes);
        size_t off = 0;
        for (int i = 0; i < njunk; i++) {
            send_packet_to(fd, p->junk_buf + off, p->junk_sizes[i], addr);
            off += (size_t)p->junk_sizes[i];
        }
    }
}

/* Remote-side counterpart of send_junk_and_cps_to(): fd is always the remote
 * socket here, so a fatal error on it is worth reporting. */
static void send_junk_and_cps(proxy_t *p, int fd) {
    awg_config_t *cfg = p->cfg;

    /* CPS packets */
    int ncps = cps_generate_all(cfg->cps, &p->cps_counter, &p->cs_c2s,
                                 p->cps_bufs, p->cps_lens);
    for (int i = 0; i < ncps; i++)
        if (send_packet(fd, p->cps_bufs[i], p->cps_lens[i]) < 0)
            note_remote_send_err(p, errno);

    /* Junk packets */
    if (cfg->jc > 0 && cfg->jmax > 0) {
        size_t junk_bytes;
        size_t junk_sizes_bytes;
        uint64_t seed;
        if (junk_layout_sizes(cfg, &junk_bytes, &junk_sizes_bytes) < 0)
            return;
        (void)junk_sizes_bytes;
        csprng_fill(&p->cs_c2s, &seed, sizeof(seed));
        csprng_fill(&p->cs_c2s, p->junk_buf, junk_bytes);
        int njunk = generate_junk(cfg, seed, p->junk_sizes);
        size_t off = 0;
        for (int i = 0; i < njunk; i++) {
            if (send_packet(fd, p->junk_buf + off, p->junk_sizes[i]) < 0)
                note_remote_send_err(p, errno);
            off += (size_t)p->junk_sizes[i];
        }
    }
}

/* ---- Send batch with GSO ---- */

/* Returns errno of the failing send, or 0 when everything went out. Only the
 * remote path acts on it (see send_batch_remote) — a failed send to the local
 * WireGuard interface says nothing about the tunnel.
 *
 * addrs is the batch's destination array, or NULL when fd is connected. A
 * batch is not one run: a keepalive at the head used to cost the whole batch
 * its offload, because only the leading run was ever offered to GSO and
 * everything behind it went out one datagram per syscall. So walk the batch,
 * offloading every run it contains and sending the packets between them
 * normally. */
static int send_batch_gso(proxy_t *p, int fd, struct mmsghdr *msgs,
                          struct iovec *iovecs, int nsend,
                          cliaddr_t *addrs, int *sent_out,
                          _Atomic uint32_t *gso_msgs, _Atomic uint32_t *gso_segs) {
    int sent = 0;
    int err = 0;
    while (sent < nsend) {
        /* With the offload off (or given up on) this stays what it always was:
         * the whole remaining batch in one sendmmsg. */
        int want = nsend - sent;
        if (p->gso_ok) {
            int run = gso_run_len(iovecs + sent, addrs ? addrs + sent : NULL, want);
            if (run > 1) {
                int n = send_gso(fd, iovecs + sent, run, addrs ? addrs + sent : NULL);
                if (n > 0) {
                    atomic_fetch_add_explicit(gso_msgs, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(gso_segs, (uint32_t)n, memory_order_relaxed);
                    sent += n;
                    err = 0;
                    continue;
                }
                if (n < 0) {
                    err = -n;
                    if (err == ENOPROTOOPT || err == EIO) {
                        p->gso_ok = 0;
                        /* Once per process: the fallback below keeps the tunnel
                         * running, so without this line the offload could be off
                         * for the container's whole life with nothing to show it. */
                        log_info2("GSO disabled by kernel: ", strerror(err));
                    }
                }
                /* Whatever went wrong, the same packets still have to go out. */
                want = run;
            } else {
                /* Nothing to coalesce at the head. Flush only as far as the
                 * next run begins — swallowing the rest of the batch here is
                 * what used to cost it its offload. */
                want = 1;
                while (sent + want < nsend &&
                       gso_run_len(iovecs + sent + want,
                                   addrs ? addrs + sent + want : NULL,
                                   nsend - sent - want) == 0)
                    want++;
            }
        }
        int r = sendmmsg(fd, msgs + sent, want, MSG_NOSIGNAL);
        if (r <= 0) {
            err = errno;
            log_debug2("sendmmsg failed: ", strerror(err));
            break;
        }
        sent += r;
        err = 0;
    }
    if (sent_out) *sent_out = sent;
    return err;
}

/* ---- A move's copies for the old port, ROT_LAG_MS behind (c2s only) ----
 *
 * The server keeps whichever copy of a packet comes first. Sent back to back,
 * the copy on the old port often won: past a balancer each port takes a path
 * of its own, and the old one may simply be faster. Held back by more than the
 * paths differ, the new port's copy arrives first and the server follows it;
 * the old one still turns up in case the new port is dead. */
static void rot_lag_send(proxy_t *p, int fd, uint32_t n) {
    struct mmsghdr m[BATCH_SIZE];
    struct iovec v[BATCH_SIZE];
    while (n > 0) {
        uint32_t k = n < BATCH_SIZE ? n : BATCH_SIZE;
        for (uint32_t i = 0; i < k; i++) {
            struct rot_lag *e = &p->rot_lag[(p->rot_lag_head + i) % ROT_LAG_N];
            v[i] = (struct iovec){ e->b, e->len };
            m[i] = (struct mmsghdr){ .msg_hdr = { .msg_iov = &v[i], .msg_iovlen = 1 } };
        }
        int s = sendmmsg(fd, m, k, MSG_DONTWAIT);
        if (s > 0)
            atomic_fetch_add_explicit(&p->rot_twice, (uint32_t)s, memory_order_relaxed);
        /* A send that fails is the old port's business: drop the copies as
         * a straight send would have. */
        p->rot_lag_head = (p->rot_lag_head + k) % ROT_LAG_N;
        p->rot_lag_n -= k;
        n -= k;
    }
}

static void rot_lag_put(proxy_t *p, int old, const void *b, int len, uint64_t now) {
    if (!p->rot_lag && len <= ROT_LAG_PKT)
        p->rot_lag = calloc(ROT_LAG_N, sizeof(*p->rot_lag));
    if (!p->rot_lag || len > ROT_LAG_PKT || p->rot_lag_n == ROT_LAG_N) {
        if (send_packet(old, b, len) >= 0)
            atomic_fetch_add_explicit(&p->rot_twice, 1, memory_order_relaxed);
        return;
    }
    struct rot_lag *e = &p->rot_lag[(p->rot_lag_head + p->rot_lag_n) % ROT_LAG_N];
    e->due_us = now + ROT_LAG_MS * 1000ULL;
    e->len = (uint16_t)len;
    memcpy(e->b, b, (size_t)len);
    p->rot_lag_n++;
}

/* What is due goes out; once the move is over, an answered port makes the rest
 * pointless and a failed one needs it now. Returns the ms until the next copy
 * is due, or -1 with nothing left. */
static int rot_lag_service(proxy_t *p, uint64_t now) {
    if (!p->rot_lag_n) return -1;
    int old = atomic_load_explicit(&p->rot_old_fd, memory_order_acquire);
    int dual = atomic_load_explicit(&p->rot_dual, memory_order_acquire);
    if (old < 0 || (!dual && atomic_load_explicit(&p->rot_won, memory_order_relaxed))) {
        p->rot_lag_n = 0;
        return -1;
    }
    uint32_t due = p->rot_lag_n;
    if (dual)
        for (due = 0; due < p->rot_lag_n; due++)
            if (p->rot_lag[(p->rot_lag_head + due) % ROT_LAG_N].due_us > now) break;
    if (due) rot_lag_send(p, old, due);
    if (!p->rot_lag_n) return -1;
    uint64_t at = p->rot_lag[p->rot_lag_head].due_us;
    return at > now ? (int)((at - now + 999) / 1000) : 0;
}

/* Every c2s → remote flush goes through here, so the Happy Eyeballs probe gets
 * its copy without the per-packet fast path knowing anything about it. This
 * half is all the sender thread does: it never sees a port move, see
 * c2s_thread_normal(). */
static inline void send_batch_remote_plain(proxy_t *p, int fd, struct mmsghdr *msgs,
                                           struct iovec *iovecs, int nsend) {
    he_stash(p, iovecs[0].iov_base, (int)iovecs[0].iov_len, 0);
    int v6 = atomic_load_explicit(&p->remote_v6, memory_order_relaxed);
    int outer = (int)iovecs[0].iov_len + (v6 ? 48 : 28);
    if (outer > atomic_load_explicit(&p->frag_lim, memory_order_relaxed))
        log_frag_warn(p, v6, outer);
    int sent = 0;
    int err = send_batch_gso(p, fd, msgs, iovecs, nsend, NULL, &sent,
                             &p->st_c2s_gso_msgs, &p->st_c2s_gso_segs);
    stats_add_tx(&p->st_c2s_tx, &p->st_c2s_drop, nsend, sent);
    if (err) note_remote_send_err(p, err);
}

static inline void send_batch_remote(proxy_t *p, int fd, struct mmsghdr *msgs,
                                     struct iovec *iovecs, int nsend) {
    /* A move that just fell back: the copies still waiting are older than
     * this batch, so they go first. */
    if (p->rot_lag_n) rot_lag_service(p, mono_us());
    send_batch_remote_plain(p, fd, msgs, iovecs, nsend);
    /* A port move: the same batch on the old port too, ROT_LAG_MS later,
     * until the new one answers. */
    if (atomic_load_explicit(&p->rot_dual, memory_order_relaxed)) {
        int old = atomic_load_explicit(&p->rot_old_fd, memory_order_acquire);
        if (old >= 0) {
            uint64_t now = mono_us();
            for (int i = 0; i < nsend; i++)
                rot_lag_put(p, old, iovecs[i].iov_base, (int)iovecs[i].iov_len, now);
        }
    }
}

/* ---- Sender thread (AWG_TX_C2S, AWG_TX_S2C) ----
 *
 * RouterOS forwards what a container hands to its veth on the core that made
 * the send: the router's whole way out (conntrack, mangle, filter, NAT, the
 * driver) runs in that core's backlog. A thread that reads, transforms and
 * sends therefore carries all of it on one core. A second thread that only
 * sends splits the work over two. Batches pass through a ring of slots in
 * order, and one sender keeps the packets in order too. The reader blocks only
 * when every slot is still waiting to go out. */
#define TX_SLOTS_MIN 2
#define TX_SLOTS_MAX 8

typedef struct {
    batch_in_t in;
    batch_out_t out;
    int n;                  /* packets in out; -1 stops the sender */
} tx_slot_t;

/* A second sender, batches alternating between two cores, doubles what the
 * router forwards (UDP upload 235 -> 285 Mbit/s on a hAP ax²), but the two
 * cores put batches out of order and TCP pays for it: 213 -> 200 up, 299 -> 240
 * down. So one sender. */
typedef struct {
    proxy_t *p;
    tx_slot_t *slots;
    int nslots;
    int cur;                /* the reader's slot */
    int tidx;               /* the sender's */
    int dir;                /* 0 c2s, 1 s2c */
    int cpu, rt;
    int min;                /* smaller batches go out from the reader while idle */
    sem_t sfree, sfull;
} txring_t;

static void *tx_thread(void *arg) {
    txring_t *r = (txring_t *)arg;
    proxy_t *p = r->p;
    const char *name = r->dir ? "s2c-tx" : "c2s-tx";
    set_thread_affinity(r->cpu, name);
    set_thread_rt(r->rt, name);
    for (;;) {
        while (sem_wait(&r->sfull) != 0) { }
        tx_slot_t *s = &r->slots[r->tidx];
        if (s->n < 0) break;
        if (r->dir) {
            int sent = 0;
            send_batch_gso(p, p->listen_fd, s->out.msgs, s->out.iovecs, s->n,
                           s->out.addrs, &sent, &p->st_s2c_gso_msgs, &p->st_s2c_gso_segs);
            stats_add_tx(&p->st_s2c_tx, &p->st_s2c_drop, s->n, sent);
        } else {
            int fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
            if (fd >= 0)
                send_batch_remote_plain(p, fd, s->out.msgs, s->out.iovecs, s->n);
            else
                stats_add_tx(&p->st_c2s_tx, &p->st_c2s_drop, s->n, 0);
        }
        r->tidx = r->tidx + 1 == r->nslots ? 0 : r->tidx + 1;
        sem_post(&r->sfree);
    }
    return NULL;
}

/* NULL when the direction has no sender thread: the reader then sends itself,
 * from the batch structures in proxy_t, as before. Client mode only. */
static txring_t *tx_start(proxy_t *p, int dir) {
    awg_config_t *cfg = p->cfg;
    if (cfg->tx_on[dir] <= 0 || cfg->mode != AWG_MODE_NORMAL) return NULL;
    int n = cfg->tx_slots;
    if (n < TX_SLOTS_MIN) n = TX_SLOTS_MIN;
    if (n > TX_SLOTS_MAX) n = TX_SLOTS_MAX;
    txring_t *r = calloc(1, sizeof(*r));
    tx_slot_t *s = calloc((size_t)n, sizeof(*s));
    if (!r || !s) {
        free(r);
        free(s);
        log_error("sender thread: out of memory, sending from the reader");
        return NULL;
    }
    r->p = p;
    r->slots = s;
    r->nslots = n;
    r->dir = dir;
    r->cpu = cfg->cpu_tx[dir];
    r->rt = thr_rt(cfg, 2);
    r->min = cfg->tx_min;
    for (int i = 0; i < n; i++) {
        if (dir) batch_setup(p, NULL, NULL, &s[i].in, &s[i].out);
        else batch_setup(p, &s[i].in, &s[i].out, NULL, NULL);
    }
    sem_init(&r->sfree, 0, (unsigned)(n - 1));   /* slot 0 is the reader's */
    sem_init(&r->sfull, 0, 0);
    if (pthread_create(&p->t_tx[dir], NULL, tx_thread, r) != 0) {
        sem_destroy(&r->sfree);
        sem_destroy(&r->sfull);
        free(s);
        free(r);
        log_error("sender thread: create failed, sending from the reader");
        return NULL;
    }
    atomic_store_explicit(&p->tx_up[dir], 1, memory_order_release);
    char nb[12];
    const char *parts[] = { dir ? "s2c" : "c2s", ": sender thread on, ",
                            u32_to_str(nb, (unsigned)n), " slots" };
    log_infon(parts, 4);
    return r;
}

/* Hand the current slot over and move to the next free one. */
static inline void tx_publish(txring_t *r, int n) {
    r->slots[r->cur].n = n;
    sem_post(&r->sfull);
    while (sem_wait(&r->sfree) != 0) { }
    r->cur = r->cur + 1 == r->nslots ? 0 : r->cur + 1;
}

/* Nothing handed over is still waiting or on its way out: a batch sent by the
 * reader itself now lands behind all of it. */
static inline int tx_idle(txring_t *r) {
    int v = 0;
    sem_getvalue(&r->sfree, &v);
    return v == r->nslots - 1;
}

/* A batch worth the handover. A small one (the ACKs of a download, a quiet
 * tunnel) costs the sender a wake-up for a few packets, so while the sender is
 * idle the reader sends it itself; under load batches are full and go through
 * the ring. */
static inline int tx_take(txring_t *r, int n) {
    return n >= r->min || !tx_idle(r);
}

/* Wait until everything handed over has gone out. Holding every free slot
 * means the sender is idle; the reader may then send itself, in order. */
static void tx_drain(txring_t *r) {
    for (int i = 1; i < r->nslots; i++)
        while (sem_wait(&r->sfree) != 0) { }
    for (int i = 1; i < r->nslots; i++)
        sem_post(&r->sfree);
}

static void tx_stop(proxy_t *p, txring_t *r) {
    if (!r) return;
    atomic_store_explicit(&p->tx_up[r->dir], 0, memory_order_release);
    r->slots[r->cur].n = -1;      /* after everything handed over before it */
    sem_post(&r->sfull);
    pthread_join(p->t_tx[r->dir], NULL);
    sem_destroy(&r->sfree);
    sem_destroy(&r->sfull);
    free(r->slots);
    free(r);
}

/* ---- Port rotation ----
 *
 * The move runs in the c2s thread, at the head of the batch that triggers it;
 * the s2c thread confirms it, and the main loop forwards what the old port
 * still receives, then closes it — or goes back when the new port never
 * answered. The socket stays the same: connect() just points it at another
 * port, and a server that redirects the band to one socket sees a new flow
 * from the same client (its conntrack quietly remaps the clash). */

/* What one direction has seen, for rot_window(). */
typedef struct {
    uint32_t busy;       /* last tick that carried more than ROT_QUIET_BYTES */
    uint32_t client;     /* c2s: last tick the client sent any transport */
    uint32_t cnt_tick;   /* tick bytes belongs to */
    uint32_t bytes;      /* carried so far in that tick */
} rot_seen_t;

/* Count a batch against the current tick. Returns 1 when the tick has just
 * turned busy; after that the rest of the tick is a compare. */
static inline int rot_seen_note(rot_seen_t *v, uint32_t t, uint32_t bytes) {
    if (t != v->cnt_tick) {
        v->cnt_tick = t;
        v->bytes = 0;
    }
    if (v->busy == t) return 0;
    v->bytes += bytes;
    if (v->bytes > ROT_QUIET_BYTES) {
        v->busy = t;
        return 1;
    }
    return 0;
}

static uint16_t rot_pick(proxy_t *p, uint16_t cur) {
    for (int t = 0; t < 4; t++) {
        uint16_t c = portset_pick(&p->remote_ports, &p->rng_c2s, cur);
        int bad = (c == cur);
        for (int i = 0; i < ROT_BAD_N && !bad; i++)
            bad = (p->rot_bad[i] == c);
        if (!bad) return c;
    }
    return cur;
}

/* Point the connected socket at port. Only under remote_mu. */
static int rot_connect(proxy_t *p, int fd, uint16_t port) {
    awg_addr_t a = p->remote;
    sa_set_port(&a.sa, port);
    if (connect(fd, (struct sockaddr *)&a.sa, a.len) < 0)
        return -1;
    p->remote = a;
    p->remote_port = port;
    return 0;
}

/* A second socket on the same local address and port, connected to the port
 * being left. The kernel hands each datagram to the socket whose peer matches
 * exactly, so this one gets only what still comes from there. -1 when it
 * cannot be had; the move goes ahead without it. Only under remote_mu. */
static int rot_keep_old(proxy_t *p, int fd) {
    struct sockaddr_storage local;
    socklen_t ll = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &ll) < 0) return -1;
    int h = create_udp_socket(local.ss_family, 0);
    if (h < 0) return -1;
    int one = 1;
    setsockopt(h, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (local.ss_family == AF_INET6)
        setsockopt(h, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    if (bind(h, (struct sockaddr *)&local, ll) < 0 ||
        connect(h, (struct sockaddr *)&p->remote.sa, p->remote.len) < 0) {
        close(h);
        return -1;
    }
    /* Under load a round trip of the download lands here: give it the receive
     * buffer the main socket has earned, not the kernel's 200 KB default. */
    set_socket_buffers(h, atomic_load_explicit(&p->rb_remote, memory_order_relaxed),
                       p->cfg->socket_buf);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = h };
    if (epoll_ctl(p->main_epfd, EPOLL_CTL_ADD, h, &ev) < 0) {
        close(h);
        return -1;
    }
    return h;
}

/* Re-point the socket at another port of the set. Returns 1 when it did.
 * Whenever the old port's socket can be had, every packet goes out on both
 * ports until the new one answers: the server keeps the copy that arrives
 * first, so a dead port costs nothing and a live one is taken at once. A soft
 * move (under load) cannot go without that socket, a quiet one can. */
static int rot_move(proxy_t *p, int fd, int soft) {
    /* A reconnect in progress owns the endpoint; the next batch will do. */
    if (pthread_mutex_trylock(&p->remote_mu) != 0) return 0;
    if (atomic_load_explicit(&p->remote_fd, memory_order_relaxed) != fd ||
        atomic_load_explicit(&p->remote_fd2, memory_order_relaxed) >= 0) {
        pthread_mutex_unlock(&p->remote_mu);
        return 0;
    }
    uint16_t from = p->remote_port, to = rot_pick(p, from);
    if (to == from) {
        pthread_mutex_unlock(&p->remote_mu);
        return 0;
    }
    int old = rot_keep_old(p, fd);
    if (soft && old < 0) {
        pthread_mutex_unlock(&p->remote_mu);
        return 0;
    }
    if (rot_connect(p, fd, to) < 0) {
        /* connect() fails before it rebinds, but say it plainly anyway. */
        if (old >= 0) close(old);
        rot_connect(p, fd, from);
        pthread_mutex_unlock(&p->remote_mu);
        return 0;
    }
    p->rot_from = from;
    p->rot_to = to;
    p->rot_t0_ms = mono_ms();
    /* A new path, as after a reconnect: amneziawg resets its trailer window
     * when the peer's endpoint changes, and so does this side. */
    atomic_store_explicit(&p->cfg->udp_window, AWG_DEFAULT_UDP_WINDOW,
                          memory_order_relaxed);
    atomic_store_explicit(&p->rot_twice, 0, memory_order_relaxed);
    atomic_store_explicit(&p->rot_refused, 0, memory_order_relaxed);
    atomic_store_explicit(&p->rot_won, 0, memory_order_relaxed);
    atomic_store_explicit(&p->rot_ans_ms, 0, memory_order_relaxed);
    p->rot_lag_n = 0;
    atomic_store_explicit(&p->rot_old_fd, old, memory_order_release);
    atomic_store_explicit(&p->rot_dual, old >= 0, memory_order_relaxed);
    atomic_store_explicit(&p->rot_state, ROT_PENDING, memory_order_release);
    pthread_mutex_unlock(&p->remote_mu);

    char tb[12];
    const char *parts[] = { soft ? "rotate: tunnel busy, moving to port "
                                 : "rotate: tunnel quiet, moving to port ",
                            u32_to_str(tb, to),
                            old >= 0 ? ", both ports carry until it answers"
                                     : " (old port not kept)" };
    log_infon(parts, 3);
    return 1;
}

/* c2s, at the head of a batch while the port is due and no move is under
 * way. Moves when the tunnel is quiet and the batch carries something the
 * server answers: that answer is what confirms the new port. Returns 1 when
 * the socket moved. */
static int rot_try(proxy_t *p, int fd, const rot_seen_t *v, const batch_in_t *rc,
                   int nrecv, int prefix) {
    uint32_t now = atomic_load_explicit(&p->tick, memory_order_relaxed);
    uint32_t busy = v->busy;
    uint32_t sb = atomic_load_explicit(&p->s2c_busy_tick, memory_order_relaxed);
    if ((int32_t)(sb - busy) > 0) busy = sb;
    /* Not quiet: only a tunnel that has waited long enough, on hardware that
     * allows it, moves anyway — softly, on both ports at once. */
    int soft = 0;
    if (now - busy <= p->rot.idle) {
        if (!p->rot_soft_on || !atomic_load_explicit(&p->rot_force, memory_order_relaxed))
            return 0;
        soft = 1;
        busy = now - p->rot.idle - 1;
    }
    int what = 0;
    for (int i = 0; i < nrecv && what != (ROT_PKT_USER | ROT_PKT_INIT); i++) {
        int n = (int)rc->msgs[i].msg_len;
        uint32_t h;
        if (n < 4) continue;
        memcpy(&h, rc->bufs[i] + prefix, 4);
        if (h == WG_TRANSPORT_DATA && n > WG_TRANSPORT_MIN) what |= ROT_PKT_USER;
        else if (h == WG_HANDSHAKE_INIT) what |= ROT_PKT_INIT;
    }
    if (!rot_window(&p->rot, now, busy, v->client, what) || !rot_move(p, fd, soft))
        return 0;
    /* The new flow opens the way a fresh connection does; an init brings its
     * own junk and I-packets. */
    if (!(what & ROT_PKT_INIT))
        send_junk_and_cps(p, fd);
    return 1;
}

/* s2c: something came in while a move is pending. The socket hears only the
 * new port now — the old one has its own socket — so that port works both
 * ways. */
static void rot_answered(proxy_t *p) {
    /* Before the state turns: the main loop counts the old port's grace from
     * here once it sees the move over. */
    atomic_store_explicit(&p->rot_ans_ms, (uint32_t)(mono_ms() - p->rot_t0_ms) | 1,
                          memory_order_relaxed);
    int expect = ROT_PENDING;
    if (!atomic_compare_exchange_strong_explicit(&p->rot_state, &expect, ROT_IDLE,
                                                 memory_order_acq_rel,
                                                 memory_order_relaxed))
        return;
    /* Before rot_dual drops: the c2s thread reads "over and won" as "drop the
     * copies still waiting", and "over" alone as "send them now". */
    atomic_store_explicit(&p->rot_won, 1, memory_order_relaxed);
    atomic_store_explicit(&p->rot_dual, 0, memory_order_release);
    atomic_store_explicit(&p->rot_due, 0, memory_order_relaxed);
    atomic_store_explicit(&p->rot_changed, 1, memory_order_relaxed);
    char tb[12], mb[12], nb[12];
    const char *parts[] = { "rotate: port ", u32_to_str(tb, p->rot_to), " answered, staying (",
        u32_to_str(mb, (uint32_t)(mono_ms() - p->rot_t0_ms)), " ms, ",
        u32_to_str(nb, atomic_load_explicit(&p->rot_twice, memory_order_relaxed)),
        " sent twice)" };
    log_infon(parts, 7);
}

/* Main loop, once a tick: fold in the traffic, take the threads' news, and
 * raise the flag when the port falls due. */
typedef struct {
    rot_sched_t s;
    uint32_t pv_c2s, pv_s2c;
    int due;
    uint32_t due_at;         /* tick the flag went up */
} rot_main_t;

static void rot_main_tick(proxy_t *p, rot_main_t *m, uint32_t now) {
    uint32_t bc = atomic_load_explicit(&p->rot_bytes_c2s, memory_order_relaxed);
    uint32_t bs = atomic_load_explicit(&p->rot_bytes_s2c, memory_order_relaxed);
    m->s.bytes += (uint64_t)(uint32_t)(bc - m->pv_c2s) + (uint32_t)(bs - m->pv_s2c);
    m->pv_c2s = bc;
    m->pv_s2c = bs;
    if (atomic_exchange_explicit(&p->rot_changed, 0, memory_order_relaxed)) {
        rot_sched_reset(&m->s, &p->rot, now, &p->rng);
        m->due = 0;
        atomic_store_explicit(&p->rot_force, 0, memory_order_relaxed);
    }
    if (atomic_exchange_explicit(&p->rot_failed, 0, memory_order_relaxed)) {
        m->due = 0;
        m->s.retry = now + p->rot.retry;
        atomic_store_explicit(&p->rot_force, 0, memory_order_relaxed);
    }
    if (m->due) {
        if (p->rot_soft_on && now - m->due_at >= p->rot.force &&
            !atomic_load_explicit(&p->rot_force, memory_order_relaxed)) {
            atomic_store_explicit(&p->rot_force, 1, memory_order_relaxed);
            char mb[12];
            const char *parts[] = { "rotate: no quiet spell for ",
                u32_to_str(mb, p->rot.force * 5), " s, moving under load" };
            log_infon(parts, 3);
        }
        return;
    }
    if (!rot_is_due(&p->rot, &m->s, now)) return;
    m->due = 1;
    m->due_at = now;
    atomic_store_explicit(&p->rot_due, 1, memory_order_relaxed);
    int by_vol = m->s.vol && m->s.bytes >= m->s.vol;
    char mb[12];
    const char *parts[] = { "rotate: port due (",
        by_vol ? u32_to_str(mb, (uint32_t)(m->s.bytes >> 20)) : "timer",
        by_vol ? " MB carried" : "", "), moving when the tunnel is quiet" };
    log_infon(parts, 4);
}

/* ---- c2s thread ---- */

/* Latch the address a batch came from as "the client". Returns 1 only when it
 * changed — normal mode uses that to re-pin its source port. A family other
 * than the socket's means the kernel never filled msg_name, so there is
 * nothing to latch. */
static int note_client_addr(proxy_t *p, const cliaddr_t *a) {
    if (a->sa.sa_family != p->listen_family) return 0;
    if (atomic_load_explicit(&p->has_client, memory_order_acquire) &&
        cliaddr_eq(&p->client_addr, a))
        return 0;
    p->client_addr = *a;
    atomic_store_explicit(&p->has_client, 1, memory_order_release);
    int v6 = (a->sa.sa_family == AF_INET6);
    char abuf[INET6_ADDRSTRLEN], pbuf[12];
    const char *parts[] = { "client: ", v6 ? "[" : "",
                            sa_str(&a->sa, abuf, sizeof(abuf)), v6 ? "]:" : ":",
                            u32_to_str(pbuf, ntohs(cliaddr_port(a))) };
    log_infon(parts, 5);
    return 1;
}

/* Server mode: a client spoke from a new address and its session followed.
 * The first move is said at info, as the proof that following works; later
 * ones go to debug, so a client whose NAT keeps rebinding cannot flood the
 * log. */
static void log_client_moved(const cliaddr_t *a, int *said) {
    int first = !(*said)++;
    if (!first && g_log_level < LOG_DEBUG) return;
    int v6 = (a->sa.sa_family == AF_INET6);
    char abuf[INET6_ADDRSTRLEN], pbuf[12];
    const char *parts[] = { "c2s: server: client moved to ", v6 ? "[" : "",
                            sa_str(&a->sa, abuf, sizeof(abuf)), v6 ? "]:" : ":",
                            u32_to_str(pbuf, ntohs(cliaddr_port(a))),
                            ", replies follow it" };
    if (first) log_infon(parts, 6);
    else log_debugn(parts, 6);
}

/* ---- c2s: normal mode ---- */

__attribute__((hot))
static void *c2s_thread_normal(void *arg) {
    proxy_t *p = (proxy_t *)arg;
    awg_config_t *cfg = p->cfg;
    set_thread_affinity(cfg->cpu_c2s, "c2s");
    set_thread_rt(thr_rt(cfg, 0), "c2s");
    const int prefix = p->c2s_headroom;
    int prev_nrecv = BATCH_SIZE;
    int gro_no_coalesce = 0;
    /* Об откате говорим один раз за жизнь потока. На veth склейка не работает
       никогда, а пауза между попытками удваивается, поэтому без этого флага в
       журнал ровным ручейком капает одно и то же сообщение. */
    int gro_said = 0;
    int gro_pend_off = 0, gro_pend_total = 0, gro_pend_seg = 0;
    int gro_rearm_in = 0, gro_rearm_gap = GRO_REARM_MIN;
    /* Port rotation: what this direction has seen. Off, it is never touched. */
    const int rot_on = p->rot_on;
    rot_seen_t rot_seen = { 0, 0, 0, 0 };
    int wg_watching = cfg->wg_core_watch;
    wg_watch_t wg_watch = { 0, 0, -1, 0 };
    /* With a sender thread every batch is read into a slot of its ring. */
    txring_t *tx = tx_start(p, 0);
    batch_in_t *rc = tx ? &tx->slots[0].in : &p->recv_c2s;
    batch_out_t *sc = tx ? &tx->slots[0].out : &p->send_c2s;

    while (!atomic_load_explicit(&p->stopped, memory_order_relaxed)) {
        int nrecv;

        /* A move's copies for the old port are waiting: sleep only until the
         * next one is due. One predicted branch otherwise. */
        if (p->rot_lag_n) {
            int w = rot_lag_service(p, mono_us());
            if (w >= 0 && gro_pend_off >= gro_pend_total) {
                struct pollfd pf = { .fd = p->listen_fd, .events = POLLIN };
                if (poll(&pf, 1, w) <= 0) continue;
            }
        }

        if (p->gro_enabled_c2s) {
            ssize_t total;
            int seg_size;

            /* A 64 KiB read can hold more segments than one batch (the kernel
             * coalesces up to UDP_GRO_CNT_MAX = 64), so the remainder is kept
             * and drained on the next turn instead of being dropped. */
            if (gro_pend_off < gro_pend_total) {
                total = gro_pend_total;
                seg_size = gro_pend_seg;
            } else {
                p->gro_hdr_c2s.msg_controllen = sizeof(p->gro_cmsg_c2s);
                p->gro_hdr_c2s.msg_flags = 0;
                p->gro_hdr_c2s.msg_namelen = p->cli_len;

                total = spin_recvmsg(p, p->listen_fd, &p->gro_hdr_c2s);
                if (total <= 0) {
                    if (atomic_load_explicit(&p->stopped, memory_order_relaxed)) break;
                    continue;
                }
                seg_size = gro_seg_size(&p->gro_hdr_c2s);
                gro_pend_off = 0;
                gro_pend_total = 0;
            }

            /* Copy source address for client detection below */
            rc->addrs[0] = p->gro_addr_c2s;
            nrecv = 0;

            if (seg_size > 0 && total > seg_size) {
                int off = gro_pend_off;
                for (; off < total && nrecv < BATCH_SIZE; off += seg_size) {
                    int plen = (off + seg_size <= total) ? seg_size : (int)(total - off);
                    if (plen > BUF_SIZE) {
                        /* Cannot split a segment this large; give up on GRO
                         * rather than silently blackhole the direction. */
                        log_info("c2s: GRO segment larger than the packet buffer, disabling GRO");
                        p->gro_enabled_c2s = 0;
                        disable_gro(p->listen_fd);
                        nrecv = 0;
                        break;
                    }
                    memcpy(rc->bufs[nrecv] + prefix, p->gro_buf_c2s + off, plen);
                    rc->msgs[nrecv].msg_len = plen;
                    nrecv++;
                }
                if (nrecv > 0) gro_no_coalesce = 0;
                if (off < total) {
                    gro_pend_off = off;
                    gro_pend_total = (int)total;
                    gro_pend_seg = seg_size;
                } else {
                    gro_pend_off = gro_pend_total = 0;
                }
                if (nrecv == 0) continue;
            } else {
                if (++gro_no_coalesce >= 8) {
                    p->gro_enabled_c2s = 0;
                    disable_gro(p->listen_fd);
                    gro_rearm_in = gro_rearm_gap;
                    if (!gro_said++)
                        log_info("c2s: GRO not coalescing, falling back to recvmmsg");
                }
                if (total > BUF_SIZE) {
                    log_debug("c2s: dropping oversized GRO datagram");
                    continue;
                }
                memcpy(rc->bufs[0] + prefix, p->gro_buf_c2s, (int)total);
                rc->msgs[0].msg_len = (unsigned int)total;
                nrecv = 1;
            }
        } else {
            /* recvmmsg path */
            if (gro_rearm_in > 0 && --gro_rearm_in == 0 && !cfg->no_gro &&
                enable_gro(p->listen_fd)) {
                p->gro_enabled_c2s = 1;
                gro_no_coalesce = 0;
                if (gro_rearm_gap < GRO_REARM_MAX) gro_rearm_gap *= 2;
                log_debug("c2s: retrying UDP GRO");
                continue;
            }
            for (int i = 0; i < prev_nrecv; i++)
                rc->iovecs[i].iov_len = BUF_SIZE;
            rc->msgs[0].msg_hdr.msg_namelen = p->cli_len;

            nrecv = spin_recvmmsg(p, p->listen_fd, rc->msgs, BATCH_SIZE);
            if (nrecv <= 0) {
                if (atomic_load_explicit(&p->stopped, memory_order_relaxed)) break;
                continue;
            }
            nrecv = batch_ripen(p, p->listen_fd, rc->msgs, nrecv);
            prev_nrecv = nrecv;
        }

        atomic_store_explicit(&p->last_active, 1, memory_order_relaxed);
        stats_add_rx(&p->st_c2s_rx, nrecv);

        if (__builtin_expect(wg_watching, 0)) {
            uint32_t t;
            memcpy(&t, rc->bufs[0] + prefix, 4);
            if (t == WG_TRANSPORT_DATA)
                wg_watching = wg_core_watch_step(p, &wg_watch, &rc->addrs[0]);
        }

        /* Check client address from first packet */
        if (note_client_addr(p, &rc->addrs[0]) && p->auto_src_port) {
            int cp = ntohs(cliaddr_port(&rc->addrs[0]));
            if (p->local_port != cp) {
                p->local_port = cp;
                char pb2[12];
                log_info2("src port: auto, reconnecting port=",
                          u32_to_str(pb2, cp));
                atomic_store_explicit(&p->reconnect_needed, 1, memory_order_relaxed);
            }
        }

        int remote_fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
        if (remote_fd < 0) continue;

        /* A due port moves before this batch goes out, so the batch is what
         * carries the server over. Three relaxed loads while not due. */
        int due = rot_on && atomic_load_explicit(&p->rot_due, memory_order_relaxed) &&
                  atomic_load_explicit(&p->rot_state, memory_order_relaxed) == ROT_IDLE &&
                  atomic_load_explicit(&p->rot_old_fd, memory_order_relaxed) < 0;
        /* The sender thread only ever sends plain data on the current port. A
         * port move, its doubled sends and anything that is not data wait until
         * it has sent everything before them, then go out from here, as
         * without it: the rotation state stays this thread's alone. */
        int sync = !tx;
        if (tx && (due || p->rot_lag_n || atomic_load_explicit(&p->rot_dual, memory_order_relaxed))) {
            tx_drain(tx);
            sync = 1;
        }
        if (due)
            rot_try(p, remote_fd, &rot_seen, rc, nrecv, prefix);

        /* Build sendmmsg batch. Both flags are hoisted out of the loop, so a
         * v2 config pays one predicted branch per packet and no ChaCha20. */
        int nsend = 0;
        const int s4 = cfg->s4;
        const int hp = cfg->hp_on;
        int xport = 0;
        uint32_t bytes = 0;

        for (int i = 0; i < nrecv; i++) {
            int n = (int)rc->msgs[i].msg_len;
            if (n <= 0) continue;

            uint8_t *data = rc->bufs[i] + prefix;

            /* Transport data fast-path */
            if (n >= WG_TRANSPORT_MIN) {
                uint32_t h;
                memcpy(&h, data, 4);
                if (h == WG_TRANSPORT_DATA) {
                    if (!cfg->h4_noop) {
                        uint32_t h4 = pick_h4(p);
                        memcpy(data, &h4, 4);
                    }
                    uint8_t *base = data;
                    int total = n;
                    if (s4 > 0) {
                        base = data - s4;
                        fastrand_fill(&p->rng_c2s, base, (size_t)s4);
                        total = s4 + n;
                    }
                    if (hp)
                        chacha20_xor(cfg->hp_key, base, data, AWG_HP_TRANSPORT_HDR);
                    awg_window_note(cfg, total);
                    sc->iovecs[nsend].iov_base = base;
                    sc->iovecs[nsend].iov_len = total;
                    nsend++;
                    xport = 1;
                    bytes += (uint32_t)total;
                    if (!atomic_exchange_explicit(&p->fe_transport_c2s, 1, memory_order_relaxed))
                        log_info("c2s: first transport packet to remote");
                    continue;
                }
            }

            /* Handshake slow path: flush batch first */
            if (!sync) {
                tx_drain(tx);
                sync = 1;
            }
            if (nsend > 0) {
                send_batch_remote(p, remote_fd, sc->msgs,
                                  sc->iovecs, nsend);
                nsend = 0;
            }

            /* Detect WG handshake init from client */
            if (n >= 4) {
                uint32_t hin;
                memcpy(&hin, data, 4);
                if (hin == WG_HANDSHAKE_INIT) {
                    /* Every init, not just the first: this is what tells the
                     * watchdog the tunnel is trying to come up rather than
                     * merely sitting idle. */
                    if (n >= 8) {
                        uint32_t sidx;
                        memcpy(&sidx, data + 4, 4);
                        init_idx_note(p, sidx);
                    }
                    atomic_store_explicit(&p->client_init, 1, memory_order_relaxed);
                    if (!atomic_exchange_explicit(&p->fe_init_seen, 1, memory_order_relaxed)) {
                        char nb[12];
                        const char *parts[] = { "c2s: WG handshake init received from client (size=",
                                                u32_to_str(nb, n), ")" };
                        log_infon(parts, 3);
                    }
                }
            }

            int out_len, sendJunk;
            uint8_t *out = transform_outbound(rc->bufs[i], prefix, n,
                                               cfg, fastrand_u64(&p->rng_c2s),
                                               &out_len, &sendJunk);
            if (!out) {
                log_debug("c2s: cookie reply dropped (AWG_DISABLE_COOKIES)");
                continue;
            }

            if (sendJunk) {
                log_debug("c2s: handshake init, sending junk");
                send_junk_and_cps(p, remote_fd);
                /* The handshake init is the packet a server actually answers,
                 * so it is the one worth replaying on the other family. */
                he_stash(p, out, out_len, 1);
                if (send_packet(remote_fd, out, out_len) < 0)
                    note_remote_send_err(p, errno);
                if (atomic_load_explicit(&p->rot_dual, memory_order_relaxed)) {
                    int old = atomic_load_explicit(&p->rot_old_fd, memory_order_acquire);
                    if (old >= 0) rot_lag_put(p, old, out, out_len, mono_us());
                }
                if (!atomic_exchange_explicit(&p->fe_init_sent, 1, memory_order_relaxed)) {
                    char nb[12];
                    const char *parts[] = { "c2s: AWG handshake init forwarded to remote (size=",
                                            u32_to_str(nb, out_len), ")" };
                    log_infon(parts, 3);
                }
                continue;
            }

            /* Non-junk handshake */
            sc->iovecs[nsend].iov_base = out;
            sc->iovecs[nsend].iov_len = out_len;
            nsend++;
        }

        if (nsend > 0 && !sync && tx_take(tx, nsend)) {
            tx_publish(tx, nsend);
            rc = &tx->slots[tx->cur].in;
            sc = &tx->slots[tx->cur].out;
            prev_nrecv = BATCH_SIZE;
        } else if (nsend > 0) {
            send_batch_remote(p, remote_fd, sc->msgs,
                              sc->iovecs, nsend);
        }
        if (rot_on && xport) {
            uint32_t t = atomic_load_explicit(&p->tick, memory_order_relaxed);
            rot_seen.client = t;
            rot_seen_note(&rot_seen, t, bytes);
            atomic_store_explicit(&p->rot_bytes_c2s,
                atomic_load_explicit(&p->rot_bytes_c2s, memory_order_relaxed) + bytes,
                memory_order_relaxed);
        }
    }

    tx_stop(p, tx);
    return NULL;
}

/* ---- c2s: reverse/server mode (AWG→WG inbound) ---- */

__attribute__((hot))
static void *c2s_thread_reverse(void *arg) {
    proxy_t *p = (proxy_t *)arg;
    awg_config_t *cfg = p->cfg;
    int server_mode = (cfg->mode == AWG_MODE_SERVER);
    /* Set up before the threads start and never changed: off is one test per datagram. */
    proxy_t *const fbp = (server_mode && p->fb) ? p : NULL;
    set_thread_affinity(cfg->cpu_c2s, "c2s");
    set_thread_rt(cfg->rt_prio, "c2s");
    int prev_nrecv = BATCH_SIZE;
    int moved_said = 0;

    while (!atomic_load_explicit(&p->stopped, memory_order_relaxed)) {
        for (int i = 0; i < prev_nrecv; i++) {
            p->recv_c2s.iovecs[i].iov_len = BUF_SIZE;
            p->recv_c2s.msgs[i].msg_hdr.msg_namelen = p->cli_len;
        }

        int nrecv = spin_recvmmsg(p, p->listen_fd, p->recv_c2s.msgs, BATCH_SIZE);
        if (nrecv <= 0) {
            if (atomic_load_explicit(&p->stopped, memory_order_relaxed)) break;
            continue;
        }
        prev_nrecv = nrecv;

        atomic_store_explicit(&p->last_active, 1, memory_order_relaxed);
        stats_add_rx(&p->st_c2s_rx, nrecv);

        /* In reverse (1:1) mode, track single client */
        if (!server_mode)
            note_client_addr(p, &p->recv_c2s.addrs[0]);

        int remote_fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
        /* With a fallback the strangers in this batch are still served while
         * the WireGuard leg reconnects. */
        if (remote_fd < 0 && !fbp) continue;

        /* Transform inbound (AWG→WG) and forward to WG server */
        int nsend = 0;
        const int multi = (cfg->profile_count > 1);
        /* The source last found to hold a session, for this batch. AF_UNSPEC
         * matches nothing: cliaddr_eq() compares the family first. */
        cliaddr_t last_client;
        last_client.sa.sa_family = AF_UNSPEC;

        for (int i = 0; i < nrecv; i++) {
            int n = (int)p->recv_c2s.msgs[i].msg_len;
            if (n <= 0) continue;

            uint8_t *pkt = p->recv_c2s.bufs[i];

            /* Whose is it? A source with a live session keeps today's handling
             * whatever it sends, decoys and junk included, and costs one
             * comparison with the source before it. Any other source is a
             * client only while it speaks AmneziaWG: the rest is a stranger's
             * and leaves for the fallback, untouched. */
            if (fbp) {
                const cliaddr_t *from = &p->recv_c2s.addrs[i];
                if (!cliaddr_eq(from, &last_client)) {
                    if (fb_known(p, from)) {
                        last_client = *from;
                    } else if (!fb_ours(p, pkt, n)) {
                        if (!(p->recv_c2s.msgs[i].msg_hdr.msg_flags & MSG_TRUNC))
                            fb_relay(p, from, pkt, n);
                        continue;
                    }
                }
                if (remote_fd < 0) continue;
            }
            /* Server mode with a chain: each client keeps its own profile, so
             * clients on different AWG versions never override each other. */
            int prof = (multi && server_mode) ? profile_for_addr(p, &p->recv_c2s.addrs[i])
                                             : cfg->active_profile;
            const awg_profile_t *pr = &cfg->profiles[prof];
            const int s4 = pr->s4;
            awg_hp_ks_t ks = { .valid = 0 };

            /* Transport fast-path: strip S4 prefix, restore type */
            if (n >= s4 + WG_TRANSPORT_MIN) {
                if (!pr->transport_size_ambiguous ||
                    (n != pr->init_total && n != pr->resp_total && n != pr->cookie_total)) {
                    uint32_t h, mask = 0;
                    memcpy(&h, pkt + s4, 4);
                    const uint8_t *kstream = NULL;
                    if (pr->hp_on) {
                        kstream = hp_recv_ks(cfg, pkt, &ks);
                        memcpy(&mask, kstream, 4);
                        h ^= mask;
                    }
                    if (hrange_contains(&pr->h4, h) &&
                        !(pr->rt && awg_rt_proved_handshake(cfg, pr, pkt, n, mask))) {
                        if (kstream)
                            chacha20_xor_ks(pkt + s4, kstream, AWG_HP_TRANSPORT_HDR);
                        uint32_t wt = WG_TRANSPORT_DATA;
                        memcpy(pkt + s4, &wt, 4);
                        awg_window_note(cfg, n);

                        /* Server mode: the transport names its session by
                         * our WireGuard's index. A session still aimed at
                         * another address means the client moved — follow it
                         * now instead of at its next handshake. The counter
                         * (little-endian on the wire and on every target) is
                         * what tells a move from a late duplicate. */
                        if (server_mode &&
                            p->recv_c2s.addrs[i].sa.sa_family == p->listen_family) {
                            uint32_t sidx;
                            uint64_t ctr;
                            memcpy(&sidx, pkt + s4 + 4, 4);
                            memcpy(&ctr, pkt + s4 + 8, 8);
                            session_entry_t *moved =
                                session_follow_client(p, sidx, &p->recv_c2s.addrs[i], ctr);
                            if (moved) {
                                log_client_moved(&p->recv_c2s.addrs[i], &moved_said);
                                if (fbp) fb_known_note(p, &p->recv_c2s.addrs[i], moved);
                            } else if (fbp && !cliaddr_eq(&p->recv_c2s.addrs[i], &last_client)) {
                                /* Ours without being known: a copy of the
                                 * client's initiation moved its session here
                                 * (Happy Eyeballs on a hub with both address
                                 * families), and the copy did not make it a
                                 * client. Its own transport does. */
                                fb_known_note_session(p, &p->recv_c2s.addrs[i], sidx);
                            }
                        }

                        p->send_c2s.iovecs[nsend].iov_base = pkt + s4;
                        p->send_c2s.iovecs[nsend].iov_len = n - s4;
                        nsend++;
                        continue;
                    }
                }
            }

            /* Handshake slow path: flush batch first */
            if (nsend > 0) {
                send_batch_remote(p, remote_fd, p->send_c2s.msgs,
                                  p->send_c2s.iovecs, nsend);
                nsend = 0;
            }

            int out_len;
            uint8_t *out = transform_inbound_profile(pkt, n, cfg, pr, &ks, 0, &out_len);
            if (!out && multi) {
                /* Backward compat: the peer may be on another stage of the
                 * chain (an old v1/v2 site talking to a v3 config). Walk the
                 * chain; if something decodes, adopt that stage. The header
                 * protection keystream is shared — ChaCha20 runs once. */
                for (int k = 0; k < cfg->profile_count; k++) {
                    if (k == prof) continue;
                    out = transform_inbound_profile(pkt, n, cfg, &cfg->profiles[k],
                                                    &ks, 0, &out_len);
                    if (!out) continue;
                    prof = k;
                    pr = &cfg->profiles[k];
                    if (server_mode) {
                        profile_remember(p, &p->recv_c2s.addrs[i], k);
                        log_debug("c2s: server: client adopted another profile stage");
                    } else {
                        switch_profile(p, k);
                        log_info("c2s: peer uses a different profile stage, switched");
                    }
                    break;
                }
            }
            if (!out) continue; /* junk packet, drop */

            /* Server mode: record sender_index from init/response for routing */
            if (server_mode && p->recv_c2s.addrs[i].sa.sa_family == p->listen_family) {
                uint32_t msg_type;
                memcpy(&msg_type, out, 4);
                if ((msg_type == WG_HANDSHAKE_INIT && out_len == WG_INIT_SIZE) ||
                    (msg_type == WG_HANDSHAKE_RESPONSE && out_len == WG_RESP_SIZE)) {
                    uint32_t sender_idx;
                    memcpy(&sender_idx, out + 4, 4);
                    session_entry_t *e = session_put_prof(p, sender_idx,
                                                          &p->recv_c2s.addrs[i], prof);
                    /* The client answering a handshake our WireGuard started:
                     * our index is its receiver field. */
                    if (msg_type == WG_HANDSHAKE_RESPONSE) {
                        uint32_t sidx;
                        memcpy(&sidx, out + 8, 4);
                        session_set_server_index(p, e, sidx);
                    }
                    if (multi) profile_remember(p, &p->recv_c2s.addrs[i], prof);
                    /* A byte-exact copy of an accepted initiation is not a
                     * client's, however it got here (fb_ours lets one through
                     * only as the client's own replay on its other address
                     * family, while WireGuard has not answered): it does not
                     * make its source a client, and is remembered once. */
                    if (fbp && (msg_type != WG_HANDSHAKE_INIT ||
                                fb_init_note(p, out + 116, sender_idx)))
                        fb_known_note(p, &p->recv_c2s.addrs[i], e);
                    log_debug("c2s: server: recorded handshake sender_index");
                }
            }

            p->send_c2s.iovecs[nsend].iov_base = out;
            p->send_c2s.iovecs[nsend].iov_len = out_len;
            nsend++;
        }

        if (nsend > 0) {
            send_batch_remote(p, remote_fd, p->send_c2s.msgs,
                              p->send_c2s.iovecs, nsend);
        }
        if (fbp) fb_kick(p);
    }

    return NULL;
}

static void *c2s_thread(void *arg) {
    proxy_t *p = (proxy_t *)arg;
    if (p->cfg->mode != AWG_MODE_NORMAL)
        return c2s_thread_reverse(arg);
    return c2s_thread_normal(arg);
}

/* ---- s2c thread ---- */

/* ---- s2c packet processing: normal mode (AWG→WG inbound) ---- */

__attribute__((hot))
static inline int process_s2c_pkt_normal(proxy_t *p, uint8_t *pkt, int n,
                                          struct iovec *send_iovecs,
                                          cliaddr_t *send_addrs,
                                          int *nsend) {
    awg_config_t *cfg = p->cfg;
    int s4 = cfg->s4;
    awg_hp_ks_t ks = { .valid = 0 };

    /* Transport fast-path with precomputed ambiguity check */
    if (n >= s4 + WG_TRANSPORT_MIN) {
        if (!cfg->transport_size_ambiguous ||
            (n != cfg->init_total && n != cfg->resp_total && n != cfg->cookie_total)) {
            uint32_t h, mask = 0;
            memcpy(&h, pkt + s4, 4);
            const uint8_t *kstream = NULL;
            if (cfg->hp_on) {
                kstream = hp_recv_ks(cfg, pkt, &ks);
                memcpy(&mask, kstream, 4);
                h ^= mask;
            }
            if (hrange_contains(&cfg->h4, h) &&
                !(cfg->rt && (awg_rt_proved_handshake(cfg, config_active_profile(cfg), pkt, n, mask) ||
                              response_names_init(p, config_active_profile(cfg), pkt, n, &ks)))) {
                if (kstream)
                    chacha20_xor_ks(pkt + s4, kstream, AWG_HP_TRANSPORT_HDR);
                uint32_t wt = WG_TRANSPORT_DATA;
                memcpy(pkt + s4, &wt, 4);
                awg_window_note(cfg, n);
                int idx = *nsend;
                send_iovecs[idx].iov_base = pkt + s4;
                send_iovecs[idx].iov_len = n - s4;
                send_addrs[idx] = p->client_addr;
                (*nsend)++;
                if (!atomic_exchange_explicit(&p->fe_transport_s2c, 1, memory_order_relaxed))
                    log_info("s2c: first transport packet to client");
                return 1;
            }
        }
    }

    /* Slow path: handshake or unknown */
    const awg_profile_t *pr = config_active_profile(cfg);
    /* Only the server we dialled can make a response whose MAC1 verifies, and
     * the transform below rewrites that MAC1: so it is checked first. */
    const int proved = awg_response_proved(cfg, pr, pkt, n, &ks);
    /* A hub that cannot make the MAC1 verify for this client still answers
     * with a response that names the client's initiation; that settles what the
     * datagram is before the lookalikes (a cookie reply, transport data) that
     * wide H ranges with trailers make of a third of such responses. */
    const int named = !proved && response_names_init(p, pr, pkt, n, &ks);
    int out_len;
    uint8_t *out = transform_inbound_profile(pkt, n, cfg, pr, &ks, proved || named, &out_len);
    if (!out) {
        log_debug("s2c: junk packet dropped");
        return 0;
    }

    /* Identify handshake type for diagnostics. A data packet whose size happens
     * to equal a handshake size also lands here; it is not a handshake and
     * used to be logged as "type=unknown" many times a second (#82). */
    uint32_t mtype = 0;
    if (out_len >= 4) memcpy(&mtype, out, 4);
    if (g_log_level >= LOG_DEBUG && mtype != WG_TRANSPORT_DATA) {
        const char *type_str = "unknown";
        if (mtype == WG_HANDSHAKE_INIT) type_str = "init";
        else if (mtype == WG_HANDSHAKE_RESPONSE) type_str = "resp";
        else if (mtype == WG_COOKIE_REPLY) type_str = "cookie";
        char nb[12];
        const char *parts[] = { "s2c: handshake type=", type_str, " size=", u32_to_str(nb, out_len) };
        log_debugn(parts, 4);
    }
    /* The answer to our initiation, for the watchdogs: a response that names
     * one of the client's recent initiations (its index is spent), or whose MAC1
     * verifies with AWG_CLIENT_PUB. Nothing else that parses as a response is
     * taken for one. */
    if (mtype == WG_HANDSHAKE_RESPONSE && response_answers_init(p, proved, out, out_len))
        atomic_store_explicit(&p->last_remote_resp, 1, memory_order_relaxed);
    if (mtype == WG_HANDSHAKE_RESPONSE &&
        !atomic_exchange_explicit(&p->fe_resp_received, 1, memory_order_relaxed)) {
        char nb[12];
        const char *parts[] = { "s2c: AWG handshake response received from remote, transformed to WG (size=",
                                u32_to_str(nb, out_len), ")" };
        log_infon(parts, 3);
    }

    int idx = *nsend;
    send_iovecs[idx].iov_base = out;
    send_iovecs[idx].iov_len = out_len;
    send_addrs[idx] = p->client_addr;
    (*nsend)++;
    if (mtype == WG_HANDSHAKE_RESPONSE &&
        !atomic_exchange_explicit(&p->fe_resp_sent, 1, memory_order_relaxed))
        log_info("s2c: WG handshake response delivered to client");
    return 1;
}

/* ---- s2c packet processing: reverse/server mode (WG→AWG outbound) ---- */

__attribute__((hot))
static inline int process_s2c_pkt_reverse(proxy_t *p, uint8_t *base, uint8_t *pkt,
                                           int n, int prefix,
                                           struct iovec *send_iovecs,
                                           cliaddr_t *send_addrs,
                                           int *nsend) {
    awg_config_t *cfg = p->cfg;
    int server_mode = (cfg->mode == AWG_MODE_SERVER);

    /* Determine destination address */
    cliaddr_t *dest_addr = NULL;
    session_entry_t *dest_entry = NULL;
    uint32_t msg_type = 0;
    const uint8_t *out_mac1key = NULL;
    int init_peer = -1;
    if (server_mode) {
        /* Look up by receiver_index based on packet type */
        if (n < 4) return 0;
        memcpy(&msg_type, pkt, 4);

        if (msg_type == WG_TRANSPORT_DATA && n >= WG_TRANSPORT_MIN) {
            /* receiver_index at bytes 4-7 */
            uint32_t recv_idx;
            memcpy(&recv_idx, pkt + 4, 4);
            dest_entry = session_get_entry(p, recv_idx);
        } else if (msg_type == WG_HANDSHAKE_RESPONSE && n == WG_RESP_SIZE) {
            /* receiver_index at bytes 8-11. Our own index at 4-7 is what the
             * client's transport carries from now on — keep it, it is how the
             * session is found again once the client moves. */
            uint32_t recv_idx, sidx;
            memcpy(&recv_idx, pkt + 8, 4);
            memcpy(&sidx, pkt + 4, 4);
            dest_entry = session_get_entry(p, recv_idx);
            session_set_server_index(p, dest_entry, sidx);
        } else if (msg_type == WG_COOKIE_REPLY && n == WG_COOKIE_SIZE) {
            /* receiver_index at bytes 4-7 */
            uint32_t recv_idx;
            memcpy(&recv_idx, pkt + 4, 4);
            dest_entry = session_get_entry(p, recv_idx);
        } else if (msg_type == WG_HANDSHAKE_INIT && n == WG_INIT_SIZE) {
            /* The response, or the cookie reply, that answers this init
             * carries its sender index: with AWG_FALLBACK it is how a client
             * that moved is told from a stranger. */
            if (p->fb) {
                uint32_t init_idx;
                memcpy(&init_idx, pkt + 4, 4);
                fb_note_server_init(p, init_idx);
            }
            /* Server-initiated handshake: no receiver_index to look up. Its
             * MAC1 is keyed on the client's static key, so the peer list names
             * the target — the sole-client fallback below only ever worked for
             * a hub with exactly one client. */
            init_peer = config_server_resolve_peer_for_init(cfg, pkt, n);
            if (init_peer >= 0) {
                dest_entry = session_find_by_peer(p, init_peer);
                if (dest_entry)
                    log_debug("s2c: server: init routed by MAC1 to its peer");
            }
            if (!dest_entry) {
                dest_entry = session_find_sole_entry(p);
                if (dest_entry)
                    log_debug("s2c: server: init routed to sole client");
            }
        }
        if (!dest_entry) {
            log_debug("s2c: server: no session for packet, dropping");
            return 0;
        }
        dest_addr = &dest_entry->addr;
    } else {
        /* reverse 1:1: use single client_addr */
        if (!atomic_load_explicit(&p->has_client, memory_order_acquire)) return 0;
        dest_addr = &p->client_addr;
    }

    /* The reply must go out in the profile this client speaks. */
    int prof = cfg->active_profile;
    if (server_mode && cfg->profile_count > 1)
        prof = atomic_load_explicit(&dest_entry->prof, memory_order_relaxed);
    const awg_profile_t *pr = &cfg->profiles[prof];

    /* Transport fast-path */
    if (n >= WG_TRANSPORT_MIN) {
        uint32_t h;
        memcpy(&h, pkt, 4);
        if (h == WG_TRANSPORT_DATA) {
            if (!pr->h4_noop) {
                uint32_t h4 = pick_h4_prof(p, prof);
                memcpy(pkt, &h4, 4);
            }
            uint8_t *out = pkt;
            int total = n;
            if (pr->s4 > 0 && prefix >= pr->s4) {
                out = pkt - pr->s4;
                fastrand_fill(&p->rng_s2c, out, (size_t)pr->s4);
                total = pr->s4 + n;
                if (pr->hp_on)
                    chacha20_xor(cfg->hp_key, out, pkt, AWG_HP_TRANSPORT_HDR);
            }
            awg_window_note(cfg, total);
            int idx = *nsend;
            send_iovecs[idx].iov_base = out;
            send_iovecs[idx].iov_len = total;
            send_addrs[idx] = *dest_addr;
            (*nsend)++;
            return 1;
        }
    }

    /* Handshake slow path */
    if (server_mode) {
        /* A MAC1-resolved init already knows its peer, and knowing it here is
         * what lets the outgoing MAC1 be recomputed under the right key. */
        if (init_peer >= 0)
            session_set_peer_slot(dest_entry, init_peer);

        int peer_slot = session_get_peer_slot(dest_entry);
        if (peer_slot >= 0 && peer_slot < cfg->server_peer_count)
            out_mac1key = cfg->server_peer_mac1keys[peer_slot];

        if (msg_type == WG_HANDSHAKE_RESPONSE && n == WG_RESP_SIZE && !out_mac1key) {
            int resolved_peer = config_server_resolve_peer_for_response(cfg, pkt, n);
            if (resolved_peer >= 0) {
                session_set_peer_slot(dest_entry, resolved_peer);
                out_mac1key = cfg->server_peer_mac1keys[resolved_peer];
                peer_slot = resolved_peer;
            }
        }

        /* Every handshake is a fresh statement of where this peer lives, so it
         * is the moment to retire whatever it left at previous addresses. */
        if (peer_slot >= 0)
            session_drop_moved_peer(p, peer_slot, dest_addr);
    }

    int out_len, sendJunk;
    uint8_t *out = transform_outbound_profile(base, prefix, n, cfg, pr,
                                              out_mac1key,
                                              fastrand_u64(&p->rng_s2c),
                                              &out_len, &sendJunk);
    if (!out) {
        log_debug("s2c: cookie reply dropped (AWG_DISABLE_COOKIES)");
        return 0;
    }

    if (sendJunk) {
        log_debug("s2c: reverse: handshake init, sending junk");
        send_junk_and_cps_to(p, p->listen_fd, dest_addr);
        send_packet_to(p->listen_fd, out, out_len, dest_addr);
        return 1;
    }

    int idx = *nsend;
    send_iovecs[idx].iov_base = out;
    send_iovecs[idx].iov_len = out_len;
    send_addrs[idx] = *dest_addr;
    (*nsend)++;
    return 1;
}

static int do_reconnect_locked(proxy_t *p) {
    int old_fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
    if (old_fd >= 0) {
        close(old_fd);
        atomic_store_explicit(&p->remote_fd, -1, memory_order_release);
    }
    /* A probe interrupted by reconnect_needed leaves its socket behind. */
    int old_fd2 = atomic_exchange_explicit(&p->remote_fd2, -1, memory_order_acq_rel);
    if (old_fd2 >= 0)
        close(old_fd2);
    /* Whatever move was pending is moot on a new connection. */
    atomic_store_explicit(&p->rot_state, ROT_IDLE, memory_order_relaxed);

    log_info2("reconnecting to ", p->remote_host);

    int fd = dial_remote(p, 1);
    if (fd < 0) return -1;

    atomic_store_explicit(&p->last_active, 1, memory_order_relaxed);
    atomic_store_explicit(&p->last_remote_rx, 0, memory_order_relaxed);
    atomic_store_explicit(&p->last_remote_resp, 0, memory_order_relaxed);
    atomic_store_explicit(&p->client_init, 0, memory_order_relaxed);
    if (p->cfg->mode == AWG_MODE_NORMAL)
        atomic_store_explicit(&p->has_client, 0, memory_order_release);
    atomic_store_explicit(&p->reconnect_needed, 0, memory_order_relaxed);
    /* The trailer window describes a path, and this is a new one — amneziawg
     * resets it the same way when a peer's endpoint changes. */
    atomic_store_explicit(&p->cfg->udp_window, AWG_DEFAULT_UDP_WINDOW,
                          memory_order_relaxed);

    /* Reset first-event flags so handshake phases re-log after reconnect */
    atomic_store_explicit(&p->fe_init_seen,     0, memory_order_relaxed);
    atomic_store_explicit(&p->fe_init_sent,     0, memory_order_relaxed);
    atomic_store_explicit(&p->fe_remote_pkt,    0, memory_order_relaxed);
    atomic_store_explicit(&p->fe_resp_received, 0, memory_order_relaxed);
    atomic_store_explicit(&p->fe_resp_sent,     0, memory_order_relaxed);
    atomic_store_explicit(&p->fe_transport_c2s, 0, memory_order_relaxed);
    atomic_store_explicit(&p->fe_transport_s2c, 0, memory_order_relaxed);

    atomic_store_explicit(&p->remote_fd, fd, memory_order_release);
    /* A new connection is a port change of its own: the schedule starts over. */
    atomic_store_explicit(&p->rot_due, 0, memory_order_relaxed);
    atomic_store_explicit(&p->rot_changed, 1, memory_order_relaxed);

    log_info2("reconnected to ", p->remote_host);
    return fd;
}

/* The rotation in the c2s thread re-points this same socket, so the endpoint
 * must not be swapped under it. */
static int do_reconnect(proxy_t *p) {
    pthread_mutex_lock(&p->remote_mu);
    int fd = do_reconnect_locked(p);
    pthread_mutex_unlock(&p->remote_mu);
    return fd;
}

__attribute__((hot))
static void *s2c_thread(void *arg) {
    proxy_t *p = (proxy_t *)arg;
    set_thread_affinity(p->cfg->cpu_s2c, "s2c");
    set_thread_rt(thr_rt(p->cfg, 1), "s2c");
    int reconnect_backoff = 1;
    int prev_nrecv = BATCH_SIZE;

    int reverse = (p->cfg->mode != AWG_MODE_NORMAL);

    /* Settle the address family before anything is attached to the socket:
     * GRO, and later every read, must land on the fd that survives the probe. */
    he_probe(p);

    /* Try to enable GRO on initial remote fd. Only in normal mode: the
     * coalesced-read path below is guarded by !reverse, and enabling the
     * sockopt without a reader that splits by segment size would hand merged
     * datagrams to recvmmsg as if they were one packet. */
    int remote_fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
    if (remote_fd >= 0 && !p->cfg->no_gro && !reverse) {
        p->gro_enabled = enable_gro(remote_fd);
        if (p->gro_enabled)
            log_info("s2c: UDP GRO enabled");
    }
    if (p->cfg->no_gro)
        log_info("s2c: UDP GRO disabled (AWG_NO_GRO)");

    int s2c_headroom = p->s2c_headroom;
    int s2c_buflen = BUF_SIZE + AWG_PACKET_HEADROOM - s2c_headroom;
    int gro_no_coalesce = 0;
    /* Об откате говорим один раз за жизнь потока. На veth склейка не работает
       никогда, а пауза между попытками удваивается, поэтому без этого флага в
       журнал ровным ручейком капает одно и то же сообщение. */
    int gro_said = 0;
    int gro_rearm_in = 0, gro_rearm_gap = GRO_REARM_MIN;
    int gro_pend_off = 0, gro_pend_total = 0, gro_pend_seg = 0;
    const int rot_on = p->rot_on;
    rot_seen_t rot_seen = { 0, 0, 0, 0 };
    /* With a sender thread every batch is read into a slot of its ring. A GRO
     * read is split out of gro_buf, which the next read overwrites, so that
     * one still goes out from here. */
    txring_t *tx = tx_start(p, 1);
    batch_in_t *rs = tx ? &tx->slots[0].in : &p->recv_s2c;
    batch_out_t *ss = tx ? &tx->slots[0].out : &p->send_s2c;

    while (!atomic_load_explicit(&p->stopped, memory_order_relaxed)) {
        remote_fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);

        /* Reconnect if needed */
        if (remote_fd < 0 || atomic_load_explicit(&p->reconnect_needed, memory_order_relaxed)) {
            struct timespec slp = { .tv_sec = reconnect_backoff };
            nanosleep(&slp, NULL);
            if (atomic_load_explicit(&p->stopped, memory_order_relaxed)) break;

            int new_fd = do_reconnect(p);
            if (new_fd < 0) {
                reconnect_backoff *= 2;
                if (reconnect_backoff > 30) reconnect_backoff = 30;
                log_error("reconnect failed, backing off");
                continue;
            }
            reconnect_backoff = 1;
            /* A fresh connection re-runs the probe: dial_remote() resolved the
             * name again, so this doubles as the re-resolve-on-failure path. */
            he_probe(p);
            remote_fd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
            if (remote_fd < 0) continue;
            /* Re-enable GRO on new fd */
            if (!p->cfg->no_gro && !reverse) {
                p->gro_enabled = enable_gro(remote_fd);
                if (p->gro_enabled)
                    log_info("s2c: UDP GRO re-enabled");
            }
            prev_nrecv = BATCH_SIZE;
            continue;
        }

        /* === Receive === */
        int nsend = 0;
        int in_gro = 0;

        if (p->gro_enabled && !reverse) {
            /* GRO path: normal mode only (reverse uses outbound which needs headroom) */
            int seg_size, n;
            in_gro = 1;

            /* Drain any segments left over from the previous read first — one
             * 64 KiB coalesced read can carry more than BATCH_SIZE of them. */
            if (gro_pend_off < gro_pend_total) {
                n = gro_pend_total;
                seg_size = gro_pend_seg;
            } else {
                n = recv_gro(p, remote_fd, &seg_size);
                if (n <= 0) {
                    note_remote_read_err(p, n, errno);
                    continue;
                }
                gro_pend_off = 0;
                gro_pend_total = 0;
            }

            atomic_store_explicit(&p->last_active, 1, memory_order_relaxed);
            reconnect_backoff = 1;

            if (!atomic_exchange_explicit(&p->fe_remote_pkt, 1, memory_order_relaxed)) {
                char nb[12];
                const char *parts[] = { "s2c: first packet received from remote (size=",
                                        u32_to_str(nb, n), ")" };
                log_infon(parts, 3);
                if (p->warp) warp_keep(p);
            }

            if (!atomic_load_explicit(&p->has_client, memory_order_acquire)) continue;

            if (seg_size > 0 && n > seg_size) {
                gro_no_coalesce = 0;
                char nb[12], sb[12];
                log_debug3("s2c: GRO recv bytes=", u32_to_str(nb, n), u32_to_str(sb, seg_size));

                /* Coalesced: split buffer by seg_size */
                int off = gro_pend_off;
                for (; off < n && nsend < BATCH_SIZE; off += seg_size) {
                    int end = off + seg_size;
                    if (end > n) end = n;
                    int pkt_len = end - off;
                    process_s2c_pkt_normal(p, p->gro_buf + off, pkt_len,
                                           ss->iovecs, ss->addrs, &nsend);
                }
                if (off < n) {
                    gro_pend_off = off;
                    gro_pend_total = n;
                    gro_pend_seg = seg_size;
                } else {
                    gro_pend_off = gro_pend_total = 0;
                }
            } else {
                /* Single packet — GRO not coalescing */
                if (++gro_no_coalesce >= 8) {
                    p->gro_enabled = 0;
                    disable_gro(remote_fd);
                    gro_rearm_in = gro_rearm_gap;
                    if (!gro_said++)
                        log_info("s2c: GRO not coalescing, falling back to recvmmsg");
                }
                process_s2c_pkt_normal(p, p->gro_buf, n,
                                       ss->iovecs, ss->addrs, &nsend);
            }
            /* Only what parsed is an answer: a datagram that did not is whatever
             * a website, a scanner or a DPI box sent. */
            if (nsend > 0)
                atomic_store_explicit(&p->last_remote_rx, 1, memory_order_relaxed);
        } else {
            /* Non-GRO path (or reverse mode): recvmmsg with MSG_WAITFORONE */
            if (gro_rearm_in > 0 && --gro_rearm_in == 0 && !reverse &&
                !p->cfg->no_gro && enable_gro(remote_fd)) {
                p->gro_enabled = 1;
                gro_no_coalesce = 0;
                if (gro_rearm_gap < GRO_REARM_MAX) gro_rearm_gap *= 2;
                log_debug("s2c: retrying UDP GRO");
                continue;
            }
            for (int i = 0; i < prev_nrecv; i++)
                rs->iovecs[i].iov_len = s2c_buflen;

            int nrecv = spin_recvmmsg(p, remote_fd, rs->msgs, BATCH_SIZE);
            if (nrecv <= 0) {
                note_remote_read_err(p, nrecv, errno);
                continue;
            }
            nrecv = batch_ripen(p, remote_fd, rs->msgs, nrecv);
            prev_nrecv = nrecv;

            atomic_store_explicit(&p->last_active, 1, memory_order_relaxed);
            /* Reverse and server mode: the remote is our own WireGuard. */
            if (reverse)
                atomic_store_explicit(&p->last_remote_rx, 1, memory_order_relaxed);
            reconnect_backoff = 1;

            if (!atomic_exchange_explicit(&p->fe_remote_pkt, 1, memory_order_relaxed)) {
                int first_n = (int)rs->msgs[0].msg_len;
                char nb[12];
                const char *parts[] = { "s2c: first packet received from remote (size=",
                                        u32_to_str(nb, first_n), ")" };
                log_infon(parts, 3);
                /* size=0 is the shutdown() of a hop, not the server. */
                if (p->warp && first_n > 0) warp_keep(p);
            }

            if (!reverse && !atomic_load_explicit(&p->has_client, memory_order_acquire)) continue;

            for (int i = 0; i < nrecv; i++) {
                int n = (int)rs->msgs[i].msg_len;
                if (n <= 0) continue;
                if (reverse) {
                    process_s2c_pkt_reverse(p, rs->bufs[i],
                                            rs->bufs[i] + s2c_headroom, n,
                                            s2c_headroom,
                                            ss->iovecs, ss->addrs, &nsend);
                } else {
                    process_s2c_pkt_normal(p, rs->bufs[i], n,
                                           ss->iovecs, ss->addrs, &nsend);
                }
            }
            if (!reverse && nsend > 0)
                atomic_store_explicit(&p->last_remote_rx, 1, memory_order_relaxed);
        }

        /* The busy tick is shared only when it moves, at most once a tick. */
        if (rot_on && nsend > 0) {
            uint32_t bytes = 0;
            for (int i = 0; i < nsend; i++)
                bytes += (uint32_t)ss->iovecs[i].iov_len;
            if (rot_seen_note(&rot_seen, atomic_load_explicit(&p->tick, memory_order_relaxed),
                              bytes))
                atomic_store_explicit(&p->s2c_busy_tick, rot_seen.busy, memory_order_relaxed);
            if (atomic_load_explicit(&p->rot_state, memory_order_acquire) == ROT_PENDING)
                rot_answered(p);
            if (p->rot.mb_lo)
                atomic_store_explicit(&p->rot_bytes_s2c,
                    atomic_load_explicit(&p->rot_bytes_s2c, memory_order_relaxed) + bytes,
                    memory_order_relaxed);
        }

        /* === Send === */
        if (nsend > 0 && tx && !in_gro && tx_take(tx, nsend)) {
            tx_publish(tx, nsend);
            rs = &tx->slots[tx->cur].in;
            ss = &tx->slots[tx->cur].out;
            prev_nrecv = BATCH_SIZE;
        } else if (nsend > 0) {
            if (tx && !tx_idle(tx)) tx_drain(tx);
            /* The listening socket is never connected, in any mode, so every
             * segmented send has to name its destination. Server mode used to
             * pass NULL here and earn EDESTADDRREQ on every batch — an error
             * that is not in the "give up on GSO" list, so it repeated for the
             * life of the container. The address array covers both modes:
             * normal mode fills it with one client over and over, server mode
             * with whoever each packet is for, and gso_run_len splits the runs
             * accordingly. */
            int sent_s2c = 0;
            send_batch_gso(p, p->listen_fd, ss->msgs,
                           ss->iovecs, nsend, ss->addrs, &sent_s2c,
                           &p->st_s2c_gso_msgs, &p->st_s2c_gso_segs);
            stats_add_tx(&p->st_s2c_tx, &p->st_s2c_drop, nsend, sent_s2c);
        }
    }

    tx_stop(p, tx);
    return NULL;
}

/* ---- Main ---- */

/* The server has been told nothing yet about a move when it sends; what it
 * sent to the port just left lands on rot_old_fd and is forwarded from here,
 * the way the s2c thread would have, a batch at a time. After a quiet move
 * that is a stray packet or two; after a soft one, a round trip's worth of
 * the download. Eight batches per wake, then epoll comes back for the rest. */
static void rot_drain_old(proxy_t *p, int fd) {
    for (int round = 0; round < 8; round++) {
        int n = recvmmsg(fd, p->rot_drain.in, BATCH_SIZE, MSG_DONTWAIT, NULL);
        if (n <= 0) return;
        if (!atomic_load_explicit(&p->has_client, memory_order_acquire)) continue;
        int ns = 0;
        for (int i = 0; i < n; i++)
            process_s2c_pkt_normal(p, p->rot_drain.bufs[i], (int)p->rot_drain.in[i].msg_len,
                                   p->rot_drain.out_iov, p->rot_drain.addrs, &ns);
        if (ns) {
            _Atomic uint32_t gm = 0, gs = 0;
            send_batch_gso(p, p->listen_fd, p->rot_drain.out, p->rot_drain.out_iov, ns,
                           p->rot_drain.addrs, NULL, &gm, &gs);
        }
        if (n < BATCH_SIZE) return;
    }
}

/* Main loop, every wake: a move that is still unanswered after ROT_VERIFY_MS,
 * or refused outright, goes back, and the old port is let go ROT_GRACE_MS
 * after the new one answered. Only this thread closes rot_old_fd, so draining
 * it never races a close. */
static void rot_main_poll(proxy_t *p) {
    int old = atomic_load_explicit(&p->rot_old_fd, memory_order_acquire);
    int st = atomic_load_explicit(&p->rot_state, memory_order_acquire);
    if (old < 0 && st != ROT_PENDING) return;
    uint64_t age = mono_ms() - p->rot_t0_ms;
    int dual = atomic_load_explicit(&p->rot_dual, memory_order_relaxed);
    int refused = st == ROT_PENDING &&
        atomic_load_explicit(&p->rot_refused, memory_order_relaxed);
    if (st == ROT_PENDING && !refused &&
        age < (dual ? ROT_VERIFY_DUAL_MS : ROT_VERIFY_MS)) return;
    if (st != ROT_PENDING &&
        age < atomic_load_explicit(&p->rot_ans_ms, memory_order_relaxed) + (uint64_t)ROT_GRACE_MS)
        return;
    if (pthread_mutex_trylock(&p->remote_mu) != 0) return;
    int expect = ROT_PENDING;
    int back = st == ROT_PENDING &&
        atomic_compare_exchange_strong_explicit(&p->rot_state, &expect, ROT_IDLE,
                                                memory_order_acq_rel, memory_order_relaxed);
    /* Going back leaves the old port's socket to its grace period: the c2s
     * thread may be mid-send on it for a soft move, and both sockets on the
     * same port and peer simply share what comes in. */
    if (!back) {
        /* Empty it first: whatever is queued there is the client's, and a
         * close would throw it away. */
        old = atomic_exchange_explicit(&p->rot_old_fd, -1, memory_order_acq_rel);
        if (old >= 0) {
            rot_drain_old(p, old);
            close(old);
        }
    }
    atomic_store_explicit(&p->rot_dual, 0, memory_order_relaxed);
    uint16_t from = p->rot_from, to = p->rot_to;    /* the c2s thread's, read under the lock */
    if (back) {
        int fd = atomic_load_explicit(&p->remote_fd, memory_order_relaxed);
        if (fd >= 0) {
            rot_connect(p, fd, from);
            /* Drop a refusal still pending from the port just left. */
            int e;
            socklen_t el = sizeof(e);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
        }
        /* A refused port, or one that stayed silent on its own, is dead. One
         * that ran beside the old port may merely have lost every race to its
         * copies (a new flow's first packets take the slow path through NAT),
         * so it is not written off: the next try just draws again, and costs
         * nothing. */
        if (!dual || refused) p->rot_bad[p->rot_bad_i++ % ROT_BAD_N] = to;
        atomic_store_explicit(&p->rot_due, 0, memory_order_relaxed);
        atomic_store_explicit(&p->rot_failed, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&p->remote_mu);
    if (back) {
        char tb[12], fb[12], nb[12];
        const char *parts[] = { "rotate: port ", u32_to_str(tb, to),
            refused ? " refused, back to " : " stayed silent, back to ",
            u32_to_str(fb, from), " (",
            u32_to_str(nb, atomic_load_explicit(&p->rot_twice, memory_order_relaxed)),
            " sent twice)" };
        log_infon(parts, 7);
    }
}

/* ---- Self-tuning spin budget -------------------------------------------
 *
 * The loss this fights is a timing one: the router's WireGuard hands the proxy
 * a burst at LAN speed, and the couple of milliseconds it takes to wake the
 * reading thread is long enough to overrun a receive buffer that cannot be
 * raised past net.core.rmem_max from inside a container. Spinning removes the
 * wakeup from that path - the thread is already looking.
 *
 * How long to spin is not a constant. It depends on how the peer paces its
 * bursts, on what else the router is doing, and on how much of a core can be
 * spared for looking rather than working. So walk a ladder of budgets, score
 * each rung by the share of packets the kernel dropped for want of buffer,
 * settle on the best and re-check the others now and then. Drop share is the
 * only signal here not swamped by throughput noise, and it is the exact
 * failure being prevented. */
#define SP_LADDER_N     6
#define SP_START_IDX    3      /* SPIN_START_US, and the ladder must agree */
#define SP_WINDOW_TICKS 3      /* 5 s timer ticks per measurement window */
#define SP_MIN_PACKETS  20000  /* quieter than this and the window judges nothing:
                                * a light window drops nothing at any setting,
                                * so it would only vote for whatever is in force */
#define SP_PROBE_EVERY  20     /* settled windows between deliberate re-checks:
                                * a probe spends 15 s on a possibly worse rung,
                                * which is 5 % of the time at this spacing */

static const int sp_ladder[SP_LADDER_N] = { 0, 50, 100, 200, 400, 800 };

typedef struct {
    int idx;                        /* ladder rung in force */
    int best;                       /* lowest-scoring rung so far */
    int tick;                       /* 5 s ticks into the current window */
    int windows;                    /* judged windows since the last probe */
    int probe_cursor;
    unsigned score[SP_LADDER_N];    /* EWMA, drops per 10 000 packets */
    unsigned char seen[SP_LADDER_N];
    uint32_t pv_pkts;
    unsigned long long pv_drops;
} spin_ctl_t;

static uint32_t sp_packets(proxy_t *p) {
    /* s2c keeps no rx counter of its own; what it forwarded to the client is
     * the same count of datagrams it took off the remote socket. Kept in 32
     * bits on purpose: the difference between two samples is what matters, and
     * it survives the wrap. */
    return atomic_load_explicit(&p->st_c2s_rx, memory_order_relaxed) +
           atomic_load_explicit(&p->st_s2c_tx, memory_order_relaxed);
}

static unsigned long long sp_drops(proxy_t *p) {
    int rfd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
    return udp_socket_drops(p->listen_fd) +
           (rfd >= 0 ? udp_socket_drops(rfd) : 0);
}

static void sp_init(proxy_t *p, spin_ctl_t *c) {
    memset(c, 0, sizeof(*c));
    c->idx = SP_START_IDX;
    c->best = SP_START_IDX;
    c->pv_pkts = sp_packets(p);
    c->pv_drops = sp_drops(p);
}

/* One 5 s tick of the controller; acts once every SP_WINDOW_TICKS. */
static void sp_tick(proxy_t *p, spin_ctl_t *c) {
    if (++c->tick < SP_WINDOW_TICKS) return;
    c->tick = 0;

    uint32_t pkts = sp_packets(p);
    unsigned long long drops = sp_drops(p);
    uint32_t d_pkts = pkts - c->pv_pkts;          /* correct across the wrap */
    unsigned long long d_drops = drops > c->pv_drops ? drops - c->pv_drops : 0;
    c->pv_pkts = pkts;
    c->pv_drops = drops;

    /* An idle window makes every rung look perfect. Averaging that in would
     * erase what the busy windows measured, so it counts as no sample at all. */
    if (d_pkts < SP_MIN_PACKETS) return;

    unsigned sample = (unsigned)((d_drops * 10000ULL) / d_pkts);
    c->score[c->idx] = c->seen[c->idx] ? (c->score[c->idx] * 3 + sample) / 4
                                       : sample;
    c->seen[c->idx] = 1;

    /* Try every rung once before trusting any comparison, opening at the one
     * that measured best on the routers this was built for. */
    for (int k = 0; k < SP_LADDER_N; k++) {
        int i = (SP_START_IDX + k) % SP_LADDER_N;
        if (!c->seen[i]) {
            c->idx = i;
            atomic_store_explicit(&p->spin_us, sp_ladder[i], memory_order_relaxed);
            return;
        }
    }

    /* Ties go to the lower rung, and the ladder is ascending: when two budgets
     * both come through a loaded window without dropping anything, the cheaper
     * one wins and the router stops burning a core on looking for work that
     * was not going to be missed anyway. */
    int best = 0;
    for (int i = 1; i < SP_LADDER_N; i++)
        if (c->score[i] < c->score[best]) best = i;

    int next = best;
    if (++c->windows >= SP_PROBE_EVERY) {
        c->windows = 0;
        for (int k = 0; k < SP_LADDER_N; k++) {
            int i = (c->probe_cursor + k) % SP_LADDER_N;
            if (i != best) { next = i; c->probe_cursor = i + 1; break; }
        }
    }

    if (best != c->best) {
        char b[2][12];
        const char *parts[] = { "spin: settled on ",
                                u32_to_str(b[0], sp_ladder[best]), "us at ",
                                u32_to_str(b[1], c->score[best]), " drops/10k" };
        log_infon(parts, 5);
        c->best = best;
    }
    if (next != c->idx) {
        char b[2][12];
        const char *parts[] = { "spin: ", u32_to_str(b[0], sp_ladder[next]),
                                "us (was ", u32_to_str(b[1], sp_ladder[c->idx]),
                                "us)" };
        log_debugn(parts, 5);
        c->idx = next;
        atomic_store_explicit(&p->spin_us, sp_ladder[next], memory_order_relaxed);
    }
}

/* One counter, driven by the remote's silence alone. The pair it replaced each
 * zeroed the other's condition, so any traffic sparser than one packet per
 * tick — a 25 s WireGuard keepalive, say — kept both pinned near zero and the
 * watchdog never fired at all, leaving a wedged tunnel wedged indefinitely.
 *
 * Silence on its own is not a fault: an established tunnel with nothing to
 * carry is legitimately quiet, and keepalives draw no reply. A handshake init
 * does — WireGuard answers one whenever it can — so an init that goes
 * unanswered for the whole timeout is the unambiguous signal that the path, not
 * the traffic, has stopped. That is when the run may drop what it learned.
 *
 * What counts as the remote answering: an initiation is answered by a
 * handshake response and by nothing else, and with none outstanding anything
 * that parses as AmneziaWG is proof of life. A datagram that does not parse is
 * none (see silence_t): a server that shares its port with a website answers a
 * client it does not know with the site's datagrams, and with wide H ranges
 * some of what a website says parses as a transport packet. */
unsigned silence_tick(silence_t *s, const silence_in_t *in, const silence_cfg_t *c) {
    unsigned act = 0;
    if (in->resp) s->unanswered = 0;
    else if (in->init) s->unanswered = 1;
    const int alive = in->resp || (in->rx && !s->unanswered);

    /* Fallback probing (initiator side of a dual-profile s2s config): after
     * fb_checks ticks of the client sending but the remote not answering,
     * switch to the other profile. Biased to the primary — we only leave it once
     * it demonstrably fails, and lock onto whichever profile the remote answers
     * on. */
    if (c->fb_checks) {
        if (alive) {
            s->fb_count = 0;   /* current profile works, stay on it */
        } else if (in->active && ++s->fb_count >= c->fb_checks) {
            act |= SIL_SWITCH_PROFILE;
            s->fb_count = 0;
            /* The profile switch reconnects on its own; the silence watchdog
             * must not also count this stretch against the new profile it has
             * not yet tried. */
            s->silent = 0;
            s->unanswered = 0;
        }
    }

    if (alive) {
        s->silent = 0;
        s->hop_rounds = 0;
        return act;
    }
    if (in->init) s->unanswered = 1;
    if (s->silent < c->checks_needed) s->silent++;
    if (c->hop_checks && s->unanswered && s->silent >= c->hop_checks) {
        act |= SIL_HOP;
        /* he_reset means "the family we settled on may be the dead one" — a
         * verdict that needs a long silence, not one short hop. Raise it once
         * per AWG_TIMEOUT worth of hops so the hop keeps its own, faster
         * clock. */
        if (++s->hop_rounds * c->hop_checks >= c->checks_needed) {
            s->hop_rounds = 0;
            act |= SIL_HE_RESET;
        }
        s->silent = 0;
        s->unanswered = 0;
    } else if (s->silent >= c->checks_needed && s->unanswered) {
        act |= SIL_RECONNECT | SIL_HE_RESET;
        s->silent = 0;
        s->unanswered = 0;
    }
    return act;
}

void init_idx_note(proxy_t *p, uint32_t idx) {
    if (!idx) return;
    atomic_store_explicit(&p->init_idx[p->init_idx_pos++ % AWG_INIT_IDX_N], idx, memory_order_release);
}

static int init_idx_has(const proxy_t *p, uint32_t rcv) {
    if (!rcv) return 0;
    for (int i = 0; i < AWG_INIT_IDX_N; i++)
        if (atomic_load_explicit(&p->init_idx[i], memory_order_acquire) == rcv) return 1;
    return 0;
}

int init_idx_take(proxy_t *p, uint32_t rcv) {
    if (!rcv) return 0;
    int taken = 0;
    for (int i = 0; i < AWG_INIT_IDX_N; i++) {
        uint32_t v = rcv;
        if (atomic_compare_exchange_strong_explicit(&p->init_idx[i], &v, 0, memory_order_acq_rel,
                                                    memory_order_acquire))
            taken = 1;
    }
    return taken;
}

int response_names_init(const proxy_t *p, const awg_profile_t *pr, const uint8_t *pkt, int n,
                        awg_hp_ks_t *ks) {
    uint32_t rcv;
    return awg_response_receiver(p->cfg, pr, pkt, n, ks, &rcv) && init_idx_has(p, rcv);
}

int response_answers_init(proxy_t *p, int mac1_proved, const uint8_t *wg_resp, int n) {
    if (n != WG_RESP_SIZE) return 0;
    uint32_t rcv;
    memcpy(&rcv, wg_resp + 8, 4);
    const int named = init_idx_take(p, rcv);
    return mac1_proved || named;
}

int proxy_run(proxy_t *p) {
    awg_config_t *cfg = p->cfg;

    /* Create listen socket (blocking for c2s thread). Family comes from
     * AWG_LISTEN; on a v6 socket V6ONLY is turned off so one hub can serve
     * clients of both families — a v4 one simply arrives v4-mapped. */
    p->listen_fd = create_udp_socket(p->listen_family, 1);
    if (p->listen_fd < 0) {
        log_error("socket create failed");
        return -1;
    }
    int opt = 1;
    setsockopt(p->listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (p->listen_family == AF_INET6) {
        int off = 0;
        setsockopt(p->listen_fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    }
    if (bind(p->listen_fd, &p->listen_addr.sa, p->cli_len) < 0) {
        log_error2("bind failed: ", strerror(errno));
        close(p->listen_fd);
        return -1;
    }
    if (p->listen_family == AF_INET6)
        log_ipv6_mtu_hint(p, "clients reach this proxy over IPv6");
    /* Unprivileged the receive side is clamped to rmem_max whatever is asked,
     * so the controller below only runs where resizing can work. */
    int rb_auto = set_socket_buffers(p->listen_fd,
                                     cfg->socket_buf_auto ? RB_FLOOR : cfg->socket_buf,
                                     cfg->socket_buf) && cfg->socket_buf_auto;
    /* Ядро WireGuard видно только без RPS, а маска переживает перезапуск контейнера
     * вместе с veth: снять её, вернётся из wg_core_watch_step(). */
    if (cfg->wg_core_watch) set_rps_ex("0", 1);
    else set_rps(cfg->rps_mask);
    atomic_store_explicit(&p->spin_us, cfg->spin_us, memory_order_relaxed);
    set_busy_poll(p->listen_fd, cfg->busy_poll);
    if (cfg->no_df)
        set_df_off(p->listen_fd, p->listen_family);
    /* Normal mode only — c2s_thread_reverse() reads with recvmmsg and has no
     * way to split a coalesced buffer back into datagrams. */
    if (!cfg->no_gro && cfg->mode == AWG_MODE_NORMAL) {
        p->gro_enabled_c2s = enable_gro(p->listen_fd);
        if (p->gro_enabled_c2s)
            log_info("c2s: UDP GRO enabled");
    }
    /* Connect to remote with infinite retry (DNS may not be ready at startup).
     * Signals are not yet blocked here, so SIGTERM/SIGINT terminate via default
     * handler — listen_fd is the only open resource and OS reclaims it. */
    int rfd = -1;
    int backoff = 1;
    for (;;) {
        rfd = dial_remote(p, 1);
        if (rfd >= 0) break;
        char db[12];
        log_error2("initial connect failed, retrying in ", u32_to_str(db, backoff));
        struct timespec slp = { .tv_sec = backoff };
        nanosleep(&slp, NULL);
        backoff *= 2;
        if (backoff > 30) backoff = 30;
    }
    atomic_store_explicit(&p->remote_fd, rfd, memory_order_release);
    log_socket_buffers(p->listen_fd, rfd, cfg);
    atomic_store_explicit(&p->last_active, 1, memory_order_relaxed);

    /* Signal handling */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    p->signal_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (p->signal_fd < 0) {
        log_error("signalfd failed");
        return -1;
    }

    /* Timer fd for timeout checks (every 5 seconds) */
    p->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (p->timer_fd < 0) {
        log_error("timerfd failed");
        return -1;
    }
    struct itimerspec ts = {
        .it_interval = { .tv_sec = 5 },
        .it_value = { .tv_sec = 5 },
    };
    timerfd_settime(p->timer_fd, 0, &ts, NULL);

    /* Epoll for signal + timer, and for the port a rotation just left. It
     * exists before the threads do: the c2s thread adds that port to it. */
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        log_error("epoll_create failed");
        return -1;
    }
    p->main_epfd = epfd;

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = p->signal_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, p->signal_fd, &ev);
    ev.data.fd = p->timer_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, p->timer_fd, &ev);

    /* The fallback first: c2s hands it datagrams from its first batch on. */
    pthread_t t_fb = 0;
    if (p->fb && pthread_create(&t_fb, NULL, fb_thread, p) != 0) {
        log_error("fallback thread failed");
        return -1;
    }

    /* Launch s2c and c2s threads. s2c first: c2s may need to move it, see
     * wg_core_watch_step(). */
    pthread_t t_c2s, t_s2c;
    pthread_create(&t_s2c, NULL, s2c_thread, p);
    p->t_s2c = t_s2c;
    pthread_create(&t_c2s, NULL, c2s_thread, p);

    /* Main thread: signal handling + timeout */
    int timeout_secs = cfg->timeout > 0 ? cfg->timeout : 180;
    int checks_needed = timeout_secs / 5;
    if (checks_needed < 1) checks_needed = 1;
    silence_t sil;
    memset(&sil, 0, sizeof(sil));
    silence_cfg_t scfg;
    scfg.checks_needed = checks_needed;

    /* Port hopping. When AWG_REMOTE names more than one port, a port that a
     * DPI box has cut must not cost the full AWG_TIMEOUT: three ticks is
     * 15 seconds, room for three WireGuard handshake retries on one port,
     * after which the next port gets its turn. A single-port remote keeps the
     * old behaviour exactly — hop_checks stays 0 and the branch is dead. */
#define PORT_HOP_CHECKS 3
    scfg.hop_checks = (p->remote_ports.total > 1) ? PORT_HOP_CHECKS : 0;

    /* Fallback probing (initiator side of a dual-profile s2s config): after
     * fb_after seconds of the client sending but the remote staying silent,
     * switch to the other profile and reconnect. */
    int fb_enabled = (cfg->profile_count > 1 && cfg->mode == AWG_MODE_NORMAL);
    int fb_checks = cfg->fb_after > 0 ? cfg->fb_after / 5 : 4;
    if (fb_checks < 1) fb_checks = 1;
    scfg.fb_checks = fb_enabled ? fb_checks : 0;

    /* Periodic DNS re-resolve: hostname remotes only. Reconnect when the
     * current IP disappears from the A records on two consecutive checks
     * (round-robin resolvers may return a rotating subset). */
    int dns_checks = 0;
    if (cfg->dns_refresh > 0) {
        struct in6_addr lit;
        if (inet_pton(AF_INET, p->remote_host, &lit) != 1 &&
            inet_pton(AF_INET6, p->remote_host, &lit) != 1) {
            dns_checks = cfg->dns_refresh / 5;
            if (dns_checks < 1) dns_checks = 1;
            log_info("periodic DNS re-resolve enabled");
        }
    }
    int dns_tick = 0;
    int dns_miss = 0;

    /* Stats ticker: AWG_STATS seconds, rounded to the 5 s timer. Prints only
     * when something moved, so an idle tunnel stays silent in the router log. */
    int stats_checks = cfg->stats_interval > 0 ? cfg->stats_interval / 5 : 0;
    if (cfg->stats_interval > 0 && stats_checks < 1) stats_checks = 1;
    int stats_tick = 0;
    spin_ctl_t spc;
    if (cfg->spin_auto) {
        sp_init(p, &spc);
        log_info("spin: self-tuning enabled");
    }
    /* Receive buffers follow the traffic, one controller per socket. The
     * remote socket's datagrams are counted where s2c hands them on: it keeps
     * no rx counter of its own. */
    rb_ctl_t rb_l = { atomic_load_explicit(&p->st_c2s_rx, memory_order_relaxed), 0, RB_FLOOR };
    rb_ctl_t rb_r = { atomic_load_explicit(&p->st_s2c_tx, memory_order_relaxed) +
                      atomic_load_explicit(&p->st_s2c_drop, memory_order_relaxed), 0, RB_FLOOR };
    int rb_fd = -1, rb_moved = 0;
    uint32_t pv_c2s_rx = 0, pv_c2s_tx = 0, pv_c2s_dr = 0;
    uint32_t pv_s2c_tx = 0, pv_s2c_dr = 0;
    uint32_t pv_cgm = 0, pv_cgs = 0, pv_sgm = 0, pv_sgs = 0;
    udp_kstats_t pv_k = { 0, 0, 0 };
    unsigned long long pv_sl_l = 0, pv_sl_r = 0;
    softnet_t pv_sn;
    pv_sn.n = 0;
    if (stats_checks > 0) {
        read_udp_kstats(&pv_k);
        pv_sl_l = udp_socket_drops(p->listen_fd);
        softnet_read(&pv_sn);
    }

    struct epoll_event events[3];
    uint32_t tick = 0;
    rot_main_t rot_m;
    memset(&rot_m, 0, sizeof(rot_m));
    if (p->rot_on) rot_sched_reset(&rot_m.s, &p->rot, 0, &p->rng);

    while (!atomic_load_explicit(&p->stopped, memory_order_relaxed)) {
        int nev = epoll_wait(epfd, events, 3, 1000);
        if (nev < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (p->rot_on) rot_main_poll(p);

        for (int i = 0; i < nev; i++) {
            int fd = events[i].data.fd;

            if (fd == atomic_load_explicit(&p->rot_old_fd, memory_order_acquire)) {
                rot_drain_old(p, fd);
                continue;
            }

            if (fd == p->signal_fd) {
                struct signalfd_siginfo si;
                read(p->signal_fd, &si, sizeof(si));
                log_info("shutting down");
                atomic_store_explicit(&p->stopped, 1, memory_order_relaxed);
                break;
            }

            if (fd == p->timer_fd) {
                uint64_t expirations;
                read(p->timer_fd, &expirations, sizeof(expirations));
                /* The port rotation's clock: the I/O threads stamp it on
                 * what they carry, and only ever compare stamps. */
                atomic_store_explicit(&p->tick, ++tick, memory_order_relaxed);
                if (p->rot_on) rot_main_tick(p, &rot_m, tick);
                check_path_mtu(p);
                uint32_t wg_since = atomic_load_explicit(&p->wg_probe_since, memory_order_acquire);
                if (wg_since && (uint32_t)(mono_us() / 1000000) - wg_since > WG_CORE_CONNECT_S) {
                    atomic_store_explicit(&p->wg_probe_since, 0, memory_order_release);
                    listen_disconnect(p);
                }
                silence_in_t obs;
                obs.active = atomic_exchange_explicit(&p->last_active, 0, memory_order_relaxed);
                obs.rx = atomic_exchange_explicit(&p->last_remote_rx, 0, memory_order_relaxed);
                obs.resp = atomic_exchange_explicit(&p->last_remote_resp, 0, memory_order_relaxed);
                obs.init = atomic_exchange_explicit(&p->client_init, 0, memory_order_relaxed);
                unsigned act = silence_tick(&sil, &obs, &scfg);

                if (act & SIL_SWITCH_PROFILE) {
                    /* Client sending, remote silent — the other side may be on a
                     * different profile. Probe by switching. */
                    int next = cfg->active_profile + 1;
                    if (next >= cfg->profile_count) next = 0;
                    switch_profile(p, next);
                    char pb[12];
                    const char *parts[] = { "fallback: remote silent, trying profile stage ",
                                            u32_to_str(pb, next) };
                    log_infon(parts, 2);
                    int rfd2 = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
                    if (rfd2 >= 0) {
                        atomic_store_explicit(&p->reconnect_needed, 1, memory_order_relaxed);
                        shutdown(rfd2, SHUT_RDWR);
                    }
                }
                if (act & (SIL_HOP | SIL_RECONNECT)) {
                    if (act & SIL_HOP)
                        log_info("no answer on this port, trying another one");
                    else
                        log_info("remote silent while the tunnel is handshaking, "
                                 "triggering reconnect");
                    if (act & SIL_HE_RESET)
                        atomic_store_explicit(&p->he_reset, 1, memory_order_relaxed);
                    atomic_store_explicit(&p->remote_dead, 1, memory_order_relaxed);
                    int rfd2 = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
                    if (rfd2 >= 0) {
                        atomic_store_explicit(&p->reconnect_needed, 1, memory_order_relaxed);
                        shutdown(rfd2, SHUT_RDWR);
                    }
                }

                if (cfg->spin_auto) sp_tick(p, &spc);

                if (rb_auto) {
                    int nl = rb_step(&rb_l, atomic_load_explicit(&p->st_c2s_rx, memory_order_relaxed),
                                     5, cfg->socket_buf);
                    if (nl) {
                        setsockopt(p->listen_fd, SOL_SOCKET, SO_RCVBUFFORCE, &nl, sizeof(nl));
                        rb_moved = 1;
                    }
                    int nr = rb_step(&rb_r, atomic_load_explicit(&p->st_s2c_tx, memory_order_relaxed) +
                                     atomic_load_explicit(&p->st_s2c_drop, memory_order_relaxed),
                                     5, cfg->socket_buf);
                    if (nr) atomic_store_explicit(&p->rb_remote, nr, memory_order_relaxed);
                    /* A reconnect opens a new socket with whatever rb_remote held
                     * at that moment; one tick later it gets the current value. */
                    int rfd3 = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
                    if (rfd3 >= 0 && (nr || rfd3 != rb_fd)) {
                        int want = atomic_load_explicit(&p->rb_remote, memory_order_relaxed);
                        setsockopt(rfd3, SOL_SOCKET, SO_RCVBUFFORCE, &want, sizeof(want));
                        rb_fd = rfd3;
                        rb_moved |= nr != 0;
                    }
                }

                if (stats_checks > 0 && ++stats_tick >= stats_checks) {
                    stats_tick = 0;
                    uint32_t c2s_rx = atomic_load_explicit(&p->st_c2s_rx, memory_order_relaxed);
                    uint32_t c2s_tx = atomic_load_explicit(&p->st_c2s_tx, memory_order_relaxed);
                    uint32_t c2s_dr = atomic_load_explicit(&p->st_c2s_drop, memory_order_relaxed);
                    uint32_t s2c_tx = atomic_load_explicit(&p->st_s2c_tx, memory_order_relaxed);
                    uint32_t s2c_dr = atomic_load_explicit(&p->st_s2c_drop, memory_order_relaxed);
                    uint32_t cgm = atomic_load_explicit(&p->st_c2s_gso_msgs, memory_order_relaxed);
                    uint32_t cgs = atomic_load_explicit(&p->st_c2s_gso_segs, memory_order_relaxed);
                    uint32_t sgm = atomic_load_explicit(&p->st_s2c_gso_msgs, memory_order_relaxed);
                    uint32_t sgs = atomic_load_explicit(&p->st_s2c_gso_segs, memory_order_relaxed);
                    udp_kstats_t k = { 0, 0, 0 };
                    read_udp_kstats(&k);
                    uint32_t d_rx = c2s_rx - pv_c2s_rx, d_tx = c2s_tx - pv_c2s_tx;
                    uint32_t d_dr = c2s_dr - pv_c2s_dr;
                    uint32_t d_stx = s2c_tx - pv_s2c_tx, d_sdr = s2c_dr - pv_s2c_dr;
                    uint32_t d_cgm = cgm - pv_cgm, d_cgs = cgs - pv_cgs;
                    uint32_t d_sgm = sgm - pv_sgm, d_sgs = sgs - pv_sgs;
                    unsigned long long d_kin = k.in_errors - pv_k.in_errors;
                    unsigned long long d_krb = k.rcvbuf_errors - pv_k.rcvbuf_errors;
                    unsigned long long d_ksb = k.sndbuf_errors - pv_k.sndbuf_errors;
                    /* Which of the two sockets actually overflowed: during an
                     * upload the listen socket carries the data and the remote
                     * one only the ACKs, and the netns-wide counter cannot tell
                     * them apart. */
                    int rfd_now = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
                    unsigned long long sl = udp_socket_drops(p->listen_fd);
                    unsigned long long sr = rfd_now >= 0 ? udp_socket_drops(rfd_now) : pv_sl_r;
                    unsigned long long d_sl = sl > pv_sl_l ? sl - pv_sl_l : 0;
                    unsigned long long d_sr = sr > pv_sl_r ? sr - pv_sl_r : 0;
                    pv_sl_l = sl; pv_sl_r = sr;
                    if (d_rx || d_tx || d_dr || d_stx || d_sdr ||
                        d_kin || d_krb || d_ksb || d_sl || d_sr) {
                        char b[11][12];
                        const char *parts[] = {
                            "stats: c2s rx=", u32_to_str(b[0], (unsigned)d_rx),
                            " tx=", u32_to_str(b[1], (unsigned)d_tx),
                            " drop=", u32_to_str(b[2], (unsigned)d_dr),
                            " | s2c tx=", u32_to_str(b[3], (unsigned)d_stx),
                            " drop=", u32_to_str(b[4], (unsigned)d_sdr),
                            " | kernel udp in_err=", u32_to_str(b[5], (unsigned)d_kin),
                            " rcvbuf_err=", u32_to_str(b[6], (unsigned)d_krb),
                            " sndbuf_err=", u32_to_str(b[7], (unsigned)d_ksb),
                            " | sockdrop listen=", u32_to_str(b[8], (unsigned)d_sl),
                            " remote=", u32_to_str(b[9], (unsigned)d_sr),
                            " | spin=", u32_to_str(b[10], (unsigned)atomic_load_explicit(
                                                &p->spin_us, memory_order_relaxed)) };
                        log_infon(parts, 22);
                    }
                    /* A line of its own, not more fields on the one above:
                     * RouterOS cuts a container's log message at 179 characters
                     * including the container name, and the stats line already
                     * sits on that edge — appending to it would silently drop
                     * whichever numbers came last, exactly under the load where
                     * they matter. run is segs/msgs to one decimal: 1.0 means
                     * the offload fired and coalesced nothing, no line at all
                     * means it never fired. */
                    if (d_cgm || d_sgm) {
                        uint32_t cw = d_cgm ? d_cgs / d_cgm : 0;
                        uint32_t ct = d_cgm ? (d_cgs % d_cgm) * 10u / d_cgm : 0;
                        uint32_t sw = d_sgm ? d_sgs / d_sgm : 0;
                        uint32_t st = d_sgm ? (d_sgs % d_sgm) * 10u / d_sgm : 0;
                        char g[8][12];
                        const char *gparts[] = {
                            "gso: c2s msgs=", u32_to_str(g[0], (unsigned)d_cgm),
                            " segs=", u32_to_str(g[1], (unsigned)d_cgs),
                            " run=", u32_to_str(g[2], cw), ".", u32_to_str(g[3], ct),
                            " | s2c msgs=", u32_to_str(g[4], (unsigned)d_sgm),
                            " segs=", u32_to_str(g[5], (unsigned)d_sgs),
                            " run=", u32_to_str(g[6], sw), ".", u32_to_str(g[7], st) };
                        log_infon(gparts, 16);
                    }
                    softnet_log(&pv_sn);
                    pv_c2s_rx = c2s_rx; pv_c2s_tx = c2s_tx; pv_c2s_dr = c2s_dr;
                    pv_s2c_tx = s2c_tx; pv_s2c_dr = s2c_dr; pv_k = k;
                    /* Only when it moved: an idle tunnel stays silent, and a busy
                     * one says once what the buffers settled on. */
                    if (rb_moved) {
                        rb_moved = 0;
                        unsigned lr, lw, rr = 0, rw = 0;
                        sock_buf_kb(p->listen_fd, &lr, &lw);
                        int rfd4 = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
                        if (rfd4 >= 0) sock_buf_kb(rfd4, &rr, &rw);
                        char rb[2][12];
                        const char *rparts[] = { "rcvbuf KB: listen=", u32_to_str(rb[0], lr),
                                                 " remote=", u32_to_str(rb[1], rr) };
                        log_infon(rparts, 4);
                    }
                    pv_cgm = cgm; pv_cgs = cgs; pv_sgm = sgm; pv_sgs = sgs;
                }

                if (dns_checks > 0 && ++dns_tick >= dns_checks) {
                    dns_tick = 0;
                    int rfd2 = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
                    if (rfd2 >= 0 &&
                        !atomic_load_explicit(&p->reconnect_needed, memory_order_relaxed)) {
                        /* A snapshot under the lock: a port rotation rewrites
                         * p->remote from the c2s thread. Busy means a reconnect
                         * is under way, and that resolves afresh anyway. */
                        struct sockaddr_storage cur;
                        int r = -1;
                        if (pthread_mutex_trylock(&p->remote_mu) == 0) {
                            cur = p->remote.sa;
                            pthread_mutex_unlock(&p->remote_mu);
                            r = resolve_addr_check(p->remote_host, (struct sockaddr *)&cur);
                        }
                        if (r == 1 && ++dns_miss >= 2) {
                            dns_miss = 0;
                            log_info("DNS changed (current IP gone), triggering reconnect");
                            atomic_store_explicit(&p->reconnect_needed, 1, memory_order_relaxed);
                            shutdown(rfd2, SHUT_RDWR);
                        } else if (r == 0) {
                            dns_miss = 0;
                        }
                        /* r == -1 (resolve error): keep the connection, retry later */
                    }
                }
            }
        }
    }

    /* Stop threads by shutting down sockets */
    atomic_store_explicit(&p->stopped, 1, memory_order_relaxed);
    if (p->listen_fd >= 0)
        shutdown(p->listen_fd, SHUT_RDWR);
    rfd = atomic_load_explicit(&p->remote_fd, memory_order_acquire);
    if (rfd >= 0)
        shutdown(rfd, SHUT_RDWR);
    rfd = atomic_load_explicit(&p->remote_fd2, memory_order_acquire);
    if (rfd >= 0)
        shutdown(rfd, SHUT_RDWR);
    if (p->fb) fb_wake(p);

    pthread_join(t_c2s, NULL);
    pthread_join(t_s2c, NULL);
    if (p->fb) {
        pthread_join(t_fb, NULL);
        fb_free(p);
    }

    /* Only now: a move under way in the c2s thread may still have opened the
     * old port's socket and added it to the epoll. */
    rfd = atomic_exchange_explicit(&p->rot_old_fd, -1, memory_order_relaxed);
    if (rfd >= 0) close(rfd);
    close(epfd);

    /* Cleanup */
    rfd = atomic_load_explicit(&p->remote_fd, memory_order_relaxed);
    if (rfd >= 0) close(rfd);
    rfd = atomic_load_explicit(&p->remote_fd2, memory_order_relaxed);
    if (rfd >= 0) close(rfd);
    if (p->listen_fd >= 0) close(p->listen_fd);
    if (p->signal_fd >= 0) close(p->signal_fd);
    if (p->timer_fd >= 0) close(p->timer_fd);
    if (p->he_evfd >= 0) close(p->he_evfd);
    free(p->junk_buf);
    free(p->junk_sizes);
    free(p->rot_lag);

    return 0;
}
