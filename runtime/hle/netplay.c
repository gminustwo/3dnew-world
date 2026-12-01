// Online co-op: the game's local wireless play (nn::ldn, the Switch's console-to-console wireless) carried over the
// internet. No server: the player who creates a room in the game hosts it - their copy listens on a port (TCP for
// joining, UDP for play, the same number: Gameplay tab, Online co-op, Port for hosting), and the others' copies connect
// to the host's address (Host to join, beside it). The game's own netcode (Nintendo's Pia, inside the game) keeps everyone in step,
// each PC running its own game, exactly as on Switch consoles side by side.
//
// What's answered here, by name (main imports them from the SDK, whose versions talk to system services the runtime
// doesn't have):
//   - nn::ldn: the wireless network - a room created (the host's access point) or joined (a station), its members
//     (node 0 the host, then 1..7), each with an address on the room's own subnet, 169.254.X.0/24 (X random per room)
//   - nn::nifm: the network request (local mode: granted; the internet: never - no Nintendo servers)
//   - nn::socket: the game's UDP sockets on that subnet are virtual - a packet sent to a member's address (or the
//     room's broadcast) travels to the host, which hands it to its own game or passes it on; one that arrives is
//     queued on the socket bound to its port. Other addresses and TCP: unreachable.
//
// The log names no one: players are "player 2".. (their node + 1), and no real address is written (the room's own
// 169.254.X.Y addresses are made up here).
// Between the copies (all through the host: a star): TCP frames [u32 length][u8 type][payload] for joining and the
// room's state, and UDP datagrams for play once a member's UDP got through (until then its packets go by TCP too).
// LARECOMP_NET_JOIN=<host[:port]> / LARECOMP_NET_PORT=<port>: the settings, for tests (two copies on one PC).
// LARECOMP_NET_DELAY=<ms>[:<jitter ms>] / LARECOMP_NET_LOSS=<percent>: (tests) the other copies' packets reach this
// copy's game that much later, or not at all - an internet link between two copies on one PC.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#define sock_err() WSAGetLastError()
#define SOCK_WOULDBLOCK(e) ((e) == WSAEWOULDBLOCK)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#define sock_err() errno
#define SOCK_WOULDBLOCK(e) ((e) == EAGAIN || (e) == EWOULDBLOCK || (e) == EINPROGRESS)
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../kernel.h"
#include "../platform.h"
#include "../settings.h"

#define NET_PORT_DEFAULT 41500
#define PROTO_VERSION 1
#define MAGIC_TCP 0x334e444cu  // "LDN3"
#define MAGIC_UDP 0x55444e4cu  // "LNDU"

// ---------------------------------------------------------------- nn::ldn's structures (switchbrew: LDN services)
#pragma pack(push, 1)
typedef struct { uint8_t lcid[8]; uint8_t r0[2]; uint16_t scene; uint8_t r1[4]; } IntentId;
typedef struct { IntentId intent; uint8_t session[16]; } NetworkId;
typedef struct { uint8_t len; char raw[33]; } Ssid;
typedef struct { uint8_t bssid[6]; Ssid ssid; uint16_t channel; uint8_t link; uint8_t type; uint8_t r[4]; } CommonInfo;
typedef struct {
    uint32_t ip;
    uint8_t mac[6];
    uint8_t node_id, connected;
    char name[33];
    uint8_t platform;
    uint16_t version;
    uint8_t r[16];
} NodeInfo;
typedef struct {
    uint8_t server_random[16];
    uint16_t security_mode;
    uint8_t accept_policy, version;
    uint8_t r0[2];
    uint8_t node_max, node_count;
    NodeInfo nodes[8];
    uint8_t r1[2];
    uint16_t adv_size;
    uint8_t adv[0x180];
    uint8_t r2[0x8c];
    uint8_t challenge[8];
} LdnInfo;
typedef struct { NetworkId id; CommonInfo common; LdnInfo ldn; } NetworkInfo;
typedef struct { IntentId intent; uint16_t channel; uint8_t node_max, r0; uint16_t version; uint8_t r1[10]; } NetworkConfig;
typedef struct { uint16_t mode, pass_len; uint8_t pass[64]; } SecurityConfig;
typedef struct { uint8_t server_random[16]; uint8_t session[16]; } SecurityParameter;
typedef struct { char name[33]; uint8_t r[15]; } UserConfig;
typedef struct { NetworkId id; uint32_t type; uint8_t bssid[6]; Ssid ssid; uint8_t r[16]; uint32_t flag; } ScanFilter;
#pragma pack(pop)
_Static_assert(sizeof(NodeInfo) == 0x40, "NodeInfo");
_Static_assert(sizeof(LdnInfo) == 0x430, "LdnNetworkInfo");
_Static_assert(sizeof(NetworkInfo) == 0x480, "NetworkInfo");
_Static_assert(sizeof(NetworkConfig) == 0x20, "NetworkConfig");
_Static_assert(sizeof(SecurityConfig) == 0x44, "SecurityConfig");
_Static_assert(sizeof(UserConfig) == 0x30, "UserConfig");
_Static_assert(sizeof(ScanFilter) == 0x60, "ScanFilter");

enum { ST_NONE, ST_INITIALIZED, ST_AP, ST_AP_CREATED, ST_STATION, ST_STATION_CONNECTED, ST_ERROR };
static const char *const st_name[] = {"none", "initialized", "access point", "room created", "station", "in a room", "error"};
enum { DR_NONE = 0, DR_USER = 1, DR_SYSTEM = 2, DR_DESTROYED_USER = 3, DR_DESTROYED_SYSTEM = 4, DR_REJECTED = 5,
       DR_SIGNAL_LOST = 6 };
// nn::Result (module 203, ldn)
#define LDN_RESULT(d) (203u | ((uint32_t)(d) << 9))
#define R_INVALID_STATE LDN_RESULT(32)
#define R_NOT_FOUND LDN_RESULT(64)
#define R_TIMEOUT LDN_RESULT(65)
#define R_REJECTED LDN_RESULT(66)
#define R_INVALID_ARG LDN_RESULT(96)
#define R_TOO_MANY LDN_RESULT(144)

// Frames between the copies
enum { F_HELLO = 1, F_INFO, F_JOIN, F_ACCEPT, F_REJECT, F_DATA, F_LEAVE, F_PING, F_PONG, F_CLOSED };

static pthread_mutex_t g_net = PTHREAD_MUTEX_INITIALIZER;  // everything below
static pthread_cond_t g_net_cond = PTHREAD_COND_INITIALIZER;

static struct {
    int state, reason;
    NetworkInfo info;          // the room: the host's own; a member's, as the host last sent it
    bool have_info;
    int my_node;
    uint32_t my_ip;
    uint8_t my_mac[6];
    KEvent *ev;                // the game's state change event
    SecurityConfig sec;        // the host's room passphrase
    uint32_t data_in, data_out, data_udp_in, data_udp_out;
} L = {.my_node = -1};

static uint64_t now_ms(void) { return plat_now_ns() / 1000000ull; }
static void rnd_bytes(uint8_t *p, int n) {
    static uint64_t s;
    if (!s) s = plat_now_ns() ^ ((uint64_t)(uintptr_t)&s << 16) ^ 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < n; i++) {
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        p[i] = (uint8_t)(s >> 24);
    }
}
static const char *ip_str(uint32_t ip, char *b) {
    snprintf(b, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    return b;
}
static uint32_t subnet_bcast(void) { return (L.my_ip & 0xFFFFFF00u) | 0xFF; }

static int log_net(void);
void upnp_host(int port);  // runtime/hle/upnp.c: the router opens the hosting port (0: closes it)
void upnp_status(char *line, size_t n, char *addr, size_t an);
// The game's state change event: signaled (under g_net) when the room changes
static void signal_state(void) {
    if (log_net()) LOG("[net] (state change signaled%s)\n", L.ev ? "" : ": no event attached");
    if (!L.ev) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal((KObject *)L.ev);
    pthread_mutex_unlock(&g_klock);
}
// Online play locks the view to 16:9 (runtime/hle/game.c widescreen_allowed): the game runs what's near its camera's
// view, so a copy with a wider view ran enemies and objects at its sides that a 16:9 one didn't, the games drifted
// apart and the game's own check ended the session ~8 s into a course (an ultrawide PC with a 16:9 Mac, 2026-11-28).
// From the room being created or joined until it ends: every player's game sees the same, as on Switches.
static atomic_bool g_room_view;
bool netplay_view_locked(void) { return atomic_load(&g_room_view); }
static void room_view_update(int s) {
    bool in = s == ST_AP_CREATED || s == ST_STATION_CONNECTED;
    if (in == atomic_load(&g_room_view)) return;
    atomic_store(&g_room_view, in);
    extern bool widescreen_setting(void);  // (game.c: what the Video tab asks for, before this lock)
    if (widescreen_setting())
        LOG("[net] %s\n", in ? "in a room: the view is 16:9 until it ends (every player's game must see the same)"
                             : "the room ended: the view is as the Video tab has it again");
}

static void set_state(int s) {
    if (L.state == s) return;
    LOG("[net] wireless: %s -> %s\n", st_name[L.state], st_name[s]);
    L.state = s;
    room_view_update(s);
    signal_state();
}

// ---------------------------------------------------------------- the link between copies
typedef struct {
    sock_t tcp;
    uint8_t rx[0x10000 + 16];
    int rx_n;
    int node;                  // host: the member's node (1..7), -1 until it joined
    uint32_t token;            // its UDP token
    struct sockaddr_in udp;    // its UDP address, once seen
    bool udp_ok;
    uint64_t ping_sent, last_rx;
    int ping_ms;
    char name[33];
} Peer;
enum { MAX_PEERS = 8 };
static Peer g_peers[MAX_PEERS];          // host: the members' connections; member: [0] the host
static sock_t g_listen = BAD_SOCK, g_udp = BAD_SOCK;
static bool g_hosting, g_thread_on;
static int g_port;
static uint32_t g_my_token;              // member: the host's token for my UDP packets
static struct sockaddr_in g_host_addr;   // member: the host's address
static bool g_udp_ok;                    // member: the host answered my UDP

static int net_port(void) {
    const char *e = getenv("LARECOMP_NET_PORT");
    int p = e ? atoi(e) : g_settings.net_port;
    return p > 0 && p < 65536 ? p : NET_PORT_DEFAULT;
}
static const char *net_join(void) {
    const char *e = getenv("LARECOMP_NET_JOIN");
    return e ? e : g_settings.net_join;
}

static void sock_nonblock(sock_t s) {
#ifdef _WIN32
    u_long one = 1;
    ioctlsocket(s, FIONBIO, &one);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}

static void net_wsa(void) {
#ifdef _WIN32
    static bool done;
    if (!done) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
        done = true;
    }
#endif
}

