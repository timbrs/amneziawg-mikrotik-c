#ifndef AWG_FALLBACK_PRIV_H
#define AWG_FALLBACK_PRIV_H

/* What fallback.c keeps. Only it and its unit tests look inside. */

#include "fallback.h"

/* Datagrams in flight from the c2s thread to the fallback thread. A power of
 * two. When it is full the newest foreign datagram is dropped, which for a
 * stranger is what a busy network does anyway; the tunnel never waits on it. */
#define FB_RING_SLOTS     512
#define FB_RING_MASK      (FB_RING_SLOTS - 1)
/* Slots only a client turning up may take: its flow must hand over even when a
 * flood has filled the rest. */
#define FB_RING_RESERVE   16
#define FB_BATCH          32     /* datagrams per sendmmsg/recvmmsg */
#define FB_RX_BUF         2048   /* what a backend's datagram may be; a longer one is dropped */
#define FB_READ_ROUNDS    4      /* batches taken from one flow per turn, so no flow starves the rest */
#define FB_KNOWN_BITS     12
#define FB_KNOWN_SIZE     (1u << FB_KNOWN_BITS)
#define FB_KNOWN_WAYS     8
#define FB_SRV_INIT_N     16
/* The initiations remembered, by the first 8 bytes of their MAC1: the last
 * FB_SEEN_SLOTS accepted ones. */
#define FB_SEEN_SLOTS     4096
#define FB_SEEN_MASK      (FB_SEEN_SLOTS - 1)
/* A source that turned into a client has already sent whatever came before its
 * handshake, and the service may still be answering it: a QUIC server takes a
 * few milliseconds, more on a loaded router. Its flow stays open that long for
 * the answers and takes nothing more. */
#define FB_HANDOVER_MS    1000
/* A source that sends again this long after its flow opened is more than a
 * probe, a scan or a spoofed flood: the flow moves to the protected list. */
#define FB_PROMOTE_MS     1000
/* A copy of an accepted initiation that comes from another address while our
 * WireGuard has not answered yet, and not longer than this after the original,
 * is the client's own Happy Eyeballs replay on its other address family (the
 * client proxy sends the same bytes on both until one answers). */
#define FB_HE_WINDOW_MS   5000
/* New-flow lines: about one a second, the rest counted. While lines keep being
 * held back (a flood) the gap grows fourfold each time, up to FB_LOG_GAP_MAX,
 * so that the log of a small router is not scrolled away in minutes. */
#define FB_LOG_GAP_MS     1000
#define FB_LOG_GAP_MAX    60000
/* Connection IDs of QUIC: at most 20 bytes (RFC 9000, 17.2). A flow keeps the
 * last FB_SCID_KEEP of the source IDs the backend gave its source; one shorter
 * than FB_SCID_MIN is too easy to guess blind to prove anything. */
#define FB_CID_MAX        20
#define FB_SCID_KEEP      2
#define FB_SCID_MIN       4
#define FB_SUMMARY_MS     300000u
#define FB_RESOLVE_GAP_MS 5000   /* a name that did not resolve is tried again after this */
#define FB_FD_RESERVE     64     /* descriptors the rest of the proxy needs */
#define FB_QUIET_PORTS    64     /* local ports a hub gave up: a new flow does not take one back for 2x idle */
#define FB_PORT_ATTEMPTS  6      /* sockets to try before accepting a port that was just freed */
#define FB_FLOW_RCVBUF    (1 << 20)   /* what a backend's answers may queue while this thread is elsewhere */
#define FB_EV_WAKE        0xFFFFFFFFu

enum { FB_MSG_DATA = 1, FB_MSG_CLIENT = 2 };
enum { FB_FREE = 0, FB_PROBATION, FB_PROTECTED, FB_DRAINING };
enum { FB_CLOSE_EVICT, FB_CLOSE_IDLE, FB_CLOSE_HANDOVER, FB_CLOSE_SHUTDOWN };

typedef struct {
    uint8_t kind;
    uint16_t len;
    cliaddr_t src;
    uint8_t data[BUF_SIZE];
} fb_msg_t;

/* Source address -> the session slot that made it a client, +1. Validated
 * against the session itself on every lookup, so a session that went away
 * simply stops matching and nothing has to be removed. */
typedef struct {
    uint32_t hash;
    uint16_t slot1;
} fb_known_t;

