#ifndef AWG_PROXY_H
#define AWG_PROXY_H

#include "transform.h"
#include "fastrand.h"
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>

#define BUF_SIZE       AWG_PACKET_BUF_SIZE
/* Datagrams one recvmmsg/sendmmsg round carries.
 *
 * 32 is measured, not guessed: on a hAP ax2 (Cortex-A53, 864 MHz) raising it to
 * 128 dropped tunnel throughput from 208 to 127 Mbit/s. The batch buffers
 * (BATCH_SIZE * ~1.7 KB per direction) stop fitting the cache, and the saving
 * on syscalls is spent again on misses. */
#ifndef BATCH_SIZE
#define BATCH_SIZE     32
#endif
#define H4_RING_SIZE   4096
#define GRO_BUF_SIZE   65536

/* Session table for server mode */
#define SESSION_TABLE_SIZE 4096
#define SESSION_TABLE_MASK (SESSION_TABLE_SIZE - 1)

/* One client-facing address. The listen leg picks its family once, at bind
 * time, from AWG_LISTEN: an IPv4 host (or none) keeps the socket AF_INET,
 * an IPv6 one makes it AF_INET6 with V6ONLY off. Every address the kernel
 * then hands back has that same family — a v4 client on a v6 socket arrives
 * v4-mapped — so the length is a per-socket constant (p->cli_len) and the
 * hot paths never branch on it. */
typedef union {
    struct sockaddr     sa;
    struct sockaddr_in  v4;
    struct sockaddr_in6 v6;
} cliaddr_t;

static inline socklen_t cliaddr_len(const cliaddr_t *a) {
    return a->sa.sa_family == AF_INET6 ? (socklen_t)sizeof(a->v6)
                                       : (socklen_t)sizeof(a->v4);
}

static inline uint16_t cliaddr_port(const cliaddr_t *a) {
    return a->sa.sa_family == AF_INET6 ? a->v6.sin6_port : a->v4.sin_port;
}

/* Address and port both — this answers "same client?", unlike sa_addr_eq. */
static inline int cliaddr_eq(const cliaddr_t *a, const cliaddr_t *b) {
    if (a->sa.sa_family != b->sa.sa_family) return 0;
    if (a->sa.sa_family == AF_INET6)
        return a->v6.sin6_port == b->v6.sin6_port &&
               memcmp(&a->v6.sin6_addr, &b->v6.sin6_addr,
                      sizeof(struct in6_addr)) == 0;
    return a->v4.sin_port == b->v4.sin_port &&
           a->v4.sin_addr.s_addr == b->v4.sin_addr.s_addr;
}

struct awg_fb;   /* server fallback, see fallback.h */

/* One batch as read, and the same batch ready to go out. addrs are filled
 * only where the leg needs them (unconnected socket, server mode). */
typedef struct {
    uint8_t bufs[BATCH_SIZE][BUF_SIZE + AWG_PACKET_HEADROOM];
    struct mmsghdr msgs[BATCH_SIZE];
    struct iovec iovecs[BATCH_SIZE];
    cliaddr_t addrs[BATCH_SIZE];
} batch_in_t;

typedef struct {
    struct mmsghdr msgs[BATCH_SIZE];
    struct iovec iovecs[BATCH_SIZE];
    cliaddr_t addrs[BATCH_SIZE];
} batch_out_t;

typedef struct {
    uint32_t sender_index;
    cliaddr_t addr;
    _Atomic uint32_t server_index; /* our WireGuard's index for it, 0 = unknown */
    _Atomic int peer_slot;
    _Atomic int prof;      /* obfuscation profile this client speaks */
    _Atomic int valid;
    /* c2s only, see session_follow_client(): the session the counter belongs
     * to, and one past the newest counter it has carried (0 = none yet). */
    uint32_t ctr_sidx;
    uint64_t ctr_next;
} session_entry_t;

/* Per-source profile cache (server mode, fallback chain enabled). Direct
 * mapped and advisory only: a miss just costs one extra decode attempt, so it
 * is written by the c2s thread alone and needs no synchronisation. */
#define PROF_CACHE_SIZE 64
#define PROF_CACHE_MASK (PROF_CACHE_SIZE - 1)

typedef struct {
    uint32_t key;   /* 0 = empty */
    uint8_t prof;
} prof_cache_entry_t;

static inline uint32_t prof_cache_key(const cliaddr_t *a) {
    uint32_t k;
    if (a->sa.sa_family == AF_INET6) {
        uint32_t w[4];
        memcpy(w, &a->v6.sin6_addr, sizeof(w));
        k = w[0] ^ w[1] ^ w[2] ^ w[3] ^ ((uint32_t)a->v6.sin6_port << 16)
          ^ (uint32_t)a->v6.sin6_port;
    } else {
        k = (uint32_t)a->v4.sin_addr.s_addr ^ ((uint32_t)a->v4.sin_port << 16)
          ^ (uint32_t)a->v4.sin_port;
    }
    return k ? k : 1u;
}


#ifndef UDP_GRO
#define UDP_GRO        104
#endif
#ifndef UDP_SEGMENT
#define UDP_SEGMENT    103
#endif
/* Hard limits the kernel puts on one segmented send: UDP_MAX_SEGMENTS chunks
 * (udp.h), and a payload that still fits a single IPv4 datagram before it is
 * sliced (65535 - 20 - 8). Exceeding either costs the whole batch with EINVAL
 * or EMSGSIZE, so gso_run_len stops short of both. */
#define GSO_MAX_SEGMENTS  64
#define GSO_MAX_BYTES     65507u
#ifndef IPPROTO_UDP
#define IPPROTO_UDP    17
#endif
#ifndef IP_MTU_DISCOVER
#define IP_MTU_DISCOVER   10
#endif
#ifndef IP_PMTUDISC_DONT
#define IP_PMTUDISC_DONT  0
#endif
#ifndef IPPROTO_IPV6
#define IPPROTO_IPV6      41
#endif
#ifndef IPV6_MTU_DISCOVER
#define IPV6_MTU_DISCOVER  23
#endif
#ifndef IPV6_PMTUDISC_DONT
#define IPV6_PMTUDISC_DONT 0
#endif
#ifndef IP_MTU
#define IP_MTU            14
#endif
#ifndef IPV6_MTU
#define IPV6_MTU          24
#endif
#ifndef IPV6_V6ONLY
#define IPV6_V6ONLY       26
#endif
#ifndef SO_DOMAIN
#define SO_DOMAIN         39
#endif