// A frame to one peer (blocking for its few bytes: TCP's buffer takes them)
static void send_frame(Peer *p, int type, const void *a, int an, const void *b, int bn) {
    if (p->tcp == BAD_SOCK) return;
    uint8_t hdr[5];
    uint32_t len = (uint32_t)(1 + an + bn);
    memcpy(hdr, &len, 4);
    hdr[4] = (uint8_t)type;
    uint8_t buf[0x10000 + 32];
    if (5 + an + bn > (int)sizeof buf) return;
    memcpy(buf, hdr, 5);
    if (an) memcpy(buf + 5, a, (size_t)an);
    if (bn) memcpy(buf + 5 + an, b, (size_t)bn);
    int off = 0, n = 5 + an + bn;
    uint64_t t0 = now_ms();
    while (off < n) {
        int k = (int)send(p->tcp, (const char *)buf + off, n - off, 0);
        if (k > 0) { off += k; continue; }
        if (k < 0 && SOCK_WOULDBLOCK(sock_err()) && now_ms() - t0 < 2000) { plat_sleep_until_ns(plat_now_ns() + 1000000); continue; }
        if (p->node >= 0) LOG("[net] send to player %d failed: dropped\n", p->node + 1);
        else LOG("[net] send to %s failed: dropped\n", g_hosting ? "a player" : "the host");
        sock_close(p->tcp), p->tcp = BAD_SOCK;
        return;
    }
}

static void peer_reset(Peer *p) {
    if (p->tcp != BAD_SOCK) sock_close(p->tcp);
    memset(p, 0, sizeof *p);
    p->tcp = BAD_SOCK, p->node = -1;
}
// (the table starts empty: no connection is BAD_SOCK, not 0 - a zeroed one read as socket 0)
static void peers_init(void) {
    static bool done;
    if (done) return;
    done = true;
    for (int i = 0; i < MAX_PEERS; i++) memset(&g_peers[i], 0, sizeof g_peers[i]), g_peers[i].tcp = BAD_SOCK, g_peers[i].node = -1;
}

// ---- virtual sockets (the game's, on the room's subnet)
typedef struct Packet {
    struct Packet *next;
    uint64_t due_ms;           // (LARECOMP_NET_DELAY: not the game's before then)
    uint32_t src_ip;
    uint16_t src_port, len;
    uint8_t data[];
} Packet;
typedef struct {
    bool used, dgram, nonblock, bcast;
    uint32_t bind_ip;          // host order
    uint16_t port;             // host order, 0: not bound
    uint32_t peer_ip;
    uint16_t peer_port;
    Packet *head, *tail;
    int queued;
    int64_t rcv_timeout_us;    // 0: forever
} VSock;
enum { MAX_VSOCK = 64, FD_BASE = 3 };
static VSock g_vs[MAX_VSOCK];
static uint16_t g_ephemeral = 49152;

// (debug) LARECOMP_LOG_NET=<n>: the first n packets each way, and the game's socket calls
static int log_net(void) {
    static int n = -1;
    if (n < 0) n = getenv("LARECOMP_LOG_NET") ? atoi(getenv("LARECOMP_LOG_NET")) : 0;
    return n;
}

// (tests) LARECOMP_NET_DELAY / LARECOMP_NET_LOSS: a slow, lossy link
static struct { int delay, jitter, loss; bool read; } g_sim;
static void sim_read(void) {
    if (g_sim.read) return;
    g_sim.read = true;
    const char *e = getenv("LARECOMP_NET_DELAY");
    if (e) {
        g_sim.delay = atoi(e);
        const char *j = strchr(e, ':');
        if (j) g_sim.jitter = atoi(j + 1);
    }
    if (getenv("LARECOMP_NET_LOSS")) g_sim.loss = atoi(getenv("LARECOMP_NET_LOSS"));
    if (g_sim.delay || g_sim.jitter || g_sim.loss)
        LOG("[net] (test) a simulated link: %d ms + up to %d ms on the way in, %d%% of packets lost\n", g_sim.delay,
            g_sim.jitter, g_sim.loss);
}
static bool pkt_ready(const Packet *p) { return p && (!p->due_ms || p->due_ms <= now_ms()); }

// A packet for this copy's game: onto the socket bound to its port
static void deliver_local(uint32_t src_ip, uint16_t src_port, uint32_t dst_ip, uint16_t dst_port, const uint8_t *d, int n) {
    static int nlog;
    if (nlog < log_net()) {
        nlog++;
        char a[16], b[16];
        LOG("[net] in: %d bytes %s:%u -> %s:%u\n", n, ip_str(src_ip, a), src_port, ip_str(dst_ip, b), dst_port);
    }
    sim_read();
    bool remote = src_ip != L.my_ip;
    if (remote && g_sim.loss) {
        uint8_t r;
        rnd_bytes(&r, 1);
        if (r * 100 < g_sim.loss * 256) return;
    }
    for (int i = 0; i < MAX_VSOCK; i++) {
        VSock *v = &g_vs[i];
        if (!v->used || !v->dgram || v->port != dst_port) continue;
        if (v->bind_ip && v->bind_ip != dst_ip && dst_ip != subnet_bcast() && dst_ip != 0xFFFFFFFFu) continue;
        if (v->queued >= 512) { Packet *o = v->head; v->head = o->next; free(o); v->queued--; if (!v->head) v->tail = NULL; }
        Packet *p = malloc(sizeof *p + (size_t)n);
        if (!p) return;
        p->next = NULL, p->src_ip = src_ip, p->src_port = src_port, p->len = (uint16_t)n;
        p->due_ms = 0;
        if (remote && (g_sim.delay || g_sim.jitter)) {  // (in order: never before the one ahead of it)
            uint8_t r;
            rnd_bytes(&r, 1);
            p->due_ms = now_ms() + (uint64_t)g_sim.delay + (uint64_t)(g_sim.jitter * r / 255);
            if (v->tail && v->tail->due_ms > p->due_ms) p->due_ms = v->tail->due_ms;
        }
        memcpy(p->data, d, (size_t)n);
        if (v->tail) v->tail->next = p; else v->head = p;
        v->tail = p;
        v->queued++;
        L.data_in++;
        pthread_cond_broadcast(&g_net_cond);
        return;
    }
    static int nmiss;
    if (nmiss++ < 8) LOG("[net] a packet for port %u: no socket of the game's there (dropped)\n", dst_port);
}

// DATA payload: src ip, src port, dst ip, dst port (host order), then the packet
typedef struct { uint32_t src_ip; uint16_t src_port; uint32_t dst_ip; uint16_t dst_port; } __attribute__((packed)) DataHdr;

static void send_data_to(Peer *p, const DataHdr *h, const uint8_t *d, int n) {
    if (p->udp_ok && g_udp != BAD_SOCK) {
        uint8_t buf[0x10000];
        uint32_t m = MAGIC_UDP;
        if (12 + (int)sizeof *h + n > (int)sizeof buf) return;
        memcpy(buf, &m, 4), memcpy(buf + 4, &p->token, 4), memset(buf + 8, 0, 4);
        memcpy(buf + 12, h, sizeof *h), memcpy(buf + 12 + sizeof *h, d, (size_t)n);
        sendto(g_udp, (const char *)buf, 12 + (int)sizeof *h + n, 0, (struct sockaddr *)&p->udp, sizeof p->udp);
        L.data_udp_out++;
        return;
    }
    send_frame(p, F_DATA, h, sizeof *h, d, n);
}

// A packet from node `from` (host: any member or itself; member: itself) to where it's going
static void route(int from, const DataHdr *h, const uint8_t *d, int n) {
    bool bcast = h->dst_ip == 0xFFFFFFFFu || (h->dst_ip & 0xFF) == 0xFF;
    if (!g_hosting) {  // a member: everything goes to the host (a broadcast too: it passes it on)
        if (from == L.my_node) {
            if (h->dst_ip == L.my_ip) { deliver_local(h->src_ip, h->src_port, h->dst_ip, h->dst_port, d, n); return; }
            if (g_peers[0].tcp == BAD_SOCK) return;
            Peer *p = &g_peers[0];
            if (g_udp_ok && g_udp != BAD_SOCK) {
                uint8_t buf[0x10000];
                uint32_t m = MAGIC_UDP;
                if (12 + (int)sizeof *h + n > (int)sizeof buf) return;
                memcpy(buf, &m, 4), memcpy(buf + 4, &g_my_token, 4), memset(buf + 8, 0, 4);
                memcpy(buf + 12, h, sizeof *h), memcpy(buf + 12 + sizeof *h, d, (size_t)n);
                sendto(g_udp, (const char *)buf, 12 + (int)sizeof *h + n, 0, (struct sockaddr *)&g_host_addr, sizeof g_host_addr);
                L.data_udp_out++;
            } else send_frame(p, F_DATA, h, sizeof *h, d, n);
            L.data_out++;
        } else deliver_local(h->src_ip, h->src_port, h->dst_ip, h->dst_port, d, n);  // (from the host)
        return;
    }
    // the host: to itself and / or the members it's for (its own broadcast not back to itself)
    if (h->dst_ip == L.my_ip) { deliver_local(h->src_ip, h->src_port, h->dst_ip, h->dst_port, d, n); return; }
    if (bcast && from != 0) deliver_local(h->src_ip, h->src_port, h->dst_ip, h->dst_port, d, n);
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *p = &g_peers[i];
        if (p->tcp == BAD_SOCK || p->node < 0 || p->node == from) continue;
        if (!bcast && L.info.ldn.nodes[p->node].ip != h->dst_ip) continue;
        send_data_to(p, h, d, n);
        L.data_out++;
    }
}

