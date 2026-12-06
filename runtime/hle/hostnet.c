// The game's internet sockets (Online Play through Nextendo Network: runtime/hle/nextendo.h) on the host's. The game
// sees the Switch's socket interface: BSD's sockaddr_in ({u8 len, u8 family, u16 port, u32 address}, big-endian),
// option numbers (SOL_SOCKET 0xFFFF, SO_REUSEADDR 4, ...), O_NONBLOCK 0x800, BSD's message flags (MSG_PEEK 2,
// MSG_WAITALL 0x40, MSG_DONTWAIT 0x80) and Linux's errno values. Every host socket is non-blocking; a blocking call
// waits in short polls, so a socket closed from another thread, a timeout (SO_RCVTIMEO / SO_SNDTIMEO) or a reboot
// ends it.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
typedef SOCKET hsock;
#define HBAD INVALID_SOCKET
#define hclose closesocket
#define HPOLL_IN POLLRDNORM  // (WSAPoll refuses POLLPRI: these, not POLLIN / POLLOUT's wider sets)
#define HPOLL_OUT POLLWRNORM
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
typedef int hsock;
#define HBAD (-1)
#define hclose close
#define HPOLL_IN POLLIN
#define HPOLL_OUT POLLOUT
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "nextendo.h"

// The Switch's errno numbers (Linux's)
enum { X_EINTR = 4, X_EBADF = 9, X_EAGAIN = 11, X_EACCES = 13, X_EFAULT = 14, X_EINVAL = 22, X_EMFILE = 24,
       X_EPIPE = 32, X_ENOTSOCK = 88, X_EMSGSIZE = 90, X_ENOPROTOOPT = 92, X_EAFNOSUPPORT = 97, X_EADDRINUSE = 98,
       X_EADDRNOTAVAIL = 99, X_ENETDOWN = 100, X_ENETUNREACH = 101, X_ECONNABORTED = 103, X_ECONNRESET = 104,
       X_ENOBUFS = 105, X_EISCONN = 106, X_ENOTCONN = 107, X_ETIMEDOUT = 110, X_ECONNREFUSED = 111,
       X_EHOSTUNREACH = 113, X_EALREADY = 114, X_EINPROGRESS = 115 };