/* One resolved remote endpoint. len == 0 means "this family has no record". */
typedef struct {
    struct sockaddr_storage sa;
    socklen_t len;
} awg_addr_t;

/* Ports AWG_REMOTE allows. A server that redirects a whole band of ports to
 * its AmneziaWG port lets the client pick a fresh one per connection, so one
 * blocked port stops being fatal. 32 ranges is well past what such a setup
 * hands out (20 blocks today) and keeps the set a flat, cheap struct. */
#define AWG_MAX_PORT_RANGES 32

typedef struct { uint16_t lo, hi; } port_range_t;   /* lo == hi — single port */

typedef struct {
    port_range_t r[AWG_MAX_PORT_RANGES];
    uint8_t  n;
    uint32_t total;      /* sum of (hi-lo+1) — the weight for a uniform draw */
} portset_t;

/* Port rotation (AWG_PORT_ROTATE, AWG_PORT_ROTATE_MB). With a port list in
 * AWG_REMOTE the tunnel moves to another server port from time to time, in two
 * steps that never meet on the hot path:
 *
 *   due     the main loop raises a flag once the port has served a timer drawn
 *           at random from AWG_PORT_ROTATE, or carried a volume drawn from
 *           AWG_PORT_ROTATE_MB, whichever comes first (rot_is_due());
 *   move    the c2s thread acts on the flag at the first batch that finds the
 *           tunnel quiet and carries something the server answers
 *           (rot_window()) — by day that waits for a lull, at night it is the
 *           next DNS query or netwatch probe.
 *
 * The move is one connect() on the same socket: local port, GRO, buffers and
 * counters carry over, and the server follows on that very packet the way
 * WireGuard follows a roaming peer. Whatever it had already sent to the old
 * port is not lost: a second socket on the same local port, connected to the
 * old one, keeps hearing it until ROT_GRACE_MS after the new port answered,
 * and the main loop forwards it.
 * The new flow opens the way a fresh connection does, with junk and I1-I5.
 * Until the new port answers every packet goes out on both ports: the server
 * takes whichever copy comes first and drops the other as a replay, so the old
 * path carries everything while the new one proves itself, and a new port that
 * never answers costs nothing but ROT_VERIFY_DUAL_MS of doubled sends. The
 * copy for the old port leaves ROT_LAG_MS after the new one: past a balancer
 * each port is a path of its own, and on a long route one can be 25 ms slower
 * than another (measured to Los Angeles), so a copy sent second on the old,
 * faster path used to win every race — the server stayed put, the new port
 * never heard back, and nearly every move fell back. A port that is dead
 * costs that lag on what the old port carries, for ROT_VERIFY_DUAL_MS: long
 * enough for a sparse tunnel to send something the server answers, and for
 * a far one under load to get that answer back. No
 * answer by then, or an ICMP refusal, and the socket goes back to the old
 * port, whose NAT entries are all still alive; the session keys are untouched
 * either way. Without the second socket there is no doubling and the wait is
 * ROT_VERIFY_MS. Ticks are the main loop's 5 s.
 *
 * A tunnel that never goes quiet — the main route of a busy household — would
 * keep its port all day. After ROT_FORCE_S of being due it moves under load,
 * the same way, on hardware that can afford it (AWG_PORT_ROTATE_SOFT). */
#define ROT_IDLE_S      30    /* no busy tick for this long, either way */
#define ROT_QUIET_BYTES 65536 /* bytes one tick may carry one way and still count as
                               * idle. Counted in bytes, not packets: the router's own
                               * netwatch probes, DNS and push heartbeats run a steady
                               * 2-4 packets a second (measured on a hAP ax2 at night),
                               * yet only ~10 KB a tick; anybody actually using the
                               * tunnel moves hundreds */
#define ROT_WARM_TICKS  6     /* an init moves the port only if the client sent within
                               * this many ticks: its session is alive, so the init is
                               * a rekey, not a cold start with packets queued behind */
#define ROT_VERIFY_MS   2000  /* the new port must answer within this */
#define ROT_VERIFY_DUAL_MS 3000 /* ...while the old port still carries everything */
#define ROT_FORCE_S     900   /* due this long without a quiet spell: move under load */
#define ROT_GRACE_MS    3000  /* the old port is still heard this long after the new one answered */
#define ROT_LAG_MS      50    /* the old port's copy waits this long behind the new one */
#define ROT_LAG_N       256   /* copies waiting at once; past that they go at once */
#define ROT_LAG_PKT     1600  /* a copy larger than this goes at once */
#define ROT_RETRY_TICKS 60    /* after a silent port, the next try is 5 min away */
#define ROT_BAD_N       8     /* ports that stayed silent, skipped by the draw */
#define ROT_IDLE        0
#define ROT_PENDING     1     /* moved, waiting for the new port to answer */
#define ROT_PKT_USER    1     /* rot_window(): the batch carries somebody's packet */
#define ROT_PKT_INIT    2     /* ...or a handshake init */

#define STATE_EP_MAX     64          /* "port address": INET6_ADDRSTRLEN and a port fit */
#define WARP_SAVE_GAP_MS 3600000u    /* a changed WARP endpoint goes to flash at most hourly */

typedef struct {
    uint32_t t_lo, t_hi;      /* timer span, ticks; 0 = none */
    uint32_t mb_lo, mb_hi;    /* volume span, MB; 0 = none */
    uint32_t idle;            /* ticks that must pass with no busy tick */
    uint32_t retry;           /* ticks from a silent port to the next try */
    uint32_t force;           /* ticks of being due before a move under load */
} rot_cfg_t;

/* The main loop's view of the port in use: when it falls due. */
typedef struct {
    uint32_t deadline;        /* tick the drawn timer runs out */
    uint32_t retry;           /* no flag before this tick */
    uint64_t bytes;           /* carried on this port, both ways */
    uint64_t vol;             /* drawn volume that makes it due, 0 = none */
} rot_sched_t;