// ---- the room's state to the members
static void broadcast_info(void) {
    uint8_t has = 1;
    for (int i = 0; i < MAX_PEERS; i++)
        if (g_peers[i].tcp != BAD_SOCK) send_frame(&g_peers[i], F_INFO, &has, 1, &L.info, sizeof L.info);
}

static void host_drop_member(Peer *p, const char *why) {
    if (p->node > 0 && p->node < 8) {
        NodeInfo *ni = &L.info.ldn.nodes[p->node];
        LOG("[net] player %d left: %s\n", p->node + 1, why);
        memset(ni, 0, sizeof *ni);
        if (L.info.ldn.node_count > 1) L.info.ldn.node_count--;
        peer_reset(p);
        broadcast_info();
        signal_state();
        return;
    }
    peer_reset(p);
}

// host: a JOIN from p
static void host_join(Peer *p, const uint8_t *d, int n) {
    if (n < (int)(sizeof(UserConfig) + 2 + sizeof(SecurityConfig) + 6)) {
        LOG("[net] a join that's too short: ignored\n");
        return;
    }
    UserConfig uc;
    uint16_t ver;
    SecurityConfig sc;
    uint8_t mac[6];
    memcpy(&uc, d, sizeof uc), memcpy(&ver, d + sizeof uc, 2), memcpy(&sc, d + sizeof uc + 2, sizeof sc);
    memcpy(mac, d + sizeof uc + 2 + sizeof sc, 6);
    uint8_t reason = 0;
    int slot = -1;
    if (L.state != ST_AP_CREATED) reason = 1;
    else if (L.info.ldn.accept_policy == 1) reason = 2;  // (AlwaysReject: the room is closed to newcomers)
    else if (sc.pass_len != L.sec.pass_len || memcmp(sc.pass, L.sec.pass, sc.pass_len < 64 ? sc.pass_len : 64)) reason = 3;
    else {
        int max = L.info.ldn.node_max ? L.info.ldn.node_max : 8;
        for (int i = 1; i < max && i < 8; i++)
            if (!L.info.ldn.nodes[i].connected) { slot = i; break; }
        if (slot < 0) reason = 4;
    }
    uc.name[32] = 0;
    if (reason) {
        static const char *const why[] = {"", "no room open", "the room is closed", "a different game version or passphrase", "the room is full"};
        LOG("[net] a player's join refused: %s\n", why[reason]);
        send_frame(p, F_REJECT, &reason, 1, NULL, 0);
        return;
    }
    NodeInfo *ni = &L.info.ldn.nodes[slot];
    memset(ni, 0, sizeof *ni);
    ni->ip = (L.my_ip & 0xFFFFFF00u) | (uint32_t)(slot + 1);
    memcpy(ni->mac, mac, 6);
    ni->node_id = (uint8_t)slot, ni->connected = 1, ni->version = ver;
    memcpy(ni->name, uc.name, 33);
    L.info.ldn.node_count++;
    p->node = slot;
    memcpy(p->name, uc.name, 33);
    rnd_bytes((uint8_t *)&p->token, 4);
    char b[16];
    LOG("[net] player %d joined (node %d, %s in the room)\n", slot + 1, slot, ip_str(ni->ip, b));
    uint8_t acc[9];
    acc[0] = (uint8_t)slot;
    memcpy(acc + 1, &ni->ip, 4), memcpy(acc + 5, &p->token, 4);
    send_frame(p, F_ACCEPT, acc, 9, NULL, 0);
    broadcast_info();
    signal_state();
}

// One frame from a peer (under g_net)
static void on_frame(Peer *p, int type, const uint8_t *d, int n) {
    p->last_rx = now_ms();
    switch (type) {
    case F_HELLO:
        if (g_hosting) {
            uint32_t magic = 0;
            uint16_t ver = 0;
            if (n >= 6) memcpy(&magic, d, 4), memcpy(&ver, d + 4, 2);
            if (magic != MAGIC_TCP || ver != PROTO_VERSION) {
                LOG("[net] a connection that isn't this port's (or another version of it): closed\n");
                peer_reset(p);
                return;
            }
            uint8_t has = L.state == ST_AP_CREATED;
            send_frame(p, F_INFO, &has, 1, &L.info, sizeof L.info);
        }
        break;
    case F_INFO:
        if (!g_hosting && n >= 1 + (int)sizeof(NetworkInfo)) {
            if (d[0]) {
                memcpy(&L.info, d + 1, sizeof L.info), L.have_info = true;
                if (L.state == ST_STATION_CONNECTED) signal_state();
            } else L.have_info = false;
            pthread_cond_broadcast(&g_net_cond);
        }
        break;
    case F_JOIN:
        if (g_hosting) host_join(p, d, n);
        break;
    case F_ACCEPT:
        if (!g_hosting && n >= 9) {
            L.my_node = d[0];
            memcpy(&L.my_ip, d + 1, 4), memcpy(&g_my_token, d + 5, 4);
            pthread_cond_broadcast(&g_net_cond);
        }
        break;
    case F_REJECT:
        if (!g_hosting) {
            L.my_node = -2;
            L.reason = DR_REJECTED;
            pthread_cond_broadcast(&g_net_cond);
        }
        break;
    case F_DATA:
        if (n >= (int)sizeof(DataHdr)) {
            DataHdr h;
            memcpy(&h, d, sizeof h);
            route(g_hosting ? p->node : -1, &h, d + sizeof h, n - (int)sizeof h);
        }
        break;
    case F_LEAVE:
        if (g_hosting) host_drop_member(p, "left the room");
        break;
    case F_PING:
        send_frame(p, F_PONG, d, n, NULL, 0);
        break;
    case F_PONG:
        if (n >= 8) {
            uint64_t t;
            memcpy(&t, d, 8);
            p->ping_ms = (int)(now_ms() - t);
        }
        break;
    case F_CLOSED:
        if (!g_hosting && L.state == ST_STATION_CONNECTED) {
            LOG("[net] the host closed the room\n");
            L.reason = DR_DESTROYED_SYSTEM;
            set_state(ST_STATION);
        }
        break;
    }
}

static void peer_read(Peer *p) {
    for (;;) {
        int k = (int)recv(p->tcp, (char *)p->rx + p->rx_n, (int)sizeof p->rx - p->rx_n, 0);
        if (k == 0 || (k < 0 && !SOCK_WOULDBLOCK(sock_err()))) {
            if (g_hosting) host_drop_member(p, "connection lost");
            else {
                LOG("[net] connection to the host lost\n");
                peer_reset(p);
                if (L.state == ST_STATION_CONNECTED) L.reason = DR_SIGNAL_LOST, set_state(ST_STATION);
                pthread_cond_broadcast(&g_net_cond);
            }
            return;
        }
        if (k < 0) return;
        p->rx_n += k;
        while (p->rx_n >= 5) {
            uint32_t len;
            memcpy(&len, p->rx, 4);
            if (len == 0 || len > 0x10000 + 8) { LOG("[net] a bad frame: connection closed\n"); peer_reset(p); return; }
            if (p->rx_n < 4 + (int)len) break;
            on_frame(p, p->rx[4], p->rx + 5, (int)len - 1);
            if (p->tcp == BAD_SOCK) return;
            memmove(p->rx, p->rx + 4 + len, (size_t)(p->rx_n - 4 - (int)len));
            p->rx_n -= 4 + (int)len;
        }
    }
}

static void udp_read(void) {
    uint8_t buf[0x10000];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int k = (int)recvfrom(g_udp, (char *)buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (k < 12) return;
        uint32_t m, tok;
        memcpy(&m, buf, 4), memcpy(&tok, buf + 4, 4);
        if (m != MAGIC_UDP) continue;
        if (g_hosting) {
            for (int i = 0; i < MAX_PEERS; i++) {
                Peer *p = &g_peers[i];
                if (p->tcp == BAD_SOCK || p->node < 1 || p->token != tok) continue;
                if (!p->udp_ok || memcmp(&p->udp, &from, sizeof from)) {
                    p->udp = from, p->udp_ok = true;
                    LOG("[net] player %d's UDP got through: play by UDP\n", p->node + 1);
                }
                if (k == 12) {  // (a hello: answered, so it knows)
                    sendto(g_udp, (const char *)buf, 12, 0, (struct sockaddr *)&from, sizeof from);
                    break;
                }
                if (k >= 12 + (int)sizeof(DataHdr)) {
                    DataHdr h;
                    memcpy(&h, buf + 12, sizeof h);
                    L.data_udp_in++;
                    route(p->node, &h, buf + 12 + sizeof h, k - 12 - (int)sizeof h);
                }
                break;
            }
        } else {
            if (tok != g_my_token) continue;
            if (!g_udp_ok) { g_udp_ok = true; LOG("[net] UDP to the host got through: play by UDP\n"); }
            if (k >= 12 + (int)sizeof(DataHdr)) {
                DataHdr h;
                memcpy(&h, buf + 12, sizeof h);
                L.data_udp_in++;
                deliver_local(h.src_ip, h.src_port, h.dst_ip, h.dst_port, buf + 12 + sizeof h, k - 12 - (int)sizeof h);
            }
        }
    }
}