typedef struct {
    cliaddr_t src;
    int fd;
    uint16_t be_lport;         /* local port of the backend socket: a hub does not give it back at once */
    uint8_t state;             /* FB_FREE, FB_PROBATION, FB_PROTECTED, FB_DRAINING */
    uint8_t cap;               /* the backend cannot tell this source from the others: hold its answers to 3x what the source sent... */
    uint8_t answered;          /* ...an answer has gone to the source... */
    uint8_t spoke;             /* ...and the source spoke again after it: lifts the limit for what is not QUIC */
    uint8_t quic_ok;           /* ...a datagram of the source carried a connection ID the backend gave it: it hears us, lifts it for all */
    uint8_t scid_n, scid_pos;
    uint8_t scid_len[FB_SCID_KEEP];
    uint8_t scid[FB_SCID_KEEP][FB_CID_MAX];   /* source IDs of the QUIC long headers that went to the source, newest last written */
    uint32_t hash;
    uint32_t hnext;            /* same-bucket chain, flow index + 1 */
    uint32_t prev, next;       /* on its list, flow index + 1; free: next only */
    uint64_t born_ms;
    uint64_t last_ms;          /* last datagram either way */
    uint64_t drain_until;
    uint64_t to_bytes, from_bytes;   /* what the source sent, what the backend said */
    uint64_t sent_back;        /* bytes of the backend's answers passed on to the source */
    uint32_t to_dgrams, from_dgrams;
} fb_flow_t;

/* A list of flows, by flow index + 1; 0 = none. */
typedef struct {
    uint32_t head, tail, n;
} fb_list_t;

typedef struct {
    uint64_t at;
    uint32_t suppressed;
    uint32_t gap;              /* ms between lines now; 0 = FB_LOG_GAP_MS */
} fb_rl_t;

struct awg_fb {
    proxy_t *p;

    struct sockaddr_storage be;
    socklen_t be_len;
    char be_host[256];
    uint16_t be_port;
    int be_ok;                 /* resolved, and not this proxy */
    int loop_said;             /* the name came to point at this proxy, and that was told once */
    int bind_said;             /* a flow could not get its own loopback address, told once */
    int perip;                 /* the backend is on 127.0.0.0/8: each source reaches it from an address of its own */
    int hub;                   /* the backend is the next hub of a chain: it holds the limit itself, nothing is held here */
    uint8_t bind_key[32];      /* which: a keyed hash of the source's IP and port */
    uint16_t quiet_port[FB_QUIET_PORTS];   /* hub only: local ports of flows just closed... */
    uint64_t quiet_at[FB_QUIET_PORTS];     /* ...and when they were closed (ms) */
    uint32_t quiet_pos;
    uint64_t be_try_ms;

    int max;
    uint32_t prot_cap;         /* the protected list holds at most this many flows */
    uint64_t idle_ms;

    uint32_t burst;            /* new flows: bucket size in flows... */
    uint64_t tok, tok_at;      /* ...what it holds, in thousandths of a flow, and when it was filled */
    uint64_t ptok, ptok_at;    /* the same for promotions to the protected list */

    int epfd, efd;

    /* c2s -> this thread. head is written by c2s alone, tail by this thread. */
    fb_msg_t *ring;
    _Atomic uint32_t head, tail;
    uint32_t kick;                     /* c2s: something was pushed since the last kick */
    _Atomic uint32_t ring_full;        /* c2s: datagrams that found the ring full */
    fb_known_t known[FB_KNOWN_SIZE];   /* c2s only */
    _Atomic uint32_t srv_init[FB_SRV_INIT_N];   /* s2c writes, c2s reads */
    /* c2s only: initiations already accepted, a ring of FB_SEEN_SLOTS keys
     * with hash chains over it. */
    uint64_t seen_key[FB_SEEN_SLOTS];
    uint32_t seen_sidx[FB_SEEN_SLOTS]; /* its sender index... */
    uint32_t seen_at[FB_SEEN_SLOTS];   /* ...and when it was accepted (ms, the low 32 bits of the clock) */
    uint16_t seen_next[FB_SEEN_SLOTS]; /* slot + 1 of the next key of the bucket */
    uint16_t seen_head[FB_SEEN_SLOTS]; /* bucket -> slot + 1 */
    uint32_t seen_pos;

    /* Everything below is this thread's alone. */
    fb_flow_t *flows;
    uint32_t *buckets;
    uint32_t nbuckets;
    uint32_t nflows;
    uint32_t free_head;
    fb_list_t probation, protect, draining;

    fb_stats_t st, mark;
    uint64_t mark_at, summary_at;
    fb_rl_t rl_new, rl_client, rl_err, rl_refuse;

    struct mmsghdr bm[FB_BATCH];
    struct iovec biov[FB_BATCH];
    struct mmsghdr rm[FB_BATCH];
    struct mmsghdr sm[FB_BATCH];       /* what of rm goes on to the source */
    struct iovec riov[FB_BATCH];
    uint8_t rbuf[FB_BATCH][FB_RX_BUF];
};

typedef struct awg_fb awg_fb_t;

/* Test seam: whether a socket to the backend may be used for a new flow (a hub
 * does not take back a local port it closed less than 2x idle ago). */
int fb_flow_port_ok(const awg_fb_t *fb, int fd, uint64_t now);

#endif
