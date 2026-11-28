// Online co-op hosts: the home router opens the hosting port by itself (UPnP, the Internet Gateway Device protocol
// most home routers speak), so friends can reach the host's copy without port forwarding by hand.
//
// While this copy hosts a room (runtime/hle/netplay.c), a thread of its own finds the router (SSDP on the local
// network), reads its description, and asks its WAN connection service to forward the port (TCP and UDP) to this PC
// for an hour, renewed every half hour while hosting; when the room closes (or the program exits) it asks the router to
// remove them. A crash leaves them for at most the hour. The router's own internet address is asked too: it's the
// address friends join (the menu's "Copy my address", to the clipboard only - never shown, never logged).
// Settings > Gameplay > Online co-op: "Open the port on the router" (net_upnp) turns it off.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#endif
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../platform.h"
#include "../settings.h"

#define LEASE_S 3600   // each mapping's lifetime on the router
#define RENEW_S 1800   // renewed this often while hosting
#define RETRY_S 300    // after a failure, the next try

enum { UP_OFF, UP_LOOKING, UP_OPEN, UP_NO_ROUTER, UP_REFUSED, UP_SHARED };

typedef struct { char host[64]; int port; char path[384]; } Url;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;  // everything in U
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static struct {
    bool thread_on, want;
    int port;                  // the port wanted open (want)
    int mapped;                // the port open on the router now (0: none)
    int state;
    char why[96];              // UP_REFUSED: the router's reason
    char ext[16];              // the router's internet address ("" unknown)
    uint64_t next_s;           // the next renewal / retry (seconds, plat_now_ns)
    // the router, once found
    bool found;
    Url ctl;
    char service[128];
    char local_ip[16];
} U;

static uint64_t now_s(void) { return plat_now_ns() / 1000000000ull; }
static int g_wait_ms = 3000;  // each request's patience (shorter at exit)

// ---------------------------------------------------------------- small HTTP over a socket of its own
static void sock_timeouts(sock_t s, int ms) {
#ifdef _WIN32
    DWORD t = (DWORD)ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof t);
#else
    struct timeval t = {ms / 1000, (ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
#endif
}

// connect() within ms (a router gone quiet mustn't hold things up for the system's 20 s), then blocking again
static bool connect_within(sock_t s, const struct sockaddr_in *a, int ms) {
#ifdef _WIN32
    u_long on = 1, off = 0;
    ioctlsocket(s, FIONBIO, &on);
    connect(s, (const struct sockaddr *)a, sizeof *a);
    fd_set ws, es;
    FD_ZERO(&ws);
    FD_ZERO(&es);
    FD_SET(s, &ws);
    FD_SET(s, &es);
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    bool ok = select(0, NULL, &ws, &es, &tv) > 0 && FD_ISSET(s, &ws);
    ioctlsocket(s, FIONBIO, &off);
#else
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    bool ok = connect(s, (const struct sockaddr *)a, sizeof *a) == 0;
    if (!ok) {
        struct pollfd pf = {s, POLLOUT, 0};
        int err = 0;
        socklen_t el = sizeof err;
        ok = poll(&pf, 1, ms) > 0 && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0;
    }
    fcntl(s, F_SETFL, fl);
#endif
    return ok;
}

static bool parse_url(const char *s, Url *u) {
    memset(u, 0, sizeof *u);
    if (strncmp(s, "http://", 7)) return false;
    s += 7;
    size_t h = strcspn(s, ":/");
    if (!h || h >= sizeof u->host) return false;
    memcpy(u->host, s, h);
    s += h;
    u->port = 80;
    if (*s == ':') u->port = atoi(++s), s += strspn(s, "0123456789");
    snprintf(u->path, sizeof u->path, "%s", *s == '/' ? s : "/");
    return u->port > 0 && u->port < 65536;
}

static bool resolve(const char *host, int port, struct sockaddr_in *a) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET, hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return false;
    memcpy(a, res->ai_addr, sizeof *a);
    freeaddrinfo(res);
    a->sin_port = htons((uint16_t)port);
    return true;
}