static void *net_thread(void *arg) {
    (void)arg;
    uint64_t last_ping = 0, last_stats = now_ms(), last_hello = 0;
    for (;;) {
#ifdef _WIN32
        fd_set rs;
        FD_ZERO(&rs);
        pthread_mutex_lock(&g_net);
        if (g_listen != BAD_SOCK) FD_SET(g_listen, &rs);
        if (g_udp != BAD_SOCK) FD_SET(g_udp, &rs);
        for (int i = 0; i < MAX_PEERS; i++) if (g_peers[i].tcp != BAD_SOCK) FD_SET(g_peers[i].tcp, &rs);
        pthread_mutex_unlock(&g_net);
        struct timeval tv = {0, 20000};
        if (rs.fd_count) select(0, &rs, NULL, NULL, &tv);
        else plat_sleep_until_ns(plat_now_ns() + 20000000);
#else
        struct pollfd pf[2 + MAX_PEERS];
        int np = 0;
        pthread_mutex_lock(&g_net);
        if (g_listen != BAD_SOCK) pf[np++] = (struct pollfd){g_listen, POLLIN, 0};
        if (g_udp != BAD_SOCK) pf[np++] = (struct pollfd){g_udp, POLLIN, 0};
        for (int i = 0; i < MAX_PEERS; i++) if (g_peers[i].tcp != BAD_SOCK) pf[np++] = (struct pollfd){g_peers[i].tcp, POLLIN, 0};
        pthread_mutex_unlock(&g_net);
        if (np) poll(pf, (nfds_t)np, 20);
        else plat_sleep_until_ns(plat_now_ns() + 20000000);
#endif
        pthread_mutex_lock(&g_net);
        if (g_listen != BAD_SOCK) {
            for (;;) {
                struct sockaddr_in a;
                socklen_t al = sizeof a;
                sock_t s = accept(g_listen, (struct sockaddr *)&a, &al);
                if (s == BAD_SOCK) break;
                sock_nonblock(s);
                int one = 1;
                setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
                int slot = -1;
                for (int i = 0; i < MAX_PEERS; i++) if (g_peers[i].tcp == BAD_SOCK) { slot = i; break; }
                if (slot < 0) { sock_close(s); break; }
                peer_reset(&g_peers[slot]);
                g_peers[slot].tcp = s, g_peers[slot].last_rx = now_ms();
                LOG("[net] a player connected\n");  // (their address: personal, not logged)
            }
        }
        if (g_udp != BAD_SOCK) udp_read();
        for (int i = 0; i < MAX_PEERS; i++) if (g_peers[i].tcp != BAD_SOCK) peer_read(&g_peers[i]);
        uint64_t t = now_ms();
        if (t - last_ping > 2000) {
            last_ping = t;
            for (int i = 0; i < MAX_PEERS; i++)
                if (g_peers[i].tcp != BAD_SOCK) send_frame(&g_peers[i], F_PING, &t, 8, NULL, 0);
        }
        if (!g_hosting && g_peers[0].tcp != BAD_SOCK && L.my_node > 0 && !g_udp_ok && g_udp != BAD_SOCK && t - last_hello > 500) {
            last_hello = t;  // (a UDP hello until the host answers one)
            uint8_t h[12];
            uint32_t m = MAGIC_UDP;
            memcpy(h, &m, 4), memcpy(h + 4, &g_my_token, 4), memset(h + 8, 0, 4);
            sendto(g_udp, (const char *)h, 12, 0, (struct sockaddr *)&g_host_addr, sizeof g_host_addr);
        }
        if (t - last_stats > 30000) {
            last_stats = t;
            int n = 0;
            char line[512];
            int o = snprintf(line, sizeof line, "[net] %s, %d member(s):", g_hosting ? "hosting" : "joined", L.info.ldn.node_count);
            for (int i = 0; i < MAX_PEERS; i++) {
                Peer *p = &g_peers[i];
                if (p->tcp == BAD_SOCK) continue;
                n++;
                char who[16];
                if (g_hosting) snprintf(who, sizeof who, "player %d", p->node + 1);
                else snprintf(who, sizeof who, "host");
                o += snprintf(line + o, sizeof line - (size_t)o, " %s %d ms %s;", who, p->ping_ms,
                              (g_hosting ? p->udp_ok : g_udp_ok) ? "UDP" : "TCP");
                if (o > (int)sizeof line - 64) break;
            }
            if (n) LOG("%s packets in %u (UDP %u), out %u (UDP %u)\n", line, L.data_in, L.data_udp_in, L.data_out, L.data_udp_out);
        }
        pthread_mutex_unlock(&g_net);
    }
    return NULL;
}

static void net_thread_start(void) {
    peers_init();
    if (g_thread_on) return;
    g_thread_on = true;
    pthread_t t;
    pthread_create(&t, NULL, net_thread, NULL);
    pthread_detach(t);
}

// The host's sockets: TCP and UDP on the port (under g_net)
static bool host_open(void) {
    net_wsa();
    net_thread_start();
    if (g_listen != BAD_SOCK) return true;
    g_port = net_port();
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET, a.sin_port = htons((uint16_t)g_port), a.sin_addr.s_addr = htonl(INADDR_ANY);
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    if (s == BAD_SOCK || bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 8) != 0) {
        LOG("[net] can't host: port %d (TCP) is taken or blocked (error %d)\n", g_port, sock_err());
        if (s != BAD_SOCK) sock_close(s);
        return false;
    }
    sock_nonblock(s);
    g_listen = s;
    sock_t u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u != BAD_SOCK && bind(u, (struct sockaddr *)&a, sizeof a) == 0) sock_nonblock(u), g_udp = u;
    else {
        LOG("[net] port %d (UDP) is taken: play goes by TCP\n", g_port);
        if (u != BAD_SOCK) sock_close(u);
    }
    g_hosting = true;
    LOG("[net] hosting on port %d (TCP and UDP): the others join this PC's address\n", g_port);
    upnp_host(g_port);
    return true;
}
static void host_close(void) {
    peers_init();
    for (int i = 0; i < MAX_PEERS; i++)
        if (g_peers[i].tcp != BAD_SOCK) send_frame(&g_peers[i], F_CLOSED, NULL, 0, NULL, 0), peer_reset(&g_peers[i]);
    if (g_listen != BAD_SOCK) sock_close(g_listen), g_listen = BAD_SOCK;
    if (g_udp != BAD_SOCK) sock_close(g_udp), g_udp = BAD_SOCK;
    if (g_hosting) LOG("[net] stopped hosting\n"), upnp_host(0);
    g_hosting = false;
}

// A member's connection to the host (under g_net; it's let go while connecting)
static bool member_connect(void) {
    net_wsa();
    net_thread_start();
    if (g_peers[0].tcp != BAD_SOCK) return true;
    const char *j = net_join();
    if (!j || !*j) {
        static int told;
        if (!told++) LOG("[net] no host to join: Settings > Online > Host to join\n");
        return false;
    }
    char host[256];
    snprintf(host, sizeof host, "%s", j);
    int port = NET_PORT_DEFAULT;
    char *colon = strrchr(host, ':');
    if (colon && strchr(host, ':') == colon) *colon = 0, port = atoi(colon + 1);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET, hints.ai_socktype = SOCK_STREAM;
    pthread_mutex_unlock(&g_net);
    int gai = getaddrinfo(host, NULL, &hints, &res);
    pthread_mutex_lock(&g_net);
    if (gai != 0 || !res) { LOG("[net] can't find the host's address\n"); return false; }
    struct sockaddr_in a;
    memcpy(&a, res->ai_addr, sizeof a);
    freeaddrinfo(res);
    a.sin_port = htons((uint16_t)port);
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == BAD_SOCK) return false;
    sock_nonblock(s);
    connect(s, (struct sockaddr *)&a, sizeof a);
    // (wait up to 3 s for it to connect)
    pthread_mutex_unlock(&g_net);
    bool ok = false;
#ifdef _WIN32
    fd_set ws, es;
    FD_ZERO(&ws);
    FD_ZERO(&es);
    FD_SET(s, &ws);
    FD_SET(s, &es);
    struct timeval tv = {3, 0};
    ok = select(0, NULL, &ws, &es, &tv) > 0 && FD_ISSET(s, &ws);
#else
    struct pollfd pf = {s, POLLOUT, 0};
    int err = 0;
    socklen_t el = sizeof err;
    ok = poll(&pf, 1, 3000) > 0 && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0;
#endif
    pthread_mutex_lock(&g_net);
    if (!ok) { LOG("[net] the host didn't answer (its port %d forwarded? its copy in a room?)\n", port); sock_close(s); return false; }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    peer_reset(&g_peers[0]);
    g_peers[0].tcp = s, g_peers[0].last_rx = now_ms();
    snprintf(g_peers[0].name, sizeof g_peers[0].name, "host");
    g_host_addr = a;
    if (g_udp == BAD_SOCK) {
        sock_t u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        struct sockaddr_in any = {0};
        any.sin_family = AF_INET;
        if (u != BAD_SOCK && bind(u, (struct sockaddr *)&any, sizeof any) == 0) sock_nonblock(u), g_udp = u;
        else if (u != BAD_SOCK) sock_close(u);
    }
    g_udp_ok = false;
    uint8_t hello[6];
    uint32_t m = MAGIC_TCP;
    uint16_t v = PROTO_VERSION;
    memcpy(hello, &m, 4), memcpy(hello + 4, &v, 2);
    send_frame(&g_peers[0], F_HELLO, hello, 6, NULL, 0);
    LOG("[net] connected to the host\n");
    return true;
}
static void member_close(void) {
    peers_init();
    if (g_peers[0].tcp != BAD_SOCK) send_frame(&g_peers[0], F_LEAVE, NULL, 0, NULL, 0), peer_reset(&g_peers[0]);
    if (g_udp != BAD_SOCK && !g_hosting) sock_close(g_udp), g_udp = BAD_SOCK;
    g_udp_ok = false;
}

// Wait on g_net's condition until cond() or the time is up (under g_net)
static bool wait_until(bool (*cond)(void), int ms) {
    uint64_t end = plat_now_ns() + (uint64_t)ms * 1000000ull;
    while (!cond()) {
        uint64_t now = plat_now_ns();
        if (now >= end) return false;
        uint64_t cap = g_sim.delay || g_sim.jitter ? 2000000ull : 20000000ull;  // (finer for a simulated link's due times)
        uint64_t step = end - now < cap ? end - now : cap;  // (a short step: a missed wake costs little)
        struct timespec rt, ts;
        clock_gettime(CLOCK_REALTIME, &rt);
        uint64_t w = (uint64_t)rt.tv_sec * 1000000000ull + (uint64_t)rt.tv_nsec + step;
        ts.tv_sec = (time_t)(w / 1000000000ull), ts.tv_nsec = (long)(w % 1000000000ull);
        pthread_cond_timedwait(&g_net_cond, &g_net, &ts);
    }
    return true;
}