/* Normal mode: how many sender indexes of the client's handshake initiations
 * are kept, see init_idx_note(). */
#define AWG_INIT_IDX_N 4

typedef struct {
    /* === Hot fields === */
    awg_config_t *cfg;              /* 8B */
    int listen_fd;                  /* 4B */
    _Atomic int remote_fd;          /* 4B */
    _Atomic int remote_fd2;         /* 4B — Happy Eyeballs probe socket, -1 = none */
    _Atomic int stopped;            /* 4B */
    _Atomic int has_client;         /* 4B */
    _Atomic int last_active;        /* 4B */
    _Atomic int last_remote_rx;     /* 4B — set when data received from remote (normal mode: that parsed as AmneziaWG) */
    _Atomic int client_init;        /* 4B — client sent a WG handshake init */
    _Atomic int he_reset;           /* 4B — drop the learned family on next dial */
    _Atomic int reconnect_needed;   /* 4B */
    /* First-event flags (one per connection — touched once after start/reconnect) */
    _Atomic uint8_t fe_init_seen;       /* WG handshake init seen from client */
    _Atomic uint8_t fe_init_sent;       /* AWG handshake init sent to remote */
    _Atomic uint8_t fe_remote_pkt;      /* any packet received from remote */
    _Atomic uint8_t fe_resp_received;   /* AWG handshake response received */
    _Atomic uint8_t fe_resp_sent;       /* WG handshake response delivered to client */
    _Atomic uint8_t fe_transport_c2s;   /* first transport packet to remote */
    _Atomic uint8_t fe_transport_s2c;   /* first transport packet to client */
    /* The MTU hint is advice about the config, not about this connection, and
     * the config cannot change while the process runs — so unlike the flags
     * above this one is never reset, or the same warning repeats verbatim on
     * every reconnect. */
    _Atomic uint8_t fe_mtu_hint;
    /* Size an outgoing datagram may reach before log_frag_warn() speaks: 1500
     * at start, the path MTU once an ICMP taught it, INT_MAX once said. */
    _Atomic int frag_lim;
    cliaddr_t client_addr;          /* 16B v4 / 28B v6 */
    socklen_t cli_len;              /* 4B — namelen for every client-leg msg */
    int gso_ok;                     /* 4B */
    int gro_enabled;                /* 4B */
    int c2s_headroom;               /* 4B — bytes reserved before recv_c2s data */
    int s2c_headroom;               /* 4B — bytes reserved before recv_s2c data */
    uint16_t h4_idx[AWG_MAX_PROFILES];
    fastrand_t rng;                 /* 8B — cold paths (init, H4 ring) */
    fastrand_t rng_c2s;             /* 8B — c2s thread only */
    fastrand_t rng_s2c;             /* 8B — s2c thread only */

    /* === Warm: batch I/O === */

    /* Batch I/O buffers. With a sender thread (AWG_TX_*) a direction works
     * in its ring's slots instead. */
    batch_in_t recv_c2s;
    batch_out_t send_c2s;
    batch_in_t recv_s2c;            /* non-GRO path */
    batch_out_t send_s2c;

    /* === Cold: init/reconnect === */
    cliaddr_t listen_addr;
    int listen_family;              /* AF_INET or AF_INET6 */
    /* Remote is the only leg that speaks both families. The socket is
     * connect()ed and every send goes through send(), so nothing on the hot
     * path ever looks at these. */
    awg_addr_t remote;              /* endpoint behind remote_fd */
    /* Its family, for the c2s hot path: p->remote itself is rewritten under
     * remote_mu by a reconnect or a port rotation, the family only on dial. */
    _Atomic int remote_v6;
    awg_addr_t remote_alt;          /* endpoint behind remote_fd2 (probe) */
    char remote_host[256];
    uint16_t remote_port;            /* the port this connection is dialing */
    portset_t remote_ports;          /* every port AWG_REMOTE allows */
    int auto_src_port;
    int local_port;
    int path_mtu;                    /* last one check_path_mtu() reported, main loop only */

    /* Learned transport preference: which family to dial first. Read from
     * cfg->state_file at init, updated at most once per run (state_written) so
     * a flapping link cannot turn into a write loop on the router's flash. */
    int prefer6;
    int state_written;
    int disk6;                       /* the preference as the file holds it */

    /* Cloudflare WARP keeps a session on the port it began on: the endpoint
     * that answered is kept through every reconnect that is not its own
     * silence, and remembered in the state file for the next run. s2c only,
     * like prefer6; remote_dead is the main loop's verdict on that silence. */
    int warp;                        /* read-only once the threads run */
    int port_keep;                   /* the port answered: the next dial keeps it */
    _Atomic int remote_dead;         /* main: the endpoint went silent, move on */
    char ep_disk[STATE_EP_MAX];      /* "port address" as the file holds it */
    uint64_t ep_saved_ms;            /* last write of it, 0 = none this run */

    /* Happy Eyeballs: c2s keeps a copy of the first packet it sends so the
     * probe can replay it on the other family. Published by the release store
     * to he_sent; he_pkt/he_pkt_len are plain fields behind it. he_evfd wakes
     * the probe the moment that happens, so the head start is measured from
     * the send and not from whenever poll() next returns. */
    _Atomic int he_sent;
    uint64_t he_sent_ms;
    int he_pkt_len;
    int he_evfd;
    uint8_t he_pkt[BUF_SIZE + AWG_PACKET_HEADROOM];

    uint32_t cps_counter;
    uint8_t *junk_buf;
    int *junk_sizes;

    int signal_fd;
    int timer_fd;

    /* Spin-drain budget in force, in microseconds. Lives here rather than in
     * cfg because the self-tuning controller rewrites it while the reader
     * threads are running. */
    _Atomic int spin_us;

    /* Receive-buffer request in force for the remote socket (rb_step). Atomic
     * because a reconnect opens the new socket from the reader thread, and it
     * must start at what the traffic already earned, not at the floor. */
    _Atomic int rb_remote;

    /* Throughput/loss accounting. Bumped once per batch, not per packet, so
     * the hot path pays one relaxed add per recvmmsg/sendmmsg round. A packet
     * counted in rx but not in tx was dropped by us — that is the number the
     * kernel counters cannot show, because the drop happens in userspace when
     * a send returns EAGAIN/ENOBUFS and the rest of the batch is abandoned.
     *
     * 32 bits, not 64: ARMv5 has no 64-bit atomic instruction, so a `_Atomic
     * unsigned long long` there turns into calls to libatomic that a static
     * build does not link, and the armv5 target stops building altogether.
     * Nothing is lost — only differences between samples are ever used, and
     * unsigned subtraction stays correct across the wrap. */
    _Atomic uint32_t st_c2s_rx;
    _Atomic uint32_t st_c2s_tx;
    _Atomic uint32_t st_c2s_drop;
    _Atomic uint32_t st_s2c_rx;
    _Atomic uint32_t st_s2c_tx;
    _Atomic uint32_t st_s2c_drop;

    /* Segment offload, per direction: how many sendmsg calls carried a
     * coalesced run, and how many packets those runs held. segs/msgs is the
     * average run length — 1.0 means the offload is doing nothing, and until
     * these existed there was no way to tell that from the outside. */
    _Atomic uint32_t st_c2s_gso_msgs;
    _Atomic uint32_t st_c2s_gso_segs;
    _Atomic uint32_t st_s2c_gso_msgs;
    _Atomic uint32_t st_s2c_gso_segs;

    uint8_t cps_bufs[5][1500];
    int cps_lens[5];

    /* GRO state — s2c */
    uint8_t gro_buf[GRO_BUF_SIZE];
    struct iovec gro_iov;
    struct msghdr gro_hdr;
    uint8_t gro_cmsg[32];

    /* GRO state — c2s */
    uint8_t gro_buf_c2s[GRO_BUF_SIZE];
    struct iovec gro_iov_c2s;
    struct msghdr gro_hdr_c2s;
    uint8_t gro_cmsg_c2s[32];
    cliaddr_t gro_addr_c2s;
    int gro_enabled_c2s;

    /* === Large cold arrays === */
    prof_cache_entry_t prof_cache[PROF_CACHE_SIZE];
    uint32_t h4_ring[AWG_MAX_PROFILES][H4_RING_SIZE];
    session_entry_t sessions[SESSION_TABLE_SIZE];
    /* Server mode: our WireGuard's index -> session slot + 1, see
     * session_set_server_index(). */
    _Atomic uint32_t sidx_map[SESSION_TABLE_SIZE];

    /* Last, so the layout of everything above stays as it was. */
    csprng_t cs_c2s;                /* I-packets and junk, c2s thread only */
    csprng_t cs_s2c;                /* I-packets and junk, s2c thread only */

    /* Port rotation, see ROT_*. tick is the main loop's clock; the I/O
     * threads stamp it on what they carry. */
    _Atomic uint32_t tick;
    _Atomic int rot_due;             /* main raises it; a confirmed move or a silent port drops it */
    _Atomic int rot_changed;         /* the port changed (move confirmed, reconnect): draw anew */
    _Atomic int rot_failed;          /* a port stayed silent: back off */
    _Atomic int rot_state;           /* ROT_IDLE / ROT_PENDING */
    _Atomic uint32_t s2c_busy_tick;  /* last tick the server sent > ROT_QUIET_BYTES */
    _Atomic uint32_t rot_bytes_c2s;  /* bytes carried; one writer each, wrap freely */
    _Atomic uint32_t rot_bytes_s2c;
    int rot_on;                      /* read-only once the threads run */
    rot_cfg_t rot;
    uint16_t rot_from, rot_to;       /* written before rot_state turns PENDING */
    uint64_t rot_t0_ms;              /* c2s writes it before rot_state turns PENDING */
    uint16_t rot_bad[ROT_BAD_N];     /* c2s only */
    int rot_bad_i;
    _Atomic int rot_old_fd;          /* the old port, still heard; c2s opens, main closes */
    _Atomic int rot_force;           /* main: due for ROT_FORCE_S, a move under load is due */
    _Atomic int rot_dual;            /* c2s sends on both ports until the new one answers */
    _Atomic uint32_t rot_twice;      /* packets that went out on both ports this move */
    _Atomic int rot_refused;         /* the new port answered with ICMP "unreachable" */
    _Atomic int rot_won;             /* s2c: the new port answered this move */
    _Atomic uint32_t rot_ans_ms;     /* s2c: when it did, ms into the move; 0 = not yet */
    /* c2s only: copies for the old port waiting out ROT_LAG_MS, oldest first.
     * Allocated at the first move, so a tunnel that never moves never pays. */
    struct rot_lag {
        uint64_t due_us;
        uint16_t len;
        uint8_t b[ROT_LAG_PKT];
    } *rot_lag;
    uint32_t rot_lag_head, rot_lag_n;
    int rot_soft_on;                 /* moves under load allowed: read-only once running */
    int main_epfd;                   /* the main loop's epoll, for rot_old_fd */
    /* The main loop's batch for what the old port still receives. Under load
     * that is a round trip's worth of the download, too much for one
     * datagram per wake. */
    struct {
        uint8_t bufs[BATCH_SIZE][BUF_SIZE + AWG_PACKET_HEADROOM];
        struct mmsghdr in[BATCH_SIZE];
        struct iovec in_iov[BATCH_SIZE];
        struct mmsghdr out[BATCH_SIZE];
        struct iovec out_iov[BATCH_SIZE];
        cliaddr_t addrs[BATCH_SIZE];
    } rot_drain;
    /* Serialises the cold-path rewrites of the remote endpoint: a rotation in
     * the c2s thread against a reconnect or the Happy Eyeballs swap in the s2c
     * one. The hot paths never take it. */
    pthread_mutex_t remote_mu;
    pthread_t t_s2c;            /* for moving it off WireGuard's core */
    pthread_t t_tx[2];          /* sender threads (c2s, s2c), same reason */
    _Atomic int tx_up[2];       /* ...and whether each exists */
    _Atomic uint32_t wg_probe_since; /* listen socket connected for that probe, since (s); 0 = no */

    /* Normal mode: the sender indexes of the client's last handshake
     * initiations. The c2s thread reads them in the clear, as the local
     * WireGuard wrote them, and is the only one to add; the s2c thread (and the
     * main thread, for the old socket of a port rotation) read, and spend one
     * with compare-and-swap when its response is accepted. */
    _Atomic uint32_t init_idx[AWG_INIT_IDX_N];
    uint32_t init_idx_pos;
    /* Normal mode: a handshake response that answers one of the client's
     * initiations came since the last tick (see response_answers_init). */
    _Atomic int last_remote_resp;
    /* Server mode with AWG_FALLBACK: where datagrams that are not ours go.
     * NULL = off, and then nothing reads it but one test per batch. */
    struct awg_fb *fb;
} proxy_t;