typedef struct { uint32_t ip; uint16_t port; int n; } Peer4;
typedef struct {
    bool used, stream, nonblock, listening, connecting;
    // a TLS connection uses it too (nn::ssl's SetSocketDescriptor): the game's descriptor stays - it polls it for the
    // server's data and closes it at the end, as on a Switch - and the socket closes when both are done with it
    bool shared, tls_done;
    hsock s;
    int64_t rcv_timeout_ms, snd_timeout_ms;  // 0: none
    // what it did, for the log (its close writes it; players attach the log: the first half of each address only)
    uint16_t port, asked;  // (asked: the port the game bound, when a stand-in serves it - see hn_bind)
    int sent, recvd, send_errs, last_send_err, recv_errs, last_recv_err;
    Peer4 to[4], from[4];
    int64_t opened_ms, last_recv_ms, last_sent_ms;  // (a session's end: who went quiet first)
} HSock;
static HSock g_hs[HN_MAX];
static pthread_mutex_t g_hl = PTHREAD_MUTEX_INITIALIZER;

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int last_err(void) {  // the host's last socket error, as the Switch numbers it
#ifdef _WIN32
    switch (WSAGetLastError()) {
    case WSAEWOULDBLOCK: return X_EAGAIN;
    case WSAEINPROGRESS: return X_EINPROGRESS;
    case WSAEALREADY: return X_EALREADY;
    case WSAEINTR: return X_EINTR;
    case WSAEBADF: case WSAENOTSOCK: return X_EBADF;
    case WSAEACCES: return X_EACCES;
    case WSAEFAULT: return X_EFAULT;
    case WSAEINVAL: return X_EINVAL;
    case WSAEMFILE: return X_EMFILE;
    case WSAEMSGSIZE: return X_EMSGSIZE;
    case WSAENOPROTOOPT: return X_ENOPROTOOPT;
    case WSAEAFNOSUPPORT: return X_EAFNOSUPPORT;
    case WSAEADDRINUSE: return X_EADDRINUSE;
    case WSAEADDRNOTAVAIL: return X_EADDRNOTAVAIL;
    case WSAENETDOWN: return X_ENETDOWN;
    case WSAENETUNREACH: return X_ENETUNREACH;
    case WSAECONNABORTED: return X_ECONNABORTED;
    case WSAECONNRESET: return X_ECONNRESET;
    case WSAENOBUFS: return X_ENOBUFS;
    case WSAEISCONN: return X_EISCONN;
    case WSAENOTCONN: return X_ENOTCONN;
    case WSAETIMEDOUT: return X_ETIMEDOUT;
    case WSAECONNREFUSED: return X_ECONNREFUSED;
    case WSAEHOSTUNREACH: return X_EHOSTUNREACH;
    default: return X_EINVAL;
    }
#else
    switch (errno) {
    case EAGAIN: return X_EAGAIN;
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK: return X_EAGAIN;
#endif
    case EINPROGRESS: return X_EINPROGRESS;
    case EALREADY: return X_EALREADY;
    case EINTR: return X_EINTR;
    case EBADF: case ENOTSOCK: return X_EBADF;
    case EACCES: return X_EACCES;
    case EFAULT: return X_EFAULT;
    case EINVAL: return X_EINVAL;
    case EMFILE: case ENFILE: return X_EMFILE;
    case EPIPE: return X_EPIPE;
    case EMSGSIZE: return X_EMSGSIZE;
    case ENOPROTOOPT: return X_ENOPROTOOPT;
    case EAFNOSUPPORT: return X_EAFNOSUPPORT;
    case EADDRINUSE: return X_EADDRINUSE;
    case EADDRNOTAVAIL: return X_EADDRNOTAVAIL;
    case ENETDOWN: return X_ENETDOWN;
    case ENETUNREACH: return X_ENETUNREACH;
    case ECONNABORTED: return X_ECONNABORTED;
    case ECONNRESET: return X_ECONNRESET;
    case ENOBUFS: return X_ENOBUFS;
    case EISCONN: return X_EISCONN;
    case ENOTCONN: return X_ENOTCONN;
    case ETIMEDOUT: return X_ETIMEDOUT;
    case ECONNREFUSED: return X_ECONNREFUSED;
    case EHOSTUNREACH: return X_EHOSTUNREACH;
    default: return X_EINVAL;
    }
#endif
}
static bool would_block(int e) { return e == X_EAGAIN || e == X_EINPROGRESS || e == X_EALREADY; }

static void host_nonblock(hsock s) {
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
}
static void wsa(void) {
#ifdef _WIN32
    static atomic_int done;
    if (!atomic_exchange(&done, 1)) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
    }
#endif
}

// Waits until the host socket is readable (out = false) or writable, up to ms (< 0: no limit): 1 ready, 0 not yet
static int wait_io(hsock s, bool out, int ms) {
#ifdef _WIN32
    WSAPOLLFD p = {s, out ? HPOLL_OUT : HPOLL_IN, 0};
    int r = WSAPoll(&p, 1, ms);
#else
    struct pollfd p = {s, out ? HPOLL_OUT : HPOLL_IN, 0};
    int r = poll(&p, 1, ms);
#endif
    return r > 0;
}

bool hn_is(int fd) { return fd >= HN_FD_BASE && fd < HN_FD_BASE + HN_MAX; }
// The socket of a descriptor, with the table locked; NULL (unlocked) when it's no socket of ours
static HSock *get(int fd) {
    if (!hn_is(fd)) return NULL;
    pthread_mutex_lock(&g_hl);
    HSock *h = &g_hs[fd - HN_FD_BASE];
    if (h->used) return h;
    pthread_mutex_unlock(&g_hl);
    return NULL;
}
static void put(void) { pthread_mutex_unlock(&g_hl); }