// ================================================================ nn::ldn
#define ARG(i) (c->x[i])
#define NPTR(T, i) ((T *)(uintptr_t)c->x[i])

HLE_FUNC("_ZN2nn3ldn10InitializeEv", ldn_init) {
    pthread_mutex_lock(&g_net);
    peers_init();
    if (L.state == ST_NONE) set_state(ST_INITIALIZED);
    rnd_bytes(L.my_mac, 6);
    L.my_mac[0] = (L.my_mac[0] & 0xFE) | 0x02;  // (a local, unicast address)
    pthread_mutex_unlock(&g_net);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3ldn8FinalizeEv", ldn_fini) {
    pthread_mutex_lock(&g_net);
    host_close(), member_close();
    L.state = ST_NONE, L.have_info = false, L.my_node = -1;
    room_view_update(ST_NONE);
    pthread_mutex_unlock(&g_net);
    LOG("[net] wireless: finalized\n");
}
HLE_FUNC("_ZN2nn3ldn8GetStateEv", ldn_get_state) {
    pthread_mutex_lock(&g_net);
    c->x[0] = (uint64_t)L.state;
    pthread_mutex_unlock(&g_net);
}
HLE_FUNC("_ZN2nn3ldn22AttachStateChangeEventEPNS_2os15SystemEventTypeE", ldn_attach_event) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_net);
    L.ev = ev;
    pthread_mutex_unlock(&g_net);
    uint64_t target = c->x[0];
    c->x[0] = target, c->x[1] = r, c->x[2] = 0, c->x[3] = 1;  // (auto clear, as the SDK attaches it)
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
}
HLE_FUNC("_ZN2nn3ldn15OpenAccessPointEv", ldn_open_ap) {
    pthread_mutex_lock(&g_net);
    uint32_t r = 0;
    if (L.state == ST_INITIALIZED || L.state == ST_STATION) {
        member_close();
        set_state(ST_AP);
    } else if (L.state != ST_AP) r = R_INVALID_STATE;
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn16CloseAccessPointEv", ldn_close_ap) {
    pthread_mutex_lock(&g_net);
    host_close();
    L.have_info = false, L.my_node = -1;
    set_state(ST_INITIALIZED);
    pthread_mutex_unlock(&g_net);
    c->x[0] = 0;
}

static uint32_t create_network(const NetworkConfig *nc, const SecurityConfig *sc, const UserConfig *uc) {
    if (L.state != ST_AP) return R_INVALID_STATE;
    if (!host_open()) return R_INVALID_STATE;
    NetworkInfo *in = &L.info;
    // (the advertise data is set before the room is made - kept: it's what the others' room list shows, the game's
    // session details; wiped, the joining game had nothing to go on and never answered the host)
    uint16_t adv_size = in->ldn.adv_size;
    uint8_t adv[sizeof in->ldn.adv];
    memcpy(adv, in->ldn.adv, sizeof adv);
    memset(in, 0, sizeof *in);
    in->ldn.adv_size = adv_size;
    memcpy(in->ldn.adv, adv, sizeof adv);
    in->id.intent = nc->intent;
    rnd_bytes(in->id.session, 16);
    memcpy(in->common.bssid, L.my_mac, 6);
    static const char hex[] = "0123456789abcdef";
    uint8_t r[16];
    rnd_bytes(r, 16);
    for (int i = 0; i < 32; i++) in->common.ssid.raw[i] = hex[(r[i / 2] >> ((i & 1) * 4)) & 15];
    in->common.ssid.len = 32;
    in->common.channel = nc->channel ? nc->channel : 6;
    in->common.link = 3;
    in->common.type = 2;
    rnd_bytes(in->ldn.server_random, 16);
    in->ldn.security_mode = sc->mode;
    in->ldn.node_max = nc->node_max && nc->node_max <= 8 ? nc->node_max : 8;
    in->ldn.node_count = 1;
    uint8_t x;
    rnd_bytes(&x, 1);
    L.my_ip = 0xA9FE0000u | ((uint32_t)(x % 254 + 1) << 8) | 1;  // 169.254.X.1
    L.my_node = 0;
    NodeInfo *h = &in->ldn.nodes[0];
    h->ip = L.my_ip;
    memcpy(h->mac, L.my_mac, 6);
    h->node_id = 0, h->connected = 1, h->version = nc->version;
    memcpy(h->name, uc->name, 33);
    h->name[32] = 0;
    L.sec = *sc;
    L.have_info = true;
    char b[16];
    LOG("[net] room created: up to %d players, game id %02x%02x%02x%02x%02x%02x%02x%02x scene %u, the room's address here %s\n",
        in->ldn.node_max, nc->intent.lcid[0], nc->intent.lcid[1], nc->intent.lcid[2], nc->intent.lcid[3],
        nc->intent.lcid[4], nc->intent.lcid[5], nc->intent.lcid[6], nc->intent.lcid[7], nc->intent.scene,
        ip_str(L.my_ip, b));
    set_state(ST_AP_CREATED);
    return 0;
}
HLE_FUNC("_ZN2nn3ldn13CreateNetworkERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_10UserConfigE", ldn_create) {
    pthread_mutex_lock(&g_net);
    uint32_t r = create_network(NPTR(NetworkConfig, 0), NPTR(SecurityConfig, 1), NPTR(UserConfig, 2));
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn20CreateNetworkPrivateERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_17SecurityParameterERKNS0_10UserConfigEiPKNS0_12AddressEntryE",
         ldn_create_private) {
    pthread_mutex_lock(&g_net);
    uint32_t r = create_network(NPTR(NetworkConfig, 0), NPTR(SecurityConfig, 1), NPTR(UserConfig, 3));
    if (!r) {  // (a room re-made with the same session: the parameter's random and session)
        const SecurityParameter *sp = NPTR(SecurityParameter, 2);
        memcpy(L.info.ldn.server_random, sp->server_random, 16), memcpy(L.info.id.session, sp->session, 16);
    }
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn14DestroyNetworkEv", ldn_destroy) {
    pthread_mutex_lock(&g_net);
    uint32_t r = 0;
    if (L.state == ST_AP_CREATED) {
        host_close();
        L.have_info = false;
        set_state(ST_AP);
    } else r = R_INVALID_STATE;
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn16SetAdvertiseDataEPKvm", ldn_set_adv) {
    size_t n = (size_t)c->x[1];
    pthread_mutex_lock(&g_net);
    if (n > sizeof L.info.ldn.adv) n = sizeof L.info.ldn.adv;
    memcpy(L.info.ldn.adv, NPTR(uint8_t, 0), n);
    L.info.ldn.adv_size = (uint16_t)n;
    static int nlog;
    if (nlog++ < 6) LOG("[net] the room's advertise data: %d bytes (%s)\n", (int)n, st_name[L.state]);
    if (g_hosting) broadcast_info();
    pthread_mutex_unlock(&g_net);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3ldn22SetStationAcceptPolicyENS0_12AcceptPolicyE", ldn_accept_policy) {
    pthread_mutex_lock(&g_net);
    L.info.ldn.accept_policy = (uint8_t)c->x[0];
    if (g_hosting) broadcast_info();
    pthread_mutex_unlock(&g_net);
    LOG("[net] the room %s newcomers\n", c->x[0] == 1 ? "is closed to" : "takes");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3ldn6RejectENS0_11Ipv4AddressE", ldn_reject) {
    uint32_t ip = (uint32_t)c->x[0];
    pthread_mutex_lock(&g_net);
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *p = &g_peers[i];
        if (p->tcp != BAD_SOCK && p->node > 0 && L.info.ldn.nodes[p->node].ip == ip) {
            uint8_t reason = 2;
            send_frame(p, F_REJECT, &reason, 1, NULL, 0);
            host_drop_member(p, "sent away by the host's game");
        }
    }
    pthread_mutex_unlock(&g_net);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3ldn11OpenStationEv", ldn_open_station) {
    pthread_mutex_lock(&g_net);
    uint32_t r = 0;
    if (L.state == ST_INITIALIZED || L.state == ST_AP) host_close(), set_state(ST_STATION);
    else if (L.state != ST_STATION) r = R_INVALID_STATE;
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn12CloseStationEv", ldn_close_station) {
    pthread_mutex_lock(&g_net);
    member_close();
    L.have_info = false, L.my_node = -1;
    set_state(ST_INITIALIZED);
    pthread_mutex_unlock(&g_net);
    c->x[0] = 0;
}