// One request; the response (headers and body) into out. The HTTP status, or -1.
static int http(const Url *u, const char *method, const char *extra, const char *body, char *out, int cap) {
    struct sockaddr_in a;
    if (!resolve(u->host, u->port, &a)) return -1;
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == BAD_SOCK) return -1;
    sock_timeouts(s, g_wait_ms);
    if (!connect_within(s, &a, g_wait_ms)) { sock_close(s); return -1; }
    int bl = body ? (int)strlen(body) : 0;
    char req[4096];
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\nContent-Length: %d\r\n%s\r\n",
                     method, u->path, u->host, u->port, bl, extra ? extra : "");
    if (n <= 0 || n >= (int)sizeof req || send(s, req, n, 0) != n || (bl && send(s, body, bl, 0) != bl)) {
        sock_close(s);
        return -1;
    }
    int got = 0;
    for (;;) {
        int k = (int)recv(s, out + got, cap - 1 - got, 0);
        if (k <= 0) break;
        got += k;
        if (got >= cap - 1) break;
    }
    sock_close(s);
    out[got] = 0;
    int status = -1;
    if (got > 12 && !strncmp(out, "HTTP/1.", 7)) status = atoi(out + 9);
    return status;
}

// The text between <tag> and </tag> (any namespace prefix) in s, into out; false if absent
static bool xml_get(const char *s, const char *tag, char *out, size_t n) {
    char open[64];
    snprintf(open, sizeof open, "%s>", tag);
    for (const char *p = strstr(s, open); p; p = strstr(p + 1, open)) {
        if (p == s || (p[-1] != '<' && p[-1] != ':')) continue;
        const char *lt = p - 1;
        while (lt > s && *lt != '<') lt--;
        if (*lt != '<' || lt[1] == '/') continue;
        const char *v = p + strlen(open), *e = strchr(v, '<');
        if (!e) return false;
        size_t l = (size_t)(e - v);
        while (l && isspace((unsigned char)*v)) v++, l--;
        while (l && isspace((unsigned char)v[l - 1])) l--;
        if (l >= n) l = n - 1;
        memcpy(out, v, l), out[l] = 0;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- finding the router
// The router's WAN connection service from its description at `loc` (into U.ctl / U.service)
static bool read_description(const char *loc) {
    Url d;
    if (!parse_url(loc, &d)) return false;
    static char buf[65536];
    if (http(&d, "GET", NULL, NULL, buf, sizeof buf) != 200) return false;
    char base[256] = "";
    xml_get(buf, "URLBase", base, sizeof base);
    for (int pass = 0; pass < 2; pass++) {  // (WANIPConnection first, then WANPPPConnection)
        const char *want = pass ? "WANPPPConnection:" : "WANIPConnection:";
        for (const char *sv = strstr(buf, "<service>"); sv; sv = strstr(sv + 1, "<service>")) {
            const char *end = strstr(sv, "</service>");
            if (!end) break;
            char block[2048];
            size_t l = (size_t)(end - sv) < sizeof block - 1 ? (size_t)(end - sv) : sizeof block - 1;
            memcpy(block, sv, l), block[l] = 0;
            char type[128], ctl[384];
            if (!xml_get(block, "serviceType", type, sizeof type) || !strstr(type, want)) continue;
            if (!xml_get(block, "controlURL", ctl, sizeof ctl)) continue;
            Url c;
            if (!strncmp(ctl, "http://", 7)) {
                if (!parse_url(ctl, &c)) continue;
            } else {
                if (!parse_url(base[0] ? base : loc, &c)) continue;
                if (ctl[0] == '/') snprintf(c.path, sizeof c.path, "%s", ctl);
                else {  // (relative to the description's folder)
                    char *slash = strrchr(c.path, '/');
                    if (slash) slash[1] = 0;
                    size_t pl = strlen(c.path);
                    snprintf(c.path + pl, sizeof c.path - pl, "%s", ctl);
                }
            }
            U.ctl = c;
            snprintf(U.service, sizeof U.service, "%s", type);
            return true;
        }
    }
    return false;
}

// This PC's IPv4 addresses (not loopback or link-local): the search goes out of each adapter - out of the default one
// only, it went into a VPN's tunnel (NordVPN's NordLynx holds the default route) and the router never heard it
static int local_addrs(struct in_addr *out, int max) {
    int n = 0;
#ifdef _WIN32
    char name[256];
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    if (gethostname(name, sizeof name) != 0 || getaddrinfo(name, NULL, &hints, &res) != 0) return 0;
    for (struct addrinfo *a = res; a && n < max; a = a->ai_next) {
        struct in_addr ad = ((struct sockaddr_in *)a->ai_addr)->sin_addr;
        uint32_t h = ntohl(ad.s_addr);
        if ((h >> 24) != 127 && (h >> 16) != 0xA9FE) out[n++] = ad;
    }
    freeaddrinfo(res);
#else
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) != 0) return 0;
    for (struct ifaddrs *i = ifs; i && n < max; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
            continue;
        struct in_addr ad = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        if ((ntohl(ad.s_addr) >> 16) != 0xA9FE) out[n++] = ad;
    }
    freeifaddrs(ifs);
#endif
    return n;
}