/* Session table operations */
static inline session_entry_t *session_get_entry(proxy_t *p, uint32_t index) {
    uint32_t slot = index & SESSION_TABLE_MASK;
    for (int i = 0; i < 4; i++) {
        uint32_t s = (slot + i) & SESSION_TABLE_MASK;
        if (atomic_load_explicit(&p->sessions[s].valid, memory_order_acquire) &&
            p->sessions[s].sender_index == index)
            return &p->sessions[s];
    }
    return NULL;
}

static inline session_entry_t *session_put_prof(proxy_t *p, uint32_t index,
                                                const cliaddr_t *addr, int prof) {
    uint32_t slot = index & SESSION_TABLE_MASK;
    for (int i = 0; i < 4; i++) {
        uint32_t s = (slot + i) & SESSION_TABLE_MASK;
        if (!atomic_load_explicit(&p->sessions[s].valid, memory_order_acquire) ||
            p->sessions[s].sender_index == index) {
            int preserve_peer = atomic_load_explicit(&p->sessions[s].valid, memory_order_relaxed) &&
                                p->sessions[s].sender_index == index;
            p->sessions[s].sender_index = index;
            p->sessions[s].addr = *addr;
            if (!preserve_peer) {
                atomic_store_explicit(&p->sessions[s].peer_slot, -1, memory_order_relaxed);
                atomic_store_explicit(&p->sessions[s].server_index, 0, memory_order_relaxed);
            }
            atomic_store_explicit(&p->sessions[s].prof, prof, memory_order_relaxed);
            atomic_store_explicit(&p->sessions[s].valid, 1, memory_order_release);
            return &p->sessions[s];
        }
    }
    p->sessions[slot].sender_index = index;
    p->sessions[slot].addr = *addr;
    atomic_store_explicit(&p->sessions[slot].peer_slot, -1, memory_order_relaxed);
    atomic_store_explicit(&p->sessions[slot].server_index, 0, memory_order_relaxed);
    atomic_store_explicit(&p->sessions[slot].prof, prof, memory_order_relaxed);
    atomic_store_explicit(&p->sessions[slot].valid, 1, memory_order_release);
    return &p->sessions[slot];
}