static bool have_info_cond(void) { return L.have_info || g_peers[0].tcp == BAD_SOCK; }
static bool filter_ok(const NetworkInfo *in, const ScanFilter *f) {
    if (!f) return true;
    if ((f->flag & 0x1) && memcmp(in->id.intent.lcid, f->id.intent.lcid, 8)) return false;
    if ((f->flag & 0x2) && memcmp(in->id.session, f->id.session, 16)) return false;
    if ((f->flag & 0x8) && memcmp(in->common.bssid, f->bssid, 6)) return false;
    if ((f->flag & 0x20) && in->id.intent.scene != f->id.intent.scene) return false;
    return true;
}
// Scan(out, count*, buffer count, filter, channel): the host's room, if there is one
static void scan(Cpu *c) {
    NetworkInfo *out = NPTR(NetworkInfo, 0);
    int *count = NPTR(int, 1), cap = (int)c->x[2];
    const ScanFilter *f = NPTR(ScanFilter, 3);
    pthread_mutex_lock(&g_net);
    int n = 0;
    if (L.state == ST_STATION || L.state == ST_STATION_CONNECTED) {
        if (member_connect()) {
            if (L.state == ST_STATION) {  // (a fresh look: ask again)
                uint8_t hello[6];
                uint32_t m = MAGIC_TCP;
                uint16_t v = PROTO_VERSION;
                memcpy(hello, &m, 4), memcpy(hello + 4, &v, 2);
                L.have_info = false;
                send_frame(&g_peers[0], F_HELLO, hello, 6, NULL, 0);
            }
            wait_until(have_info_cond, 1500);
            if (L.have_info && cap > 0 && filter_ok(&L.info, f)) out[0] = L.info, n = 1;
        }
    }
    static int nlog;
    if (nlog++ < 20) LOG("[net] scan: %d room(s)\n", n);
    pthread_mutex_unlock(&g_net);
    if (count) *count = n;
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3ldn4ScanEPNS0_11NetworkInfoEPiiRKNS0_10ScanFilterEi", ldn_scan) { scan(c); }
HLE_FUNC("_ZN2nn3ldn11ScanPrivateEPNS0_11NetworkInfoEPiiRKNS0_10ScanFilterEi", ldn_scan_private) { scan(c); }

static bool joined_cond(void) { return L.my_node != -1 || g_peers[0].tcp == BAD_SOCK; }
static uint32_t do_connect(const SecurityConfig *sc, const UserConfig *uc, int version) {
    if (L.state != ST_STATION) return R_INVALID_STATE;
    if (!member_connect()) return R_NOT_FOUND;
    uint8_t j[sizeof(UserConfig) + 2 + sizeof(SecurityConfig) + 6];
    uint16_t v = (uint16_t)version;
    memcpy(j, uc, sizeof *uc), memcpy(j + sizeof *uc, &v, 2), memcpy(j + sizeof *uc + 2, sc, sizeof *sc);
    memcpy(j + sizeof *uc + 2 + sizeof *sc, L.my_mac, 6);
    L.my_node = -1;
    L.have_info = false;  // (the room as the scan saw it hasn't this player yet: wait for the host's new one)
    send_frame(&g_peers[0], F_JOIN, j, sizeof j, NULL, 0);
    if (!wait_until(joined_cond, 5000) || L.my_node == -1) { LOG("[net] the host didn't answer the join\n"); return R_TIMEOUT; }
    if (L.my_node < 0) { L.my_node = -1; return R_REJECTED; }
    wait_until(have_info_cond, 2000);
    char b[16];
    LOG("[net] joined the room as node %d (%s), %d player(s) there\n", L.my_node, ip_str(L.my_ip, b), L.info.ldn.node_count);
    L.reason = DR_NONE;
    set_state(ST_STATION_CONNECTED);
    return 0;
}
HLE_FUNC("_ZN2nn3ldn7ConnectERKNS0_11NetworkInfoERKNS0_14SecurityConfigERKNS0_10UserConfigEiNS0_13ConnectOptionE", ldn_connect) {
    pthread_mutex_lock(&g_net);
    uint32_t r = do_connect(NPTR(SecurityConfig, 1), NPTR(UserConfig, 2), (int)c->x[3]);
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn14ConnectPrivateERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_17SecurityParameterERKNS0_10UserConfigEiNS0_13ConnectOptionE",
         ldn_connect_private) {
    pthread_mutex_lock(&g_net);
    uint32_t r = do_connect(NPTR(SecurityConfig, 1), NPTR(UserConfig, 3), (int)c->x[4]);
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn10DisconnectEv", ldn_disconnect) {
    pthread_mutex_lock(&g_net);
    uint32_t r = 0;
    if (L.state == ST_STATION_CONNECTED) {
        member_close();
        L.have_info = false, L.my_node = -1, L.reason = DR_USER;
        set_state(ST_STATION);
    } else r = R_INVALID_STATE;
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn14GetNetworkInfoEPNS0_11NetworkInfoE", ldn_get_info) {
    pthread_mutex_lock(&g_net);
    static int nlog;
    if (log_net() && nlog++ < 12)
        LOG("[net] the game reads the room: %d member(s), state %s\n", L.info.ldn.node_count, st_name[L.state]);
    uint32_t r = 0;
    if ((L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) && L.have_info) *NPTR(NetworkInfo, 0) = L.info;
    else r = R_INVALID_STATE;
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn14GetIpv4AddressEPNS0_11Ipv4AddressEPNS0_10SubnetMaskE", ldn_get_ip) {
    pthread_mutex_lock(&g_net);
    uint32_t r = 0;
    if (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) {
        if (c->x[0]) *NPTR(uint32_t, 0) = L.my_ip;
        if (c->x[1]) *NPTR(uint32_t, 1) = 0xFFFFFF00u;
    } else r = R_INVALID_STATE;
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn19GetDisconnectReasonEv", ldn_reason) {
    pthread_mutex_lock(&g_net);
    c->x[0] = (uint64_t)(int64_t)L.reason;
    pthread_mutex_unlock(&g_net);
}
HLE_FUNC("_ZN2nn3ldn20GetSecurityParameterEPNS0_17SecurityParameterE", ldn_get_secparam) {
    pthread_mutex_lock(&g_net);
    SecurityParameter *sp = NPTR(SecurityParameter, 0);
    memcpy(sp->server_random, L.info.ldn.server_random, 16), memcpy(sp->session, L.info.id.session, 16);
    pthread_mutex_unlock(&g_net);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3ldn16GetNetworkConfigEPNS0_13NetworkConfigE", ldn_get_config) {
    pthread_mutex_lock(&g_net);
    NetworkConfig *nc = NPTR(NetworkConfig, 0);
    memset(nc, 0, sizeof *nc);
    nc->intent = L.info.id.intent;
    nc->channel = L.info.common.channel;
    nc->node_max = L.info.ldn.node_max;
    nc->version = L.info.ldn.nodes[0].version;
    pthread_mutex_unlock(&g_net);
    c->x[0] = 0;
}

// ================================================================ nn::friends: the play history ("played with")
// The game swaps registration keys with the room's players and adds them to the play history; the friend service
// isn't here (its stub left the game a null object). The key: made from the user id; adding: noted only.
HLE_FUNC("_ZN2nn7friends29GetPlayHistoryRegistrationKeyEPNS0_26PlayHistoryRegistrationKeyERKNS_7account3UidEb",
         friends_ph_key) {
    uint8_t *key = NPTR(uint8_t, 0);
    const uint8_t *uid = NPTR(const uint8_t, 1);
    if (key) {
        memset(key, 0, 0x40);
        key[0] = 1;  // (a version byte, then the user id)
        if (uid) memcpy(key + 8, uid, 16);
    }
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn7friends14AddPlayHistoryERKNS_7account3UidERKNS0_26PlayHistoryRegistrationKeyERKNS0_15InAppScreenNameESA_",
         friends_add_ph) {
    static int nlog;
    if (nlog++ < 8) LOG("[net] played with another player (the play history isn't kept here)\n");
    c->x[0] = 0;
}

// ================================================================ nn::nifm: local mode granted, the internet never
static bool g_local_mode;
HLE_FUNC("_ZN2nn4nifm10InitializeEv", nifm_init) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn4nifm19SetLocalNetworkModeEb", nifm_local_mode) {
    g_local_mode = c->x[0] & 1;
    static int nlog;
    if (nlog++ < 6) LOG("[net] network request mode: %s\n", g_local_mode ? "local (wireless play)" : "internet");
}
HLE_FUNC("_ZN2nn4nifm20SubmitNetworkRequestEv", nifm_submit) { (void)c; }
HLE_FUNC("_ZN2nn4nifm20CancelNetworkRequestEv", nifm_cancel) { (void)c; }
HLE_FUNC("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", nifm_on_hold) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn4nifm18IsNetworkAvailableEv", nifm_available) { c->x[0] = g_local_mode; }
HLE_FUNC("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", nifm_handle_error) {
    LOG("[net] the game asked to connect to the internet: not available here (Nintendo's servers aren't used)\n");
    c->x[0] = 110u | (2000u << 9);
}
HLE_FUNC("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", nifm_primary_ip) {
    pthread_mutex_lock(&g_net);
    uint32_t ip = L.my_ip;
    pthread_mutex_unlock(&g_net);
    if (!ip) { c->x[0] = 110u | (300u << 9); return; }
    *NPTR(uint32_t, 0) = htonl(ip);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn4nifm22GetCurrentIpConfigInfoEPNS_6socket6InAddrES3_S3_S3_S3_", nifm_ipconfig) {
    pthread_mutex_lock(&g_net);
    uint32_t ip = L.my_ip;
    pthread_mutex_unlock(&g_net);
    if (!ip) { c->x[0] = 110u | (300u << 9); return; }
    uint32_t v[5] = {htonl(ip), htonl(0xFFFFFF00u), htonl((ip & 0xFFFFFF00u) | 1), 0, 0};
    for (int i = 0; i < 5; i++) if (c->x[i]) *NPTR(uint32_t, i) = v[i];
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", nifm_proxy) {
    if (c->x[0]) memset(NPTR(uint8_t, 0), 0, 0xAA);
    c->x[0] = 0;
}

// ================================================================ nn::socket: virtual UDP on the room's subnet
// Errors as the Switch's (Linux numbers); options and flags as BSD's (SOL_SOCKET 0xFFFF; O_NONBLOCK 0x800).
enum { E_BADF = 9, E_AGAIN = 11, E_INVAL = 22, E_MFILE = 24, E_NOTSOCK = 88, E_MSGSIZE = 90, E_AFNOSUPPORT = 97,
       E_ADDRINUSE = 98, E_NETUNREACH = 101, E_NOTCONN = 107, E_TIMEDOUT = 110, E_CONNREFUSED = 111 };
static __thread int t_errno;
static int fail(int e) { t_errno = e; return -1; }
static VSock *vs_get(int fd) {
    int i = fd - FD_BASE;
    return i >= 0 && i < MAX_VSOCK && g_vs[i].used ? &g_vs[i] : NULL;
}
// nn::socket's sockaddr_in: {u8 len, u8 family, u16 port (big-endian), u32 address (big-endian), u8 zero[8]}
static void sa_read(uint64_t a, uint32_t *ip, uint16_t *port) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)a;
    uint16_t pt;
    uint32_t ad;
    memcpy(&pt, p + 2, 2), memcpy(&ad, p + 4, 4);
    *port = ntohs(pt), *ip = ntohl(ad);
}
static void sa_write(uint64_t a, uint64_t lenp, uint32_t ip, uint16_t port) {
    if (!a) return;
    uint8_t *p = (uint8_t *)(uintptr_t)a;
    memset(p, 0, 16);
    p[0] = 16, p[1] = 2;
    uint16_t pt = htons(port);
    uint32_t ad = htonl(ip);
    memcpy(p + 2, &pt, 2), memcpy(p + 4, &ad, 4);
    if (lenp) *(uint32_t *)(uintptr_t)lenp = 16;
}