// SSDP: ask the local network for an Internet Gateway Device; the first one with a WAN connection service
static bool discover(void) {
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCK) return false;
    sock_timeouts(s, 250);
    struct in_addr ifs[16];
    int nif = local_addrs(ifs, 16);
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET, to.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &to.sin_addr);
    static const char *const st[] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                                     "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
                                     "urn:schemas-upnp-org:service:WANIPConnection:1"};
    char locs[4][384];
    int nloc = 0;
    uint64_t end = plat_now_ns() + 2500000000ull, resend = 0;
    int sends = 0;
    while (plat_now_ns() < end && nloc < 4) {
        if (sends < 2 && plat_now_ns() >= resend) {  // (twice: a lost multicast is common on Wi-Fi)
            for (int f = 0; f < (nif ? nif : 1); f++) {
                if (nif) setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char *)&ifs[f], sizeof ifs[f]);
                for (int i = 0; i < 3; i++) {
                    char m[256];
                    int n = snprintf(m, sizeof m, "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                                     "MAN: \"ssdp:discover\"\r\nMX: 2\r\nST: %s\r\n\r\n", st[i]);
                    sendto(s, m, n, 0, (struct sockaddr *)&to, sizeof to);
                }
            }
            sends++, resend = plat_now_ns() + 800000000ull;
        }
        char r[2048];
        int k = (int)recv(s, r, sizeof r - 1, 0);
        if (k <= 0) continue;
        r[k] = 0;
        for (char *p = r; *p; p++) *p = (char)(*p == '\r' ? '\n' : *p);
        const char *l = NULL;
        for (char *p = r; *p; p++)
            if ((p == r || p[-1] == '\n') && !strncasecmp(p, "location:", 9)) { l = p + 9; break; }
        if (!l) continue;
        l += strspn(l, " \t");
        char loc[384];
        size_t ll = strcspn(l, "\n");
        if (ll >= sizeof loc) continue;
        memcpy(loc, l, ll), loc[ll] = 0;
        bool dup = false;
        for (int i = 0; i < nloc; i++) dup |= !strcmp(locs[i], loc);
        if (!dup) memcpy(locs[nloc++], loc, sizeof loc);
        if (nloc == 1) end = plat_now_ns() + 400000000ull < end ? plat_now_ns() + 400000000ull : end;  // (others soon)
    }
    sock_close(s);
    for (int i = 0; i < nloc; i++)
        if (read_description(locs[i])) return true;
    return false;
}

// This PC's address on the router's network: the one a packet to the router leaves from
static bool local_ip(char *out) {
    struct sockaddr_in a;
    if (!resolve(U.ctl.host, U.ctl.port, &a)) return false;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BAD_SOCK) return false;
    bool ok = false;
    struct sockaddr_in me;
    socklen_t ml = sizeof me;
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&me, &ml) == 0)
        ok = inet_ntop(AF_INET, &me.sin_addr, out, 16) != NULL;
    sock_close(s);
    return ok;
}

