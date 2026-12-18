// Online co-op: the game's local wireless play (nn::ldn, the Switch's console-to-console wireless) carried over the
// internet. No server: the player who creates a room in the game hosts it - their copy listens on a port (TCP for
// joining, UDP for play, the same number: Online tab, Port for hosting), and the others' copies connect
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
// The link between copies comes two ways (Settings > Online > Connection, g_settings.net_mode):
//   - through the room service (service/relay: our Cloudflare Worker): the host's copy makes a room there and gets a
//     code; a player's copy finds the room by its code (or in the public list), and the two set up a WebRTC
//     connection (runtime/hle/netrelay.cpp, libdatachannel) - "Direct first" (the default after v1.1.0): a direct
//     path when one works, else Cloudflare's relay (TURN); "Private relay" (v1.1.0's default): only through the relay,
//     so no player's address reaches another. Members in one room also link to each other (F_MESH, below), so their
//     packets for each other skip the host; the star below stays for the room's state and as the fallback.
//     The same frames as below travel on its two channels: "ctrl" (reliable, in order) and "play" (F_DATA: unordered,
//     no resends - what UDP carries otherwise).
//   - "Host on my own port": no service - the host's copy listens on its port, the others type its address.
// LARECOMP_NET_JOIN=<host[:port]> / LARECOMP_NET_PORT=<port>: the settings, for tests (two copies on one PC).
// LARECOMP_NET_MODE=relay|direct|port, LARECOMP_NET_ROOM=<code>, LARECOMP_NET_PUBLIC=0|1: the settings, for tests;
// LARECOMP_NET_SERVICE=<wss url>: another room service; LARECOMP_NET_CODE_FILE=<path>: (tests) a host writes its
// room's code there (the log never shows a whole code), and LARECOMP_NET_ROOM_FILE=<path> a player reads it.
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
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../kernel.h"
#include "../platform.h"
#include "../settings.h"
#include "netplay.h"
#include "netrelay.h"
#include "nextendo.h"

#define NET_PORT_DEFAULT 41500
#define PROTO_VERSION 1                 // the frames over TCP / UDP (Host on my own port)
#define PROTO_VERSION_RTC 2             // the same frames over WebRTC (through the room service)
#define NET_SERVICE_DEFAULT "wss://relay.gminustwo.workers.dev"
#define SERVICE_PROTO "1"               // the room service's own protocol (service/relay/src/index.js PROTO)
#define GAME_ID_DEFAULT "010028600ebda000"  // (the public list when the game's scan names no game)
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

// Frames between the copies. Added after v1.1.0 (a copy only sends them to one that said it reads them: the caps byte
// a member adds to its HELLO and the host to its ACCEPT - older copies send and read neither, and play on as before):
//   F_MESH      [u8 op][u8 node][text]: two members linking up directly (through the room service only): the host
//               tells both (MESH_LINK, [u8 offer] after the node), then passes their WebRTC descriptions and
//               candidates between them (MESH_DESC "<type>\n<sdp>", MESH_CAND "<mid>\n<candidate>"); MESH_UNLINK:
//               that member left
//   F_DATAM     [u8 nodes][DATA]: a member's packet the host passes on to everyone except the nodes (bits) the member
//               already sent it to over their direct link
//   F_STATS     member -> host, each second: its own NetStat and its direct links' ([u8 n] NetStat...)
//   F_ROOMSTATS host -> members, each second: every player's NetStat ([u8 n] NetStat...)
enum { F_HELLO = 1, F_INFO, F_JOIN, F_ACCEPT, F_REJECT, F_DATA, F_LEAVE, F_PING, F_PONG, F_CLOSED,
       F_MESH, F_DATAM, F_STATS, F_ROOMSTATS };
enum { CAP_MESH = 1, CAP_STATS = 2 };
enum { MESH_LINK = 1, MESH_DESC, MESH_CAND, MESH_UNLINK };
// One player's copy, as it measures itself (the overlay and menu: netplay_players): frame rate, game speed, how busy
// its rendering or GPU is (of real time: near 100, it can't go faster) and its round trip to the host
#pragma pack(push, 1)
typedef struct {
    uint8_t node;
    uint16_t fps10;            // frames shown a second, x10
    uint8_t speed;             // game time against real time, % (100: full speed)
    uint8_t load;              // its rendering or GPU busy, % of real time (the busier one)
    uint16_t ping;             // ms to the host (a direct link's: to that player); 0xFFFF: not known
    uint8_t route;             // that link: 0 not known, 1 direct, 2 relay, 3 TCP/UDP (Host on my own port)
} NetStat;
#pragma pack(pop)
_Static_assert(sizeof(NetStat) == 8, "NetStat");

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
// From the room being created or joined until it ends: every player's game sees the same, as on Switches. Online Play
// through Nextendo too, while the game is connected to its game server (nextendo_in_play).
static atomic_bool g_room_view;
bool netplay_view_locked(void) { return atomic_load(&g_room_view) || nextendo_in_play(); }
// Which of the player's settings a room sets aside - only those set otherwise than the game's own - over the game for
// a few seconds as it starts and as it ends (the menu shows them grayed out at the game's own meanwhile: menu.mm)
void netplay_lock_note(bool on) {
    extern double output_scale_shape(void);  // (the window's shape against 16:9: 1 at 16:9)
    double shape = output_scale_shape();
    char list[200] = "";
    size_t k = 0;
    const char *names[6];
    int n = 0;
    if (g_settings.aspect == ASPECT_UNLOCKED && (shape > 1.01 || shape < 0.99)) names[n++] = "aspect ratio";
    if (g_settings.frame_rate > 60) names[n++] = "frame rate";
    if (g_settings.fov_scale != 100) names[n++] = "field of view";
    if (g_settings.analog_360) names[n++] = "360-degree movement";
    if (g_settings.wiiu_physics) names[n++] = "Wii U movement";
    if (g_settings.gpu_max_clocks) names[n++] = "maximum GPU clocks";
    for (int i = 0; i < n && k < sizeof list; i++)
        k += (size_t)snprintf(list + k, sizeof list - k, "%s%s", i == 0 ? "" : i == n - 1 ? " and " : ", ", names[i]);
    if (!n) return;
    char head[260];
    if (on) {
        snprintf(head, sizeof head, "Online room: your %s %s the game's own until you leave", list, n > 1 ? "are" : "is");
        nextendo_show_note(head, "Every player's game has to match, or the session ends", 8000);
    } else {
        snprintf(head, sizeof head, "You left the online room: your %s %s back", list, n > 1 ? "are" : "is");
        nextendo_show_note(head, NULL, 5000);
    }
}
static void room_view_update(int s) {
    bool in = s == ST_AP_CREATED || s == ST_STATION_CONNECTED;
    if (in == atomic_load(&g_room_view)) return;
    atomic_store(&g_room_view, in);
    extern bool widescreen_setting(void);  // (game.c: what the Video tab asks for, before this lock)
    if (widescreen_setting())
        LOG("[net] %s\n", in ? "in a room: the view is 16:9 until it ends (every player's game must see the same)"
                             : "the room ended: the view is as the Video tab has it again");
    if (!nextendo_in_play()) netplay_lock_note(in);  // (in Online Play already: its note said it)
}

static void mesh_reset_all(void);
static void set_state(int s) {
    if (L.state == s) return;
    LOG("[net] wireless: %s -> %s\n", st_name[L.state], st_name[s]);
    if (L.state == ST_STATION_CONNECTED) mesh_reset_all();  // (a member's direct links last as long as its room)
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
    int pc;                    // through the room service: its WebRTC connection (netrelay.cpp), 0: none
    bool ch_open[2];           // its channels: ctrl, play
    bool pc_up;                // the connection came up (once: logged)
    int seat;                  // host: the seat the room service gave this player (1..7), 0: none
    uint64_t pc_started;       // when its connection was started
    uint64_t bytes_in, bytes_out;
    uint8_t caps;              // host: what the member said it reads (CAP_*)
    bool mesh;                 // member: a direct link to another member (node), not the host
    uint8_t route;             // as NetStat's, each second (stats_tick)
} Peer;
enum { MAX_PEERS = 8 };
static Peer g_peers[MAX_PEERS];          // host: the members' connections; member: [0] the host, then direct links
static uint8_t g_host_caps;              // member: what the host said it reads (CAP_*)
// every player's copy as last measured (by node; the host's from the members' F_STATS, a member's from F_ROOMSTATS)
static struct { NetStat s; uint64_t at; } g_rs[8];
static NetStat g_my_stat;                // this copy's, each second (net_thread)
static bool peer_up(const Peer *p) { return p->tcp != BAD_SOCK || p->pc; }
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
    if (p->pc) {  // WebRTC: one message, [u8 type][payload]; F_DATA on "play", the rest in order on "ctrl"
        uint8_t m[0x10000 + 32];
        if (1 + an + bn > (int)sizeof m) return;
        m[0] = (uint8_t)type;
        if (an) memcpy(m + 1, a, (size_t)an);
        if (bn) memcpy(m + 1 + an, b, (size_t)bn);
        if (p->ch_open[type == F_DATA]) nr_pc_send(p->pc, type == F_DATA, m, 1 + an + bn), p->bytes_out += (uint64_t)(1 + an + bn);
        return;
    }
    if (p->tcp == BAD_SOCK) return;
    p->bytes_out += (uint64_t)(5 + an + bn);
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
    if (p->pc) nr_pc_close(p->pc);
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