static inline void session_put(proxy_t *p, uint32_t index, const cliaddr_t *addr) {
    session_put_prof(p, index, addr, 0);
}

static inline cliaddr_t *session_get(proxy_t *p, uint32_t index) {
    session_entry_t *entry = session_get_entry(p, index);
    return entry ? &entry->addr : NULL;
}

static inline void session_set_peer_slot(session_entry_t *entry, int peer_slot) {
    if (entry)
        atomic_store_explicit(&entry->peer_slot, peer_slot, memory_order_relaxed);
}

static inline int session_get_peer_slot(session_entry_t *entry) {
    return entry ? atomic_load_explicit(&entry->peer_slot, memory_order_relaxed) : -1;
}

/* Find client entry when only one unique client exists in session table */
static inline session_entry_t *session_find_sole_entry(proxy_t *p) {
    session_entry_t *found = NULL;
    for (int i = 0; i < SESSION_TABLE_SIZE; i++) {
        if (!atomic_load_explicit(&p->sessions[i].valid, memory_order_acquire))
            continue;
        if (!found) {
            found = &p->sessions[i];
        } else if (!cliaddr_eq(&found->addr, &p->sessions[i].addr)) {
            return NULL; /* multiple clients */
        }
    }
    return found;
}

/* Find client address when only one unique client exists in session table */
static inline cliaddr_t *session_find_sole_client(proxy_t *p) {
    session_entry_t *entry = session_find_sole_entry(p);
    return entry ? &entry->addr : NULL;
}

/* First live entry belonging to a peer. Used to aim a server-initiated
 * handshake once its MAC1 has named the peer. */
static inline session_entry_t *session_find_by_peer(proxy_t *p, int peer_slot) {
    if (peer_slot < 0) return NULL;
    for (int i = 0; i < SESSION_TABLE_SIZE; i++) {
        if (!atomic_load_explicit(&p->sessions[i].valid, memory_order_acquire))
            continue;
        if (atomic_load_explicit(&p->sessions[i].peer_slot, memory_order_relaxed)
                == peer_slot)
            return &p->sessions[i];
    }
    return NULL;
}

/* Retire the entries a peer left at addresses it no longer uses.
 *
 * Nothing else ever clears this table, and a client that comes back from a new
 * address (a DHCPv6 lease that renewed into a different one, say) simply adds
 * entries beside the old ones. Two entries with different addresses stop
 * looking like one client, so session_find_sole_entry() returns NULL and every
 * server-initiated handshake is dropped from then on — permanently, since
 * nothing expires. Once a handshake has identified the peer, its entries at
 * *other* addresses are provably dead: that client is not there any more.
 * Entries at the current address are left alone, because a rekey legitimately
 * keeps the previous session alive for packets still in flight. */
static inline void session_drop_moved_peer(proxy_t *p, int peer_slot,
                                           const cliaddr_t *cur) {
    if (peer_slot < 0 || !cur) return;
    for (int i = 0; i < SESSION_TABLE_SIZE; i++) {
        if (!atomic_load_explicit(&p->sessions[i].valid, memory_order_acquire))
            continue;
        if (atomic_load_explicit(&p->sessions[i].peer_slot, memory_order_relaxed)
                != peer_slot)
            continue;
        if (cliaddr_eq(&p->sessions[i].addr, cur))
            continue;
        atomic_store_explicit(&p->sessions[i].valid, 0, memory_order_release);
    }
}