int hn_socket(int type, int proto) {
    wsa();
    int t = type & 0xFFFF;  // (SOCK_NONBLOCK 0x20000000 / SOCK_CLOEXEC 0x10000000 above)
    if (t != 1 && t != 2) return -X_EINVAL;
    hsock s = socket(AF_INET, t == 1 ? SOCK_STREAM : SOCK_DGRAM, proto == 6 ? IPPROTO_TCP : proto == 17 ? IPPROTO_UDP : 0);
    if (s == HBAD) return -last_err();
    host_nonblock(s);
#ifdef _WIN32
    if (t == 2) {  // (a UDP socket on Windows: an ICMP "port unreachable" would fail the next receive - not on a Switch)
        BOOL off = FALSE;
        DWORD n = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &n, NULL, NULL);
    }
#elif defined(SO_NOSIGPIPE)
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    pthread_mutex_lock(&g_hl);
    for (int i = 0; i < HN_MAX; i++) {
        if (g_hs[i].used) continue;
        memset(&g_hs[i], 0, sizeof g_hs[i]);
        g_hs[i].used = true, g_hs[i].s = s, g_hs[i].stream = t == 1, g_hs[i].nonblock = (type & 0x20000000) != 0;
        g_hs[i].opened_ms = now_ms();
        pthread_mutex_unlock(&g_hl);
        nextendo_activity();
        static int nlog;
        if (nlog++ < 24) LOG("[net] the game's internet socket %d (%s)\n", HN_FD_BASE + i, t == 1 ? "TCP" : "UDP");
        return HN_FD_BASE + i;
    }
    pthread_mutex_unlock(&g_hl);
    hclose(s);
    return -X_EMFILE;
}

static void to_host(struct sockaddr_in *a, uint32_t ip, uint16_t port) {
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET, a->sin_port = htons(port), a->sin_addr.s_addr = htonl(ip);
}

// The first half of an address, for the log (players attach it as is)
static const char *half(uint32_t ip, char *b) {
    snprintf(b, 16, "%u.%u.x.x", ip >> 24, (ip >> 16) & 255);
    return b;
}

static void peer_count(Peer4 *t, uint32_t ip, uint16_t port) {
    for (int i = 0; i < 4; i++) {
        if (t[i].n && t[i].ip == ip && t[i].port == port) { t[i].n++; return; }
        if (!t[i].n) { t[i].ip = ip, t[i].port = port, t[i].n = 1; return; }
    }
}
static void peers_str(const Peer4 *t, char *out, size_t n) {
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < 4 && t[i].n && k + 40 < n; i++) {
        char b[16];
        k += (size_t)snprintf(out + k, n - k, "%s%s:%u x%d", i ? ", " : "", half(t[i].ip, b), t[i].port, t[i].n);
    }
}
static int verbose(void) { return ENV("LARECOMP_LOG_NET") ? 1 : 0; }

// Ports Windows keeps for itself: with Hyper-V, WSL or Docker it reserves blocks of ports (netsh int ipv4 show
// excludedportrange), and binding one fails with "access denied". The game picks its peer-to-peer port at random and
// binds it more than once (its NAT check, then its session, on the same port): a reserved one failed its Online Play
// (2618-0201). Such a port gets a stand-in - a free port the system picks, the same one each time the game asks for
// that port again - and the game keeps seeing the port it asked for.
static struct { uint16_t asked, got; } g_alias[16];
static int g_nalias;
static uint16_t alias_of(uint16_t asked) {  // (g_hl held)
    for (int i = 0; i < g_nalias; i++)
        if (g_alias[i].asked == asked) return g_alias[i].got;
    return 0;
}