static int s_socket(int domain, int type, int proto) {
    (void)proto;
    if (domain != 2) return fail(E_AFNOSUPPORT);
    pthread_mutex_lock(&g_net);
    for (int i = 0; i < MAX_VSOCK; i++) {
        if (g_vs[i].used) continue;
        memset(&g_vs[i], 0, sizeof g_vs[i]);
        g_vs[i].used = true, g_vs[i].dgram = (type & 0xF) == 2;
        pthread_mutex_unlock(&g_net);
        return FD_BASE + i;
    }
    pthread_mutex_unlock(&g_net);
    return fail(E_MFILE);
}
static int s_bind(int fd, uint64_t addr) {
    uint32_t ip;
    uint16_t port;
    sa_read(addr, &ip, &port);
    pthread_mutex_lock(&g_net);
    VSock *v = vs_get(fd);
    if (!v) { pthread_mutex_unlock(&g_net); return fail(E_BADF); }
    if (!port) port = g_ephemeral++;
    for (int i = 0; i < MAX_VSOCK; i++)
        if (&g_vs[i] != v && g_vs[i].used && g_vs[i].port == port && g_vs[i].dgram == v->dgram) {
            pthread_mutex_unlock(&g_net);
            return fail(E_ADDRINUSE);
        }
    v->bind_ip = ip, v->port = port;
    static int nlog;
    if (nlog++ < 16) { char b[16]; LOG("[net] the game's socket %d on %s:%u\n", fd, ip_str(ip, b), port); }
    pthread_mutex_unlock(&g_net);
    return 0;
}
static int s_sendto(int fd, uint64_t buf, uint64_t len, uint32_t ip, uint16_t port) {
    pthread_mutex_lock(&g_net);
    VSock *v = vs_get(fd);
    if (!v) { pthread_mutex_unlock(&g_net); return fail(E_BADF); }
    if (!v->dgram) { pthread_mutex_unlock(&g_net); return fail(E_NOTCONN); }
    if (len > 0xFF00) { pthread_mutex_unlock(&g_net); return fail(E_MSGSIZE); }
    if (!L.my_ip || (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED)) {
        pthread_mutex_unlock(&g_net);
        return fail(E_NETUNREACH);
    }
    if (!v->port) v->port = g_ephemeral++;
    DataHdr h = {L.my_ip, v->port, ip, port};
    static int nlog;
    if (nlog < log_net()) {
        nlog++;
        char a[16];
        LOG("[net] out: %d bytes from port %u to %s:%u\n", (int)len, v->port, ip_str(ip, a), port);
    }
    route(L.my_node, &h, (const uint8_t *)(uintptr_t)buf, (int)len);
    pthread_mutex_unlock(&g_net);
    return (int)len;
}
static __thread int g_wait_fd;
static bool fd_ready_cond(void) {
    VSock *v = vs_get(g_wait_fd);
    return !v || pkt_ready(v->head);
}
static int s_recvfrom(int fd, uint64_t buf, uint64_t len, int flags, uint64_t addr, uint64_t alen) {
    static int ncall;
    if (ncall < log_net() && ncall++ < 6) LOG("[net] the game reads socket %d (flags %#x, len %llu)\n", fd, flags, (unsigned long long)len);
    pthread_mutex_lock(&g_net);
    VSock *v = vs_get(fd);
    if (!v) { pthread_mutex_unlock(&g_net); return fail(E_BADF); }
    bool nb = v->nonblock || (flags & 0x80) || (flags & 0x40);
    if (!pkt_ready(v->head) && !nb) {
        int ms = v->rcv_timeout_us > 0 ? (int)(v->rcv_timeout_us / 1000) : 100000000;
        uint64_t end = now_ms() + (uint64_t)ms;
        while (vs_get(fd) && !pkt_ready(vs_get(fd)->head) && now_ms() < end) {
            g_wait_fd = fd;
            wait_until(fd_ready_cond, 50);
        }
        v = vs_get(fd);
        if (!v) { pthread_mutex_unlock(&g_net); return fail(E_BADF); }
    }
    Packet *p = v->head;
    if (!pkt_ready(p)) { pthread_mutex_unlock(&g_net); return fail(nb ? E_AGAIN : E_TIMEDOUT); }
    static int ngot;
    if (ngot < log_net()) { ngot++; LOG("[net] the game got %d bytes on socket %d\n", p->len, fd); }
    int n = p->len < len ? p->len : (int)len;
    memcpy((void *)(uintptr_t)buf, p->data, (size_t)n);
    sa_write(addr, alen, p->src_ip, p->src_port);
    if (!(flags & 0x2)) {  // (MSG_PEEK leaves it)
        v->head = p->next;
        if (!v->head) v->tail = NULL;
        v->queued--;
        free(p);
    }
    pthread_mutex_unlock(&g_net);
    return n;
}
static int s_close(int fd) {
    pthread_mutex_lock(&g_net);
    VSock *v = vs_get(fd);
    if (!v) { pthread_mutex_unlock(&g_net); return fail(E_BADF); }
    while (v->head) { Packet *p = v->head; v->head = p->next; free(p); }
    memset(v, 0, sizeof *v);
    pthread_cond_broadcast(&g_net_cond);
    pthread_mutex_unlock(&g_net);
    return 0;
}
// Poll(pollfd *fds, nfds, timeout ms): pollfd {int fd; short events; short revents}
static __thread int g_poll_n;
static __thread uint8_t *g_poll_fds;
static int poll_count(void) {
    int ready = 0;
    for (int i = 0; i < g_poll_n; i++) {
        uint8_t *e = g_poll_fds + i * 8;
        int fd;
        int16_t ev, rev = 0;
        memcpy(&fd, e, 4), memcpy(&ev, e + 4, 2);
        VSock *v = vs_get(fd);
        if (!v) rev = 0x20;  // POLLNVAL
        else {
            if ((ev & 0x1) && pkt_ready(v->head)) rev |= 0x1;
            if ((ev & 0x4) && v->dgram) rev |= 0x4;
        }
        memcpy(e + 6, &rev, 2);
        if (rev) ready++;
    }
    return ready;
}
static bool poll_cond(void) { return poll_count() > 0; }
static int s_poll(uint64_t fds, uint64_t n, int timeout) {
    static int ncall;
    if (ncall < log_net() && ncall++ < 6) LOG("[net] the game polls %llu socket(s), timeout %d\n", (unsigned long long)n, timeout);
    pthread_mutex_lock(&g_net);
    g_poll_fds = (uint8_t *)(uintptr_t)fds, g_poll_n = (int)n;
    int r = poll_count();
    if (!r && timeout != 0) {
        uint64_t end = timeout < 0 ? UINT64_MAX : now_ms() + (uint64_t)timeout;
        while (!r && now_ms() < end) {
            g_poll_fds = (uint8_t *)(uintptr_t)fds, g_poll_n = (int)n;
            wait_until(poll_cond, 20);
            g_poll_fds = (uint8_t *)(uintptr_t)fds, g_poll_n = (int)n;
            r = poll_count();
        }
    }
    pthread_mutex_unlock(&g_net);
    return r;
}
static int s_setsockopt(int fd, int level, int name, uint64_t val, int len) {
    if (log_net()) LOG("[net] the game sets option %#x/%#x on socket %d (%d bytes)\n", level, name, fd, len);
    pthread_mutex_lock(&g_net);
    VSock *v = vs_get(fd);
    if (!v) { pthread_mutex_unlock(&g_net); return fail(E_BADF); }
    if (level == 0xFFFF && name == 0x20 && len >= 4) v->bcast = *(const int *)(uintptr_t)val != 0;   // SO_BROADCAST
    if (level == 0xFFFF && name == 0x1006 && len >= 16) {                                              // SO_RCVTIMEO
        const int64_t *tv = (const int64_t *)(uintptr_t)val;
        v->rcv_timeout_us = tv[0] * 1000000 + tv[1];
    }
    pthread_mutex_unlock(&g_net);
    return 0;
}
static int s_getsockopt(int fd, int level, int name, uint64_t val, uint64_t lenp) {
    if (!vs_get(fd)) return fail(E_BADF);
    if (val && lenp && *(uint32_t *)(uintptr_t)lenp >= 4) {
        int v = level == 0xFFFF && (name == 0x1001 || name == 0x1002) ? 0x40000 : 0;  // (buffer sizes; SO_ERROR 0)
        *(int *)(uintptr_t)val = v;
        *(uint32_t *)(uintptr_t)lenp = 4;
    }
    return 0;
}
static int s_fcntl(int fd, int cmd, int arg) {
    if (log_net()) LOG("[net] the game's fcntl %d %#x on socket %d\n", cmd, arg, fd);
    pthread_mutex_lock(&g_net);
    VSock *v = vs_get(fd);
    int r = 0;
    if (!v) r = fail(E_BADF);
    else if (cmd == 3) r = v->nonblock ? 0x800 : 0;  // F_GETFL
    else if (cmd == 4) v->nonblock = (arg & 0x800) != 0;  // F_SETFL
    pthread_mutex_unlock(&g_net);
    return r;
}
static int s_getsockname(int fd, uint64_t addr, uint64_t lenp) {
    pthread_mutex_lock(&g_net);
    VSock *v = vs_get(fd);
    if (!v) { pthread_mutex_unlock(&g_net); return fail(E_BADF); }
    sa_write(addr, lenp, v->bind_ip, v->port);
    pthread_mutex_unlock(&g_net);
    return 0;
}