/* Server mode: remember the index our WireGuard gave this session (the
 * sender_index of its handshake response). A client's transport carries that
 * index, never its own, so it is the only handle a client that moved can be
 * recognised by. The map is direct-mapped and advisory: a lost or stale slot
 * only means that session waits for its next handshake to be found again. */
static inline void session_set_server_index(proxy_t *p, session_entry_t *e,
                                            uint32_t sidx) {
    if (!e || !sidx) return;
    atomic_store_explicit(&e->server_index, sidx, memory_order_relaxed);
    atomic_store_explicit(&p->sidx_map[sidx & SESSION_TABLE_MASK],
                          (uint32_t)(e - p->sessions) + 1, memory_order_release);
}

static inline session_entry_t *session_get_by_server_index(proxy_t *p,
                                                           uint32_t sidx) {
    if (!sidx) return NULL;
    uint32_t ref = atomic_load_explicit(&p->sidx_map[sidx & SESSION_TABLE_MASK],
                                        memory_order_acquire);
    if (!ref) return NULL;
    session_entry_t *e = &p->sessions[ref - 1];
    if (!atomic_load_explicit(&e->valid, memory_order_acquire) ||
        atomic_load_explicit(&e->server_index, memory_order_relaxed) != sidx)
        return NULL;
    return e;
}

/* A client's transport for session sidx came from `from`. If the session still
 * points elsewhere, the client moved: its NAT rebound, or its own proxy
 * restarted onto a new port. Follow it, as WireGuard follows a roaming peer —
 * otherwise every reply keeps going to the dead address until the client's
 * next handshake, up to two minutes later. Every entry at the old address
 * moves too: they are the same client (a rekey keeps the previous session
 * alive), and leaving them behind would make one client look like two.
 *
 * Only a packet newer than anything the session has carried (ctr, its
 * WireGuard counter) moves it, as WireGuard roams only on a packet that passed
 * its replay window. A client changing ports sends every packet down both
 * until the new one answers, and the copy from the old port comes second:
 * following it dragged replies back to the old port every time, so the new
 * one was never heard and every move fell back.
 *
 * Unlike WireGuard, the proxy cannot authenticate the packet, so whoever knows
 * a live session index can redirect its replies. They stay encrypted. A
 * counter that leaps further ahead than SESSION_CTR_LEAP is not believed, so a
 * forged one cannot lock the client out for longer than the session lives.
 *
 * Returns the entry whose address changed, NULL when nothing moved. The entry
 * is handed back because looking it up again afterwards is not safe: the s2c
 * thread can overwrite or drop it in between. The c2s thread is the only writer
 * of addr and of the counter; a reply read mid-update may go out once to a
 * half-written address, as with any in-place update of this table. */
#define SESSION_CTR_LEAP (1ULL << 24)

static inline session_entry_t *session_follow_client(proxy_t *p, uint32_t sidx,
                                                     const cliaddr_t *from, uint64_t ctr) {
    session_entry_t *e = session_get_by_server_index(p, sidx);
    if (!e) return NULL;
    if (e->ctr_sidx != sidx) {      /* a new session in this entry */
        e->ctr_sidx = sidx;
        e->ctr_next = 0;
    }
    uint64_t next = e->ctr_next;
    if (next && (ctr < next || ctr - next > SESSION_CTR_LEAP))
        return NULL;                /* a duplicate, a straggler or a forgery */
    e->ctr_next = ctr + 1;
    if (cliaddr_eq(&e->addr, from)) return NULL;
    cliaddr_t old = e->addr;
    for (int i = 0; i < SESSION_TABLE_SIZE; i++)
        if (atomic_load_explicit(&p->sessions[i].valid, memory_order_acquire) &&
            cliaddr_eq(&p->sessions[i].addr, &old))
            p->sessions[i].addr = *from;
    return e;
}

/* Re-check DNS records (A and AAAA) for host: 0 = cur still present,
 * 1 = cur gone, -1 = resolve error. Walks every record to tolerate
 * round-robin DNS; a record matches only when family and address both do. */
int resolve_addr_check(const char *host, const struct sockaddr *cur);

/* Persisted state. Byte 0 is the transport preference, '6' or '4'. Anything
 * else (missing file, empty path, unreadable) reads as "no preference" = 0,
 * which keeps the stock IPv4-first Happy Eyeballs order. For Cloudflare WARP
 * a second line follows: "port address", the endpoint that answered last. */
int state_read_prefer6(const char *path);
/* That line into ep, "" when there is none. */
void state_read_ep(const char *path, char *ep, int max);
/* Byte 0, then the line when ep is non-empty. */
int state_write(const char *path, int prefer6, const char *ep);

/* Split "host:port" / "[v6addr]:port". A bare IPv6 literal is rejected: the
 * port is mandatory, so brackets are the only unambiguous form. */
int parse_host_port(const char *s, char *host, int hostmax, uint16_t *port);

/* Same split, but the part after the colon is a set: "443", "443,8080",
 * "20150-20299,21500-21649". A comma cannot appear in a host — not in an IPv4
 * literal, not in a name, not inside brackets — so the two never collide.
 * Rejects an empty token, a non-digit, port 0, a port above 65535, a reversed
 * range and more than AWG_MAX_PORT_RANGES tokens. */
int parse_host_ports(const char *s, char *host, int hostmax, portset_t *ps);

/* Draw a port uniformly over the ports of the set, not over its ranges, so a
 * 150-port block does not weigh the same as a single port. `avoid` (the port
 * just abandoned) gets one redraw. */
uint16_t portset_pick(const portset_t *ps, fastrand_t *rng, uint16_t avoid);

/* "30m-2h", "1800-7200", "45m" when time (s/m/h, bare = seconds); "800-1200",
 * "1G" otherwise (MB, G = 1024 MB). A single value is a span of one. Returns 0;
 * anything it does not understand leaves *lo = *hi = 0 and returns -1. */