int hn_bind(int fd, uint32_t ip, uint16_t port) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    struct sockaddr_in a;
    uint16_t stand_in = port ? alias_of(port) : 0, use = stand_in ? stand_in : port;
    to_host(&a, ip, use);
    // (LARECOMP_NET_STANDIN_TEST=1, development: every port the game asks for taken as reserved)
    int r = ENV("LARECOMP_NET_STANDIN_TEST") && port >= 1024 && !stand_in ? -X_EACCES
          : bind(h->s, (struct sockaddr *)&a, sizeof a) ? -last_err() : 0;
    if (r == -X_EACCES && port >= 1024 && !stand_in) {  // (a reserved port: a free one stands in)
        to_host(&a, ip, 0);
        r = bind(h->s, (struct sockaddr *)&a, sizeof a) ? -last_err() : 0;
        stand_in = 1;
    } else if (r && stand_in) {  // (its stand-in is taken now: another free one)
        to_host(&a, ip, 0);
        r = bind(h->s, (struct sockaddr *)&a, sizeof a) ? -last_err() : 0;
    }
    if (!r) {
        struct sockaddr_in b;
        socklen_t bl = sizeof b;
        if (!getsockname(h->s, (struct sockaddr *)&b, &bl)) h->port = ntohs(b.sin_port);
        if (stand_in) {
            h->asked = port;
            int i = 0;
            while (i < g_nalias && g_alias[i].asked != port) i++;
            if (i == g_nalias && g_nalias < 16) g_nalias++;
            if (i < 16) g_alias[i].asked = port, g_alias[i].got = h->port;
        }
    }
    put();
    static int nlog;
    if (nlog++ < 24) {
        if (!r && h->asked)
            LOG("[net] internet socket %d on port %u (port %u is reserved by Windows - Hyper-V, WSL or Docker - so %u stands in)\n",
                fd, port, port, h->port);
        else LOG("[net] internet socket %d on port %u%s%s\n", fd, port, ip ? " (one address)" : "", r ? " - failed" : "");
    }
    if (r) LOG("[net] internet socket %d: port %u refused (errno %d)\n", fd, port, -r);
    return r;
}

int hn_connect(int fd, uint32_t ip, uint16_t port) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    hsock s = h->s;
    bool nb = h->nonblock, stream = h->stream;
    int64_t limit = h->snd_timeout_ms;
    put();
    if (!stream) port = nextendo_nat_port(ip, port);  // (Nextendo's NAT check: its working port - nextendo.c)
    struct sockaddr_in a;
    to_host(&a, ip, port);
    static int nlog;
    char b[16];
    if (nlog++ < 24) LOG("[net] internet socket %d connects to %s:%u (%s)\n", fd, half(ip, b), port, stream ? "TCP" : "UDP");
    if (!connect(s, (struct sockaddr *)&a, sizeof a)) return 0;
    int e = last_err();
    if (!stream || !would_block(e)) return -e;
    if (nb) return -X_EINPROGRESS;
    // a blocking connect: until it's writable (connected) or failed
    int64_t end = now_ms() + (limit > 0 ? limit : 30000);
    while (now_ms() < end) {
        if (!get(fd)) return -X_EBADF;
        put();
        if (wait_io(s, true, 50)) {
            int err = 0;
            socklen_t n = sizeof err;
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &n);
            if (!err) return 0;
#ifdef _WIN32
            WSASetLastError(err);
#else
            errno = err;
#endif
            return -last_err();
        }
    }
    return -X_ETIMEDOUT;
}

int hn_listen(int fd, int backlog) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    int r = listen(h->s, backlog) ? -last_err() : 0;
    if (!r) h->listening = true;
    put();
    return r;
}

static void sa_from_host(const struct sockaddr_in *a, uint32_t *ip, uint16_t *port) {
    if (ip) *ip = ntohl(a->sin_addr.s_addr);
    if (port) *port = ntohs(a->sin_port);
}

int hn_accept(int fd, uint32_t *ip, uint16_t *port) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    hsock s = h->s;
    bool nb = h->nonblock;
    put();
    for (;;) {
        struct sockaddr_in a;
        socklen_t n = sizeof a;
        hsock c = accept(s, (struct sockaddr *)&a, &n);
        if (c != HBAD) {
            host_nonblock(c);
            pthread_mutex_lock(&g_hl);
            for (int i = 0; i < HN_MAX; i++) {
                if (g_hs[i].used) continue;
                memset(&g_hs[i], 0, sizeof g_hs[i]);
                g_hs[i].used = true, g_hs[i].s = c, g_hs[i].stream = true;
                pthread_mutex_unlock(&g_hl);
                sa_from_host(&a, ip, port);
                return HN_FD_BASE + i;
            }
            pthread_mutex_unlock(&g_hl);
            hclose(c);
            return -X_EMFILE;
        }
        int e = last_err();
        if (!would_block(e) || nb) return -e;
        if (!get(fd)) return -X_EBADF;
        put();
        wait_io(s, false, 50);
    }
}