// ---------------------------------------------------------------- the router's WAN connection service
// A SOAP action: the HTTP status; the response in out; the UPnP error code (or 0) in *err
static int soap(const char *action, const char *args, char *out, int cap, int *err) {
    char body[2048], extra[256];
    snprintf(body, sizeof body,
             "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s>"
             "</s:Body></s:Envelope>\r\n", action, U.service, args, action);
    snprintf(extra, sizeof extra, "SOAPAction: \"%s#%s\"\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n", U.service, action);
    int st = http(&U.ctl, "POST", extra, body, out, cap);
    char code[16] = "";
    *err = st != 200 && xml_get(out, "errorCode", code, sizeof code) ? atoi(code) : 0;
    return st;
}

static int add_mapping(int port, const char *proto, int lease, int *err) {
    char args[768], out[8192];
    snprintf(args, sizeof args,
             "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>%s</NewProtocol>"
             "<NewInternalPort>%d</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
             "<NewPortMappingDescription>3DWorldRecomp online co-op</NewPortMappingDescription>"
             "<NewLeaseDuration>%d</NewLeaseDuration>", port, proto, port, U.local_ip, lease);
    int st = soap("AddPortMapping", args, out, sizeof out, err);
    if (st != 200 && *err == 725 && lease)  // (OnlyPermanentLeasesSupported: no lifetime, then)
        return add_mapping(port, proto, 0, err);
    return st;
}

static void delete_mapping(int port, const char *proto) {
    char args[256], out[4096];
    int err;
    snprintf(args, sizeof args, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%d</NewExternalPort><NewProtocol>%s</NewProtocol>",
             port, proto);
    soap("DeletePortMapping", args, out, sizeof out, &err);
}

static bool private_addr(const char *ip) {
    unsigned a, b;
    if (sscanf(ip, "%u.%u", &a, &b) != 2) return true;
    return a == 10 || a == 0 || a == 127 || (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168) ||
           (a == 100 && b >= 64 && b < 128) || (a == 169 && b == 254);
}

static const char *err_text(int st, int err) {
    switch (err) {
    case 718: return "the port is already forwarded to another device";
    case 606: case 401: return "UPnP port changes are turned off in the router's settings";
    case 501: return "the router failed the request";
    case 724: case 727: return "the router wants the same outside and inside port";
    default: return st < 0 ? "no answer" : "refused";
    }
}

// (both under g_mu released: the network calls take time)
static void open_port(int port) {
    uint64_t t0 = plat_now_ns();
    if (!U.found) {
        pthread_mutex_lock(&g_mu);
        U.state = UP_LOOKING;
        pthread_mutex_unlock(&g_mu);
        bool f = discover() && local_ip(U.local_ip);
        pthread_mutex_lock(&g_mu);
        U.found = f;
        if (!f) {
            U.state = UP_NO_ROUTER, U.next_s = now_s() + RETRY_S;
            pthread_mutex_unlock(&g_mu);
            LOG("[net] router (UPnP): no router answered (%d ms) - forward port %d (TCP and UDP) to this PC by hand, "
                "or play on one home network\n", (int)((plat_now_ns() - t0) / 1000000), port);
            return;
        }
        pthread_mutex_unlock(&g_mu);
    }
    int e1 = 0, e2 = 0;
    int s1 = add_mapping(port, "TCP", LEASE_S, &e1);
    int s2 = s1 == 200 ? add_mapping(port, "UDP", LEASE_S, &e2) : -1;
    char ext[16] = "", out[4096];
    int e3;
    if (s1 == 200 && s2 == 200 && soap("GetExternalIPAddress", "", out, sizeof out, &e3) == 200)
        xml_get(out, "NewExternalIPAddress", ext, sizeof ext);
    pthread_mutex_lock(&g_mu);
    bool was = U.mapped == port;
    if (s1 == 200 && s2 == 200) {
        U.mapped = port, U.next_s = now_s() + RENEW_S;
        snprintf(U.ext, sizeof U.ext, "%s", ext);
        U.state = ext[0] && private_addr(ext) ? UP_SHARED : UP_OPEN;
    } else {
        if (s1 == 200) delete_mapping(port, "TCP");
        U.found = s1 >= 0;  // (no answer at all: look for the router again next time)
        U.state = UP_REFUSED, U.next_s = now_s() + RETRY_S;
        snprintf(U.why, sizeof U.why, "%s", err_text(s1 != 200 ? s1 : s2, s1 != 200 ? e1 : e2));
    }
    int state = U.state;
    pthread_mutex_unlock(&g_mu);
    int ms = (int)((plat_now_ns() - t0) / 1000000);
    if (state == UP_REFUSED)
        LOG("[net] router (UPnP): it didn't open port %d: %s (HTTP %d, error %d; %d ms) - forward it by hand\n", port,
            U.why, s1 != 200 ? s1 : s2, s1 != 200 ? e1 : e2, ms);
    else if (!was) {
        LOG("[net] router (UPnP): port %d opened to this PC for TCP and UDP (%d ms), renewed while hosting\n", port, ms);
        if (state == UP_SHARED)
            LOG("[net] router (UPnP): but the router's own internet address is a shared one (carrier-grade NAT or a "
                "second router): friends outside can't reach it - one of them hosts instead\n");
    }
}