int rot_parse_span(const char *s, int time, uint32_t *lo, uint32_t *hi);

/* Ticks and MB for the configured spans. A timer shorter than ROT_IDLE_S or
 * the back-off shortens those too, or it could never run out in time. */
rot_cfg_t rot_cfg_make(uint32_t t_lo_s, uint32_t t_hi_s, uint32_t mb_lo, uint32_t mb_hi);

/* Uniform draw over [lo, hi]. */
uint32_t rot_draw(uint32_t lo, uint32_t hi, fastrand_t *rng);

/* A fresh schedule for the port that started serving at tick now. */
void rot_sched_reset(rot_sched_t *s, const rot_cfg_t *c, uint32_t now, fastrand_t *rng);

/* Has the port in use fallen due at tick now? */
int rot_is_due(const rot_cfg_t *c, const rot_sched_t *s, uint32_t now);

/* May a batch seen at tick `now` move the port? busy is the last tick either
 * direction carried more than ROT_QUIET_BYTES, client the last tick the client
 * sent anything, what the ROT_PKT_* it carries: keepalives draw no answer and
 * cannot vouch for a new port, an init only does when the session is alive.
 * Tick arithmetic is unsigned, so the wrap is harmless. */
int rot_window(const rot_cfg_t *c, uint32_t now, uint32_t busy, uint32_t client, int what);

/* The remote's silence, judged once per 5 s tick of the main loop: the tunnel
 * dropping what it learned (reconnect), a closed port giving way to the next
 * (port hopping) and a profile that is never answered giving way to the next
 * stage of a chain. A datagram only counts as an answer when it parses as
 * AmneziaWG, and while the client's handshake initiation is unanswered only a
 * handshake response does. Whatever else the remote sends proves nothing: a
 * server that shares its port with a website, or a DPI box that answers with
 * its own datagrams, would keep a wedged tunnel waiting for ever. */
typedef struct {
    int silent;        /* consecutive ticks without proof that the remote answers */
    int unanswered;    /* an initiation went out and no handshake response came since */
    int hop_rounds;    /* port hops since the last proof */
    int fb_count;      /* ticks the client sent and the remote did not answer, for the chain */
} silence_t;

typedef struct {
    int active;        /* a packet moved either way since the last tick */
    int rx;            /* the remote sent something that parses (reverse and server mode: anything) */
    int resp;          /* a handshake response came that answers one of the client's initiations (response_answers_init) */
    int init;          /* the client sent a handshake initiation */
} silence_in_t;

typedef struct {
    int checks_needed; /* AWG_TIMEOUT in ticks */
    int hop_checks;    /* ticks that make a port give way, 0 = one port, no hopping */
    int fb_checks;     /* ticks that make a profile give way, 0 = no chain */
} silence_cfg_t;

enum {
    SIL_SWITCH_PROFILE = 1,   /* the profile has not been answered: the next stage */
    SIL_HOP            = 2,   /* no answer on this port: another one */
    SIL_HE_RESET       = 4,   /* ...and the family settled on may be the dead one */
    SIL_RECONNECT      = 8,   /* silent for the whole timeout while the tunnel handshakes */
};

/* One tick: what to do about it, as SIL_* flags. */
unsigned silence_tick(silence_t *s, const silence_in_t *in, const silence_cfg_t *c);

/* Normal mode: the sender index of a handshake initiation the client sent,
 * remembered with the last AWG_INIT_IDX_N before it. WireGuard picks a new one
 * for every initiation, retries included, and the response to it carries it as
 * its receiver index. 0 is no index. c2s thread only. */
void init_idx_note(proxy_t *p, uint32_t idx);

/* The response to the initiation came: its index is spent, and the result says
 * whether it was one of those kept. The receiver index of a transport packet
 * (and of a cookie reply) of the session that initiation made is the same
 * number, and where the layout of the profile puts the bytes of a "response"
 * over them (no header protection, trailers, S2 = S4 - 4 or S2 = S3 - 4) the
 * index would name every packet of the session whose padding happened to look
 * like a response's type: about |H2| / 2^32 of the client's whole downstream.
 * Spent, it names nothing. Compare-and-swap: the s2c thread and the main thread
 * (the old socket during a port rotation) can both get here, and c2s may be
 * writing a newer index into the slot. */
int init_idx_take(proxy_t *p, uint32_t rcv);

/* Does this datagram, as it came off the wire (profile pr, header protection
 * still on, ks as for transform_inbound_profile), have the size and type of a
 * handshake response whose receiver index is one of those sender indexes? The
 * server we dialled wrote it in answer to ours, and no datagram that is not an
 * answer can carry it (a chance of 2^-32 for each). The transform then takes
 * it for a response before a cookie reply or transport data it also looks like
 * (resp_proved). Read-only: the index is spent by init_idx_take() when the
 * response is accepted. */
int response_names_init(const proxy_t *p, const awg_profile_t *pr, const uint8_t *pkt, int n,
                        awg_hp_ks_t *ks);

/* Is this handshake response, as the local WireGuard will read it (type and
 * sizes of plain WireGuard), the answer to one of the client's initiations?
 * Its receiver index is one of those sender indexes (spent here), or its MAC1
 * verified against AWG_CLIENT_PUB (mac1_proved), which fails when the hub does
 * not rewrite that MAC1 for this client: either counts. Nothing else that
 * parses as a response is taken for one. */
int response_answers_init(proxy_t *p, int mac1_proved, const uint8_t *wg_resp, int n);

/* Path MTU assumed until the kernel learns a smaller one from ICMP. */
#define AWG_PATH_MTU 1500

/* A learned path MTU worth acting on. Every IPv4 path carries 576 bytes and
 * every IPv6 one 1280, so a smaller reading is a link caught going down (68,
 * the IPv4 minimum, came from a switch port that kept flapping, #76) — and the
 * MTU it would advise is "0 or lower". 1500 and up is the default, nothing
 * learned. */
static inline int awg_path_mtu_usable(int mtu) {
    return mtu >= 576 && mtu < AWG_PATH_MTU;
}