int hn_send(int fd, const void *buf, size_t len, int flags, bool to, uint32_t ip, uint16_t port) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    hsock s = h->s;
    bool nb = h->nonblock || (flags & 0x80);
    int64_t limit = h->snd_timeout_ms;
    bool stream = h->stream;
    put();
    if (!stream && to) port = nextendo_nat_port(ip, port);  // (Nextendo's NAT check: its working port - nextendo.c)
    struct sockaddr_in a;
    to_host(&a, ip, port);
    if (!stream && ENV("LARECOMP_NX_FAKE")) {  // (testing without an account: its made-up token never leaves)
        static int nlog;
        char b[16];
        if (nlog++ < 16) LOG("[net] (test, no account) datagram of %zu bytes to %s:%u not sent\n", len, half(ip, b), port);
        return (int)len;
    }
    int hf = 0;
#ifdef MSG_NOSIGNAL
    hf |= MSG_NOSIGNAL;
#endif
    int64_t end = limit > 0 ? now_ms() + limit : INT64_MAX;
    for (;;) {
        int r = to ? (int)sendto(s, (const char *)buf, (int)len, hf, (struct sockaddr *)&a, sizeof a)
                   : (int)send(s, (const char *)buf, (int)len, hf);
        int e = r >= 0 ? 0 : last_err();
        if (!stream && (r >= 0 || e != X_EAGAIN || nb)) {
            HSock *k = get(fd);
            if (k) {
                if (r >= 0) k->sent++, peer_count(k->to, ip, port), k->last_sent_ms = now_ms();
                else k->send_errs++, k->last_send_err = e;
                put();
            }
            static int nlog;
            char b[16];
            if (verbose() && nlog++ < 300)
                LOG("[net] internet socket %d: %d bytes to %s:%u%s\n", fd, (int)len, half(ip, b), port, r >= 0 ? "" : " - failed");
        }
        if (r >= 0) return r;
        if (e != X_EAGAIN || nb) return -e;
        if (now_ms() >= end) return -X_EAGAIN;
        if (!get(fd)) return -X_EBADF;
        put();
        wait_io(s, true, 50);
    }
}

int hn_recv(int fd, void *buf, size_t len, int flags, uint32_t *ip, uint16_t *port) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    hsock s = h->s;
    bool nb = h->nonblock || (flags & 0x80);
    int64_t limit = h->rcv_timeout_ms;
    put();
    int hf = (flags & 0x2) ? MSG_PEEK : 0;
    int64_t end = limit > 0 ? now_ms() + limit : INT64_MAX;
    for (;;) {
        struct sockaddr_in a;
        socklen_t n = sizeof a;
        memset(&a, 0, sizeof a);
        int r = (int)recvfrom(s, (char *)buf, (int)len, hf, (struct sockaddr *)&a, &n);
#ifdef _WIN32
        if (r < 0 && WSAGetLastError() == WSAEMSGSIZE) r = (int)len;  // (a datagram cut to the buffer: as on a Switch)
#endif
        if (r >= 0) {
            sa_from_host(&a, ip, port);
            HSock *k = get(fd);
            bool dgram = k && !k->stream;
            if (dgram && port) *port = nextendo_nat_port(ntohl(a.sin_addr.s_addr), *port);  // (the port the game sent to)
            if (k) {
                if (dgram && !(flags & 0x2))
                    k->recvd++, peer_count(k->from, ntohl(a.sin_addr.s_addr), ntohs(a.sin_port)), k->last_recv_ms = now_ms();
                put();
            }
            static int nlog;
            char b[16];
            if (dgram && verbose() && nlog++ < 300)
                LOG("[net] internet socket %d: got %d bytes from %s:%u\n", fd, r, half(ntohl(a.sin_addr.s_addr), b), ntohs(a.sin_port));
            return r;
        }
        int e = last_err();
        if (e != X_EAGAIN) {  // (an error the game sees: counted for its close line)
            HSock *k = get(fd);
            if (k) k->recv_errs++, k->last_recv_err = e, put();
        }
        if (e != X_EAGAIN || nb) return -e;
        if (now_ms() >= end) return -X_EAGAIN;
        if (!get(fd)) return -X_EBADF;
        put();
        wait_io(s, false, 50);
    }
}

