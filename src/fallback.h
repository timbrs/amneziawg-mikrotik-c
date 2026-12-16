#ifndef AWG_FALLBACK_H
#define AWG_FALLBACK_H

/* Server mode: what is not AmneziaWG goes to a real service.
 *
 * With AWG_FALLBACK=host:port the listening port also answers whoever is not
 * a client. A source with a live session is ours and everything it sends is
 * handled as before. Any other source is ours only while it speaks AmneziaWG:
 * a handshake initiation (its MAC1 must verify, and it must not be a copy of
 * one already accepted), or a packet that names a session we hold by its
 * receiver index (a client that moved speaks before it handshakes). The rest
 * is relayed to the backend over one UDP socket per source, and what the
 * backend answers goes back to that source from the listening socket, so the
 * service on the other end sees an ordinary client and the client sees the
 * port it wrote to.
 *
 * The c2s thread only classifies and copies. The flows, their sockets and the
 * clock that closes them belong to a thread of their own (fb_thread), fed
 * through a ring: the tunnel never waits for a socket call, a flood of
 * strangers costs it one copy per datagram, and nothing here needs a lock.
 *
 * What a flood of spoofed sources can do is bounded on every side: the flows
 * are few (AWG_FALLBACK_MAX, within the ephemeral ports), opening them is
 * metered, the ones that proved they hear us are kept before the ones that
 * did not, the thread runs at a low priority off the cores the tunnel is
 * pinned to, and what the backend sends to a source that never answers is
 * held to what a QUIC server would send itself. */

#include "proxy.h"

#define FB_DEFAULT_MAX    256
#define FB_MAX_LIMIT      65535      /* a flow is a socket */
#define FB_DEFAULT_IDLE   60
#define FB_IDLE_LIMIT     86400

/* New flows: a few hundred a second after a burst of a quarter of the table
 * (at least FB_OPEN_BURST_MIN). More than that is a flood, not visitors. */
#define FB_OPEN_RATE      300
#define FB_OPEN_BURST_MIN 16
/* Before a source has shown that it hears the answers, the backend may send it
 * this many times what it received from it (RFC 9000, 8.1), and never less
 * than for FB_AMP_BASE bytes: the smallest datagram a QUIC client starts with
 * (RFC 9000, 14.1). Not for the next hub of a chain (AWG_FALLBACK_HUB): that one
 * holds the limit for each flow itself, and its answers are passed back as they are. */
#define FB_AMP_FACTOR     3
#define FB_AMP_BASE       1200
/* Flows move to the protected list at most this often (a burst of
 * FB_PROMOTE_BURST): a source can ask for it blind by sending twice, and
 * emptying the list of 192 flows must take longer than a client's keepalive. */
#define FB_PROMOTE_RATE   4
#define FB_PROMOTE_BURST  4
/* The flows may hold this fraction of the ephemeral UDP ports, no more:
 * DNS lookups, the WireGuard leg's reconnects and every other process on the
 * host draw from the same range. */
#define FB_PORT_SHARE     4
/* The thread's nice value: strangers come after the tunnel. */
#define FB_NICE           10

/* Counters since start. */
typedef struct {
    uint32_t open;                        /* flows now, those handing over included */
    uint64_t opened, evicted, expired;    /* flows made; pushed out by a newer one; gone quiet */
    uint64_t refused;                     /* flows that were not made: more than FB_OPEN_RATE a second */
    uint64_t handed;                      /* flows whose source turned into a client */
    uint64_t to_dgrams, to_bytes;         /* source -> backend */
    uint64_t from_dgrams, from_bytes;     /* backend -> source */
    uint64_t capped;                      /* answers held back: over FB_AMP_FACTOR times what the source sent */
    uint64_t dropped;                     /* ring full, no backend, send failed, answer too long, refused, capped */
} fb_stats_t;

/* proxy_init: resolve AWG_FALLBACK, size the tables. 0 on success; -1, after
 * saying why, when this target can never work. */
int fb_init(proxy_t *p);