/* Largest WireGuard MTU whose full-size transport packet still fits a path
 * of path_mtu bytes:
 *   IP(20|40) + UDP(8) + S4 + WG hdr(16) + round_up(mtu,16) + tag(16) <= path_mtu
 * The IPv6 header is 20 bytes longer, so the same config needs a lower MTU —
 * the reason wg-quick picks 1420 for IPv4 and 1400 for IPv6. */
static inline int awg_max_wg_mtu(int path_mtu, int s4, int ipv6) {
    int room = path_mtu - (ipv6 ? 80 : 60) - s4;
    if (room < 0) room = 0;
    return (room / 16) * 16;
}

/* Segment size of a coalesced UDP read, 0 when the kernel did not coalesce. */
int gro_seg_size(const struct msghdr *hdr);

/* How many packets from the head of a batch one UDP_SEGMENT send can carry;
 * 0 when nothing can be coalesced. addrs non-NULL splits the run by
 * destination (unconnected socket). */
int gso_run_len(const struct iovec *iov, const cliaddr_t *addrs, int count);

/* Perf knobs vs the hardware the container actually got, see perf_fit_hw(). */
#define PERF_MIN_CPUS     4
#define PERF_FEW_CPUS     1   /* fewer than PERF_MIN_CPUS: the whole set dropped */
#define PERF_NO_C2S_CPU   2   /* AWG_CPU_C2S names a core this process cannot use */
#define PERF_NO_S2C_CPU   4
#define PERF_RPS_TRIMMED  8   /* AWG_RPS lost the cores the threads are pinned to */
#define PERF_RPS_DROPPED 16   /* ...and nothing was left of it */
#define PERF_32BIT       32   /* a 32-bit CPU: the whole set dropped */
int perf_fit_hw(awg_config_t *cfg, int ncpu, uint32_t allowed, int wide);

/* Nothing set by hand on a strong router: the set the proxy picks for itself. */
#define PERF_AUTO_RT     10
#define BATCH_WAIT_AUTO_US 300
/* A batch smaller than this goes out from the reader while its sender idles:
 * handing over the ACKs of a download cost it 6 % (hAP ax²). */
#define TX_MIN_AUTO       8
void perf_auto_defaults(awg_config_t *cfg, uint32_t allowed);
int perf_rt_possible(void);
int awg_v6_src_usable(const struct in6_addr *src, const struct in6_addr *dst);

/* Keep the threads off the core WireGuard sends this tunnel from. */
#define PERF_MOVED_C2S    1
#define PERF_MOVED_S2C    2
#define PERF_MOVED_RPS    4
#define PERF_MOVED_TXC    8   /* c2s sender thread */
#define PERF_MOVED_TXS   16   /* s2c sender thread */

/* Threads that may be pinned: c2s, s2c and the two senders (AWG_TX_*). */
#define PERF_THREADS      4
static inline int perf_moved_flag(int t) {
    return t == 0 ? PERF_MOVED_C2S : t == 1 ? PERF_MOVED_S2C : t == 2 ? PERF_MOVED_TXC : PERF_MOVED_TXS;
}

/* Real-time priority of a thread: AWG_RT_C2S/_S2C/_TX (stored +1, 0 = unset)
 * over AWG_RT. Index 0 c2s, 1 s2c, 2 both senders. */
static inline int thr_rt(const awg_config_t *cfg, int t) {
    if (t > 2) t = 2;
    return cfg->rt_thr[t] ? cfg->rt_thr[t] - 1 : cfg->rt_prio;
}

/* Each thread's pin, NULL for a sender that is off. */
static inline void perf_pins(awg_config_t *cfg, int *pin[PERF_THREADS]) {
    pin[0] = &cfg->cpu_c2s;
    pin[1] = &cfg->cpu_s2c;
    pin[2] = cfg->tx_on[0] > 0 ? &cfg->cpu_tx[0] : NULL;
    pin[3] = cfg->tx_on[1] > 0 ? &cfg->cpu_tx[1] : NULL;
}

/* Cores with a pinned real-time thread: RPS there loses to it. */
static inline uint32_t perf_rt_cores(awg_config_t *cfg) {
    int *pin[PERF_THREADS];
    perf_pins(cfg, pin);
    uint32_t m = 0;
    for (int t = 0; t < PERF_THREADS; t++)
        if (pin[t] && *pin[t] >= 0 && *pin[t] < 32 && thr_rt(cfg, t) > 0) m |= 1u << *pin[t];
    return m;
}
int perf_avoid_wg_core(awg_config_t *cfg, int wg_core, uint32_t allowed);
/* A router the proxy is not the bottleneck on: 64-bit, four cores or more. */
static inline int hw_strong(int ncpu, int wide) { return wide && ncpu >= PERF_MIN_CPUS; }

/* Receive buffer sized by the traffic, see rb_step(). Values are setsockopt
 * requests: the kernel doubles them. */
#define RB_FLOOR     212992   /* the kernel's own rmem_default */
#define RB_QUEUE_MS  50       /* how much traffic, in time, a buffer may hold */
#define RB_TRUESIZE  2304     /* kernel accounting for one full-size datagram */
typedef struct {
    uint32_t pv_pkts;
    uint32_t peak_pps;
    int req;                  /* request in force */
} rb_ctl_t;
int rb_for_rate(uint32_t pps, int cap);
int rb_step(rb_ctl_t *c, uint32_t pkts, int secs, int cap);

/* Per-CPU drops and budget squeezes of the kernel backlog, see softnet_parse(). */
#define SN_MAX       32
#define SN_LOG_CPUS  5     /* a stats line names at most this many cores: RouterOS
                            * cuts a container's log line at 179 characters */
typedef struct {
    int n;
    uint32_t drop[SN_MAX], sq[SN_MAX];
} softnet_t;
int softnet_parse(const char *buf, int len, softnet_t *out);

/* Initialize proxy. Returns 0 on success. */
int proxy_init(proxy_t *p, awg_config_t *cfg,
               const char *listen_str, const char *remote_str, int src_port);

/* Run proxy event loop. Blocks until signal or error. Returns 0 on clean shutdown. */
int proxy_run(proxy_t *p);

#endif