int hn_shutdown(int fd, int how) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    int r = shutdown(h->s, how) ? -last_err() : 0;
    put();
    return r;
}

int hn_close(int fd) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    hsock s = h->s;
    HSock was = *h;
    memset(h, 0, sizeof *h);
    put();
    if (!was.shared || was.tls_done) hclose(s);  // (else the TLS connection closes it when it ends)
    static int nlog;
    if (!was.stream && nlog++ < 40) {
        char to[200], from[200];
        peers_str(was.to, to, sizeof to), peers_str(was.from, from, sizeof from);
        LOG("[net] internet socket %d (UDP, port %u) closed: %d sent%s%s%s, %d received%s%s%s", fd, was.port, was.sent,
            to[0] ? " (" : "", to, to[0] ? ")" : "", was.recvd, from[0] ? " (" : "", from, from[0] ? ")" : "");
        if (was.send_errs) LOG(", %d sends failed (errno %d)", was.send_errs, was.last_send_err);
        if (was.recv_errs) LOG(", %d reads failed (errno %d)", was.recv_errs, was.last_recv_err);
        int64_t now = now_ms();
        if (was.recvd > 100 && was.opened_ms)  // (a session's socket: how long it lasted, who went quiet)
            LOG("; open %.1f s, last datagram in %.1f s ago, last out %.1f s ago", (double)(now - was.opened_ms) / 1000.0,
                (double)(now - was.last_recv_ms) / 1000.0, (double)(now - was.last_sent_ms) / 1000.0);
        LOG("\n");
    }
    return 0;
}

int hn_setsockopt(int fd, int level, int name, const void *val, uint32_t len) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    hsock s = h->s;
    int iv = len >= 4 && val ? *(const int *)val : 0;
    int r = 0, hl = -1, hn = -1;
    if (level == 0xFFFF) {
        switch (name) {
        case 0x4: hl = SOL_SOCKET, hn = SO_REUSEADDR; break;
        case 0x8: hl = SOL_SOCKET, hn = SO_KEEPALIVE; break;
        case 0x20: hl = SOL_SOCKET, hn = SO_BROADCAST; break;
        case 0x1001: hl = SOL_SOCKET, hn = SO_SNDBUF; break;
        case 0x1002: hl = SOL_SOCKET, hn = SO_RCVBUF; break;
#ifdef SO_REUSEPORT
        case 0x200: hl = SOL_SOCKET, hn = SO_REUSEPORT; break;
#else
        case 0x200: hl = SOL_SOCKET, hn = SO_REUSEADDR; break;  // (Windows: SO_REUSEADDR does both)
#endif
        case 0x1005: case 0x1006:  // SO_SNDTIMEO / SO_RCVTIMEO: {s64 seconds, s64 microseconds}, kept here
            if (len >= 16 && val) {
                const int64_t *tv = (const int64_t *)val;
                int64_t ms = tv[0] * 1000 + tv[1] / 1000;
                if (name == 0x1005) h->snd_timeout_ms = ms;
                else h->rcv_timeout_ms = ms;
            }
            break;
        case 0x80: {  // SO_LINGER {int on, int seconds}
            if (len >= 8 && val) {
                struct linger l = {(unsigned short)((const int *)val)[0], (unsigned short)((const int *)val)[1]};
                setsockopt(s, SOL_SOCKET, SO_LINGER, (const char *)&l, sizeof l);
            }
            break;
        }
        default: break;  // (the rest: the Switch's own, nothing to do here)
        }
    } else if (level == 6 && name == 1) hl = IPPROTO_TCP, hn = TCP_NODELAY;
    else if (level == 0 && name == 4) hl = IPPROTO_IP, hn = IP_TTL;
    else if (level == 0 && name == 3) hl = IPPROTO_IP, hn = IP_TOS;
    if (hl >= 0 && setsockopt(s, hl, hn, (const char *)&iv, sizeof iv)) r = -last_err();
    put();
    static int nlog;
    if (nlog++ < 24) LOG("[net] internet socket %d option %#x/%#x = %d\n", fd, level, name, iv);
    return r;
}