static bool mesh_up(const Peer *p) { return p->mesh && p->pc && p->ch_open[0] && p->ch_open[1] && p->node > 0 && p->node < 8; }
// A packet from node `from` (host: any member or itself; member: itself) to where it's going. skip (host): the nodes
// the member already sent it to directly (F_DATAM)
static void route(int from, const DataHdr *h, const uint8_t *d, int n, uint8_t skip) {
    bool bcast = h->dst_ip == 0xFFFFFFFFu || (h->dst_ip & 0xFF) == 0xFF;
    if (!g_hosting) {  // a member: to the host (a broadcast too: it passes it on), or straight to a member linked directly
        if (from == L.my_node) {
            if (h->dst_ip == L.my_ip) { deliver_local(h->src_ip, h->src_port, h->dst_ip, h->dst_port, d, n); return; }
            uint8_t sent = 0;  // (the nodes it went to directly)
            if (g_host_caps & CAP_MESH)
                for (int i = 1; i < MAX_PEERS; i++) {
                    Peer *q = &g_peers[i];
                    if (!mesh_up(q) || (!bcast && L.info.ldn.nodes[q->node].ip != h->dst_ip)) continue;
                    send_frame(q, F_DATA, h, sizeof *h, d, n);
                    sent |= (uint8_t)(1u << q->node);
                    L.data_out++;
                }
            if (sent && !bcast) return;  // (one player's, and it's there)
            if (!peer_up(&g_peers[0])) return;
            Peer *p = &g_peers[0];
            if (sent) {  // (a broadcast: the host passes it on to the others)
                uint8_t mh[1 + sizeof *h];
                mh[0] = sent;
                memcpy(mh + 1, h, sizeof *h);
                send_frame(p, F_DATAM, mh, (int)sizeof mh, d, n);
            } else if (!p->pc && g_udp_ok && g_udp != BAD_SOCK) {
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
        if (!peer_up(p) || p->node < 0 || p->node == from || (p->node < 8 && (skip >> p->node) & 1)) continue;
        if (!bcast && L.info.ldn.nodes[p->node].ip != h->dst_ip) continue;
        send_data_to(p, h, d, n);
        L.data_out++;
    }
}

// ---- the room's state to the members
static void svc_info_changed(void);
static void broadcast_info(void) {
    uint8_t has = 1;
    for (int i = 0; i < MAX_PEERS; i++)
        if (peer_up(&g_peers[i])) send_frame(&g_peers[i], F_INFO, &has, 1, &L.info, sizeof L.info);
    svc_info_changed();  // (and the room service's copy, for those looking at the room)
}

static void host_mesh_unlink(int node);
static void host_mesh_pair(Peer *p);
static void mesh_frame(Peer *p, const uint8_t *d, int n);
static void stats_in(Peer *p, int type, const uint8_t *d, int n);
static void host_drop_member(Peer *p, const char *why) {
    if (p->node > 0 && p->node < 8) {
        NodeInfo *ni = &L.info.ldn.nodes[p->node];
        int node = p->node;
        LOG("[net] player %d left: %s\n", node + 1, why);
        memset(ni, 0, sizeof *ni);
        if (L.info.ldn.node_count > 1) L.info.ldn.node_count--;
        peer_reset(p);
        memset(&g_rs[node], 0, sizeof g_rs[node]);
        host_mesh_unlink(node);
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
    uint8_t acc[10];  // (and what this host reads: an older member reads the first 9 bytes only)
    acc[0] = (uint8_t)slot;
    memcpy(acc + 1, &ni->ip, 4), memcpy(acc + 5, &p->token, 4);
    acc[9] = CAP_MESH | CAP_STATS;
    send_frame(p, F_ACCEPT, acc, 10, NULL, 0);
    memset(&g_rs[slot], 0, sizeof g_rs[slot]);
    broadcast_info();
    signal_state();
    host_mesh_pair(p);
}

// One frame from a peer (under g_net)
static void on_frame(Peer *p, int type, const uint8_t *d, int n) {
    p->last_rx = now_ms();
    if (p->mesh && type != F_DATA && type != F_PING && type != F_PONG) return;  // (a direct link: play only)
    switch (type) {
    case F_HELLO:
        if (g_hosting) {
            uint32_t magic = 0;
            uint16_t ver = 0;
            if (n >= 6) memcpy(&magic, d, 4), memcpy(&ver, d + 4, 2);
            if (magic != MAGIC_TCP || ver != (p->pc ? PROTO_VERSION_RTC : PROTO_VERSION)) {
                LOG("[net] a connection that isn't this port's (or another version of it): closed\n");
                peer_reset(p);
                return;
            }
            p->caps = n >= 7 ? d[6] : 0;  // (what the member reads: an older one sent no byte)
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
            g_host_caps = n >= 10 ? d[9] : 0;  // (an older host: nothing more)
            memset(g_rs, 0, sizeof g_rs);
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
            route(g_hosting ? p->node : -1, &h, d + sizeof h, n - (int)sizeof h, 0);
        }
        break;
    case F_DATAM:  // (host: a member's packet some got from it directly)
        if (g_hosting && p->node > 0 && n >= 1 + (int)sizeof(DataHdr)) {
            DataHdr h;
            memcpy(&h, d + 1, sizeof h);
            route(p->node, &h, d + 1 + sizeof h, n - 1 - (int)sizeof h, d[0]);
        }
        break;
    case F_MESH:
        mesh_frame(p, d, n);
        break;
    case F_STATS:
    case F_ROOMSTATS:
        stats_in(p, type, d, n);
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
            // (tests: a simulated link holds the game's packets on the way in at each copy - as both copies run it,
            // twice its delay is what the games see on top)
            p->ping_ms = (int)(now_ms() - t) + (g_sim.delay || g_sim.jitter ? 2 * g_sim.delay + g_sim.jitter : 0);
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
        p->bytes_in += (uint64_t)k;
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
                    route(p->node, &h, buf + 12 + sizeof h, k - 12 - (int)sizeof h, 0);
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

static void relay_poll(void);
static void relay_tick(uint64_t t);
static void stats_tick(uint64_t t);
static void stats_log(void);
static void *net_thread(void *arg) {
    (void)arg;
    uint64_t last_ping = 0, last_stats = now_ms(), last_hello = 0, last_tick = 0;
    intptr_t wake = nr_available() ? nr_wake_socket() : -1;  // (readable while WebRTC / room service events wait)
    for (;;) {
#ifdef _WIN32
        fd_set rs;
        FD_ZERO(&rs);
        pthread_mutex_lock(&g_net);
        if (g_listen != BAD_SOCK) FD_SET(g_listen, &rs);
        if (g_udp != BAD_SOCK) FD_SET(g_udp, &rs);
        for (int i = 0; i < MAX_PEERS; i++) if (g_peers[i].tcp != BAD_SOCK) FD_SET(g_peers[i].tcp, &rs);
        if (wake != -1) FD_SET((SOCKET)wake, &rs);
        pthread_mutex_unlock(&g_net);
        struct timeval tv = {0, 20000};
        if (rs.fd_count) select(0, &rs, NULL, NULL, &tv);
        else plat_sleep_until_ns(plat_now_ns() + 20000000);
#else
        struct pollfd pf[3 + MAX_PEERS];
        int np = 0;
        pthread_mutex_lock(&g_net);
        if (g_listen != BAD_SOCK) pf[np++] = (struct pollfd){g_listen, POLLIN, 0};
        if (g_udp != BAD_SOCK) pf[np++] = (struct pollfd){g_udp, POLLIN, 0};
        for (int i = 0; i < MAX_PEERS; i++) if (g_peers[i].tcp != BAD_SOCK) pf[np++] = (struct pollfd){g_peers[i].tcp, POLLIN, 0};
        if (wake != -1) pf[np++] = (struct pollfd){(int)wake, POLLIN, 0};
        pthread_mutex_unlock(&g_net);
        if (np) poll(pf, (nfds_t)np, 20);
        else plat_sleep_until_ns(plat_now_ns() + 20000000);
#endif
        pthread_mutex_lock(&g_net);
        if (wake != -1) relay_poll();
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
        if (wake != -1) relay_tick(t);
        if (t - last_ping > 2000) {
            last_ping = t;
            for (int i = 0; i < MAX_PEERS; i++)
                if (peer_up(&g_peers[i])) send_frame(&g_peers[i], F_PING, &t, 8, NULL, 0);
        }
        if (t - last_tick >= 1000) last_tick = t, stats_tick(t);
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
                if (!peer_up(p)) continue;
                n++;
                char who[32], route[16] = "";
                if (g_hosting) snprintf(who, sizeof who, "player %d", p->node + 1);
                else if (p->mesh) snprintf(who, sizeof who, "player %d (direct link%s)", p->node + 1, mesh_up(p) ? "" : ", not up");
                else snprintf(who, sizeof who, "host");
                if (p->pc) nr_pc_route(p->pc, route, sizeof route, NULL);
                o += snprintf(line + o, sizeof line - (size_t)o, " %s %d ms %s, %llu KB in, %llu KB out;", who, p->ping_ms,
                              p->pc ? (route[0] ? route : "WebRTC") : (g_hosting ? p->udp_ok : g_udp_ok) ? "UDP" : "TCP",
                              (unsigned long long)(p->bytes_in / 1024), (unsigned long long)(p->bytes_out / 1024));
                if (o > (int)sizeof line - 96) break;
            }
            if (n) LOG("%s packets in %u (UDP %u), out %u (UDP %u)\n", line, L.data_in, L.data_udp_in, L.data_out, L.data_udp_out);
            if (n) stats_log();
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
static void svc_end(void);
static void host_close(void) {
    peers_init();
    bool port = g_listen != BAD_SOCK;
    for (int i = 0; i < MAX_PEERS; i++)
        if (peer_up(&g_peers[i])) send_frame(&g_peers[i], F_CLOSED, NULL, 0, NULL, 0), peer_reset(&g_peers[i]);
        else if (g_peers[i].seat) peer_reset(&g_peers[i]);
    if (g_listen != BAD_SOCK) sock_close(g_listen), g_listen = BAD_SOCK;
    if (g_udp != BAD_SOCK) sock_close(g_udp), g_udp = BAD_SOCK;
    if (g_hosting) {
        LOG("[net] stopped hosting\n");
        if (port) upnp_host(0);
        svc_end();
    }
    g_hosting = false;
}

// A member's connection to the host (under g_net; it's let go while connecting). want: the room the game picked
// (through the room service: which room's code), NULL when the game gave none.
static int net_mode(void);
static bool relay_member_connect(const NetworkInfo *want);
enum { NM_RELAY, NM_DIRECT, NM_PORT };
static bool member_connect(const NetworkInfo *want) {
    net_wsa();
    net_thread_start();
    if (net_mode() != NM_PORT) return relay_member_connect(want);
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
    uint8_t hello[7];  // (magic, version, what this copy reads: an older host reads the first 6 bytes only)
    uint32_t m = MAGIC_TCP;
    uint16_t v = PROTO_VERSION;
    memcpy(hello, &m, 4), memcpy(hello + 4, &v, 2);
    hello[6] = CAP_STATS;
    send_frame(&g_peers[0], F_HELLO, hello, 7, NULL, 0);
    LOG("[net] connected to the host\n");
    return true;
}
static void member_close(void) {
    peers_init();
    mesh_reset_all();
    g_host_caps = 0;
    if (peer_up(&g_peers[0])) send_frame(&g_peers[0], F_LEAVE, NULL, 0, NULL, 0), peer_reset(&g_peers[0]);
    if (g_udp != BAD_SOCK && !g_hosting) sock_close(g_udp), g_udp = BAD_SOCK;
    g_udp_ok = false;
    if (!g_hosting) svc_end();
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

// ---------------------------------------------------------------- the room service and WebRTC links
// (Private relay and Direct first; see the top.) The service's socket: the host's while its room is open (players are
// put in touch through it), a player's while it looks at a room and until its connection to the host is up, or the
// public list's. Its messages: service/relay/src/room.js and directory.js. The two copies' WebRTC descriptions and
// candidates travel through it as text: "offer\n<sdp>", "answer\n<sdp>", "cand\n<mid>\n<candidate>".
// Never logged: addresses, candidates, descriptions, tokens, relay credentials, whole room codes (2 characters).
static int net_mode(void) {
    if (!nr_available()) return NM_PORT;  // (built without the WebRTC library)
    const char *e = getenv("LARECOMP_NET_MODE");
    const char *m = e ? e : g_settings.net_mode;
    return !strcmp(m, "port") ? NM_PORT : !strcmp(m, "direct") ? NM_DIRECT : NM_RELAY;
}
static const char *net_service(void) {
    const char *e = getenv("LARECOMP_NET_SERVICE");
    return e && *e ? e : NET_SERVICE_DEFAULT;
}
static bool net_public(void) {
    const char *e = getenv("LARECOMP_NET_PUBLIC");
    return e ? atoi(e) != 0 : g_settings.net_public;
}
// the code to join: letters and digits, upper case (a typed "ab3 x7q" is AB3X7Q); empty: none
static void net_room(char out[8]) {
    const char *e = getenv("LARECOMP_NET_ROOM");
    const char *s = e ? e : g_settings.net_room;
    char filed[16] = "";
    const char *rf = getenv("LARECOMP_NET_ROOM_FILE");  // (tests: the code a host wrote with LARECOMP_NET_CODE_FILE)
    FILE *f = rf ? fopen(rf, "r") : NULL;
    if (f) { if (fgets(filed, sizeof filed, f)) s = filed; fclose(f); }
    int k = 0;
    for (; *s && k < 7; s++)
        if ((*s >= '0' && *s <= '9') || (*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) out[k++] = (char)(*s & ~(*s >= 'a' ? 0x20 : 0));
    out[k] = 0;
}

enum { SV_NONE, SV_HOST, SV_LOOK, SV_LOBBY };
static struct {
    int ws, role;
    bool open;                 // the socket is up
    char code[8], token[80];   // the room (host: its token, to come back with if the socket drops)
    char game[17];             // the game's id, as the service takes it (hex)
    NrIce ice[6];
    int nice;
    bool relay;                // relay (TURN) credentials came; else why
    char why[48];
    bool created;              // host: the service made the room
    bool info_dirty;           // host: the room changed since the service heard
    uint64_t info_sent, opened, lost_at, retry_at;
    bool have_room;            // look: the room's details came
    NetworkInfo room;
    int room_players, room_max;
    bool room_open;
    bool joined;               // look: the service gave this player a seat
    int seat;
    bool failed;               // refused (why) or unreachable
    int nrooms;                // lobby: the last list
    struct { char code[8]; NetworkInfo info; int players, max; } rooms[16];
    bool rooms_fresh;
    uint64_t listed;
} S;

static NrIce g_mesh_ice[6];     // member: the WebRTC servers the service gave it, for direct links (S's go with its socket)
static int g_mesh_nice;
static bool g_mesh_relay;        // member: they include the relay's (TURN)

// the public rooms the game's scan last returned, by session: the code to join one by (kept apart from S - the game
// closes and reopens its station between the scan and the connect, which ends the service's socket and clears S)
static struct { char code[8]; uint8_t session[16]; } g_listed[16];
static int g_nlisted;

static const char *code2(const char *code, char out[8]) {  // (the log: a room code's first 2 characters)
    snprintf(out, 8, "%.2s..", code[0] ? code : "--");
    return out;
}

// ---- JSON (the service's messages are ours: flat, simple; strings as runtime/update.c json_str reads them)
const char *json_str(const char *at, const char *key, char *out, size_t n);
static long json_int(const char *j, const char *key, long def) {
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(j, pat);
    return p ? strtol(p + strlen(pat), NULL, 10) : def;
}
static bool json_bool(const char *j, const char *key) {
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(j, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ') p++;
    return !strncmp(p, "true", 4);
}
// s as a JSON string's inside (quotes, backslashes and control characters escaped); returns the length written
static size_t json_esc(char *out, size_t cap, const char *s) {
    size_t k = 0;
    for (; *s && k + 7 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') out[k++] = '\\', out[k++] = (char)c;
        else if (c == '\n') out[k++] = '\\', out[k++] = 'n';
        else if (c == '\r') out[k++] = '\\', out[k++] = 'r';
        else if (c < 0x20) k += (size_t)snprintf(out + k, cap - k, "\\u%04x", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
    return k;
}
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void b64_enc(const uint8_t *d, size_t n, char *out) {
    size_t k = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        out[k++] = B64[v >> 18], out[k++] = B64[(v >> 12) & 63];
        out[k++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
        out[k++] = i + 2 < n ? B64[v & 63] : '=';
    }
    out[k] = 0;
}
static size_t b64_dec(const char *s, uint8_t *out, size_t cap) {
    uint32_t v = 0;
    int bits = 0;
    size_t k = 0;
    for (; *s && *s != '='; s++) {
        const char *c = strchr(B64, *s);
        if (!c || !*s) continue;
        v = v << 6 | (uint32_t)(c - B64), bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (k < cap) out[k++] = (uint8_t)(v >> bits);
        }
    }
    return k;
}
// a NetworkInfo in a message (base64), whole or not at all
static bool json_info(const char *j, const char *key, NetworkInfo *out) {
    char b[(sizeof(NetworkInfo) + 2) / 3 * 4 + 8];
    if (!json_str(j, key, b, sizeof b)) return false;
    NetworkInfo in;
    if (b64_dec(b, (uint8_t *)&in, sizeof in) != sizeof in) return false;
    *out = in;
    return true;
}
// the WebRTC servers: ice: [{urls: [...], username, credential}, ...]
static void json_ice(const char *j) {
    S.nice = 0;
    const char *p = strstr(j, "\"ice\":[");
    if (!p) return;
    p += 7;
    while (*p && *p != ']' && S.nice < (int)(sizeof S.ice / sizeof *S.ice)) {
        const char *o = strchr(p, '{'), *end = o ? strchr(o, '}') : NULL;
        if (!o || !end) break;
        char obj[2048];
        size_t n = (size_t)(end - o + 1) < sizeof obj - 1 ? (size_t)(end - o + 1) : sizeof obj - 1;
        memcpy(obj, o, n), obj[n] = 0;
        char user[256] = "", pass[256] = "";
        json_str(obj, "username", user, sizeof user);
        json_str(obj, "credential", pass, sizeof pass);
        const char *u = strstr(obj, "\"urls\":");
        if (u) u = strchr(u, '[');
        for (const char *q = u; q && *q && *q != ']' && S.nice < (int)(sizeof S.ice / sizeof *S.ice);) {
            const char *a = strchr(q, '"');
            if (!a || a > strchr(q, ']')) break;
            const char *b = strchr(a + 1, '"');
            if (!b) break;
            NrIce *ice = &S.ice[S.nice];
            size_t un = (size_t)(b - a - 1) < sizeof ice->url - 1 ? (size_t)(b - a - 1) : sizeof ice->url - 1;
            memcpy(ice->url, a + 1, un), ice->url[un] = 0;
            snprintf(ice->user, sizeof ice->user, "%s", user), snprintf(ice->pass, sizeof ice->pass, "%s", pass);
            if (!strncmp(ice->url, "stun:", 5) || !strncmp(ice->url, "turn:", 5)) S.nice++;
            q = b + 1;
        }
        p = end + 1;
    }
}

// ---- the service's socket
static void svc_send(const char *json) {
    if (S.ws && S.open) nr_ws_send(S.ws, json);
}
static void svc_open(int role, const char *path) {
    if (S.ws) nr_ws_close(S.ws);
    S.ws = 0, S.open = false, S.role = role, S.failed = false, S.why[0] = 0;
    char url[512];
    snprintf(url, sizeof url, "%s%s", net_service(), path);
    static bool told;
    if (!told) {  // (once: which service; another one's address may be personal)
        told = true;
        LOG("[net] online co-op: %s, through %s\n", net_mode() == NM_RELAY ? "Private relay" : "Direct first",
            getenv("LARECOMP_NET_SERVICE") ? "a custom room service" : "the port's room service");
    }
    S.ws = nr_ws_open(url);
    S.opened = now_ms();
    if (!S.ws) S.failed = true, snprintf(S.why, sizeof S.why, "unreachable");
}
static void svc_end(void) {
    if (S.ws) {
        if (S.role == SV_HOST && S.created) svc_send("{\"t\":\"close\"}");
        nr_ws_close(S.ws);
    }
    memset(&S, 0, sizeof S);
}
static void svc_info_changed(void) {
    if (S.role == SV_HOST) S.info_dirty = true;
}
static void game_hex(const IntentId *intent, char out[17]) {
    uint64_t id;
    memcpy(&id, intent->lcid, 8);
    snprintf(out, 17, "%016llx", (unsigned long long)id);
}
// A refusal, in words
static const char *svc_why(const char *why) {
    if (!strcmp(why, "update")) return "this copy of the game is too old for the room service: update it";
    if (!strcmp(why, "no-room")) return "no open room has that code";
    if (!strcmp(why, "full")) return "the room is full";
    if (!strcmp(why, "game")) return "the room service doesn't take this game";
    if (!strcmp(why, "busy") || !strcmp(why, "limit") || !strcmp(why, "rate")) return "the room service is busy: try again in a minute";
    if (!strcmp(why, "unreachable")) return "the room service can't be reached (internet connection?)";
    return why;
}

// host: the room to the service (create), and its changes (info)
static void svc_room_json(char *out, size_t cap, const char *t) {
    char b64[(sizeof(NetworkInfo) + 2) / 3 * 4 + 8];
    b64_enc((const uint8_t *)&L.info, sizeof L.info, b64);
    int players = L.info.ldn.node_count, max = L.info.ldn.node_max ? L.info.ldn.node_max : 8;
    bool open = L.info.ldn.accept_policy != 1 && players < max;
    if (!strcmp(t, "create")) {
        char name[80];
        json_esc(name, sizeof name, L.info.ldn.nodes[0].name);
        snprintf(out, cap, "{\"t\":\"create\",\"scene\":%u,\"max\":%d,\"name\":\"%s\",\"public\":%s,\"info\":\"%s\"}",
                 L.info.id.intent.scene, max, name, net_public() ? "true" : "false", b64);
    } else snprintf(out, cap, "{\"t\":\"info\",\"info\":\"%s\",\"players\":%d,\"open\":%s}", b64, players, open ? "true" : "false");
}
static void svc_host_start(void) {
    char path[128];
    game_hex(&L.info.id.intent, S.game);
    if (S.role == SV_HOST && S.created && S.token[0]) {  // (back after a dropped socket)
        char code[8], token[80];
        snprintf(code, sizeof code, "%s", S.code), snprintf(token, sizeof token, "%s", S.token);
        snprintf(path, sizeof path, "/v1/host/%s?token=%s&proto=" SERVICE_PROTO, code, token);
        int ws = S.ws;
        S.ws = 0;
        if (ws) nr_ws_close(ws);
        svc_open(SV_HOST, path);
        snprintf(S.code, sizeof S.code, "%s", code), snprintf(S.token, sizeof S.token, "%s", token), S.created = true;
        return;
    }
    snprintf(path, sizeof path, "/v1/host?game=%s&proto=" SERVICE_PROTO, S.game);
    svc_open(SV_HOST, path);
}
static void svc_look(const char *code) {
    char path[64];
    snprintf(path, sizeof path, "/v1/join/%s?proto=" SERVICE_PROTO, code);
    svc_open(SV_LOOK, path);
    snprintf(S.code, sizeof S.code, "%s", code);
}
static void svc_lobby(const char *game) {
    char path[96];
    snprintf(path, sizeof path, "/v1/lobby?game=%s&proto=" SERVICE_PROTO, game);
    svc_open(SV_LOBBY, path);
    snprintf(S.game, sizeof S.game, "%s", game);
}

// ---- WebRTC peers
static Peer *peer_by_pc(int pc) {
    for (int i = 0; i < MAX_PEERS; i++) if (pc && g_peers[i].pc == pc) return &g_peers[i];
    return NULL;
}
static Peer *peer_by_seat(int seat) {
    for (int i = 0; i < MAX_PEERS; i++) if (seat && g_peers[i].seat == seat) return &g_peers[i];
    return NULL;
}
static bool relay_only(void) { return net_mode() == NM_RELAY; }

// ---- direct links between members. In a room of 3 or more, a member's play packets for another member would go
// through the host's home connection (both ways); members that both read F_MESH and came through the room service get
// their own link instead, set up through the host (which passes their descriptions and candidates on, as the room
// service does for the host's), each side as its Connection setting has it (Private relay: relayed only). Until a link
// is up, or when it fails, their packets go through the host as before.
static bool mesh_able(void) { return !relay_only() || g_mesh_relay; }  // (Private relay needs the relay's credentials)
static Peer *mesh_peer(int node) {
    for (int i = 1; i < MAX_PEERS; i++) if (g_peers[i].mesh && g_peers[i].node == node) return &g_peers[i];
    return NULL;
}
static void mesh_drop(Peer *p, const char *why) {
    if (why) LOG("[net] the direct link to player %d %s: its play goes through the host\n", p->node + 1, why);
    peer_reset(p);
}
static void mesh_reset_all(void) {
    for (int i = 1; i < MAX_PEERS; i++) if (g_peers[i].mesh) peer_reset(&g_peers[i]);
}
// host: a member that can link up (read F_MESH, came through the room service)
static bool host_mesh_ok(const Peer *p) { return peer_up(p) && p->pc && (p->caps & CAP_MESH) && p->node > 0 && p->node < 8; }
// host: a new member (p) and each one already here that can, linked; the one already here makes the offer
static void host_mesh_pair(Peer *p) {
    if (!host_mesh_ok(p)) return;
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *q = &g_peers[i];
        if (q == p || !host_mesh_ok(q)) continue;
        uint8_t a[3] = {MESH_LINK, (uint8_t)p->node, 1}, b[3] = {MESH_LINK, (uint8_t)q->node, 0};
        send_frame(q, F_MESH, a, 3, NULL, 0);
        send_frame(p, F_MESH, b, 3, NULL, 0);
        LOG("[net] players %d and %d: linking them directly\n", q->node + 1, p->node + 1);
    }
}
static void host_mesh_unlink(int node) {
    uint8_t a[2] = {MESH_UNLINK, (uint8_t)node};
    for (int i = 0; i < MAX_PEERS; i++)
        if (host_mesh_ok(&g_peers[i]) && g_peers[i].node != node) send_frame(&g_peers[i], F_MESH, a, 2, NULL, 0);
}
// member: a description or candidate of a direct link's, to the other member through the host
static void mesh_signal_out(Peer *p, bool desc, const char *text) {
    uint8_t h[2] = {(uint8_t)(desc ? MESH_DESC : MESH_CAND), (uint8_t)p->node};
    if (peer_up(&g_peers[0])) send_frame(&g_peers[0], F_MESH, h, 2, text, (int)strlen(text));
}
static void mesh_frame(Peer *p, const uint8_t *d, int n) {
    if (n < 2) return;
    int op = d[0], node = d[1];
    if (g_hosting) {  // (from a member, for another: passed on as from this one)
        if ((op != MESH_DESC && op != MESH_CAND) || !host_mesh_ok(p) || node == p->node) return;
        Peer *q = NULL;
        for (int i = 0; i < MAX_PEERS; i++) if (host_mesh_ok(&g_peers[i]) && g_peers[i].node == node) q = &g_peers[i];
        if (!q) {
            uint8_t a[2] = {MESH_UNLINK, (uint8_t)node};
            send_frame(p, F_MESH, a, 2, NULL, 0);
            return;
        }
        uint8_t h[2] = {(uint8_t)op, (uint8_t)p->node};
        send_frame(q, F_MESH, h, 2, d + 2, n - 2);
        return;
    }
    if (p != &g_peers[0] || node <= 0 || node >= 8 || node == L.my_node) return;  // (the host's word only)
    Peer *q = mesh_peer(node);
    if (op == MESH_LINK) {
        if (!(g_host_caps & CAP_MESH) || !g_peers[0].pc || !mesh_able()) return;
        if (q) peer_reset(q);
        q = NULL;
        for (int i = 1; i < MAX_PEERS && !q; i++) if (!peer_up(&g_peers[i])) q = &g_peers[i];
        if (!q) return;
        peer_reset(q);
        q->mesh = true, q->node = node, q->pc_started = q->last_rx = now_ms(), q->ping_ms = -1;
        snprintf(q->name, sizeof q->name, "player %d", node + 1);
        q->pc = nr_pc_new(g_mesh_ice, g_mesh_nice, relay_only(), n >= 3 && d[2]);
        if (!q->pc) { peer_reset(q); return; }
        LOG("[net] linking directly to player %d (%s)\n", node + 1, n >= 3 && d[2] ? "offering" : "answering");
    } else if (op == MESH_UNLINK) {
        if (q) peer_reset(q);
    } else if (q && q->pc && (op == MESH_DESC || op == MESH_CAND) && n > 2) {
        char *t = malloc((size_t)n - 1);
        if (!t) return;
        memcpy(t, d + 2, (size_t)n - 2), t[n - 2] = 0;
        char *nl = strchr(t, '\n');
        if (nl) {
            *nl = 0;
            if (op == MESH_CAND) nr_pc_candidate(q->pc, t, nl + 1);
            else if (!strcmp(t, "offer") || !strcmp(t, "answer")) nr_pc_remote(q->pc, t, nl + 1);
        }
        free(t);
    }
}

// ---- every player's copy, measured each second (net_thread): its frame rate, game speed, how busy its rendering or
// GPU is, and the round trips; members send theirs to the host (F_STATS), the host sends everyone's to them
// (F_ROOMSTATS). For the overlay and the menu (netplay_players), the lag watch below and the log. Old copies send
// none: their frame rate shows as not known.
static uint16_t g_link_ping[8][8];   // host: members' direct links (from their F_STATS): [a][b] ms, 0xFFFF none
static uint8_t g_link_route[8][8];
static int route_code(const Peer *p) {
    if (!p->pc) return p->tcp != BAD_SOCK ? 3 : 0;
    char r[16];
    nr_pc_route(p->pc, r, sizeof r, NULL);
    return !strcmp(r, "direct") ? 1 : !strcmp(r, "relay") ? 2 : 0;
}
static const char *route_name(int r) { return r == 1 ? "direct" : r == 2 ? "relay" : r == 3 ? "own port" : ""; }
static bool in_room(void) { return (g_hosting && L.state == ST_AP_CREATED) || L.state == ST_STATION_CONNECTED; }
static Peer *peer_of_node(int node) {  // host: that member's connection
    for (int i = 0; i < MAX_PEERS; i++) if (peer_up(&g_peers[i]) && !g_peers[i].mesh && g_peers[i].node == node) return &g_peers[i];
    return NULL;
}
static uint16_t ping16(int ms) { return ms < 0 ? 0xFFFF : ms > 0xFFFE ? 0xFFFE : (uint16_t)ms; }
static void stat_measure(uint64_t t) {
    extern uint64_t renderer_present_count(void), game_sim_ns(void);
    extern void renderer_frame_times(float out[3]);
    static uint64_t lt, lf, ls;
    uint64_t f = renderer_present_count(), sim = game_sim_ns();
    if (lt && t > lt) {
        double dt = (double)(t - lt) / 1000.0;
        double fps = (double)(f - lf) / dt, speed = (double)(sim - ls) / 1e9 / dt;
        float ms[3];
        renderer_frame_times(ms);
        double busy = ms[1] > ms[2] ? ms[1] : ms[2];  // (per frame: the render thread's work or the GPU's)
        double load = busy > 0 ? busy * fps / 10.0 : -1;  // (% of real time)
        g_my_stat.fps10 = (uint16_t)(fps * 10 > 0xFFFE ? 0xFFFE : fps * 10 + 0.5);
        g_my_stat.speed = (uint8_t)(speed * 100 > 250 ? 250 : speed * 100 + 0.5);
        g_my_stat.load = load < 0 ? 255 : (uint8_t)(load > 250 ? 250 : load + 0.5);
    } else g_my_stat.fps10 = 0xFFFF, g_my_stat.speed = 255, g_my_stat.load = 255;
    lt = t, lf = f, ls = sim;
}
// the players as this copy sees them (under g_net)
static int players_view(NetPlayer *out, int cap) {
    if (!in_room()) return 0;
    uint64_t t = now_ms();
    int k = 0, me = g_hosting ? 0 : L.my_node;
    for (int nd = 0; nd < 8 && k < cap; nd++) {
        const NodeInfo *ni = &L.info.ldn.nodes[nd];
        if (nd && !ni->connected) continue;
        NetPlayer *o = &out[k++];
        memset(o, 0, sizeof *o);
        o->node = nd, o->me = nd == me, o->ping = -1, o->route = "";
        snprintf(o->name, sizeof o->name, "%s", ni->name);
        bool fresh = o->me || (g_rs[nd].at && t - g_rs[nd].at < 5000);
        NetStat st = o->me ? g_my_stat : g_rs[nd].s;
        o->fps = fresh && st.fps10 != 0xFFFF ? st.fps10 / 10.0f : -1;
        o->speed = fresh && st.speed != 255 ? st.speed : -1;
        o->load = fresh && st.load != 255 ? st.load : -1;
        if (o->me) continue;
        Peer *p = g_hosting ? peer_of_node(nd) : nd == 0 ? &g_peers[0] : mesh_peer(nd);
        if (p && (g_hosting || nd == 0 || mesh_up(p))) {  // (the round trip on the link to it)
            o->ping = p->ping_ms, o->route = route_name(p->route), o->linked = p->mesh;
        } else if (!g_hosting && g_peers[0].ping_ms >= 0 && fresh && st.ping != 0xFFFF) {  // (through the host)
            o->ping = g_peers[0].ping_ms + st.ping, o->route = "through the host";
        }
    }
    return k;
}
// The lag watch: a player whose game runs slow, whose copy is near its limit or who is far away, for 5 s or more:
// logged (where the log says what it was) and the overlay shows (Settings > Online > Players' connection).
// Measured (2026-12-02, two copies on one PC): a copy held to ~31 fps ran its game at half speed while the host's ran
// at full speed, the room never got past character select and the host's game said "Your network connection is
// unstable" (with 1 ms between them); 220 ms between two copies left both at full speed.
static atomic_int g_overlay_on;
static uint64_t g_lag_since, g_lag_logged, g_show_until;
static int g_lag_lines;
// printf onto the end of out (o: what's there), never past cap (what doesn't fit is cut)
static int cat(char *out, size_t cap, int o, const char *fmt, ...) {
    if (o < 0 || (size_t)o >= cap - 1) return o;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(out + o, cap - (size_t)o, fmt, ap);
    va_end(ap);
    return k < 0 ? o : (size_t)o + (size_t)k >= cap ? (int)cap - 1 : o + k;
}
static void lag_watch(uint64_t t) {
    NetPlayer pl[8];
    int n = players_view(pl, 8);
    char why[1024] = "";
    int o = 0;
    for (int i = 0; i < n && n > 1; i++) {
        const NetPlayer *p = &pl[i];
        char who[24];
        snprintf(who, sizeof who, p->me ? "this copy (player %d)" : "player %d", p->node + 1);
        if (p->load >= 95 && p->fps >= 0)
            o = cat(why, sizeof why, o, "%s%s can't keep full speed (%d%% busy at %.0f fps: it falls behind the others, and "
                    "the game takes that for a bad connection)", o ? "; " : "", who, p->load, p->fps);
        else if (p->speed >= 0 && p->speed < 95)
            o = cat(why, sizeof why, o, "%s%s runs at %d%% speed (%.0f fps)", o ? "; " : "", who, p->speed, p->fps < 0 ? 0 : p->fps);
        if (p->ping > 150)
            o = cat(why, sizeof why, o, "%s%s is %d ms away (%s: moves arrive that much later)", o ? "; " : "", who, p->ping,
                    p->route);
    }
    if (o) {
        if (!g_lag_since) g_lag_since = t;
        if (t - g_lag_since >= 5000) {
            g_show_until = t + 10000;
            if (!g_lag_logged && g_lag_lines < 40) {
                g_lag_lines++;
                LOG("[net] lag: %s\n", why);
            }
            if (!g_lag_logged) g_lag_logged = t;
        }
    } else {
        if (g_lag_logged && g_lag_lines < 40) g_lag_lines++, LOG("[net] lag over after %d s\n", (int)((t - g_lag_logged) / 1000));
        g_lag_since = 0, g_lag_logged = 0;
    }
    int mode = g_settings.net_overlay;
    atomic_store(&g_overlay_on, n > 1 && (mode == 2 || (mode == 1 && t < g_show_until)));
}
static void stats_tick(uint64_t t) {
    stat_measure(t);
    for (int i = 0; i < MAX_PEERS; i++) if (peer_up(&g_peers[i])) g_peers[i].route = (uint8_t)route_code(&g_peers[i]);
    if (!in_room()) { atomic_store(&g_overlay_on, 0); g_lag_since = g_lag_logged = g_show_until = 0; return; }
    if (g_hosting) {  // (everyone's, to the members that read them)
        uint8_t buf[1 + 8 * sizeof(NetStat)];
        int k = 0;
        for (int nd = 0; nd < 8; nd++) {
            Peer *p = nd ? peer_of_node(nd) : NULL;
            if (nd && !p) continue;
            NetStat st = nd ? g_rs[nd].s : g_my_stat;
            if (nd && !(g_rs[nd].at && t - g_rs[nd].at < 5000)) st.fps10 = 0xFFFF, st.speed = 255, st.load = 255;
            st.node = (uint8_t)nd;
            st.ping = nd ? ping16(p->ping_ms) : 0xFFFF, st.route = nd ? p->route : 0;
            memcpy(buf + 1 + k++ * sizeof st, &st, sizeof st);
        }
        buf[0] = (uint8_t)k;
        for (int i = 0; i < MAX_PEERS; i++)
            if (peer_up(&g_peers[i]) && g_peers[i].node > 0 && (g_peers[i].caps & CAP_STATS))
                send_frame(&g_peers[i], F_ROOMSTATS, buf, 1 + k * (int)sizeof(NetStat), NULL, 0);
    } else if ((g_host_caps & CAP_STATS) && peer_up(&g_peers[0]) && L.my_node > 0) {  // (mine and my direct links')
        uint8_t buf[sizeof(NetStat) + 1 + 8 * sizeof(NetStat)];
        NetStat me = g_my_stat;
        me.node = (uint8_t)L.my_node, me.ping = ping16(g_peers[0].ping_ms), me.route = g_peers[0].route;
        memcpy(buf, &me, sizeof me);
        int k = 0;
        for (int i = 1; i < MAX_PEERS; i++) {
            Peer *q = &g_peers[i];
            if (!mesh_up(q)) continue;
            NetStat l = {.node = (uint8_t)q->node, .fps10 = 0xFFFF, .speed = 255, .load = 255, .ping = ping16(q->ping_ms), .route = q->route};
            memcpy(buf + sizeof me + 1 + k++ * sizeof l, &l, sizeof l);
        }
        buf[sizeof me] = (uint8_t)k;
        send_frame(&g_peers[0], F_STATS, buf, (int)sizeof me + 1 + k * (int)sizeof(NetStat), NULL, 0);
    }
    lag_watch(t);
}
static void stats_in(Peer *p, int type, const uint8_t *d, int n) {
    uint64_t t = now_ms();
    if (type == F_STATS && g_hosting && p->node > 0 && p->node < 8 && n >= (int)sizeof(NetStat) + 1) {
        NetStat st;
        memcpy(&st, d, sizeof st);
        st.node = (uint8_t)p->node;
        g_rs[p->node].s = st, g_rs[p->node].at = t;
        for (int b = 0; b < 8; b++) g_link_ping[p->node][b] = 0xFFFF;
        for (int i = 0, k = d[sizeof st]; i < k && (int)(sizeof st + 1 + (size_t)(i + 1) * sizeof st) <= n; i++) {
            NetStat l;
            memcpy(&l, d + sizeof st + 1 + (size_t)i * sizeof l, sizeof l);
            if (l.node < 8) g_link_ping[p->node][l.node] = l.ping, g_link_route[p->node][l.node] = l.route;
        }
    } else if (type == F_ROOMSTATS && !g_hosting && p == &g_peers[0] && n >= 1) {
        for (int i = 0, k = d[0]; i < k && 1 + (i + 1) * (int)sizeof(NetStat) <= n; i++) {
            NetStat st;
            memcpy(&st, d + 1 + (size_t)i * sizeof st, sizeof st);
            if (st.node < 8) g_rs[st.node].s = st, g_rs[st.node].at = t;
        }
    }
}
// the log's 30 s line on the players (net_thread, under g_net)
static void stats_log(void) {
    NetPlayer pl[8];
    int n = players_view(pl, 8);
    if (n < 2) return;
    char line[1200];
    int o = cat(line, sizeof line, 0, "[net] players:");
    for (int i = 0; i < n; i++) {
        const NetPlayer *p = &pl[i];
        o = cat(line, sizeof line, o, " %d%s%s", p->node + 1, p->node == 0 ? " (host)" : "", p->me ? " (this copy)" : "");
        if (p->fps >= 0) o = cat(line, sizeof line, o, " %.1f fps %d%% speed %d%% busy", p->fps, p->speed, p->load);
        else o = cat(line, sizeof line, o, " (not measured: an older version in the room)");
        if (p->ping >= 0) o = cat(line, sizeof line, o, ", %d ms %s", p->ping, p->route);
        o = cat(line, sizeof line, o, ";");
    }
    if (g_hosting)  // (the members' direct links, as they said)
        for (int a = 1; a < 8; a++)
            for (int b = a + 1; b < 8; b++)
                if (g_rs[a].at && g_link_ping[a][b] != 0xFFFF)
                    o = cat(line, sizeof line, o, " link %d-%d %d ms %s;", a + 1, b + 1, g_link_ping[a][b],
                            route_name(g_link_route[a][b]));
    LOG("%s\n", line);
}
// host: a player took a seat at the service; its offer comes next
static Peer *host_seat(int seat) {
    Peer *p = peer_by_seat(seat);
    if (p) return p;
    for (int i = 0; i < MAX_PEERS; i++)
        if (!peer_up(&g_peers[i]) && !g_peers[i].seat) {
            p = &g_peers[i];
            peer_reset(p);
            p->seat = seat, p->last_rx = now_ms();
            LOG("[net] a player is joining through the room service\n");
            return p;
        }
    LOG("[net] a player came to join with no place left: ignored\n");
    return NULL;
}
// a description ("<type>\n<sdp>") or candidate ("<mid>\n<candidate>") of ours, to the other copy through the
// service, as the browsers' shapes: data {type, sdp} / {cand, mid}
static int g_sig_out, g_sig_in;  // (counted for the log when a connection doesn't come up)
static void svc_signal(Peer *p, bool desc, const char *text) {
    const char *nl = strchr(text, '\n');
    if (!nl) return;
    size_t n = strlen(text) * 2 + 64;
    char *a = malloc(n), *b = malloc(n), *msg = malloc(2 * n + 160), *head = malloc((size_t)(nl - text) + 1);
    if (!a || !b || !msg || !head) { free(a), free(b), free(msg), free(head); return; }
    memcpy(head, text, (size_t)(nl - text)), head[nl - text] = 0;
    json_esc(a, n, head);    // type, or mid
    json_esc(b, n, nl + 1);  // sdp, or the candidate
    char to[24] = "";
    if (g_hosting) snprintf(to, sizeof to, "\"to\":%d,", p->seat);
    if (desc) snprintf(msg, 2 * n + 160, "{\"t\":\"signal\",%s\"data\":{\"type\":\"%s\",\"sdp\":\"%s\"}}", to, a, b);
    else snprintf(msg, 2 * n + 160, "{\"t\":\"signal\",%s\"data\":{\"mid\":\"%s\",\"cand\":\"%s\"}}", to, a, b);
    svc_send(msg);
    g_sig_out++;
    free(a), free(b), free(msg), free(head);
}
// the other copy's description or candidate (the whole message: its data's fields are read from it)
static void signal_in(int from, const char *j) {
    Peer *p = g_hosting ? host_seat(from) : &g_peers[0];
    if (!p) return;
    g_sig_in++;
    size_t n = strlen(j) + 1;
    char *v = malloc(n), type[16] = "", mid[32] = "";
    if (!v) return;
    if (json_str(j, "cand", v, n)) {
        json_str(j, "mid", mid, sizeof mid);
        if (p->pc) nr_pc_candidate(p->pc, mid, v);
    } else if (json_str(j, "type", type, sizeof type) && json_str(j, "sdp", v, n)) {
        if (!strcmp(type, "offer") && g_hosting) {
            if (!p->pc) {  // (one connection a seat)
                if (relay_only() && !S.relay)
                    LOG("[net] a player can't connect: the relay isn't available (%s)\n", S.why[0] ? S.why : "no credentials");
                else {
                    p->pc = nr_pc_new(S.ice, S.nice, relay_only(), false);
                    p->pc_started = now_ms();
                    if (p->pc) nr_pc_remote(p->pc, "offer", v);
                }
            }
        } else if (!strcmp(type, "answer") && !g_hosting && p->pc) nr_pc_remote(p->pc, "answer", v);
    }
    free(v);
}
static void link_lost(Peer *p, const char *why) {
    if (p->mesh) { mesh_drop(p, p->pc_up ? "closed" : "couldn't be made"); return; }
    if (g_hosting) {
        if (p->node > 0) host_drop_member(p, why);
        else peer_reset(p);
        return;
    }
    LOG("[net] connection to the host lost (%s)\n", why);
    peer_reset(p);
    if (L.state == ST_STATION_CONNECTED) L.reason = DR_SIGNAL_LOST, set_state(ST_STATION);
}
static void pc_state(Peer *p, int st) {
    if (st == 2 && !p->pc_up) {  // connected
        p->pc_up = true;
        char route[16];
        int rtt;
        nr_pc_route(p->pc, route, sizeof route, &rtt);
        if (p->mesh) LOG("[net] direct link to player %d up in %d ms (%s)\n", p->node + 1, (int)(now_ms() - p->pc_started), route[0] ? route : "?");
        else if (g_hosting) LOG("[net] a player's connection is up in %d ms (%s)\n", (int)(now_ms() - p->pc_started), route[0] ? route : "?");
        else LOG("[net] connection to the host up in %d ms (%s)\n", (int)(now_ms() - p->pc_started), route[0] ? route : "?");
    } else if (st == 4) link_lost(p, p->pc_up ? "the connection failed" : "no path between the copies (firewall?)");
    else if (st == 5 && p->pc_up) link_lost(p, "the connection closed");
}
static void ch_opened(Peer *p, int which) {
    p->ch_open[which & 1] = true;
    if (!p->ch_open[0] || !p->ch_open[1]) return;
    p->last_rx = now_ms();
    if (!g_hosting && !p->mesh) {  // (a member: its hello, as on TCP, and what it reads - an older host: the first 6 bytes)
        uint8_t hello[7];
        uint32_t m = MAGIC_TCP;
        uint16_t v = PROTO_VERSION_RTC;
        memcpy(hello, &m, 4), memcpy(hello + 4, &v, 2);
        hello[6] = (uint8_t)(CAP_STATS | (mesh_able() ? CAP_MESH : 0));
        send_frame(p, F_HELLO, hello, 7, NULL, 0);
    }
}

// ---- the service's messages
static void svc_lost(const char *why) {
    int role = S.role;
    if (S.ws) nr_ws_close(S.ws);
    S.ws = 0, S.open = false;
    if (role == SV_HOST && S.created) {  // (the room waits a minute for its host: back in a few seconds)
        if (!S.lost_at) {
            S.lost_at = now_ms();
            LOG("[net] the room service's connection dropped: reconnecting\n");
        }
        S.retry_at = now_ms() + 3000;
        return;
    }
    if (!S.failed) {
        S.failed = true;
        if (!S.why[0]) snprintf(S.why, sizeof S.why, "%s", why && *why ? "unreachable" : "closed");
        if (role == SV_HOST) LOG("[net] the room service: %s - players can't join this room\n", svc_why(S.why));
    }
}
static void svc_message(const char *j) {
    char t[24], c2[8];
    if (!json_str(j, "t", t, sizeof t)) return;
    if (!strcmp(t, "hello")) {  // host: the service holds a code for the room; make it
        json_str(j, "code", S.code, sizeof S.code);
        char msg[2048];
        svc_room_json(msg, sizeof msg, "create");
        svc_send(msg);
    } else if (!strcmp(t, "created")) {
        json_str(j, "code", S.code, sizeof S.code);
        json_str(j, "token", S.token, sizeof S.token);
        json_ice(j);
        S.relay = json_bool(j, "relay");
        if (!S.relay) json_str(j, "why", S.why, sizeof S.why);
        S.created = true, S.info_dirty = false, S.info_sent = now_ms();
        LOG("[net] room %s open on the room service (%d ms)%s; relay %s\n", code2(S.code, c2), (int)(now_ms() - S.opened),
            net_public() ? ", listed for everyone" : "", S.relay ? "ready" : S.why[0] ? S.why : "unavailable");
        const char *f = getenv("LARECOMP_NET_CODE_FILE");  // (tests)
        FILE *cf = f ? fopen(f, "w") : NULL;
        if (cf) fprintf(cf, "%s\n", S.code), fclose(cf);
    } else if (!strcmp(t, "resumed")) {
        LOG("[net] back on the room service after %d ms\n", (int)(now_ms() - S.lost_at));
        S.lost_at = 0, S.info_dirty = true;
    } else if (!strcmp(t, "member")) host_seat((int)json_int(j, "id", 0));
    else if (!strcmp(t, "left")) {  // (a player's service socket gone: before its connection came up, it gave up)
        Peer *p = peer_by_seat((int)json_int(j, "id", 0));
        if (p && !(p->ch_open[0] && p->ch_open[1])) { LOG("[net] a joining player gave up\n"); peer_reset(p); }
        else if (p) p->seat = 0;
    } else if (!strcmp(t, "signal")) signal_in((int)json_int(j, "from", 0), j);
    else if (!strcmp(t, "room")) {  // look: the room's details (as its host last told the service)
        if (json_info(j, "info", &S.room)) S.have_room = true;
        S.room_players = (int)json_int(j, "players", 0), S.room_max = (int)json_int(j, "max", 8);
        S.room_open = json_bool(j, "open");
    } else if (!strcmp(t, "joined")) {
        S.seat = (int)json_int(j, "id", 0);
        json_ice(j);
        S.relay = json_bool(j, "relay");
        if (!S.relay) json_str(j, "why", S.why, sizeof S.why);
        S.joined = true;
        memcpy(g_mesh_ice, S.ice, sizeof g_mesh_ice);  // (kept for direct links to the other players: the
        g_mesh_nice = S.nice, g_mesh_relay = S.relay;  // service's socket closes once this one is in the room)
    } else if (!strcmp(t, "rooms")) {  // lobby: [{code, name, players, max, info}]
        S.nrooms = 0;
        const char *p = strstr(j, "\"rooms\":[");
        while (p && S.nrooms < (int)(sizeof S.rooms / sizeof *S.rooms)) {
            const char *o = strchr(p + 1, '{'), *end = o ? strchr(o, '}') : NULL;
            if (!o || !end) break;
            size_t n = (size_t)(end - o + 1);
            char *obj = malloc(n + 1);
            if (!obj) break;
            memcpy(obj, o, n), obj[n] = 0;
            if (json_str(obj, "code", S.rooms[S.nrooms].code, sizeof S.rooms[S.nrooms].code) &&
                json_info(obj, "info", &S.rooms[S.nrooms].info)) {
                S.rooms[S.nrooms].players = (int)json_int(obj, "players", 0);
                S.rooms[S.nrooms].max = (int)json_int(obj, "max", 0);
                S.nrooms++;
            }
            free(obj);
            p = end;
        }
        if (g_settings.net_any && !g_settings.net_room[0]) {  // Join any public room: only the fullest one with space
            int best = -1;                                       // in the game's list, so one press joins it
            for (int i = 0; i < S.nrooms; i++)
                if ((S.rooms[i].max <= 0 || S.rooms[i].players < S.rooms[i].max) && (best < 0 || S.rooms[i].players > S.rooms[best].players)) best = i;
            static char said[8];
            if (best >= 0 && strcmp(said, S.rooms[best].code)) {
                char c[8];
                LOG("[net] join any public room: %s (%d of %d players), the fullest of %d\n", code2(S.rooms[best].code, c), S.rooms[best].players, S.rooms[best].max, S.nrooms);
            } else if (best < 0 && said[0] != '-') LOG("[net] join any public room: none has space (%d listed)\n", S.nrooms);
            snprintf(said, sizeof said, "%s", best >= 0 ? S.rooms[best].code : "-");
            if (best > 0) S.rooms[0] = S.rooms[best];
            S.nrooms = best >= 0 ? 1 : 0;
        }
        S.rooms_fresh = true;
    } else if (!strcmp(t, "closed")) {
        json_str(j, "why", S.why, sizeof S.why);
        if (S.role == SV_LOOK) S.have_room = false;
        S.failed = true;
    } else if (!strcmp(t, "error")) {
        json_str(j, "why", S.why, sizeof S.why);
        S.failed = true;
        LOG("[net] the room service: %s\n", svc_why(S.why));
    }
}

// The events of the WebRTC library and the service's socket (net_thread, under g_net)
static void relay_poll(void) {
    nr_wake_drain();
    NrEvent e;
    bool any = false;
    while (nr_next(&e)) {
        any = true;
        Peer *p = e.kind >= NR_PC_DESC ? peer_by_pc(e.id) : NULL;
        switch (e.kind) {
        case NR_WS_OPEN:
            if (e.id == S.ws) {
                S.open = true;
                if (S.role == SV_LOBBY) svc_send("{\"t\":\"list\"}"), S.listed = now_ms(), S.rooms_fresh = false;
            }
            break;
        case NR_WS_TEXT:
            if (e.id == S.ws && e.text) svc_message(e.text);
            break;
        case NR_WS_CLOSED:
            if (e.id == S.ws) svc_lost(e.text);
            break;
        case NR_PC_DESC:
        case NR_PC_CAND:
            if (p && e.text && p->mesh) mesh_signal_out(p, e.kind == NR_PC_DESC, e.text);
            else if (p && e.text) svc_signal(p, e.kind == NR_PC_DESC, e.text);
            break;
        case NR_PC_STATE:
            if (p) pc_state(p, e.value);
            break;
        case NR_CH_OPEN:
            if (p) ch_opened(p, e.value);
            break;
        case NR_CH_CLOSED:
            if (p && e.value == 0 && p->ch_open[0]) link_lost(p, "the connection closed");
            break;
        case NR_CH_MSG:
            if (p && e.len >= 1 && e.data) {
                p->bytes_in += (uint64_t)e.len;
                on_frame(p, e.data[0], e.data + 1, e.len - 1);
            }
            break;
        }
        free(e.text), free(e.data);
    }
    if (any) pthread_cond_broadcast(&g_net_cond);
}
// Now and then (net_thread, under g_net): the room's changes to the service, a host's socket back after a drop,
// players that never connected let go
static void relay_tick(uint64_t t) {
    if (S.role == SV_HOST && S.created && S.open && S.info_dirty && t - S.info_sent >= 2000) {
        char msg[2048];
        svc_room_json(msg, sizeof msg, "info");
        svc_send(msg);
        S.info_dirty = false, S.info_sent = t;
    }
    if (S.role == SV_HOST && !S.ws && S.lost_at && t >= S.retry_at) {
        if (t - S.lost_at > 55000) {
            LOG("[net] the room service stayed out of reach: new players can't join this room (those in it play on)\n");
            S.lost_at = 0, S.failed = true, S.role = SV_NONE;
        } else svc_host_start();
    }
    for (int i = 1; i < MAX_PEERS && !g_hosting; i++) {
        Peer *q = &g_peers[i];
        if (q->mesh && q->pc && !mesh_up(q) && t - q->pc_started > 20000) mesh_drop(q, "didn't come up in 20 s");
    }
    if (g_hosting)
        for (int i = 0; i < MAX_PEERS; i++) {
            Peer *p = &g_peers[i];
            if (p->seat && p->node < 0 && t - p->last_rx > 30000 && !(p->ch_open[0] && p->ch_open[1])) {
                LOG("[net] a joining player didn't connect in 30 s: let go\n");
                peer_reset(p);
            }
        }
}

// ---- a player: the rooms the game's scan sees, and the connection to one host
static bool room_cond(void) { return S.have_room || S.failed; }
static bool rooms_cond(void) { return S.rooms_fresh || S.failed; }
static bool seat_cond(void) { return S.joined || S.failed; }
static bool channels_cond(void) {
    const Peer *p = &g_peers[0];
    return !p->pc || (p->ch_open[0] && p->ch_open[1]);
}
static bool filter_ok(const NetworkInfo *in, const ScanFilter *f);
static int relay_scan(NetworkInfo *out, int cap, const ScanFilter *f) {
    char code[8];
    net_room(code);
    if (code[0]) {  // a code: that room
        if (S.role != SV_LOOK || strcmp(S.code, code) || (!S.ws && S.failed && now_ms() - S.opened > 5000)) svc_look(code);
        wait_until(room_cond, 1500);
        if (S.have_room && cap > 0 && filter_ok(&S.room, f)) { out[0] = S.room; return 1; }
        return 0;
    }
    char game[17];  // no code: the public rooms of the game the scan looks for
    if (f && (f->flag & 0x1)) game_hex(&f->id.intent, game);
    else snprintf(game, sizeof game, "%s", GAME_ID_DEFAULT);
    if (S.role != SV_LOBBY || strcmp(S.game, game) || (!S.ws && now_ms() - S.opened > 5000)) svc_lobby(game);
    else if (S.open && now_ms() - S.listed > 2000) svc_send("{\"t\":\"list\"}"), S.listed = now_ms(), S.rooms_fresh = false;
    wait_until(rooms_cond, 1500);
    int n = 0;
    if (S.rooms_fresh) g_nlisted = 0;
    for (int i = 0; i < S.nrooms && n < cap; i++)
        if (filter_ok(&S.rooms[i].info, f)) {
            out[n++] = S.rooms[i].info;
            if (S.rooms_fresh && g_nlisted < (int)(sizeof g_listed / sizeof *g_listed)) {
                snprintf(g_listed[g_nlisted].code, sizeof g_listed[g_nlisted].code, "%s", S.rooms[i].code);
                memcpy(g_listed[g_nlisted].session, S.rooms[i].info.id.session, 16);
                g_nlisted++;
            }
        }
    return n;
}
static bool relay_member_connect(const NetworkInfo *want) {
    Peer *p = &g_peers[0];
    if (p->pc && p->ch_open[0] && p->ch_open[1]) return true;
    char code[8], c2[8];
    net_room(code);
    if (!code[0] && want)  // (a room from the public list: its code)
        for (int i = 0; i < g_nlisted; i++)
            if (!memcmp(g_listed[i].session, want->id.session, 16)) snprintf(code, sizeof code, "%s", g_listed[i].code);
    if (!code[0]) {
        LOG("[net] no room to join: Settings > Online > Room code (or a room from the public list)\n");
        return false;
    }
    if (S.role != SV_LOOK || strcmp(S.code, code) || !S.ws) svc_look(code);
    if (!wait_until(room_cond, 6000) || !S.have_room) {
        LOG("[net] room %s: %s\n", code2(code, c2), S.why[0] ? svc_why(S.why) : "the room service didn't answer");
        return false;
    }
    S.joined = false;
    svc_send("{\"t\":\"join\"}");
    if (!wait_until(seat_cond, 8000) || !S.joined) {
        LOG("[net] room %s: no seat (%s)\n", code2(code, c2), S.why[0] ? svc_why(S.why) : "the room service didn't answer");
        return false;
    }
    if (relay_only() && !S.relay) {
        LOG("[net] the relay isn't available (%s): Private relay can't connect (Direct first can try)\n", S.why[0] ? S.why : "no credentials");
        return false;
    }
    peer_reset(p);
    snprintf(p->name, sizeof p->name, "host");
    p->pc = nr_pc_new(S.ice, S.nice, relay_only(), true);
    p->pc_started = now_ms(), p->last_rx = now_ms();
    if (!p->pc) return false;
    if (!wait_until(channels_cond, 15000) || !p->pc || !p->ch_open[0] || !p->ch_open[1]) {
        LOG("[net] couldn't connect to the host of room %s in 15 s (setup messages: %d sent, %d received; %d relay "
            "server(s))\n", code2(code, c2), g_sig_out, g_sig_in, S.nice);
        if (p->pc) peer_reset(p);
        return false;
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
    bool relay = net_mode() != NM_PORT;
    if (relay) net_wsa(), net_thread_start(), g_hosting = true;  // (the room service: opened below, with the room)
    else if (!host_open()) return R_INVALID_STATE;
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
    if (relay) svc_host_start();  // (the code comes back in a moment: the menu shows it)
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
        if (peer_up(p) && p->node > 0 && L.info.ldn.nodes[p->node].ip == ip) {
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

static bool have_info_cond(void) { return L.have_info || !peer_up(&g_peers[0]); }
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
    if (L.state == ST_STATION_CONNECTED && net_mode() != NM_PORT) {  // (in the room already: the room as it is)
        if (L.have_info && cap > 0 && filter_ok(&L.info, f)) out[0] = L.info, n = 1;
    } else if (L.state == ST_STATION && net_mode() != NM_PORT) {
        net_wsa(), net_thread_start();
        n = relay_scan(out, cap, f);
    } else if (L.state == ST_STATION || L.state == ST_STATION_CONNECTED) {
        if (member_connect(NULL)) {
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

static bool joined_cond(void) { return L.my_node != -1 || !peer_up(&g_peers[0]); }
static uint32_t do_connect(const NetworkInfo *want, const SecurityConfig *sc, const UserConfig *uc, int version) {
    if (L.state != ST_STATION) return R_INVALID_STATE;
    if (!member_connect(want)) return R_NOT_FOUND;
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
    if (g_peers[0].pc) svc_end();  // (through the room service: the connection is up, its socket isn't needed now)
    return 0;
}
HLE_FUNC("_ZN2nn3ldn7ConnectERKNS0_11NetworkInfoERKNS0_14SecurityConfigERKNS0_10UserConfigEiNS0_13ConnectOptionE", ldn_connect) {
    pthread_mutex_lock(&g_net);
    uint32_t r = do_connect(NPTR(NetworkInfo, 0), NPTR(SecurityConfig, 1), NPTR(UserConfig, 2), (int)c->x[3]);
    pthread_mutex_unlock(&g_net);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn3ldn14ConnectPrivateERKNS0_13NetworkConfigERKNS0_14SecurityConfigERKNS0_17SecurityParameterERKNS0_10UserConfigEiNS0_13ConnectOptionE",
         ldn_connect_private) {
    pthread_mutex_lock(&g_net);
    uint32_t r = do_connect(NULL, NPTR(SecurityConfig, 1), NPTR(UserConfig, 3), (int)c->x[4]);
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

// ================================================================ nn::nifm: local mode granted; the internet when a
// Nextendo Network account is signed in (Online Play: runtime/hle/nextendo.h), never Nintendo's
static bool g_local_mode;
static bool inet(void) { return !g_local_mode && nextendo_online(); }  // the game's sockets are internet ones now
HLE_FUNC("_ZN2nn4nifm10InitializeEv", nifm_init) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn4nifm19SetLocalNetworkModeEb", nifm_local_mode) {
    g_local_mode = c->x[0] & 1;
    static int nlog;
    if (nlog++ < 6) LOG("[net] network request mode: %s\n", g_local_mode ? "local (wireless play)" : "internet");
}
HLE_FUNC("_ZN2nn4nifm20SubmitNetworkRequestEv", nifm_submit) { (void)c; }
HLE_FUNC("_ZN2nn4nifm20CancelNetworkRequestEv", nifm_cancel) { (void)c; }
HLE_FUNC("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", nifm_on_hold) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn4nifm18IsNetworkAvailableEv", nifm_available) { c->x[0] = g_local_mode || nextendo_online(); }
// (On a Switch this shows the system's connection screen; here a note over the game says why and where to sign in -
// without it the game went straight back to its menu and players didn't know why.)
HLE_FUNC("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", nifm_handle_error) {
    if (nextendo_online()) { c->x[0] = 0; return; }
    LOG("[net] the game asked to connect to the internet: only through Nextendo Network here (Settings > Online: sign "
        "in), never Nintendo's servers\n");
    nextendo_offline_notice();
    c->x[0] = 110u | (2000u << 9);
}
HLE_FUNC("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", nifm_primary_ip) {
    pthread_mutex_lock(&g_net);
    uint32_t ip = L.my_ip;
    pthread_mutex_unlock(&g_net);
    if (inet()) ip = hn_local_ip();  // (online: this computer's own address)
    if (!ip) { c->x[0] = 110u | (300u << 9); return; }
    *NPTR(uint32_t, 0) = htonl(ip);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn4nifm22GetCurrentIpConfigInfoEPNS_6socket6InAddrES3_S3_S3_S3_", nifm_ipconfig) {
    pthread_mutex_lock(&g_net);
    uint32_t ip = L.my_ip;
    pthread_mutex_unlock(&g_net);
    if (inet()) ip = hn_local_ip();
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

// hostnet.c's answer (-errno) as a call's
static int hn_ret(int r) { return r < 0 ? fail(-r) : r; }
static int s_socket(int domain, int type, int proto) {
    if (domain != 2) return fail(E_AFNOSUPPORT);
    if (inet()) return hn_ret(hn_socket(type, proto));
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
    if (hn_is(fd)) return hn_ret(hn_bind(fd, ip, port));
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
    if (hn_is(fd)) return hn_ret(hn_send(fd, (const void *)(uintptr_t)buf, len, 0, true, ip, port));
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
    route(L.my_node, &h, (const uint8_t *)(uintptr_t)buf, (int)len, 0);
    pthread_mutex_unlock(&g_net);
    return (int)len;
}
static __thread int g_wait_fd;
static bool fd_ready_cond(void) {
    VSock *v = vs_get(g_wait_fd);
    return !v || pkt_ready(v->head);
}
static int s_recvfrom(int fd, uint64_t buf, uint64_t len, int flags, uint64_t addr, uint64_t alen) {
    if (hn_is(fd)) {
        uint32_t ip = 0;
        uint16_t port = 0;
        int r = hn_recv(fd, (void *)(uintptr_t)buf, len, flags, &ip, &port);
        if (r >= 0 && addr) sa_write(addr, alen, ip, port);
        return hn_ret(r);
    }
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
    if (hn_is(fd)) return hn_ret(hn_close(fd));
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
    {   // the internet's sockets: all of them (hostnet.c waits), or some among the virtual ones (looked at in turns)
        uint8_t *f = (uint8_t *)(uintptr_t)fds;
        int nh = 0;
        for (uint64_t i = 0; i < n; i++) {
            int fd;
            memcpy(&fd, f + i * 8, 4);
            nh += hn_is(fd);
        }
        if (nh && nh == (int)n) return hn_ret(hn_poll(f, (int)n, timeout));
        if (nh) {
            uint64_t end = timeout < 0 ? UINT64_MAX : now_ms() + (uint64_t)timeout;
            for (;;) {
                for (uint64_t i = 0; i < n; i++) memset(f + i * 8 + 6, 0, 2);
                pthread_mutex_lock(&g_net);
                g_poll_fds = f, g_poll_n = (int)n;
                int r = poll_count();  // (the virtual ones; the others it marks invalid - set again just below)
                pthread_mutex_unlock(&g_net);
                for (uint64_t i = 0; i < n; i++) {
                    int fd;
                    memcpy(&fd, f + i * 8, 4);
                    if (hn_is(fd)) { r -= f[i * 8 + 6] || f[i * 8 + 7]; memset(f + i * 8 + 6, 0, 2); }
                }
                r += hn_poll_now(f, (int)n);
                if (r || now_ms() >= end) return r;
                plat_sleep_until_ns(plat_now_ns() + 5000000);
            }
        }
    }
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
    if (hn_is(fd)) return hn_ret(hn_setsockopt(fd, level, name, (const void *)(uintptr_t)val, (uint32_t)len));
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
    if (hn_is(fd)) return hn_ret(hn_getsockopt(fd, level, name, (void *)(uintptr_t)val, (uint32_t *)(uintptr_t)lenp));
    if (!vs_get(fd)) return fail(E_BADF);
    if (val && lenp && *(uint32_t *)(uintptr_t)lenp >= 4) {
        int v = level == 0xFFFF && (name == 0x1001 || name == 0x1002) ? 0x40000 : 0;  // (buffer sizes; SO_ERROR 0)
        *(int *)(uintptr_t)val = v;
        *(uint32_t *)(uintptr_t)lenp = 4;
    }
    return 0;
}
static int s_fcntl(int fd, int cmd, int arg) {
    if (hn_is(fd)) return hn_ret(hn_fcntl(fd, cmd, arg));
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
    if (hn_is(fd)) {
        uint32_t ip = 0;
        uint16_t port = 0;
        int r = hn_sockname(fd, false, &ip, &port);
        if (r >= 0) sa_write(addr, lenp, ip, port);
        return hn_ret(r);
    }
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
    if (hn_is((int)c->x[0])) { RET_INT(hn_ret(hn_send((int)c->x[0], (const void *)(uintptr_t)c->x[1], c->x[2], (int)c->x[3], false, 0, 0))); return; }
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
HLE_FUNC("_ZN2nn6socket8ShutdownEii", so_shutdown) {
    if (hn_is((int)c->x[0])) { RET_INT(hn_ret(hn_shutdown((int)c->x[0], (int)c->x[1]))); return; }
    RET_INT(vs_get((int)c->x[0]) ? 0 : fail(E_BADF));
}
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
    if (hn_is((int)c->x[0])) {
        uint32_t ip = 0;
        uint16_t port = 0;
        int r = hn_sockname((int)c->x[0], true, &ip, &port);
        if (r >= 0) sa_write(c->x[1], c->x[2], ip, port);
        RET_INT(hn_ret(r));
        return;
    }
    VSock *v = vs_get((int)c->x[0]);
    if (!v || !v->peer_ip) { RET_INT(fail(v ? E_NOTCONN : E_BADF)); return; }
    sa_write(c->x[1], c->x[2], v->peer_ip, v->peer_port);
    RET_INT(0);
}
static void connect_c(Cpu *c) {
    if (hn_is((int)c->x[0])) {
        uint32_t ip;
        uint16_t port;
        sa_read(c->x[1], &ip, &port);
        RET_INT(hn_ret(hn_connect((int)c->x[0], ip, port)));
        return;
    }
    VSock *v = vs_get((int)c->x[0]);
    if (!v) { RET_INT(fail(E_BADF)); return; }
    if (!v->dgram) { RET_INT(fail(E_CONNREFUSED)); return; }  // (TCP: nothing to connect to here)
    sa_read(c->x[1], &v->peer_ip, &v->peer_port);
    RET_INT(0);
}
HLE_FUNC("_ZN2nn6socket7ConnectEiPK8sockaddrj", so_connect) { connect_c(c); }
HLE_FUNC("nnsocketConnect", so_connect2) { connect_c(c); }
HLE_FUNC("_ZN2nn6socket6ListenEii", so_listen) {
    RET_INT(hn_is((int)c->x[0]) ? hn_ret(hn_listen((int)c->x[0], (int)c->x[1])) : fail(E_INVAL));
}
HLE_FUNC("_ZN2nn6socket6AcceptEiP8sockaddrPj", so_accept) {
    if (!hn_is((int)c->x[0])) { RET_INT(fail(E_INVAL)); return; }
    uint32_t ip = 0;
    uint16_t port = 0;
    int r = hn_accept((int)c->x[0], &ip, &port);
    if (r >= 0) sa_write(c->x[1], c->x[2], ip, port);
    RET_INT(hn_ret(r));
}
HLE_FUNC("_ZN2nn6socket12GetLastErrnoEv", so_errno) { RET_INT(t_errno); }
HLE_FUNC("nnsocketGetLastErrno", so_errno2) { RET_INT(t_errno); }
HLE_FUNC("_ZN2nn6socket12GetLastErrorEv", so_errno3) { RET_INT(t_errno); }
HLE_FUNC("nnsocketSetLastErrno", so_set_errno) { t_errno = (int)c->x[0]; RET_INT(0); }
// Name lookups: only online (Nextendo Network: Nintendo's names go to its server, hostnet.c hn_resolve). The answers
// are in guest memory from a ring of slots, each kept until 64 lookups later (the game reads them right away).
enum { NAME_SLOTS = 64, NAME_SLOT = 384 };
static uint8_t *name_slot(void) {
    static uint8_t *ring;
    static atomic_int next;
    if (!ring) ring = hle_alloc(NAME_SLOTS * NAME_SLOT);
    return ring + (atomic_fetch_add(&next, 1) % NAME_SLOTS) * NAME_SLOT;
}
static bool lookup(const char *name, uint32_t *ip) {
    // (a '%' in a Nintendo name is the server environment, as nn::nsd fills it in: "lp1", a retail Switch's)
    char full[256];
    size_t k = 0;
    for (size_t i = 0; name && name[i] && k + 4 < sizeof full; i++) {
        if (name[i] == '%') memcpy(full + k, "lp1", 3), k += 3;
        else full[k++] = name[i];
    }
    full[k] = 0;
    bool ok = inet() && name && !hn_resolve(full, ip);
    static int nlog;
    if (nlog++ < 24) LOG("[net] the game looks up %s: %s\n", name ? full : "(none)", ok ? "found" : inet() ? "not found" : "offline");
    return ok;
}
// GetAddrInfo(node, service, hints, res **): one IPv4 answer, {int flags, family, socktype, protocol; u32 addrlen; then
// two pointers - nn::socket::AddrInfo: sockaddr *addr, char *canonname; BSD's addrinfo: canonname, addr - then next}
static void gai_c(Cpu *c, int addr_at) {
    const char *node = (const char *)(uintptr_t)c->x[0], *service = (const char *)(uintptr_t)c->x[1];
    uint64_t res = c->x[3];
    if (res) *(uint64_t *)(uintptr_t)res = 0;
    uint32_t ip;
    if (!lookup(node, &ip)) { RET_INT(8); return; }  // (EAI_NONAME)
    int socktype = 0, proto = 0;
    if (c->x[2]) memcpy(&socktype, (const uint8_t *)(uintptr_t)c->x[2] + 8, 4), memcpy(&proto, (const uint8_t *)(uintptr_t)c->x[2] + 12, 4);
    uint8_t *m = name_slot();
    memset(m, 0, NAME_SLOT);
    uint8_t *sa = m + 64;
    int fam = 2;
    uint32_t alen = 16;
    memcpy(m + 4, &fam, 4), memcpy(m + 8, &socktype, 4), memcpy(m + 12, &proto, 4), memcpy(m + 16, &alen, 4);
    uint64_t sa_addr = (uint64_t)(uintptr_t)sa;
    memcpy(m + addr_at, &sa_addr, 8);
    sa_write(sa_addr, 0, ip, service ? (uint16_t)atoi(service) : 0);
    if (res) *(uint64_t *)(uintptr_t)res = (uint64_t)(uintptr_t)m;
    RET_INT(0);
}
HLE_FUNC("_ZN2nn6socket11GetAddrInfoEPKcS2_PK8addrinfoPPS3_", so_gai) { gai_c(c, 32); }
HLE_FUNC("_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_", so_gai2) { gai_c(c, 24); }
HLE_FUNC("_ZN2nn6socket12FreeAddrInfoEP8addrinfo", so_fai) { (void)c; }
HLE_FUNC("_ZN2nn6socket12FreeAddrInfoEPNS0_8AddrInfoE", so_fai2) { (void)c; }
// GetHostByNameWithOptions(name, options, count) -> hostent* {char *name; char **aliases; int addrtype, length;
// char **addr_list}, NULL when not found
HLE_FUNC("nnsocketGetHostByNameWithOptions", so_ghbn) {
    const char *name = (const char *)(uintptr_t)c->x[0];
    uint32_t ip;
    if (!lookup(name, &ip)) { c->x[0] = 0; return; }
    uint8_t *m = name_slot();
    memset(m, 0, NAME_SLOT);
    uint8_t *nm = m + 64, *aliases = m + 320, *list = m + 336, *addr = m + 360;
    snprintf((char *)nm, 255, "%s", name);
    uint32_t be = htonl(ip);
    memcpy(addr, &be, 4);
    uint64_t a = (uint64_t)(uintptr_t)addr, p;
    memcpy(list, &a, 8);
    p = (uint64_t)(uintptr_t)nm, memcpy(m, &p, 8);
    p = (uint64_t)(uintptr_t)aliases, memcpy(m + 8, &p, 8);
    int type = 2, len = 4;
    memcpy(m + 16, &type, 4), memcpy(m + 20, &len, 4);
    p = (uint64_t)(uintptr_t)list, memcpy(m + 24, &p, 8);
    c->x[0] = (uint64_t)(uintptr_t)m;
}

// For the menu (Settings > Online): where things stand, one line
void netplay_status(char *out, size_t n) {
    pthread_mutex_lock(&g_net);
    int ping = -1, members = L.info.ldn.node_count;
    for (int i = 0; i < MAX_PEERS; i++)
        if (peer_up(&g_peers[i]) && !g_peers[i].mesh && g_peers[i].ping_ms > ping) ping = g_peers[i].ping_ms;
    bool relay = net_mode() != NM_PORT;
    if (relay && g_hosting && L.state == ST_AP_CREATED) {
        if (S.created && S.open)
            snprintf(out, n, "Hosting a room: %d player%s here%s%s", members, members == 1 ? "" : "s",
                     ping >= 0 ? "" : " (give the others the room code)", S.relay ? "" : " - the relay is unavailable");
        else if (S.lost_at) snprintf(out, n, "Hosting a room: reconnecting to the room service");
        else if (S.failed) snprintf(out, n, "Hosting, but the room service: %s", svc_why(S.why));
        else snprintf(out, n, "Hosting a room: getting a code from the room service");
    } else if (relay && L.state == ST_STATION && S.failed && S.why[0])
        snprintf(out, n, "Looking for the room: %s", svc_why(S.why));
    else if (g_hosting && L.state == ST_AP_CREATED) {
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

// For the overlay and the menu: the room's players as this copy sees them (0 outside a room)
int netplay_players(NetPlayer *out, int cap) {
    pthread_mutex_lock(&g_net);
    int n = players_view(out, cap);
    pthread_mutex_unlock(&g_net);
    return n;
}
// For the overlay: whether the players panel shows now (the setting, the room and the lag watch: each second)
bool netplay_overlay_on(void) { return atomic_load(&g_overlay_on) != 0; }

// For the menu: the room code of the room this copy hosts through the room service ("" otherwise)
void netplay_room_code(char *out, size_t n) {
    pthread_mutex_lock(&g_net);
    snprintf(out, n, "%s", g_hosting && S.role == SV_HOST && S.created ? S.code : "");
    pthread_mutex_unlock(&g_net);
}
// For the menu: whether this build has the room service (else only Host on my own port)
bool netplay_has_service(void) { return nr_available(); }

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