#define RET_INT(v) (c->x[0] = (uint64_t)(int64_t)(v))
// (both spellings: nn::socket::X and nnsocketX; the typed overloads take the same values)
HLE_FUNC("_ZN2nn6socket10InitializeERKNS0_6ConfigE", so_init) { net_wsa(); c->x[0] = 0; }
HLE_FUNC("_ZN2nn6socket8FinalizeEv", so_fini) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn6socket6SocketEiii", so_socket) { RET_INT(s_socket((int)c->x[0], (int)c->x[1], (int)c->x[2])); }
HLE_FUNC("_ZN2nn6socket6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE", so_socket2) { RET_INT(s_socket((int)c->x[0], (int)c->x[1], (int)c->x[2])); }
HLE_FUNC("nnsocketSocket", so_socket3) { RET_INT(s_socket((int)c->x[0], (int)c->x[1], (int)c->x[2])); }
HLE_FUNC("_ZN2nn6socket4BindEiPK8sockaddrj", so_bind) { RET_INT(s_bind((int)c->x[0], c->x[1])); }
HLE_FUNC("_ZN2nn6socket4BindEiPKNS0_8SockAddrEj", so_bind2) { RET_INT(s_bind((int)c->x[0], c->x[1])); }
HLE_FUNC("nnsocketBind", so_bind3) { RET_INT(s_bind((int)c->x[0], c->x[1])); }
static void sendto_c(Cpu *c) {
    uint32_t ip;
    uint16_t port;
    if (!c->x[4]) { RET_INT(fail(E_NOTCONN)); return; }
    sa_read(c->x[4], &ip, &port);
    RET_INT(s_sendto((int)c->x[0], c->x[1], c->x[2], ip, port));
}
HLE_FUNC("_ZN2nn6socket6SendToEiPKvmiPK8sockaddrj", so_sendto) { sendto_c(c); }
HLE_FUNC("_ZN2nn6socket6SendToEiPKvmNS0_7MsgFlagEPKNS0_8SockAddrEj", so_sendto2) { sendto_c(c); }
static void send_c(Cpu *c) {
    VSock *v = vs_get((int)c->x[0]);
    if (!v) { RET_INT(fail(E_BADF)); return; }
    if (!v->peer_ip) { RET_INT(fail(E_NOTCONN)); return; }
    RET_INT(s_sendto((int)c->x[0], c->x[1], c->x[2], v->peer_ip, v->peer_port));
}
HLE_FUNC("_ZN2nn6socket4SendEiPKvmi", so_send) { send_c(c); }
HLE_FUNC("nnsocketSend", so_send2) { send_c(c); }
HLE_FUNC("_ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj", so_recvfrom) {
    RET_INT(s_recvfrom((int)c->x[0], c->x[1], c->x[2], (int)c->x[3], c->x[4], c->x[5]));
}
HLE_FUNC("_ZN2nn6socket8RecvFromEiPvmNS0_7MsgFlagEPNS0_8SockAddrEPj", so_recvfrom2) {
    RET_INT(s_recvfrom((int)c->x[0], c->x[1], c->x[2], (int)c->x[3], c->x[4], c->x[5]));
}
HLE_FUNC("_ZN2nn6socket4RecvEiPvmi", so_recv) { RET_INT(s_recvfrom((int)c->x[0], c->x[1], c->x[2], (int)c->x[3], 0, 0)); }
HLE_FUNC("nnsocketRecv", so_recv2) { RET_INT(s_recvfrom((int)c->x[0], c->x[1], c->x[2], (int)c->x[3], 0, 0)); }
HLE_FUNC("_ZN2nn6socket5CloseEi", so_close) { RET_INT(s_close((int)c->x[0])); }
HLE_FUNC("nnsocketClose", so_close2) { RET_INT(s_close((int)c->x[0])); }
HLE_FUNC("_ZN2nn6socket8ShutdownEii", so_shutdown) { RET_INT(vs_get((int)c->x[0]) ? 0 : fail(E_BADF)); }
HLE_FUNC("_ZN2nn6socket4PollEP6pollfdmi", so_poll) { RET_INT(s_poll(c->x[0], c->x[1], (int)c->x[2])); }
HLE_FUNC("nnsocketPoll", so_poll2) { RET_INT(s_poll(c->x[0], c->x[1], (int)c->x[2])); }
HLE_FUNC("_ZN2nn6socket10SetSockOptEiiiPKvj", so_setopt) {
    RET_INT(s_setsockopt((int)c->x[0], (int)c->x[1], (int)c->x[2], c->x[3], (int)c->x[4]));
}
HLE_FUNC("_ZN2nn6socket10SetSockOptEiNS0_5LevelENS0_6OptionEPKvj", so_setopt2) {
    RET_INT(s_setsockopt((int)c->x[0], (int)c->x[1], (int)c->x[2], c->x[3], (int)c->x[4]));
}
HLE_FUNC("nnsocketSetSockOpt", so_setopt3) { RET_INT(s_setsockopt((int)c->x[0], (int)c->x[1], (int)c->x[2], c->x[3], (int)c->x[4])); }
HLE_FUNC("_ZN2nn6socket10GetSockOptEiiiPvPj", so_getopt) { RET_INT(s_getsockopt((int)c->x[0], (int)c->x[1], (int)c->x[2], c->x[3], c->x[4])); }
HLE_FUNC("nnsocketGetSockOpt", so_getopt2) { RET_INT(s_getsockopt((int)c->x[0], (int)c->x[1], (int)c->x[2], c->x[3], c->x[4])); }
HLE_FUNC("_ZN2nn6socket5FcntlEiiz", so_fcntl) { RET_INT(s_fcntl((int)c->x[0], (int)c->x[1], (int)c->x[2])); }
HLE_FUNC("nnsocketFcntl", so_fcntl2) { RET_INT(s_fcntl((int)c->x[0], (int)c->x[1], (int)c->x[2])); }
HLE_FUNC("_ZN2nn6socket11GetSockNameEiP8sockaddrPj", so_getname) { RET_INT(s_getsockname((int)c->x[0], c->x[1], c->x[2])); }
HLE_FUNC("nnsocketGetSockName", so_getname2) { RET_INT(s_getsockname((int)c->x[0], c->x[1], c->x[2])); }
HLE_FUNC("nnsocketGetPeerName", so_getpeer) {
    VSock *v = vs_get((int)c->x[0]);
    if (!v || !v->peer_ip) { RET_INT(fail(v ? E_NOTCONN : E_BADF)); return; }
    sa_write(c->x[1], c->x[2], v->peer_ip, v->peer_port);
    RET_INT(0);
}
static void connect_c(Cpu *c) {
    VSock *v = vs_get((int)c->x[0]);
    if (!v) { RET_INT(fail(E_BADF)); return; }
    if (!v->dgram) { RET_INT(fail(E_CONNREFUSED)); return; }  // (TCP: nothing to connect to here)
    sa_read(c->x[1], &v->peer_ip, &v->peer_port);
    RET_INT(0);
}
HLE_FUNC("_ZN2nn6socket7ConnectEiPK8sockaddrj", so_connect) { connect_c(c); }
HLE_FUNC("nnsocketConnect", so_connect2) { connect_c(c); }
HLE_FUNC("_ZN2nn6socket6ListenEii", so_listen) { RET_INT(fail(E_INVAL)); }
HLE_FUNC("_ZN2nn6socket6AcceptEiP8sockaddrPj", so_accept) { RET_INT(fail(E_INVAL)); }
HLE_FUNC("_ZN2nn6socket12GetLastErrnoEv", so_errno) { RET_INT(t_errno); }
HLE_FUNC("nnsocketGetLastErrno", so_errno2) { RET_INT(t_errno); }
HLE_FUNC("_ZN2nn6socket12GetLastErrorEv", so_errno3) { RET_INT(t_errno); }
HLE_FUNC("nnsocketSetLastErrno", so_set_errno) { t_errno = (int)c->x[0]; RET_INT(0); }
// (name lookups: no internet play here)
HLE_FUNC("_ZN2nn6socket11GetAddrInfoEPKcS2_PK8addrinfoPPS3_", so_gai) { if (c->x[3]) *NPTR(uint64_t, 3) = 0; RET_INT(-2); }
HLE_FUNC("_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_", so_gai2) { if (c->x[3]) *NPTR(uint64_t, 3) = 0; RET_INT(-2); }
HLE_FUNC("_ZN2nn6socket12FreeAddrInfoEP8addrinfo", so_fai) { (void)c; }
HLE_FUNC("_ZN2nn6socket12FreeAddrInfoEPNS0_8AddrInfoE", so_fai2) { (void)c; }
HLE_FUNC("nnsocketGetHostByNameWithOptions", so_ghbn) { c->x[0] = 0; }

// For the menu (Settings > Gameplay > Online co-op): where things stand, one line
void netplay_status(char *out, size_t n) {
    pthread_mutex_lock(&g_net);
    int ping = -1, members = L.info.ldn.node_count;
    for (int i = 0; i < MAX_PEERS; i++)
        if (g_peers[i].tcp != BAD_SOCK && g_peers[i].ping_ms > ping) ping = g_peers[i].ping_ms;
    if (g_hosting && L.state == ST_AP_CREATED) {
        char router[256], addr[32];
        upnp_status(router, sizeof router, addr, sizeof addr);
        snprintf(out, n, "Hosting a room on port %d: %d player%s here%s%s%s", g_port, members, members == 1 ? "" : "s",
                 ping >= 0 ? "" : " (waiting for the others)", router[0] ? "; " : "", router);
    }
    else if (L.state == ST_STATION_CONNECTED)
        snprintf(out, n, "In the host's room: %d players, %d ms to the host", members, ping < 0 ? 0 : ping);
    else if (L.state == ST_STATION) snprintf(out, n, "Looking for the host's room");
    else snprintf(out, n, "Not in a room");
    pthread_mutex_unlock(&g_net);
}

// For the Discord status (runtime/hle/presence.c): the systems in the room this one hosts or is in, 0 outside one
int netplay_room_members(void) {
    pthread_mutex_lock(&g_net);
    int m = (g_hosting && L.state == ST_AP_CREATED) || L.state == ST_STATION_CONNECTED ? L.info.ldn.node_count : 0;
    pthread_mutex_unlock(&g_net);
    return m;
}

RT_ON_RESET(netplay_reset) {
    pthread_mutex_lock(&g_net);
    host_close(), member_close();
    for (int i = 0; i < MAX_VSOCK; i++) {
        while (g_vs[i].head) { Packet *p = g_vs[i].head; g_vs[i].head = p->next; free(p); }
        memset(&g_vs[i], 0, sizeof g_vs[i]);
    }
    memset(&L, 0, sizeof L);
    L.my_node = -1;
    pthread_mutex_unlock(&g_net);
}