/* proxy_run: the thread that carries the flows; needs listen_fd. */
void *fb_thread(void *arg);
/* One turn of its loop: wait up to timeout_ms (-1 = until something is due),
 * move what the ring holds to the backend, what the backend sent back to the
 * sources, close what is due. fb_thread is this in a loop; tests call it. */
void fb_step(proxy_t *p, int timeout_ms);
/* The same turn with the clock (milliseconds, CLOCK_MONOTONIC's) in the
 * caller's hands: tests make time pass without waiting for it. */
void fb_step_at(proxy_t *p, int timeout_ms, uint64_t now);
/* After p->stopped is set: let fb_thread see it. */
void fb_wake(proxy_t *p);
/* After the thread is joined: last summary, close everything. */
void fb_free(proxy_t *p);
void fb_stats(proxy_t *p, fb_stats_t *out);

/* AWG_FALLBACK_MAX against the ephemeral UDP ports of the host (the width of
 * ip_local_port_range): the flows may take FB_PORT_SHARE-th of them. */
int fb_clamp_max(int want, int ports);

/* ---- c2s thread ---- */

/* Does a live session sit at this address? */
int fb_known(const proxy_t *p, const cliaddr_t *a);
/* A session was recorded at a (a handshake, or a client that moved): from now
 * on a is a client and its flow, if any, hands over. e is the session; NULL
 * (it went away meanwhile) is ignored. */
void fb_known_note(proxy_t *p, const cliaddr_t *a, const session_entry_t *e);
/* A datagram from a source that holds no session: is it ours? It is when,
 * under any stage of the chain, it is a handshake initiation whose MAC1
 * verifies and that is not a copy of one already accepted — such a copy is a
 * stranger's, whoever captured it, with one exception: the client's own
 * replay on its other address family, which comes within FB_HE_WINDOW_MS of
 * the original and while our WireGuard has not answered it — or when it names
 * a session we hold by the receiver index it carries (a client that moved), or
 * the handshake our WireGuard started. Whatever the proxy would have thrown
 * away as junk is not. Reads the datagram only. The _at form takes the clock
 * (ms, CLOCK_MONOTONIC's); 0 reads it, and only when it is needed. */
int fb_ours(proxy_t *p, const uint8_t *pkt, int n);
int fb_ours_at(proxy_t *p, const uint8_t *pkt, int n, uint64_t now);
/* An initiation was accepted: its MAC1 (16 bytes, as WireGuard wrote it) and
 * sender index are remembered, the last FB_SEEN_SLOTS of them. Returns 1 when
 * it is new, 0 when the same bytes were accepted before (that one is not noted
 * again, nor is its time moved): the source of such a copy is not made a client
 * by it. Whoever sends the same bytes again is not ours, however its address
 * looks. */
int fb_init_note(proxy_t *p, const uint8_t *mac1, uint32_t sidx);
int fb_init_note_at(proxy_t *p, const uint8_t *mac1, uint32_t sidx, uint64_t now);
int fb_init_seen(const proxy_t *p, const uint8_t *mac1);
/* A datagram of a source that is no client yet named our session sidx, and
 * that session sits at the source's address (a copy of its initiation moved it
 * there): the source is the client. */
void fb_known_note_session(proxy_t *p, const cliaddr_t *a, uint32_t sidx);
/* Copy a datagram from a stranger to the thread. Dropped when the ring is full. */
void fb_relay(proxy_t *p, const cliaddr_t *src, const uint8_t *pkt, int n);
/* End of a batch: wake the thread if the ring got something. */
void fb_kick(proxy_t *p);
/* Is index the sender index of a handshake our WireGuard started? */
int fb_server_init_pending(const proxy_t *p, uint32_t index);

/* ---- s2c thread ---- */

/* A handshake initiation of our WireGuard goes to a client: its sender index is
 * the receiver index of the response, or the cookie reply, that comes back. */
void fb_note_server_init(proxy_t *p, uint32_t index);

/* QUIC v1 long header with packet type Initial (RFC 9000, 17.2). */
int fb_quic_initial(const uint8_t *pkt, int n);

#endif
