# Server Mode: a MikroTik or a VPS as an AmneziaWG Server — Detailed Setup

> Part of the [awg-proxy](../../README_en.md) documentation: a RouterOS container that connects MikroTik to AmneziaWG servers. The easiest way to install it is the [configurator](https://timbrs.github.io/amneziawg-mikrotik-c/conf3.0.html), which generates all commands. Other pages: [install](install.md) · [updating](update.md) · [variables](env.md) · [AWG 3.x and IPv6](protocol.md) · [routing and MTU](routing.md) · [server mode](server-mode.md) · [troubleshooting](troubleshooting.md) · [FAQ](faq.md).

Server mode allows a single awg-proxy to serve multiple MikroTik clients simultaneously. It acts as a full AmneziaWG server, implemented via a WireGuard server + awg-proxy pair.

## Architecture

```
MikroTik1 + awg-proxy(normal) ──AWG──┐
MikroTik2 + awg-proxy(normal) ──AWG──┤──> VPS: [awg-proxy server :443] ──WG──> [WG server :51820]
MikroTik3 + awg-proxy(normal) ──AWG──┘
```

- **WireGuard server** — a standard WG server that receives WG traffic from awg-proxy. Each MikroTik client is a separate peer.
- **awg-proxy in `server` mode** — listens on a public port (e.g., 443/udp), accepts AWG traffic from client normal-proxies, converts it to standard WG, and forwards it to the local WG server. A session table routes responses back to the correct client.

## 1. Server Side Setup (VPS)

### WireGuard Server

Install WireGuard on your VPS and create a configuration. Example `/etc/wireguard/wg0.conf`:

```ini
[Interface]
PrivateKey = <server_private_key>
Address = 10.0.0.1/24
ListenPort = 51820

# Client 1 (MikroTik1)
[Peer]
PublicKey = <client_1_public_key>
AllowedIPs = 10.0.0.2/32

# Client 2 (MikroTik2)
[Peer]
PublicKey = <client_2_public_key>
AllowedIPs = 10.0.0.3/32
```

```bash
wg-quick up wg0
```

### awg-proxy in Server Mode

**Option A: Docker Compose** (recommended)

Create `docker-compose.yml`:

```yaml
services:
  awg-proxy:
    image: ghcr.io/timbrs/awg-proxy:latest
    container_name: awg-proxy-server
    restart: unless-stopped
    network_mode: host
    environment:
      AWG_MODE: server
      AWG_LISTEN: ":443"              # public port for AWG clients
      AWG_REMOTE: "127.0.0.1:51820"   # local WireGuard server
      AWG_JC: "4"
      AWG_JMIN: "50"
      AWG_JMAX: "1000"
      AWG_S1: "84"
      AWG_S2: "40"
      AWG_H1: "1263070671"
      AWG_H2: "1883150219"
      AWG_H3: "1505218884"
      AWG_H4: "1343091225"
      AWG_SERVER_PUB: "<wg_server_public_key>"
      AWG_CLIENT_PUB: "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="
      AWG_CLIENT_PUBS: "<client_public_key_1>,<client_public_key_2>"
      # or instead of the line above:
      # AWG_CLIENT_PUBS_FILE: "/etc/awg-proxy/client-pubs.txt"
      AWG_LOG_LEVEL: info
```

> Replace AWG_JC, AWG_S1, AWG_H1--H4 etc. with your values. These parameters must match on the server and all clients.

> In server mode, `AWG_CLIENT_PUBS` / `AWG_CLIENT_PUBS_FILE` is the new explicit list of **real client public keys** required for direct AmneziaWG 2.0 clients. `AWG_CLIENT_PUB` remains a legacy single-peer / proxy-only fallback. The old `proxy → server → WG` placeholder setup still works because the normal client-side proxy rewrites inbound MAC1 one more time. A direct client does not have that extra rewrite, so a placeholder alone is no longer sufficient.

> If pulling the image from ghcr.io is not possible, build it locally: clone the repository, run `docker build -t awg-proxy .`, and set `image: awg-proxy` in the compose file.

```bash
docker compose up -d
```

**Option B: binary + systemd**

```bash
# Download the binary for your platform
wget https://github.com/timbrs/amneziawg-mikrotik-c/releases/latest/download/awg-proxy-linux-amd64
chmod +x awg-proxy-linux-amd64

# Create a systemd service
cat > /etc/systemd/system/awg-proxy.service << 'EOF'
[Unit]
Description=AWG Proxy Server
After=network.target wg-quick@wg0.service

[Service]
Type=simple
Environment=AWG_MODE=server
Environment=AWG_LISTEN=:443
Environment=AWG_REMOTE=127.0.0.1:51820
Environment=AWG_JC=4
Environment=AWG_JMIN=50
Environment=AWG_JMAX=1000
Environment=AWG_S1=84
Environment=AWG_S2=40
Environment=AWG_H1=1263070671
Environment=AWG_H2=1883150219
Environment=AWG_H3=1505218884
Environment=AWG_H4=1343091225
Environment=AWG_SERVER_PUB=<wg_server_public_key>
Environment=AWG_CLIENT_PUB=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=
Environment=AWG_CLIENT_PUBS=<client_public_key_1>,<client_public_key_2>
# Or instead of AWG_CLIENT_PUBS:
# Environment=AWG_CLIENT_PUBS_FILE=/etc/awg-proxy/client-pubs.txt
Environment=AWG_LOG_LEVEL=info
ExecStart=/usr/local/bin/awg-proxy-linux-amd64
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF

cp awg-proxy-linux-amd64 /usr/local/bin/
systemctl daemon-reload
systemctl enable --now awg-proxy
```

## 2. Client Side Setup (MikroTik)

Each MikroTik client uses a standard awg-proxy in `normal` mode (default).

1. Create a `.conf` file for each client. In the `[Peer]` section:
   - `Endpoint` = YOUR_VPS_IP:443 (the AWG_LISTEN port on the server)
   - `PublicKey` = WG server public key

2. Open the [configurator](https://timbrs.github.io/amneziawg-mikrotik-c/conf3.0.html), paste the `.conf` and run the generated commands on MikroTik.

3. Obfuscation parameters (Jc, S1, S2, H1--H4) must **exactly match** the server parameters.

## 3. Adding a New Client

1. Generate a WireGuard key pair:
   ```bash
   wg genkey | tee client_private.key | wg pubkey > client_public.key
   ```

2. Add the peer to the WG server:
   ```bash
   wg set wg0 peer $(cat client_public.key) allowed-ips 10.0.0.X/32
   ```

3. Create a `.conf` file for the new client (based on a template, with a unique PrivateKey and Address).

4. Configure MikroTik via the configurator.

5. If this client should connect **directly as AmneziaWG 2.0**, add its real public key to `AWG_CLIENT_PUBS` (or to the file referenced by `AWG_CLIENT_PUBS_FILE`) on the server. For proxy-only clients, the old placeholder behavior via `AWG_CLIENT_PUB` still works.

> **Note:** you usually do **not** need to restart awg-proxy on the server when adding a new client — the session table updates automatically. But if you change the `AWG_CLIENT_PUBS` / `AWG_CLIENT_PUBS_FILE` list itself, restart awg-proxy so it reloads the peer list.

## 4. Verification

On VPS:
```bash
# awg-proxy logs
docker logs awg-proxy-server
# or
journalctl -u awg-proxy -f

# Check WireGuard peers
wg show wg0
```

On MikroTik:
```routeros
# Check handshake
/interface/wireguard/peers/print where interface~"awg-proxy"
# Should show a recent handshake
```

## A Real Site on the Same Port (`AWG_FALLBACK`)

A hub on UDP 443 can also be a website. A server-mode proxy with `AWG_FALLBACK` hands every datagram that is not AmneziaWG to a real service, the HTTP/3 listener of a site on the same host or the next hub of a chain, and sends its answers back from the same port. It has to be a QUIC site or an AmneziaWG hub, not an arbitrary UDP service such as a DNS resolver (see the rules for a site that is not on loopback below). A browser, a scanner or a DPI box that talks to the port gets that site, over real QUIC; WireGuard sees only authenticated AmneziaWG traffic.

```
                          ┌── a client with a session ────────────> WG server :51820
 UDP 443 ─ awg-proxy ─────┤── a handshake initiation (valid MAC1) ─> becomes a client
                          └── anything else ──────────────────────> AWG_FALLBACK (site, HTTP/3)
```

### How a datagram is told apart

By its **source**, address and port:

1. A source with a live session in the proxy's table is a client. Everything it sends is handled as without the fallback: a re-handshake's decoys (`I1`--`I5`) and junk from a known address are dropped, as before.
2. Any other source is a client only while it speaks AmneziaWG:
   - a **handshake initiation**: the right size and type, its MAC1 verifies against `AWG_SERVER_PUB` (with wide `H` ranges and trailers a stranger's datagram passes size and type by chance, MAC1 it cannot), and it is **not a copy of one the proxy already accepted**. The proxy remembers the MAC1 of the last 4096 initiations accepted (each real one has a MAC1 of its own: a fresh ephemeral key and timestamp), whatever address they came from. Whoever sends the same bytes again from a new address, a DPI box that captured them, say, is a stranger: its datagram goes to the site, nothing is recorded, no session is aimed at it. Without this a replay made its sender a client, and the site that had answered it a moment before went silent for it, which tells a hub from a website. (WireGuard drops a replay by its timestamp anyway.) A genuine one becomes a client;
   - a **copy of an accepted initiation** from another address that comes within five seconds of the original, **while our WireGuard has not answered it yet**. That is the client's own replay: a client proxy whose server name carries both an A and an AAAA record sends its first initiation on both address families (Happy Eyeballs) and repeats the copy until one of them answers, and a hub that listens on both sees it from an address that holds no session. It is handled as before the fallback, the session moves to it: sent to the site, the copy could be answered (with Version Negotiation, say) before WireGuard answers, and the client would leave the family that works. It does not make its source a client; the source's own transport does, once it names the session at that address. After the answer, or after those five seconds, a copy is a stranger's again;
   - a **packet that names a live session** by the receiver index it carries (transport, and the response or cookie reply to a handshake our WireGuard started), once the header protection is off. That is a client that moved, a phone that changed networks or a NAT that rebound: it speaks before it handshakes, and its session follows it to the new address, as it does without the fallback since 1.4.4. It never reaches the site.
3. Everything else goes to the fallback.

A datagram is only read before the decision, never changed: whatever goes to the site is byte for byte what arrived. For a client with a live session the decision is one comparison of its address with the previous datagram's.

### What the site sees

- **One UDP socket per source**, connected to `AWG_FALLBACK`; whatever the site sends on it goes back to that source from the listening socket (the same local port).
- **A site on 127.0.0.0/8** (`AWG_FALLBACK=127.0.0.1:443`) sees **an address of its own for each source address (IP and port)**: the flow's socket is bound, before it connects, to `127.x.y.z` out of a keyed hash of the source's IP and port (the key is drawn at start and stays in the process). What a QUIC server keeps per client address -- address-validation tokens, rate limits, logs -- is kept per source again, and a token one source earned is no good for another. Without it every stranger is the proxy's one address, and a single token from a real handshake would lift the server's 3-times amplification limit for a spoofed victim's address.
- **Any other site** (a neighbouring container, `172.17.0.3:443`) cannot tell the sources apart, so the proxy keeps the rule itself, as RFC 9000 (8.1) states it for a server: until a source has shown that it hears the answers, it is passed no more than **3 times what it sent**, and never less than for 1200 bytes (the smallest datagram a QUIC client starts with: the handshake response of the next stage of a chain, with a big `S2`, to a client that sent no decoys is many times its initiation), and the rest is dropped (the journal counts it). What shows it depends on what the answers are:
  - **QUIC long headers**, which the first flight of a QUIC server is made of and which a token can make it send many times over, stay under the limit until a datagram of the source carries **the connection ID the site chose**. It is the source connection ID of those long headers, in clear, and the client names it as the destination of everything it sends next (in its long headers, and right after the first byte of its short ones). A spoofed source never sees it, however often it sends: sending twice proves nothing. IDs shorter than 4 bytes, and Version Negotiation (which only echoes the client's own ID), prove nothing and are not taken. **Once such a long header has gone to the source, everything else the site sends it stays under the limit too, short headers included, until the ID comes back**: a server that accepts 0-RTT answers in 1-RTT packets before it has heard from the client, and with a token earned by a real client it can do that for a spoofed address, which a second datagram sent blind would otherwise release. A real QUIC client is not held up: it names the ID in its next flight, and only what the server sent past the limit before that waits for it.
  - **Anything else** (a site that chooses a connection ID shorter than 4 bytes, or none, or answers with something that is not QUIC) has no connection ID to show, and no long header with one has gone to the source: it is released when the source speaks again after an answer. That is the weak rule, safe only where the service cannot amplify. That is why `AWG_FALLBACK` has to be a QUIC site or an AmneziaWG hub, and not an arbitrary UDP service such as a DNS resolver, which answers a small query with a large reply and needs no handshake to do it: a spoofed source would be released by its second datagram. Behind such a site, and in general behind one that accepts 0-RTT, a site on `127.0.0.0/8` (an address per source) is the stronger arrangement. Turning 0-RTT off at the site (in Caddy, `servers { 0rtt off }`) closes the 0.5-RTT answer at its source.
  - **The next hub of a chain** (`AWG_FALLBACK_HUB=on`, see [the chain](#chain-several-inputs-on-one-port)) is held to nothing here. A client of that hub is a stranger to this proxy and its tunnel is a flow of this table: its decoys go through, the site behind the hub answers them with QUIC long headers, and the flow would learn a connection ID that an AmneziaWG client never names, so that everything its tunnel carries afterwards would sit under the limit for good: 3 times what the client sent, a few per cent of a download. The hub at the end of the chain, the one that talks to the site, keeps the limit for each flow; a stranger has one flow in every stage, so what it holds is the limit for that stranger.
- **`AWG_FALLBACK_MAX`** (default 256) bounds the sources served at once, and with them the sockets and the memory. It is also lowered to a quarter of the host's ephemeral UDP ports (`net.ipv4.ip_local_port_range`: 28232 by default, so 7058), because a flow is a socket on one of them, and DNS lookups, the WireGuard leg's reconnects and every other process on the host draw from the same range; the log says when it was lowered.
- **Who makes room when the table is full:** a flow that is handing over first, then the flow on **probation** quiet for longest, and only when there is none a **protected** one. A flow starts on probation and is protected once its source sends again at least a second after the flow opened, **at most 4 flows a second** (a burst of 4), and at most three quarters of the table can be protected. A scan or a flood of sources that send once never gets there. A source that sends twice does, spoofed or not (asking needs no answer), but at that rate only: emptying 192 protected places takes about 48 s, longer than the 25 s between two keepalives of an idle client of a chain, which keeps its flow meanwhile. About eleven spoofed sources a second are enough to empty a plain LRU of 256 flows between those two keepalives. A flow pushed back from protected to probation takes the place its last datagram gives it, so it closes after `AWG_FALLBACK_IDLE` like any other.
- **New flows are metered:** a burst of a quarter of the table (at least 16), then 300 a second. A flood of random sources past that is refused: nothing is opened, nobody is pushed out, the journal counts it. **`AWG_FALLBACK_IDLE`** (default 60 s) closes a flow after that long without a datagram in either direction.
- The thread that carries the flows runs at **nice 10** and, where the tunnel's threads are pinned to cores (`AWG_CPU_*`, `AWG_TX_*`), off those cores. A flood of random datagrams from thousands of sources costs the tunnel's receive thread one copy per datagram (a full queue drops the newest strangers, never a client); the rest happens at a low priority.
- Datagrams longer than 1500 bytes are not relayed, and neither are the site's answers longer than 2048 bytes. Each flow asks for a 1 MiB receive buffer (the kernel clamps it to `net.core.rmem_max` without `CAP_NET_ADMIN`; behind a high-rate chain raise it).
- The fallback costs about 1 MB of memory (the queue between the threads) and a few hundred bytes per flow.
- After a restart the proxy's table is empty: a client that has not handshaked yet is a stranger until it does (its transport packets go to the site, and its replies cannot be routed either way). WireGuard starts the handshake itself within about 15 seconds of silence, and without the fallback the tunnel is down for as long.

### A client's first datagrams

A client sends its decoys and junk before every handshake. From a **known** address they are dropped, as before. From a **new** address (first start, a new NAT port) they reach the site, and a real QUIC server answers a Chrome-like `I1`/`I2`. Then the handshake initiation arrives, and the source becomes a client: its flow takes nothing more, but the site's answers to what already went still pass for a second. Behind Caddy, a Chrome snapshot of two 1250-byte Initials and three junk packets drew 8 datagrams, 6.3 KB; the journal says so for every such source (below). The client's proxy drops those answers as junk.

### A client the hub turned away

A client whose initiation the hub does not accept (another profile or key, a DPI box that drops it) keeps sending its decoys and its initiations, and the site answers the decoys: a Chrome snapshot draws 8 datagrams, 6.3 KB. For the client those are not answers. In normal mode its watchdogs (the reconnect after `AWG_TIMEOUT`, the port hop of a multi-port `AWG_REMOTE`, the next stage of an `AWG_FB_*` chain) count a datagram from the remote as proof of life only when it **parses as AmneziaWG**, and while a handshake initiation is unanswered only a **handshake response that answers it** counts: its receiver index is the sender index of one of the client's last few initiations (the client's proxy reads those in the clear, as its WireGuard writes them), or its MAC1 verifies with `AWG_CLIENT_PUB`. The index is what the server we dialled writes in answer to ours, whether or not it can rewrite the MAC1 for this client (it cannot when the client's key is not in its `AWG_CLIENT_PUBS`, or when it holds someone else's `AWG_CLIENT_PUB` and `H2` is not 2), and nothing a site says to a stranger carries it. The same index settles what the datagram is: with wide `H` ranges and trailers a response whose MAC1 cannot be verified is only a candidate, and a third of them used to pass for a cookie reply or for transport data and were lost (the client's WireGuard retries 5 s later); one that names an initiation is a response before anything else. With wide `H` ranges some of what a site says parses as a transport packet; as a response none of it does. This is how the client behaves whether or not the hub has a fallback, so a client turned away goes on to the next profile, the next port or a reconnect on the same clock as one that hears nothing at all.

### Journal (`info`)

```
INFO: fallback: strangers go to 127.0.0.1:443, up to 256 flows, closed after 60 s of silence
INFO: fallback: each source reaches it from a loopback address of its own
INFO: fallback: the target is a hub (AWG_FALLBACK_HUB): its answers go back as they are, the 3 times limit is held by the last stage
INFO: fallback: new flow from 203.0.113.7:51234, 1252 B first datagram, QUIC v1 Initial
INFO: fallback: 148 more new flows since the last line
INFO: fallback: new flow from 198.51.100.4:40113 refused: more than 300 a second
INFO: fallback: 10.60.0.2:43979 became a client; the backend answered its 5 datagrams (2939 B) with 8 datagrams, 6265 B
INFO: fallback: last 300 s: 12 flows opened (3 open, 1 evicted, 8 closed quiet)
INFO: fallback: to backend 340 datagrams 381000 B, from backend 512 datagrams 640000 B
INFO: fallback: dropped 52 datagrams, 49 new flows refused (over 300 a second), 3 answers held back (3x rule)
```

A line per new flow, at most about one a second, the rest counted; whether the first datagram looks like a QUIC v1 Initial; a refused flow the same way. While more than one a second keeps coming (a flood) the gap between lines grows fourfold each time, up to a minute, so that the log of a small router, which lives in its memory, is not scrolled away in minutes; it shrinks again once the traffic is calm. A summary every 5 minutes when something moved, and at shutdown: two lines, and a third when something was dropped. For a site that is not on loopback the second line at the top says that its answers are held to 3 times what a source sent; for the next hub of a chain (`AWG_FALLBACK_HUB`), that its answers go back as they are and the limit is the last stage's.

### Chain: several inputs on one port

Floating client addresses (a router behind CGNAT, phones) and several profiles on one UDP 443 are put together by pointing one proxy at another:

```
clients of A ─┐
clients of B ─┴─> UDP 443 ─ proxy A (own profile) ── AWG_FALLBACK ──> proxy B (own profile, own AWG_REMOTE)
strangers ─────────────────────────────────────────────────────────────── AWG_FALLBACK ──> the real site
```

- Proxy A's `AWG_FALLBACK` is proxy B's listening address, B's own `AWG_FALLBACK` the site. The profiles (`H1`--`H4`, `S1`--`S4`, header protection key) differ: for A a client of B is a stranger.
- **A has `AWG_FALLBACK_HUB=on`**, because its target is a hub and not a site, and so does every hub that has another hub behind it (in a chain of three, A and B; the last one, whose target is the site, does not). With the flag the proxy passes what the next hub says back as it is. Without it the answers of a target that is not on loopback are held to 3 times what the source sent, until the source shows that it hears them, and for a client of the next hub that is its whole tunnel: its decoys go through, the site behind answers them with QUIC long headers, the flow learns a connection ID that an AmneziaWG client never names, and from then on what the tunnel carries back is held to 3 times what the client sent, a few per cent of a download. A tunnel that was loaded before the hub behind it restarted is dead at once afterwards.
- **The limit is the last stage's, for each flow.** Every stage keys its flows by the source address it sees (a socket for each source address and port), and the stages in front pass the answers on 1:1. A hub does not give a new flow a local port it closed less than 2×`AWG_FALLBACK_IDLE` ago: the next stage's flow on that port may still be alive and already confirmed (the connection-ID echo), and a new stranger must not inherit that confirmation. So keep the last stage **smaller and quieter than every stage in front of it** (its `AWG_FALLBACK_MAX` and `AWG_FALLBACK_IDLE` lower than the hubs' in front): its flows die first. The rules are the ones above. For that the last hub has to hold them, and its site must **not be on loopback** (an address of its own, a container of its own). On loopback the last hub would give each source address (IP and port) an address of its own at the site, and its sources are the hubs in front of it: every stranger of the chain would share the address of the hub in front, and a token earned by one lifts the site's limit for all. Never set the flag on a hub whose target is a site or any other service: nothing would hold the limit, and the port would be a reflector for spoofed sources.
- A client of B reaches B through A's port. In A's journal it looks like any stranger, the real strangers show at the last stage. B sees the client at the address of A's flow socket, and a new flow is a new address: B follows the client as it follows a roaming one. If A drops the flow (`AWG_FALLBACK_MAX` too small, a flood of strangers), the client's next packet opens a new flow, B takes it for a roaming packet, and the tunnel goes on without a handshake. Keep `AWG_FALLBACK_IDLE` above the client's `PersistentKeepalive`. A client of B that sends no decoys starts with an initiation of 148 bytes plus `S1`, and B's response can be many times that (a big `S2`, trailers): A holds nothing back, the response passes as it is. A flow its source keeps talking to is protected (see above), so an idle client of B is pushed out of A only by a table full of such flows.
- Every client behind a hub is a flow of the hubs in front of it, with the strangers: `AWG_FALLBACK_MAX` of A (and of B in the middle) has to hold the clients of the hubs behind it that are connected at the same time, with a margin (at most three quarters of the table are protected places); the summary every 5 minutes counts the flows evicted.
- Three containers, A the entry on UDP 443 (the addresses are examples; set the flags first and add the site last: when the site appears, every stage in front of it must already have the flag):

```
# A: the entry
AWG_FALLBACK=172.17.0.3:443     # B
AWG_FALLBACK_HUB=on
# B: the middle
AWG_FALLBACK=172.17.0.4:443     # C
AWG_FALLBACK_HUB=on
# C: the last stage; its site is in a container of its own, not on loopback
AWG_FALLBACK=172.17.0.5:443     # the site
```

The journal of A and of B says `fallback: the target is a hub (AWG_FALLBACK_HUB)`, and neither shows `answers held back` in its summaries; the last stage's does when it held a stranger to the limit.

### Checking

```bash
# the page, over HTTP/3, through the proxy
curl --http3-only -k --resolve site.example:443:<hub-ip> https://site.example/

# in the journal: a stranger's flow, and the clients are not there
journalctl -u awg-proxy | grep fallback
```

Without `AWG_FALLBACK` the same request gets no answer, as before.

## Several Ports on the Hub

A hub can take clients on a range of ports instead of one: client routers then draw a random port for every connection and move to another every 30–120 minutes on the fly. For a MikroTik hub that is the **"More server ports"** field in the configurator, for a hub on a VPS the `awg-ports.sh` script. How to switch it on, an existing hub included — [ports.md](ports.md#a-mikrotik-as-an-amneziawg-server-server-mode). The hub needs awg-proxy 1.4.4 or newer: an older one sent replies back to the old port, and every move on the clients fell back.

## Routing Between Clients

In the star topology, each client only sees the server's LAN by default. Client 1 (192.168.8.0/24) **does not know** about client 2's network (192.168.11.0/24) and vice versa. Traffic between clients goes through the server, but routes must be added manually.

### Diagram

```
Client 1 (192.168.8.0/24)                    Client 2 (192.168.11.0/24)
   WG: 10.10.10.2                               WG: 10.10.10.3
         \                                            /
          \_________ Server (192.168.1.0/24) ________/
                      WG: 10.10.10.1
```

Routes set up by default:
- Client 1 → server network (192.168.1.0/24)
- Client 2 → server network (192.168.1.0/24)
- Server → client 1 network (192.168.8.0/24)
- Server → client 2 network (192.168.11.0/24)

There are **no** client 1 ↔ client 2 routes.

### How to Add

**Step 1. On the server** — add both client subnets to each WG peer's `allowed-address`:

```routeros
# View current peers
/interface/wireguard/peers/print where interface=wg-awg-server-1

# Add client 2 subnet to client 1 peer
/interface/wireguard/peers/set [find where comment=awg-server-1-client-1] \
    allowed-address=10.10.10.2/32,192.168.8.0/24,192.168.11.0/24

# Add client 1 subnet to client 2 peer
/interface/wireguard/peers/set [find where comment=awg-server-1-client-2] \
    allowed-address=10.10.10.3/32,192.168.11.0/24,192.168.8.0/24
```

**Step 2. On client 1** — add a route to client 2's network:

```routeros
/ip/route/add dst-address=192.168.11.0/24 gateway=wg-awg-server-1
```

**Step 3. On client 2** — add a route to client 1's network:

```routeros
/ip/route/add dst-address=192.168.8.0/24 gateway=wg-awg-server-1
```

### Verification

From a device on client 1's network, ping a device on client 2's network:

```
ping 192.168.11.X
```

Traffic goes: client 1 → WG → server → WG → client 2. This is a double hop through the server — latency will be the sum of both tunnels.

### Multiple Clients

For N clients:
- On the server: add **all other** client subnets to each peer's `allowed-address`
- On each client: add routes to **all other** client subnets

With 3+ clients, this is easier to automate with a script on the server.