static void close_port(int port) {
    delete_mapping(port, "TCP");
    delete_mapping(port, "UDP");
    LOG("[net] router (UPnP): port %d closed again\n", port);
}

static void *upnp_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        // (next_s: the renewal, or after a failure the next try; upnp_host sets it to now for a new room)
        if (U.want && now_s() >= U.next_s) {
            int port = U.port, old = U.mapped;
            pthread_mutex_unlock(&g_mu);
            if (old && old != port) close_port(old);
            if (old && old != port) {
                pthread_mutex_lock(&g_mu);
                U.mapped = 0;
                pthread_mutex_unlock(&g_mu);
            }
            open_port(port);
            pthread_mutex_lock(&g_mu);
            continue;
        }
        if (!U.want && U.mapped) {
            int port = U.mapped;
            U.mapped = 0, U.state = UP_OFF, U.ext[0] = 0;
            pthread_mutex_unlock(&g_mu);
            close_port(port);
            pthread_mutex_lock(&g_mu);
            continue;
        }
        if (!U.want && U.state != UP_OFF) U.state = UP_OFF;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;
        pthread_cond_timedwait(&g_cv, &g_mu, &ts);
    }
    return NULL;
}

// (at exit: the mapping off the router, if there is one - a short wait at most)
static void upnp_atexit(void) {
    pthread_mutex_lock(&g_mu);
    int port = U.mapped;
    U.mapped = 0, U.want = false;
    pthread_mutex_unlock(&g_mu);
    if (port) g_wait_ms = 800, close_port(port);
}

// netplay.c: hosting on `port` (open it on the router) or not (0: close it)
void upnp_host(int port) {
    pthread_mutex_lock(&g_mu);
    if (port && !g_settings.net_upnp) port = 0;
    U.want = port != 0;
    if (port && U.mapped != port) U.next_s = 0;  // (a new room: a try now, even after an earlier failure)
    if (port) U.port = port;
    if (U.want && !U.thread_on) {
        U.thread_on = true;
        atexit(upnp_atexit);
        pthread_t t;
        pthread_create(&t, NULL, upnp_thread, NULL);
        pthread_detach(t);
    }
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

// For the menu: the router's part, one line (empty: nothing to say); the address friends join, if known ("" if not)
void upnp_status(char *line, size_t n, char *addr, size_t an) {
    pthread_mutex_lock(&g_mu);
    line[0] = 0, addr[0] = 0;
    switch (U.want ? U.state : UP_OFF) {
    case UP_LOOKING: snprintf(line, n, "looking for the router to open port %d", U.port); break;
    case UP_OPEN: snprintf(line, n, "the router forwards port %d here (UPnP)", U.mapped); break;
    case UP_SHARED:
        snprintf(line, n, "the router forwards port %d here, but its internet address is shared by your provider: "
                 "friends can't reach you - one of them hosts", U.mapped);
        break;
    case UP_NO_ROUTER: snprintf(line, n, "no router answered UPnP: forward port %d (TCP and UDP) by hand", U.port); break;
    case UP_REFUSED: snprintf(line, n, "the router didn't open port %d (%s): forward it by hand", U.port, U.why); break;
    }
    if (U.want && U.state == UP_OPEN && U.ext[0]) snprintf(addr, an, "%s:%d", U.ext, U.mapped);
    pthread_mutex_unlock(&g_mu);
}