int hn_getsockopt(int fd, int level, int name, void *val, uint32_t *len) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    hsock s = h->s;
    put();
    if (!val || !len || *len < 4) return -X_EINVAL;
    int v = 0;
    socklen_t n = sizeof v;
    if (level == 0xFFFF && name == 0x1007) {  // SO_ERROR
        getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&v, &n);
        if (v) {
#ifdef _WIN32
            WSASetLastError(v);
#else
            errno = v;
#endif
            v = last_err();
        }
    } else if (level == 0xFFFF && (name == 0x1001 || name == 0x1002))
        getsockopt(s, SOL_SOCKET, name == 0x1001 ? SO_SNDBUF : SO_RCVBUF, (char *)&v, &n);
    else if (level == 0xFFFF && name == 0x1008) v = g_hs[fd - HN_FD_BASE].stream ? 1 : 2;  // SO_TYPE
    *(int *)val = v;
    *len = 4;
    return 0;
}

int hn_fcntl(int fd, int cmd, int arg) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    int r = 0;
    if (cmd == 3) r = h->nonblock ? 0x800 : 0;          // F_GETFL
    else if (cmd == 4) h->nonblock = (arg & 0x800) != 0;  // F_SETFL
    put();
    return r;
}

int hn_sockname(int fd, bool peer, uint32_t *ip, uint16_t *port) {
    HSock *h = get(fd);
    if (!h) return -X_EBADF;
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    memset(&a, 0, sizeof a);
    int r = (peer ? getpeername(h->s, (struct sockaddr *)&a, &n) : getsockname(h->s, (struct sockaddr *)&a, &n)) ? -last_err() : 0;
    uint16_t asked = peer ? 0 : h->asked;
    bool dgram = !h->stream;
    put();
    if (!r) sa_from_host(&a, ip, port);
    if (!r && asked && port) *port = asked;  // (the port the game asked for, not its stand-in)
    if (!r && peer && dgram && port) *port = nextendo_nat_port(ntohl(a.sin_addr.s_addr), *port);
    return r;
}

// One look at the sockets in a Switch pollfd array: their revents set, the ready count. Others (Local Wireless Play's
// virtual sockets) are left to the caller.
static int poll_once(uint8_t *fds, int n, int ms) {
    enum { MAXP = 64 };
#ifdef _WIN32
    WSAPOLLFD p[MAXP];
#else
    struct pollfd p[MAXP];
#endif
    int idx[MAXP], k = 0, ready = 0;
    for (int i = 0; i < n && k < MAXP; i++) {
        int fd;
        int16_t ev;
        memcpy(&fd, fds + i * 8, 4), memcpy(&ev, fds + i * 8 + 4, 2);
        if (!hn_is(fd)) continue;
        HSock *h = get(fd);
        if (!h) {
            int16_t nv = 0x20;  // POLLNVAL
            memcpy(fds + i * 8 + 6, &nv, 2);
            ready++;
            continue;
        }
        p[k].fd = h->s;
        put();
        short he = 0;
        if (ev & (0x1 | 0x40)) he |= HPOLL_IN;   // the Switch's POLLIN / POLLRDNORM
        if (ev & (0x4 | 0x100)) he |= HPOLL_OUT; // POLLOUT / POLLWRBAND
        p[k].events = he, p[k].revents = 0;
        idx[k++] = i;
    }
    if (!k) return ready;
#ifdef _WIN32
    int r = WSAPoll(p, (ULONG)k, ms);
#else
    int r = poll(p, (nfds_t)k, ms);
#endif
    if (r < 0) return ready;
    for (int j = 0; j < k; j++) {
        int16_t ev, rev = 0;
        memcpy(&ev, fds + idx[j] * 8 + 4, 2);
        short h = p[j].revents;
        if (h & HPOLL_IN) rev |= ev & (0x1 | 0x40);
        if (h & HPOLL_OUT) rev |= ev & (0x4 | 0x100);
        if (h & POLLERR) rev |= 0x8;
        if (h & POLLHUP) rev |= 0x10 | (ev & 0x1);  // (a closed connection reads as readable too: its 0)
        if (h & POLLNVAL) rev |= 0x20;
        memcpy(fds + idx[j] * 8 + 6, &rev, 2);
        if (rev) ready++;
    }
    return ready;
}
int hn_poll_now(uint8_t *fds, int n) { return poll_once(fds, n, 0); }
int hn_poll(uint8_t *fds, int n, int timeout_ms) {
    for (int i = 0; i < n; i++) memset(fds + i * 8 + 6, 0, 2);
    int64_t end = timeout_ms < 0 ? INT64_MAX : now_ms() + timeout_ms;
    for (;;) {
        int64_t left = end - now_ms();
        int r = poll_once(fds, n, left <= 0 ? 0 : left > 50 ? 50 : (int)left);  // (short waits: see the top)
        if (r || left <= 0) return r;
    }
}

int hn_resolve(const char *name, uint32_t *ip) {
    if (!name || !*name) return -1;
    struct in_addr a;
    if (inet_pton(AF_INET, name, &a) == 1) { *ip = ntohl(a.s_addr); return 0; }
    if (nextendo_redirect(name, ip)) return 0;
    wsa();
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, NULL, &hints, &res) || !res) return -1;
    *ip = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
    freeaddrinfo(res);
    return 0;
}

uint32_t hn_local_ip(void) {
    // the address a datagram toward the internet would leave from (no packet is sent)
    wsa();
    hsock s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == HBAD) return 0;
    struct sockaddr_in a;
    to_host(&a, 0x01010101u, 53);
    uint32_t ip = 0;
    if (!connect(s, (struct sockaddr *)&a, sizeof a)) {
        socklen_t n = sizeof a;
        if (!getsockname(s, (struct sockaddr *)&a, &n)) ip = ntohl(a.sin_addr.s_addr);
    }
    hclose(s);
    return ip;
}

// ---------------------------------------------------------------- TLS's raw I/O (nxtls.c)
intptr_t hn_share(int fd) {
    HSock *h = get(fd);
    if (!h) return -1;
    h->shared = true, h->tls_done = false;
    hsock s = h->s;
    put();
    return (intptr_t)s;
}
int hn_io_send(intptr_t hs, const void *b, size_t n, bool block, int timeout_ms) {
    hsock s = (hsock)hs;
    int hf = 0;
#ifdef MSG_NOSIGNAL
    hf |= MSG_NOSIGNAL;
#endif
    int64_t end = timeout_ms < 0 ? INT64_MAX : now_ms() + timeout_ms;
    for (;;) {
        int r = (int)send(s, (const char *)b, (int)n, hf);
        if (r >= 0) return r;
        int e = last_err();
        if (e != X_EAGAIN || !block) return -e;
        if (now_ms() >= end) return -X_ETIMEDOUT;
        wait_io(s, true, 50);
    }
}
int hn_io_recv(intptr_t hs, void *b, size_t n, bool block, int timeout_ms) {
    hsock s = (hsock)hs;
    int64_t end = timeout_ms < 0 ? INT64_MAX : now_ms() + timeout_ms;
    for (;;) {
        int r = (int)recv(s, (char *)b, (int)n, 0);
        if (r >= 0) return r;
        int e = last_err();
        if (e != X_EAGAIN || !block) return -e;
        if (now_ms() >= end) return -X_ETIMEDOUT;
        wait_io(s, false, 50);
    }
}
void hn_io_close(intptr_t hs) {
    pthread_mutex_lock(&g_hl);
    for (int i = 0; i < HN_MAX; i++)
        if (g_hs[i].used && g_hs[i].shared && !g_hs[i].tls_done && g_hs[i].s == (hsock)hs) {
            g_hs[i].tls_done = true;  // (the game's descriptor still has it: its close closes it)
            pthread_mutex_unlock(&g_hl);
            return;
        }
    pthread_mutex_unlock(&g_hl);
    hclose((hsock)hs);
}
uint32_t hn_io_peer(intptr_t hs) {
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    memset(&a, 0, sizeof a);
    return getpeername((hsock)hs, (struct sockaddr *)&a, &n) ? 0 : ntohl(a.sin_addr.s_addr);
}

RT_ON_RESET(hostnet_reset) {
    pthread_mutex_lock(&g_hl);
    for (int i = 0; i < HN_MAX; i++)
        if (g_hs[i].used) hclose(g_hs[i].s);
    memset(g_hs, 0, sizeof g_hs);
    pthread_mutex_unlock(&g_hl);
}
