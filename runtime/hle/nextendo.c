// Online Play through Nextendo Network: the player's account (runtime/hle/nextendo.h has the whole picture).
//
// Sign-in: OAuth 2.0 with PKCE, as Nextendo's developer pages describe for desktop and mobile emulators - the system
// browser opens nextendo.network's page (the password never reaches the port), which comes back to a listener on
// http://127.0.0.1:<any free port>/callback with a one-time code; that code and the PKCE verifier give an access
// token, and the access token the account's game token (GET /api/nex-token: "nx2.<payload>.<signature>", which the
// game servers check). The tokens stay in <data root>/nextendo_account.json - never in the log, never shared.
//
// The game's side (its imports, all through here): its network service account is available and its id is the
// account's (nn::account::IsNetworkServiceAccountAvailable, EnsureNetworkServiceAccountAvailable,
// GetNetworkServiceAccountId); its id token (EnsureNetworkServiceAccountIdTokenCacheAsync + AsyncContext,
// LoadNetworkServiceAccountIdTokenCache) is a JWT whose "nnex" claim is the game token and "tv" the game's version -
// the game hands it to the NEX login unread, and the server takes the account from the game token. The SDK's own
// versions of these would ask its account and network services, which aren't here. nn::nsd::ResolveEx fills in the
// server environment ("lp1"), and the names it makes resolve to Nextendo's server (nextendo_redirect).
//
// LARECOMP_NX_CLIENT_ID=<id>: the OAuth application's id (else the one this build was made with: NEXTENDO_CLIENT_ID);
// LARECOMP_NX_SERVER / LARECOMP_NX_NAT=<IPv4>: Nextendo's server and its second NAT-check address;
// LARECOMP_NX_API=<https://...nextendo.network>: the account API (only *.nextendo.network: tokens go there);
// LARECOMP_NX_FAKE=1 (development): online without an account - a made-up game token, refused at the login, to test
// everything up to it.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET lsock;
#define LBAD INVALID_SOCKET
#define lclose closesocket
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int lsock;
#define LBAD (-1)
#define lclose close
#endif
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "../gamever.h"
#include "../hle.h"
#include "../kernel.h"
#include "../paths.h"
#include "../settings.h"
#include "nextendo.h"

#ifndef NEXTENDO_CLIENT_ID
// The port's own OAuth application at nextendo.network/developers ("3DNewWorld", a public PKCE client: no secret - its
// id is meant to ship in the program). Scopes granted to it: identity, friends, presence, game.matchmaking.
#define NEXTENDO_CLIENT_ID "nxc_n1nfAUt0-vPz"
#endif
// The phone sign-in's application ("3DNewWorld (phone sign-in)", public PKCE, same scopes): Nextendo won't let one
// application have both 127.0.0.1 return addresses (the browser sign-in) and a web one (the phone sign-in's helper)
#define NEXTENDO_PHONE_CLIENT_ID "nxc_Ar7bd7YXMbso"
#define NX_SCOPES "identity friends presence game.matchmaking"
#define NX_TITLE "010028600ebda000"

// Results of the account module (124): the network service account isn't available / its token couldn't be had
#define ACC_RES(d) (124u | ((uint32_t)(d) << 9))
enum { ACC_NSA_UNAVAILABLE = 280, ACC_TOKEN_FAILED = 3000 };

typedef struct {
    char access[1024], refresh[512], nex[512], name[64], client[64];  // (client: the application the tokens are for)
    int64_t access_exp, nex_exp;
    uint64_t pid, nsa;
} Acct;
static Acct g_acct;
static pthread_mutex_t g_al = PTHREAD_MUTEX_INITIALIZER;  // g_acct, g_status
static char g_status[160];
static atomic_int g_busy, g_cancel;
static atomic_llong g_activity_ms;
static bool g_loaded;

static int64_t now_s(void) { return (int64_t)time(NULL); }
static int64_t mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

bool nextendo_built(void) {
#ifdef NET_TLS
    return true;
#else
    return false;
#endif
}
static const char *client_id(void) {
    const char *e = getenv("LARECOMP_NX_CLIENT_ID");
    return e && *e ? e : NEXTENDO_CLIENT_ID;
}
bool nextendo_has_client_id(void) { return nextendo_built() && client_id()[0]; }
static const char *phone_client_id(void) {
    const char *e = getenv("LARECOMP_NX_PHONE_CLIENT_ID");
    return e && *e ? e : NEXTENDO_PHONE_CLIENT_ID;
}
// The application the signed-in account's tokens are for (a sign-in from before 2026-12-05 has none saved: the
// browser one's), into out
static void acct_client(char *out, size_t n) {
    pthread_mutex_lock(&g_al);
    snprintf(out, n, "%s", g_acct.client[0] ? g_acct.client : client_id());
    pthread_mutex_unlock(&g_al);
}
static bool fake(void) { return ENV("LARECOMP_NX_FAKE") != NULL; }
static const char *api(void) {
    const char *e = getenv("LARECOMP_NX_API");
    if (e && !strncmp(e, "https://", 8)) {  // (only Nextendo's own hosts: every request carries the account's token)
        const char *h = e + 8;
        size_t n = strcspn(h, "/:");
        if ((n == 16 && !strncasecmp(h, "nextendo.network", 16)) || (n > 17 && !strncasecmp(h + n - 17, ".nextendo.network", 17)))
            return e;
    }
    return "https://nextendo.network";
}

// ---------------------------------------------------------------- JSON (the API's flat answers)
// The value of "key" (the first at any depth) as text: a string unescaped, or a number / literal as written
static bool json_get(const char *js, const char *key, char *out, size_t n) {
    if (!js) return false;
    char pat[80];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    for (const char *p = strstr(js, pat); p; p = strstr(p + 1, pat)) {
        const char *q = p + strlen(pat);
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != ':') continue;
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        size_t k = 0;
        if (*q == '"') {
            for (q++; *q && *q != '"' && k + 1 < n; q++) {
                if (*q == '\\' && q[1]) {
                    q++;
                    if (*q == 'u') {  // (\uXXXX: not in the values read here; a '?' for it)
                        out[k++] = '?';
                        for (int i = 0; i < 4 && q[1]; i++) q++;
                    } else out[k++] = *q == 'n' ? '\n' : *q == 't' ? '\t' : *q;
                } else out[k++] = *q;
            }
        } else {
            while (*q && *q != ',' && *q != '}' && *q != ']' && *q != ' ' && *q != '\r' && *q != '\n' && k + 1 < n) out[k++] = *q++;
        }
        out[k] = 0;
        return k > 0 && strcmp(out, "null");
    }
    return false;
}
// A string for a JSON value (quotes, backslashes and control characters escaped)
static void json_esc(const char *s, char *out, size_t n) {
    size_t k = 0;
    for (; *s && k + 7 < n; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') out[k++] = '\\', out[k++] = (char)ch;
        else if (ch < 0x20) k += (size_t)snprintf(out + k, n - k, "\\u%04x", ch);
        else out[k++] = (char)ch;
    }
    out[k] = 0;
}

// ---------------------------------------------------------------- the account file
static void acct_path(char *out, size_t n) { snprintf(out, n, "%s/nextendo_account.json", rt_data_root()); }
// The game token's expiry: its payload is base64url("pid.username.expiry")
static int64_t nex_expiry(const char *tok) {
    if (strncmp(tok, "nx2.", 4)) return 0;
    const char *p = tok + 4, *dot = strchr(p, '.');
    if (!dot) return 0;
    char raw[256];
    size_t k = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *q = p; q < dot && k + 1 < sizeof raw; q++) {
        int v = *q >= 'A' && *q <= 'Z' ? *q - 'A' : *q >= 'a' && *q <= 'z' ? *q - 'a' + 26 : *q >= '0' && *q <= '9' ? *q - '0' + 52
              : *q == '-' ? 62 : *q == '_' ? 63 : -1;
        if (v < 0) return 0;
        acc = (acc << 6) | (uint32_t)v, bits += 6;
        if (bits >= 8) raw[k++] = (char)((acc >> (bits - 8)) & 0xFF), bits -= 8;
    }
    raw[k] = 0;
    const char *last = strrchr(raw, '.');
    return last ? atoll(last + 1) : 0;
}
static void acct_save_locked(void) {
    char path[1200], tmp[1210];
    acct_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!g_acct.nex[0] && !g_acct.refresh[0] && !g_acct.access[0]) { remove(path); return; }
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    char name[140], client[140];
    json_esc(g_acct.name, name, sizeof name), json_esc(g_acct.client, client, sizeof client);
    fprintf(f, "{\n  \"note\": \"Your Nextendo Network sign-in on this computer. Keep it private: don't share or upload it.\",\n"
               "  \"access_token\": \"%s\",\n  \"access_exp\": %lld,\n  \"refresh_token\": \"%s\",\n  \"nex_token\": \"%s\",\n"
               "  \"nex_exp\": %lld,\n  \"pid\": %llu,\n  \"nsa\": %llu,\n  \"username\": \"%s\",\n  \"client_id\": \"%s\"\n}\n",
            g_acct.access, (long long)g_acct.access_exp, g_acct.refresh, g_acct.nex, (long long)g_acct.nex_exp,
            (unsigned long long)g_acct.pid, (unsigned long long)g_acct.nsa, name, client);
    fclose(f);
    remove(path);
    rename(tmp, path);
}
static void acct_load(void) {
    pthread_mutex_lock(&g_al);
    if (!g_loaded) {
        g_loaded = true;
        char path[1200], v[1100];
        acct_path(path, sizeof path);
        FILE *f = fopen(path, "rb");
        if (f) {
            char *js = calloc(1, 16384);
            if (js) {
                fread(js, 1, 16383, f);
                if (json_get(js, "access_token", v, sizeof v)) snprintf(g_acct.access, sizeof g_acct.access, "%s", v);
                if (json_get(js, "refresh_token", v, sizeof v)) snprintf(g_acct.refresh, sizeof g_acct.refresh, "%s", v);
                if (json_get(js, "nex_token", v, sizeof v)) snprintf(g_acct.nex, sizeof g_acct.nex, "%s", v);
                if (json_get(js, "username", v, sizeof v)) snprintf(g_acct.name, sizeof g_acct.name, "%s", v);
                if (json_get(js, "client_id", v, sizeof v)) snprintf(g_acct.client, sizeof g_acct.client, "%s", v);
                if (json_get(js, "access_exp", v, sizeof v)) g_acct.access_exp = atoll(v);
                if (json_get(js, "nex_exp", v, sizeof v)) g_acct.nex_exp = atoll(v);
                if (json_get(js, "pid", v, sizeof v)) g_acct.pid = strtoull(v, NULL, 10);
                if (json_get(js, "nsa", v, sizeof v)) g_acct.nsa = strtoull(v, NULL, 10);
                free(js);
            }
            fclose(f);
            if (!g_acct.nex_exp && g_acct.nex[0]) g_acct.nex_exp = nex_expiry(g_acct.nex);
            LOG("[nextendo] %s\n", g_acct.nex[0] || g_acct.refresh[0] ? "a Nextendo account is signed in on this computer"
                                                                       : "no Nextendo account signed in");
        }
    }
    pthread_mutex_unlock(&g_al);
}

static void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&g_al);
    vsnprintf(g_status, sizeof g_status, fmt, ap);
    pthread_mutex_unlock(&g_al);
    va_end(ap);
}

bool nextendo_signed_in(void) {
    if (!nextendo_built()) return false;
    acct_load();
    pthread_mutex_lock(&g_al);
    bool s = g_acct.nex[0] || g_acct.refresh[0];
    pthread_mutex_unlock(&g_al);
    return s;
}
bool nextendo_online(void) { return nextendo_built() && g_settings.nextendo && (fake() || nextendo_signed_in()); }
bool nextendo_busy(void) { return atomic_load(&g_busy) != 0; }
static void presence_start(void);
void nextendo_activity(void) {
    atomic_store(&g_activity_ms, mono_ms());
    presence_start();
}

void nextendo_status(char *out, size_t n) {
    if (!nextendo_built()) { snprintf(out, n, "Not in this build"); return; }
    if (!nextendo_has_client_id() && !nextendo_signed_in()) { snprintf(out, n, "This build has no Nextendo application id yet"); return; }
    acct_load();
    pthread_mutex_lock(&g_al);
    if (g_status[0]) snprintf(out, n, "%s", g_status);
    else if (g_acct.nex[0] || g_acct.refresh[0]) snprintf(out, n, "Signed in%s%s", g_acct.name[0] ? " as " : "", g_acct.name);
    else snprintf(out, n, "Not signed in");
    pthread_mutex_unlock(&g_al);
}

// ---------------------------------------------------------------- the account API
// (cid: the application the call is for - the sign-in's, or the account's; NULL: the account's)
static char *api_call(const char *cid, const char *method, const char *path, const char *bearer, const char *form, int *status) {
    char url[512], hdr[1700], acid[64];
    snprintf(url, sizeof url, "%s%s", api(), path);
    if (!cid) acct_client(acid, sizeof acid), cid = acid;
    int k = snprintf(hdr, sizeof hdr, "X-Nextendo-Client-Id: %s\r\n", cid);
    if (bearer && *bearer) k += snprintf(hdr + k, sizeof hdr - (size_t)k, "Authorization: Bearer %s\r\n", bearer);
    if (form) snprintf(hdr + k, sizeof hdr - (size_t)k, "Content-Type: %s\r\n",
                       form[0] == '{' ? "application/json" : "application/x-www-form-urlencoded");
    char *body = NULL;
    *status = nx_https(method, url, hdr, form, form ? strlen(form) : 0, &body, NULL);
    return body;
}
// The token endpoint: Nextendo's pages give /oauth/token, its server /api/oauth/token - the second if the first isn't there
static char *token_call(const char *cid, const char *form, int *status) {
    char *b = api_call(cid, "POST", "/oauth/token", NULL, form, status);
    if (*status == 404 || *status == 405) { free(b); b = api_call(cid, "POST", "/api/oauth/token", NULL, form, status); }
    return b;
}
static void url_enc(const char *s, char *out, size_t n) {
    size_t k = 0;
    for (; *s && k + 4 < n; s++) {
        unsigned char ch = (unsigned char)*s;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || strchr("-._~", ch)) out[k++] = (char)ch;
        else k += (size_t)snprintf(out + k, n - k, "%%%02X", ch);
    }
    out[k] = 0;
}
// An access token's answer into the account (locked)
static void take_tokens_locked(const char *js) {
    char v[1100];
    if (json_get(js, "access_token", v, sizeof v)) snprintf(g_acct.access, sizeof g_acct.access, "%s", v);
    g_acct.access_exp = now_s() + (json_get(js, "expires_in", v, sizeof v) ? atoll(v) : 3600);
    if (json_get(js, "refresh_token", v, sizeof v)) snprintf(g_acct.refresh, sizeof g_acct.refresh, "%s", v);
    if (json_get(js, "nex_token", v, sizeof v)) {  // (some applications get the game token right away)
        snprintf(g_acct.nex, sizeof g_acct.nex, "%s", v);
        g_acct.nex_exp = nex_expiry(v);
    }
}
// The game token from the access token (GET /api/nex-token), and who the account is; false: none
static bool fetch_nex_token(void) {
    pthread_mutex_lock(&g_al);
    char access[1024];
    snprintf(access, sizeof access, "%s", g_acct.access);
    pthread_mutex_unlock(&g_al);
    if (!access[0]) return false;
    int st;
    char *js = api_call(NULL, "GET", "/api/nex-token", access, NULL, &st);
    char v[600];
    bool ok = st == 200 && json_get(js, "nex_token", v, sizeof v);
    if (ok) {
        pthread_mutex_lock(&g_al);
        snprintf(g_acct.nex, sizeof g_acct.nex, "%s", v);
        g_acct.nex_exp = nex_expiry(v);
        if (json_get(js, "pid", v, sizeof v)) g_acct.pid = strtoull(v, NULL, 10);
        if (json_get(js, "username", v, sizeof v)) snprintf(g_acct.name, sizeof g_acct.name, "%s", v);
        acct_save_locked();
        pthread_mutex_unlock(&g_al);
    } else LOG("[nextendo] the game token wasn't given (HTTP %d)\n", st);
    free(js);
    return ok;
}
static bool refresh_access(void) {
    pthread_mutex_lock(&g_al);
    char rt[512];
    snprintf(rt, sizeof rt, "%s", g_acct.refresh);
    pthread_mutex_unlock(&g_al);
    if (!rt[0]) return false;
    char e_rt[1600], e_id[200], form[2000], cid[64];
    acct_client(cid, sizeof cid);  // (a refresh token is good only with the application it was issued to)
    url_enc(rt, e_rt, sizeof e_rt), url_enc(cid, e_id, sizeof e_id);
    snprintf(form, sizeof form, "grant_type=refresh_token&refresh_token=%s&client_id=%s", e_rt, e_id);
    int st;
    char *js = token_call(cid, form, &st);
    bool ok = st == 200 && js && strstr(js, "access_token");
    if (ok) {
        pthread_mutex_lock(&g_al);
        take_tokens_locked(js);
        acct_save_locked();
        pthread_mutex_unlock(&g_al);
    } else LOG("[nextendo] the sign-in couldn't be renewed (HTTP %d)\n", st);
    free(js);
    return ok;
}
// A game token good for a while yet: renewed when it's near its end. false: sign in again.
static bool ensure_game_token(void) {
    if (fake()) return true;
    acct_load();
    pthread_mutex_lock(&g_al);
    bool fresh = g_acct.nex[0] && (!g_acct.nex_exp || g_acct.nex_exp > now_s() + 3600);
    bool access_ok = g_acct.access[0] && g_acct.access_exp > now_s() + 60;
    pthread_mutex_unlock(&g_al);
    if (fresh) return true;
    if (access_ok && fetch_nex_token()) return true;
    if (refresh_access() && fetch_nex_token()) return true;
    pthread_mutex_lock(&g_al);
    bool still = g_acct.nex[0] && g_acct.nex_exp > now_s() + 60;  // (near its end, but not past it: used)
    pthread_mutex_unlock(&g_al);
    if (!still) set_status("Signed out: sign in to Nextendo again (Settings > Online)");
    return still;
}

// ---------------------------------------------------------------- sign-in
static void html_reply(lsock c, bool ok, const char *why) {
    char page[1400], resp[1700];
    snprintf(page, sizeof page,
             "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>3DNewWorld</title><style>body{font-family:"
             "system-ui,sans-serif;background:#d60000;color:#fff;display:flex;align-items:center;justify-content:center;"
             "height:100vh;margin:0}div{background:#fff;color:#333;border-radius:18px;padding:32px 40px;max-width:480px;"
             "text-align:center}h1{color:#d60000;font-size:1.4em}</style></head><body><div><h1>%s</h1><p>%s</p></div>"
             "</body></html>",
             ok ? "Signed in to Nextendo Network" : "Not signed in",
             ok ? "You can close this tab and go back to the game." : why);
    int n = snprintf(resp, sizeof resp, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\n"
                                        "Connection: close\r\n\r\n%s", strlen(page), page);
    send(c, resp, n, 0);
}
static bool query_param(const char *q, const char *name, char *out, size_t n) {
    size_t l = strlen(name);
    for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (!strncmp(p, name, l) && p[l] == '=') {
            const char *v = p + l + 1;
            size_t k = 0;
            for (; *v && *v != '&' && *v != ' ' && k + 1 < n; v++) {
                if (*v == '%' && v[1] && v[2]) {
                    char hx[3] = {v[1], v[2], 0};
                    out[k++] = (char)strtol(hx, NULL, 16), v += 2;
                } else out[k++] = *v == '+' ? ' ' : *v;
            }
            out[k] = 0;
            return true;
        }
    }
    return false;
}
// The phone sign-in (a Steam Deck, where a browser is a bother): the menu shows a QR code of Nextendo's page (through
// the helper's short link /go, which builds that page's link with the same client id and scopes as here) with the
// port's sign-in helper (service/nxauth, a Cloudflare Worker) as the return address; the phone signs in there, the
// helper keeps the one-time code under this sign-in's random state, and the game picks it up by polling. The code is
// useless without the PKCE verifier, which stays here. LARECOMP_NX_PHONE=<https://...>: another helper (testing).
static char g_phone_url[1200];  // (under g_al: the QR code's text while the phone sign-in waits, else empty)
static const char *phone_service(void) {
    const char *e = getenv("LARECOMP_NX_PHONE");
    return e && !strncmp(e, "https://", 8) ? e : "https://nxauth.gminustwo.workers.dev";
}
static void set_phone_url(const char *u) {
    pthread_mutex_lock(&g_al);
    snprintf(g_phone_url, sizeof g_phone_url, "%s", u);
    pthread_mutex_unlock(&g_al);
}
bool nextendo_phone_url(char *out, size_t n) {
    pthread_mutex_lock(&g_al);
    bool on = g_phone_url[0] != 0;
    if (on) snprintf(out, n, "%s", g_phone_url);
    pthread_mutex_unlock(&g_al);
    return on;
}
// The phone's answer, polled every 1.5 s until end: the code, or "" (canceled, refused, timed out)
static void phone_wait(const char *state, int64_t end, char *code, size_t n) {
    char poll[256];
    snprintf(poll, sizeof poll, "%s/poll?state=%s", phone_service(), state);
    while (!code[0] && mono_ms() < end && !atomic_load(&g_cancel)) {
        char *b = NULL, err[64] = "";
        int st = nx_https("GET", poll, NULL, NULL, 0, &b, NULL);
        if (st == 200 && b && !json_get(b, "code", code, n) && json_get(b, "error", err, sizeof err)) {
            LOG("[nextendo] sign-in: refused on the phone (%s)\n", err);
            set_status("Sign-in canceled on the phone");
            free(b);
            return;
        }
        free(b);
        for (int i = 0; i < 15 && !code[0] && !atomic_load(&g_cancel); i++) SDL_Delay(100);
    }
}

static void *sign_in_thread(void *arg) {
    bool phone = arg != NULL;
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    // PKCE: a random verifier, its SHA-256 the challenge; a random state ties the answer to this request
    uint8_t rnd[64], st_rnd[16], hash[32];
    char verifier[80], state[40], challenge[64];
    static const char alpha[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";  // (66: RFC 7636's)
    if (!nx_random(rnd, sizeof rnd) || !nx_random(st_rnd, sizeof st_rnd)) { set_status("Sign-in failed: no random numbers"); goto out; }
    for (int i = 0; i < 64; i++) verifier[i] = alpha[rnd[i] % 66];
    verifier[64] = 0;
    for (int i = 0; i < 16; i++) snprintf(state + i * 2, 3, "%02x", st_rnd[i]);
    nx_sha256(verifier, 64, hash);
    {
        static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        int k = 0;
        for (int i = 0; i < 32; i += 3) {
            uint32_t v = (uint32_t)hash[i] << 16 | (i + 1 < 32 ? (uint32_t)hash[i + 1] << 8 : 0) | (i + 2 < 32 ? hash[i + 2] : 0);
            challenge[k++] = b64[(v >> 18) & 63], challenge[k++] = b64[(v >> 12) & 63];
            if (i + 1 < 32) challenge[k++] = b64[(v >> 6) & 63];
            if (i + 2 < 32) challenge[k++] = b64[v & 63];
        }
        challenge[k] = 0;
    }
    // the return address: the phone helper's, or a listener on 127.0.0.1 (any free port) for this computer's browser
    lsock l = LBAD;
    char redirect[256], e_redirect[400], e_id[200], e_scope[200], url[1200];
    if (phone) snprintf(redirect, sizeof redirect, "%s/cb", phone_service());
    else {
        l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET, a.sin_addr.s_addr = htonl(0x7F000001);
        socklen_t al = sizeof a;
        if (l == LBAD || bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4) || getsockname(l, (struct sockaddr *)&a, &al)) {
            if (l != LBAD) lclose(l);
            set_status("Sign-in failed: couldn't listen for the browser's answer");
            goto out;
        }
        snprintf(redirect, sizeof redirect, "http://127.0.0.1:%u/callback", ntohs(a.sin_port));
    }
    const char *cid = phone ? phone_client_id() : client_id();
    url_enc(redirect, e_redirect, sizeof e_redirect), url_enc(cid, e_id, sizeof e_id), url_enc(NX_SCOPES, e_scope, sizeof e_scope);
    snprintf(url, sizeof url, "%s/oauth/authorize?response_type=code&client_id=%s&redirect_uri=%s&scope=%s&state=%s"
                              "&code_challenge=%s&code_challenge_method=S256",
             api(), e_id, e_redirect, e_scope, state, challenge);
    // the answer (5 minutes): the helper's, or GET /callback?code=...&state=... from the browser
    char code[512] = "";
    int64_t end = mono_ms() + 5 * 60 * 1000;
    if (phone) {
        set_status("Signing in: scan the code with your phone");
        LOG("[nextendo] sign-in with a phone: the code is on screen\n");
        // (the QR code carries the helper's short link, which goes on to the same page: a third as long, bigger modules)
        char go[200];
        snprintf(go, sizeof go, "%s/go?s=%s&c=%s", phone_service(), state, challenge);
        set_phone_url(go);
        phone_wait(state, end, code, sizeof code);
        set_phone_url("");
    } else {
        set_status("Signing in: finish in the browser");
        LOG("[nextendo] sign-in: the browser opens Nextendo's page\n");
        if (!SDL_OpenURL(url)) LOG("[nextendo] the browser didn't open (%s)\n", SDL_GetError());
    }
    while (!phone && !code[0] && mono_ms() < end && !atomic_load(&g_cancel)) {
#ifdef _WIN32
        WSAPOLLFD p = {l, POLLRDNORM, 0};
        if (WSAPoll(&p, 1, 200) <= 0) continue;
#else
        struct pollfd p = {l, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0) continue;
#endif
        lsock c = accept(l, NULL, NULL);
        if (c == LBAD) continue;
        char req[4096];
        int n = (int)recv(c, req, sizeof req - 1, 0);
        req[n > 0 ? n : 0] = 0;
        char *q = strstr(req, "GET /callback?");
        char got_state[64] = "", err[64] = "";
        if (q) {
            q += 14;
            query_param(q, "state", got_state, sizeof got_state);
            query_param(q, "error", err, sizeof err);
            if (!err[0] && !strcmp(got_state, state)) query_param(q, "code", code, sizeof code);
        }
        html_reply(c, code[0] != 0, err[0] ? "Nextendo didn't sign you in. You can close this tab and try again from the game."
                                           : "This wasn't the answer the game was waiting for. Try again from the game.");
        lclose(c);
        if (err[0]) { set_status("Sign-in canceled in the browser"); break; }
    }
    if (l != LBAD) lclose(l);
    if (!code[0]) {
        if (atomic_load(&g_cancel)) set_status("Sign-in canceled");
        else if (mono_ms() >= end) set_status("Sign-in timed out: try again");
        goto out;
    }
    // the code + the verifier -> tokens
    set_status("Signing in: getting the account's tokens");
    char e_code[1600], e_ver[200], form[3000];
    url_enc(code, e_code, sizeof e_code), url_enc(verifier, e_ver, sizeof e_ver);
    snprintf(form, sizeof form, "grant_type=authorization_code&client_id=%s&code=%s&redirect_uri=%s&code_verifier=%s", e_id,
             e_code, e_redirect, e_ver);
    int st;
    char *js = token_call(cid, form, &st);
    if (st < 0 && !atomic_load(&g_cancel)) {  // (no answer at all - nxtls.c logged why: once more, the code still good)
        free(js);
        LOG("[nextendo] sign-in: no answer from Nextendo's server, trying once more\n");
        SDL_Delay(1000);
        js = token_call(cid, form, &st);
    }
    if (st != 200 || !js || (!strstr(js, "access_token") && !strstr(js, "nex_token"))) {
        char why[120] = "";
        json_get(js, "error", why, sizeof why);
        if (st < 0) {
            LOG("[nextendo] sign-in failed: no answer from Nextendo's server (nextendo.network)\n");
            set_status("Sign-in failed: no answer from Nextendo's server - check the connection and try again");
        } else {
            LOG("[nextendo] sign-in refused by the server (HTTP %d%s%s)\n", st, why[0] ? ": " : "", why);
            set_status("Sign-in failed: Nextendo answered HTTP %d%s%s - try again", st, why[0] ? ", " : "", why);
        }
        free(js);
        goto out;
    }
    pthread_mutex_lock(&g_al);
    take_tokens_locked(js);
    snprintf(g_acct.client, sizeof g_acct.client, "%s", cid);  // (its refreshes go to the same application)
    char v[100];
    if (json_get(js, "username", v, sizeof v)) snprintf(g_acct.name, sizeof g_acct.name, "%s", v);
    if (json_get(js, "pid", v, sizeof v)) g_acct.pid = strtoull(v, NULL, 10);
    bool have_nex = g_acct.nex[0] != 0;
    acct_save_locked();
    pthread_mutex_unlock(&g_al);
    free(js);
    if (!have_nex && !fetch_nex_token()) {
        set_status("Signed in, but Nextendo gave no game token: is the account's e-mail confirmed?");
        goto out;
    }
    LOG("[nextendo] signed in\n");
    set_status("");
out:
    atomic_store(&g_busy, 0);
    return NULL;
}
static void sign_in_start(bool phone) {
    if (!nextendo_has_client_id() || atomic_exchange(&g_busy, 1)) return;
    atomic_store(&g_cancel, 0);
    acct_load();
    pthread_t t;
    if (pthread_create(&t, NULL, sign_in_thread, phone ? (void *)1 : NULL)) { atomic_store(&g_busy, 0); return; }
    pthread_detach(t);
}
void nextendo_sign_in(void) { sign_in_start(false); }
void nextendo_sign_in_phone(void) { sign_in_start(true); }
void nextendo_cancel(void) { atomic_store(&g_cancel, 1); }
// At the start (runtime/main.c, the data root known): LARECOMP_NX_SIGNIN=1 opens the sign-in page if no account is
// signed in yet (as the Online tab's Sign in does); LARECOMP_NX_SIGNIN=phone starts the phone sign-in instead
void nextendo_boot(void);
void nextendo_boot(void) {
    const char *e = getenv("LARECOMP_NX_SIGNIN");
    if (e && nextendo_has_client_id() && !nextendo_signed_in()) sign_in_start(!strcmp(e, "phone"));
}
void nextendo_sign_out(void) {
    acct_load();
    pthread_mutex_lock(&g_al);
    memset(&g_acct, 0, sizeof g_acct);
    acct_save_locked();  // (nothing to keep: the file goes)
    g_status[0] = 0;
    pthread_mutex_unlock(&g_al);
    LOG("[nextendo] signed out\n");
}

// ---------------------------------------------------------------- names: Nintendo's -> Nextendo's
// Nextendo's addresses: its own names for them (nex.nextendo.network, nat.nextendo.network), looked up once; the
// addresses those had on 2026-12-02 if that fails; LARECOMP_NX_SERVER / LARECOMP_NX_NAT for another server
static uint32_t ip_env(const char *env, const char *host, const char *def) {
    const char *e = getenv(env);
    struct in_addr a;
    if (e && *e && inet_pton(AF_INET, e, &a) == 1) return ntohl(a.s_addr);
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (!getaddrinfo(host, NULL, &hints, &res) && res) {
        uint32_t ip = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
        freeaddrinfo(res);
        return ip;
    }
    LOG("[nextendo] %s not found: its last known address\n", host);
    inet_pton(AF_INET, def, &a);
    return ntohl(a.s_addr);
}
static uint32_t g_ips[2];
static void ips_init(void) {
    g_ips[0] = ip_env("LARECOMP_NX_SERVER", "nex.nextendo.network", "51.178.29.194");
    g_ips[1] = ip_env("LARECOMP_NX_NAT", "nat.nextendo.network", "164.132.111.120");
}
static uint32_t server_ip(bool nat) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, ips_init);
    return g_ips[nat];
}
static bool ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcasecmp(s + a - b, suffix);
}
bool nextendo_is_server(uint32_t ip) { return ip && nextendo_online() && (ip == server_ip(false) || ip == server_ip(true)); }

// ---------------------------------------------------------------- the NAT check's ports
// The game learns its NAT from UDP probes to the NAT-check server's port 10025 (16 bytes: four big-endian words, the
// test - 101, 102, 103 - first): 101 and 103 are answered from the port they went to, 102 from the other one, 10125.
// On 2026-12-05 Nextendo's main address stopped answering on 10025 while 10125 still did, and every player's Online
// Play ended in 2618-0201. So when the game looks up the NAT check's name, one quick probe of both ports decides: if
// 10025 is silent and 10125 answers, the game's datagrams to the main address swap the two ports and the answers'
// ports are swapped back (runtime/hle/hostnet.c) - the game sees the server it expects. Checked again at each lookup
// (at most once a minute), so it ends by itself once 10025 answers. LARECOMP_NX_NAT_SWAP=0 never, 1 always.
static _Atomic int g_nat_swap;  // 0 off, 1 on
static int64_t g_nat_checked;   // (mono_ms of the last check; under g_nat_lock)
static pthread_mutex_t g_nat_lock = PTHREAD_MUTEX_INITIALIZER;
// One probe (test 101) to each port of ip; *a / *b: answered from 10025 / 10125. false: no socket.
static bool nat_probe(uint32_t ip, bool *a, bool *b) {
    *a = *b = false;
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
#endif
    lsock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == LBAD) return false;
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET, to.sin_addr.s_addr = htonl(ip);
    uint8_t pk[16] = {0, 0, 0, 101};
    for (int tries = 0; tries < 2 && !*a && !*b; tries++) {  // (again only if nothing came back: a lost datagram)
        for (int k = 0; k < 2; k++) {
            to.sin_port = htons(k ? 10125 : 10025);
            sendto(s, (const char *)pk, sizeof pk, 0, (struct sockaddr *)&to, sizeof to);
        }
        int64_t end = mono_ms() + 600;
        while (mono_ms() < end && !(*a && *b)) {
#ifdef _WIN32
            WSAPOLLFD p = {s, POLLRDNORM, 0};
            if (WSAPoll(&p, 1, 50) <= 0) continue;
#else
            struct pollfd p = {s, POLLIN, 0};
            if (poll(&p, 1, 50) <= 0) continue;
#endif
            uint8_t in[64];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            int n = (int)recvfrom(s, (char *)in, sizeof in, 0, (struct sockaddr *)&from, &fl);
            if (n < 16 || ntohl(from.sin_addr.s_addr) != ip) continue;
            if (ntohs(from.sin_port) == 10025) *a = true;
            if (ntohs(from.sin_port) == 10125) *b = true;
        }
    }
    lclose(s);
    return true;
}
static void nat_check(void) {
    const char *e = getenv("LARECOMP_NX_NAT_SWAP");
    pthread_mutex_lock(&g_nat_lock);
    if (e && (*e == '0' || *e == '1')) {
        if (!g_nat_checked) LOG("[nextendo] NAT check ports %s (LARECOMP_NX_NAT_SWAP)\n", *e == '1' ? "swapped" : "as they are");
        atomic_store(&g_nat_swap, *e == '1');
        g_nat_checked = 1;
        pthread_mutex_unlock(&g_nat_lock);
        return;
    }
    if (g_nat_checked && mono_ms() - g_nat_checked < 60000) { pthread_mutex_unlock(&g_nat_lock); return; }
    g_nat_checked = mono_ms();
    uint32_t ip = server_ip(false);
    bool a, b;
    int64_t t0 = mono_ms();
    if (nat_probe(ip, &a, &b)) {
        int on = !a && b;
        int was = atomic_exchange(&g_nat_swap, on);
        LOG("[nextendo] Nextendo's NAT check answers on port 10025: %s, 10125: %s (%lld ms)%s\n", a ? "yes" : "no",
            b ? "yes" : "no", (long long)(mono_ms() - t0),
            on ? " - the game's NAT check goes to 10125, its answers shown as from the ports it expects"
            : was ? " - back to the game's own ports" : !a && !b ? " - no answer at all: a firewall, VPN or Nextendo's server" : "");
    }
    pthread_mutex_unlock(&g_nat_lock);
}
// The NAT check's ports at an address that is neither of Nextendo's two (seen once: the game's probes when it joined
// a room went to 10025 unswapped, and nothing answered): logged once an address, in full when it's in one of
// Nextendo's networks (their servers' /16; a player's address stays half hidden)
static void nat_other(uint32_t ip, uint16_t port) {
    static uint32_t seen[8];
    static int nseen;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // (not g_nat_lock: held through a check's probe)
    if (ip == server_ip(true) || !ip) return;
    pthread_mutex_lock(&lock);
    bool fresh = nseen < 8;
    for (int i = 0; i < nseen && fresh; i++) fresh = seen[i] != ip;
    if (fresh) seen[nseen++] = ip;
    pthread_mutex_unlock(&lock);
    if (!fresh) return;
    bool theirs = (ip >> 16) == (server_ip(false) >> 16) || (ip >> 16) == (server_ip(true) >> 16);
    if (theirs)
        LOG("[nextendo] the game's NAT-check datagrams also go to %u.%u.%u.%u:%u, not one of Nextendo's known addresses: "
            "its ports aren't swapped\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, port);
    else LOG("[nextendo] the game's datagrams to %u.%u.x.x:%u (a NAT-check port at another address): not swapped\n",
             ip >> 24, (ip >> 16) & 255, port);
}
uint16_t nextendo_nat_port(uint32_t ip, uint16_t port) {
    if (port != 10025 && port != 10125) return port;
    if (ip != server_ip(false)) { nat_other(ip, port); return port; }
    if (!atomic_load(&g_nat_swap)) return port;
    return port == 10025 ? 10125 : 10025;
}

bool nextendo_redirect(const char *name, uint32_t *ip) {
    if (!name || !nextendo_online()) return false;
    if (!ends_with(name, ".nintendo.net") && !ends_with(name, ".nintendo.com") && !ends_with(name, ".nintendowifi.net"))
        return false;
    if (!strncasecmp(name, "nncs1", 5)) nat_check();  // (the game's NAT check is next)
    // the NAT check's second name answers from the second address (it compares the two)
    bool second = !strncasecmp(name, "nncs2", 5);
    *ip = server_ip(second);
    static int nlog;
    if (nlog++ < 24) LOG("[nextendo] %s -> Nextendo's %s\n", name, second ? "second NAT-check address" : "server");
    return true;
}

// nn::nsd::ResolveEx(Fqdn *out, const Fqdn &in): a name with '%' gets the server environment, "lp1" (a retail Switch's)
HLE_FUNC("_ZN2nn3nsd9ResolveExEPNS0_4FqdnERKS1_", nsd_resolve_ex) {
    const char *in = (const char *)(uintptr_t)c->x[1];
    char *out = (char *)(uintptr_t)c->x[0];
    char tmp[256];
    size_t k = 0;
    for (size_t i = 0; in && in[i] && k + 4 < sizeof tmp; i++) {
        if (in[i] == '%') memcpy(tmp + k, "lp1", 3), k += 3;
        else tmp[k++] = in[i];
    }
    tmp[k] = 0;
    if (out) memcpy(out, tmp, k + 1);
    static int nlog;
    if (nlog++ < 12) LOG("[nextendo] server name %s\n", tmp);
    c->x[0] = 0;
}

// ---------------------------------------------------------------- the game's network service account
static uint64_t nsa_id(void) {
    pthread_mutex_lock(&g_al);
    uint64_t pid = g_acct.pid, nsa = g_acct.nsa;
    pthread_mutex_unlock(&g_al);
    if (nsa) return nsa;
    // (a stable id of the account: its PID's hash)
    char s[48];
    snprintf(s, sizeof s, "3dworldrecomp-nsa:%llu", (unsigned long long)pid);
    uint8_t h[32];
    nx_sha256(s, strlen(s), h);
    uint64_t v;
    memcpy(&v, h, 8);
    return v | 1;
}

HLE_FUNC("_ZN2nn7account32IsNetworkServiceAccountAvailableEPbRKNS0_10UserHandleE", acc_nsa_available) {
    bool on = nextendo_online();
    if (c->x[0]) *(uint8_t *)(uintptr_t)c->x[0] = on;
    static int nlog;
    if (nlog++ < 4) LOG("[nextendo] the game asks for its online account: %s\n", on ? "Nextendo" : "none (not signed in)");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn7account36EnsureNetworkServiceAccountAvailableERKNS0_10UserHandleE", acc_nsa_ensure) {
    c->x[0] = nextendo_online() ? 0 : ACC_RES(ACC_NSA_UNAVAILABLE);
}
HLE_FUNC("_ZN2nn7account26GetNetworkServiceAccountIdEPNS0_23NetworkServiceAccountIdERKNS0_10UserHandleE", acc_nsa_id) {
    if (!nextendo_online()) { c->x[0] = ACC_RES(ACC_NSA_UNAVAILABLE); return; }
    if (c->x[0]) *(uint64_t *)(uintptr_t)c->x[0] = nsa_id();
    c->x[0] = 0;
}

// The id token, made by the asynchronous call below
static char g_id_token[3072];
static pthread_mutex_t g_tok_lock = PTHREAD_MUTEX_INITIALIZER;
static bool make_id_token(void) {
    char nex[600], e_nex[700], claims[1200];
    pthread_mutex_lock(&g_al);
    snprintf(nex, sizeof nex, "%s", fake() && !g_acct.nex[0] ? "nx2.MA.MA" : g_acct.nex);
    pthread_mutex_unlock(&g_al);
    json_esc(nex, e_nex, sizeof e_nex);
    uint8_t j[16];
    nx_random(j, sizeof j);
    int64_t t = now_s();
    int k = snprintf(claims, sizeof claims, "{\"sub\":\"%016llx\",\"typ\":\"id_token\",\"iat\":%lld,\"exp\":%lld,"
                                            "\"jti\":\"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\","
                                            "\"nnex\":\"%s\"",
                     (unsigned long long)nsa_id(), (long long)t, (long long)(t + 3 * 3600), j[0], j[1], j[2], j[3], j[4], j[5],
                     j[6], j[7], j[8], j[9], j[10], j[11], j[12], j[13], j[14], j[15], e_nex);
    if (g_ver) k += snprintf(claims + k, sizeof claims - (size_t)k, ",\"tv\":\"%s\"", g_ver->name);
    snprintf(claims + k, sizeof claims - (size_t)k, "}");
    pthread_mutex_lock(&g_tok_lock);
    bool ok = nx_jwt(claims, g_id_token, sizeof g_id_token);
    if (!ok) g_id_token[0] = 0;
    pthread_mutex_unlock(&g_tok_lock);
    return ok;
}

// nn::account::AsyncContext: the object holds our id (its first 8 bytes); the state is here
typedef struct {
    bool used, done, cancelled;
    uint64_t id;
    uint32_t result;
    KEvent *ev;
    uint32_t ev_readable;
} Async;
enum { MAX_ASYNC = 16 };
static Async g_async[MAX_ASYNC];
static pthread_mutex_t g_asl = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_async_next = 0xA5C0000000000001ull;

static Async *async_of(uint64_t obj, bool make) {  // (g_asl held)
    if (!obj) return NULL;
    uint64_t id = *(uint64_t *)(uintptr_t)obj;
    for (int i = 0; i < MAX_ASYNC; i++)
        if (g_async[i].used && g_async[i].id == id) return &g_async[i];
    if (!make) return NULL;
    for (int i = 0; i < MAX_ASYNC; i++)
        if (!g_async[i].used) {
            memset(&g_async[i], 0, sizeof g_async[i]);
            g_async[i].used = true, g_async[i].id = g_async_next++;
            *(uint64_t *)(uintptr_t)obj = g_async[i].id;
            return &g_async[i];
        }
    return NULL;
}
static void async_signal(KEvent *e) {
    if (!e) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal((KObject *)e);
    pthread_mutex_unlock(&g_klock);
}
HLE_FUNC("_ZN2nn7account12AsyncContextC1Ev", acc_async_ctor) {
    if (c->x[0]) *(uint64_t *)(uintptr_t)c->x[0] = 0;
}
HLE_FUNC("_ZN2nn7account12AsyncContextD1Ev", acc_async_dtor) {
    pthread_mutex_lock(&g_asl);
    Async *a = async_of(c->x[0], false);
    if (a) a->used = false;  // (a token still being made finishes on its own)
    pthread_mutex_unlock(&g_asl);
}
HLE_FUNC("_ZN2nn7account12AsyncContextaSEOS1_", acc_async_move) {  // operator=(AsyncContext &&)
    uint64_t self = c->x[0], other = c->x[1];
    pthread_mutex_lock(&g_asl);
    Async *mine = async_of(self, false);
    if (mine && self != other) mine->used = false;
    if (self && other && self != other) {
        *(uint64_t *)(uintptr_t)self = *(uint64_t *)(uintptr_t)other;
        *(uint64_t *)(uintptr_t)other = 0;
    }
    pthread_mutex_unlock(&g_asl);
    c->x[0] = self;
}
HLE_FUNC("_ZN2nn7account12AsyncContext7HasDoneEPb", acc_async_done) {
    pthread_mutex_lock(&g_asl);
    Async *a = async_of(c->x[0], false);
    bool d = !a || a->done;
    pthread_mutex_unlock(&g_asl);
    if (c->x[1]) *(uint8_t *)(uintptr_t)c->x[1] = d;
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn7account12AsyncContext9GetResultEv", acc_async_result) {
    pthread_mutex_lock(&g_asl);
    Async *a = async_of(c->x[0], false);
    uint32_t r = !a ? ACC_RES(ACC_TOKEN_FAILED) : a->cancelled ? ACC_RES(ACC_TOKEN_FAILED) : a->result;
    pthread_mutex_unlock(&g_asl);
    c->x[0] = r;
}
HLE_FUNC("_ZN2nn7account12AsyncContext6CancelEv", acc_async_cancel) {
    pthread_mutex_lock(&g_asl);
    Async *a = async_of(c->x[0], false);
    if (a) a->cancelled = true;
    pthread_mutex_unlock(&g_asl);
    c->x[0] = 0;
}
// GetSystemEvent(this, os::SystemEvent *): signaled when it's done
HLE_FUNC("_ZN2nn7account12AsyncContext14GetSystemEventEPNS_2os11SystemEventE", acc_async_event) {
    uint64_t self = c->x[0], target = c->x[1];
    pthread_mutex_lock(&g_asl);
    Async *a = async_of(self, true);
    KEvent *ev = NULL;
    uint32_t r = 0;
    bool done = false;
    if (a) {
        if (!a->ev) {
            uint32_t w;
            a->ev = kernel_create_event_pair(&w, &a->ev_readable);
        }
        ev = a->ev, r = a->ev_readable, done = a->done;
    }
    pthread_mutex_unlock(&g_asl);
    if (!ev) { c->x[0] = ACC_RES(ACC_TOKEN_FAILED); return; }
    c->x[0] = target, c->x[1] = r, c->x[2] = 0, c->x[3] = 0;  // (manual clear: it stays signaled once done)
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
    if (done) async_signal(ev);
    c->x[0] = 0;
}

typedef struct { uint64_t id; } AsyncJob;
static void *token_job(void *arg) {
    uint64_t id = ((AsyncJob *)arg)->id;
    free(arg);
    bool ok = ensure_game_token() && make_id_token();
    LOG("[nextendo] the game's id token: %s\n", ok ? "ready" : "not available");
    pthread_mutex_lock(&g_asl);
    KEvent *ev = NULL;
    for (int i = 0; i < MAX_ASYNC; i++)
        if (g_async[i].used && g_async[i].id == id) {
            g_async[i].result = ok ? 0 : ACC_RES(ACC_TOKEN_FAILED);
            g_async[i].done = true;
            ev = g_async[i].ev;
        }
    pthread_mutex_unlock(&g_asl);
    async_signal(ev);
    return NULL;
}
// EnsureNetworkServiceAccountIdTokenCacheAsync(AsyncContext *, const UserHandle &)
HLE_FUNC("_ZN2nn7account44EnsureNetworkServiceAccountIdTokenCacheAsyncEPNS0_12AsyncContextERKNS0_10UserHandleE", acc_token_async) {
    if (!nextendo_online()) { c->x[0] = ACC_RES(ACC_NSA_UNAVAILABLE); return; }
    pthread_mutex_lock(&g_asl);
    Async *a = async_of(c->x[0], true);
    if (a) a->done = false, a->cancelled = false, a->result = 0;
    uint64_t id = a ? a->id : 0;
    pthread_mutex_unlock(&g_asl);
    AsyncJob *j = a ? malloc(sizeof *j) : NULL;
    pthread_t t;
    if (!j) { c->x[0] = ACC_RES(ACC_TOKEN_FAILED); return; }
    j->id = id;
    if (pthread_create(&t, NULL, token_job, j)) { free(j); c->x[0] = ACC_RES(ACC_TOKEN_FAILED); return; }
    pthread_detach(t);
    c->x[0] = 0;
}
// LoadNetworkServiceAccountIdTokenCache(size_t *size, char *buf, size_t cap, const UserHandle &)
HLE_FUNC("_ZN2nn7account37LoadNetworkServiceAccountIdTokenCacheEPmPcmRKNS0_10UserHandleE", acc_token_load) {
    pthread_mutex_lock(&g_tok_lock);
    size_t n = strlen(g_id_token), cap = (size_t)c->x[2];
    bool ok = n && c->x[1] && cap > n;
    if (ok) memcpy((void *)(uintptr_t)c->x[1], g_id_token, n + 1);
    pthread_mutex_unlock(&g_tok_lock);
    if (c->x[0]) *(uint64_t *)(uintptr_t)c->x[0] = ok ? n : 0;
    c->x[0] = ok ? 0 : ACC_RES(ACC_TOKEN_FAILED);
}

// ---------------------------------------------------------------- presence
// While the game uses the internet (its sockets: nextendo_activity), the account shows online in Nextendo's friend
// lists - POST /api/presence each minute (the server takes a player as offline after 90 s without one)
static void *presence_thread(void *arg) {
    (void)arg;
    for (;;) {
        SDL_Delay(5000);
        static int64_t last_post;
        int64_t act = atomic_load(&g_activity_ms), now = mono_ms();
        if (!act || now - act > 3 * 60 * 1000 || !nextendo_online() || fake() || now - last_post < 60000) continue;
        last_post = now;
        // (the access token, the "presence" scope's: renewed first when it's near its end; Nextendo refuses the game
        // token here)
        pthread_mutex_lock(&g_al);
        bool stale = g_acct.access_exp <= now_s() + 60;
        pthread_mutex_unlock(&g_al);
        if (stale) refresh_access();
        char access[1024];
        pthread_mutex_lock(&g_al);
        snprintf(access, sizeof access, "%s", g_acct.access_exp > now_s() ? g_acct.access : "");
        pthread_mutex_unlock(&g_al);
        if (!access[0]) continue;
        int st;
        char *js = api_call(NULL, "POST", "/api/presence", access,
                            "{\"status\":2,\"app_field\":\"\",\"app_id\":\"" NX_TITLE "\",\"app_detail\":\"\"}", &st);
        free(js);
        static int nlog, ok_logged;
        if (st != 200 && nlog++ < 6) LOG("[nextendo] presence not updated (HTTP %d)\n", st);
        if (st == 200 && !ok_logged++) LOG("[nextendo] online in Nextendo's friend lists\n");
    }
    return NULL;
}
static void presence_start(void) {
    static atomic_int started;
    if (!nextendo_built() || atomic_exchange(&started, 1)) return;
    pthread_t t;
    if (!pthread_create(&t, NULL, presence_thread, NULL)) pthread_detach(t);
}

// ---------------------------------------------------------------- the game's error screens
// nn::err::ShowError: on a Switch the system's error screen, with its code ("2306-0802"); not here (no such applet:
// the game waited for it forever) - the code goes in the log and over the game for a few seconds, with what it means
// for the Nextendo codes players meet, and the game goes on as when the player closes that screen.
static char g_notice[320];
static int64_t g_notice_until;
bool nextendo_notice(char *out, size_t n) {
    pthread_mutex_lock(&g_al);
    bool on = g_notice[0] && mono_ms() < g_notice_until;
    if (on) snprintf(out, n, "%s", g_notice);
    pthread_mutex_unlock(&g_al);
    return on;
}
static void show_error(const char *code) {
    const char *why = !strcmp(code, "2306-0802") ? "Nextendo refused the login: is your account's e-mail confirmed and "
                                                   "Discord linked? Or is the account online somewhere else?"
                    : !strcmp(code, "2306-0819") ? "Nextendo doesn't take this version of the game online"
                    : !strncmp(code, "2306-05", 7) ? "Nextendo's server couldn't be reached, or it closed the connection"
                    : !strcmp(code, "2618-0201") ? "The game's NAT check failed: a VPN, a strict router or firewall, or "
                                                   "Nextendo's NAT-check server"
                    : !strncmp(code, "2618-", 5) ? "No connection to the other player: either side's network or firewall"
                    : !strncmp(code, "2124-", 5) ? "Sign in to Nextendo Network: Settings > Online"
                                                 : "";
    LOG("[nextendo] the game shows error %s%s%s\n", code, why[0] ? ": " : "", why);
    pthread_mutex_lock(&g_al);
    snprintf(g_notice, sizeof g_notice, "Error %s%s%s", code, why[0] ? "\n" : "", why);
    g_notice_until = mono_ms() + 10000;
    pthread_mutex_unlock(&g_al);
}
void nextendo_offline_notice(void) {
    char head[120], body[240];
    bool signed_in = nextendo_signed_in();  // (before g_al: it takes the lock)
    pthread_mutex_lock(&g_al);
    if (!nextendo_built())
        snprintf(head, sizeof head, "Online Play isn't in this build"),
            snprintf(body, sizeof body, "Local Wireless Play works over the internet: menu (F1 or Back + Start) > Online");
    else if (atomic_load(&g_busy))
        snprintf(head, sizeof head, "Signing in to Nextendo Network"),
            snprintf(body, sizeof body, g_phone_url[0] ? "Scan the code in the menu (Online) with your phone, then choose Online Play again"
                                                       : "Finish in your browser, then choose Online Play again");
    else if (!signed_in) {
        bool failed = !strncmp(g_status, "Sign-in failed: ", 16);  // (the last try's reason, if it failed)
        snprintf(head, sizeof head, "Online Play needs a Nextendo Network sign-in");
        snprintf(body, sizeof body, "Menu (F1 or Back + Start) > Online > Account: Sign in%s%s", failed ? ". Last try: " : "",
                 failed ? g_status + 16 : "");
    } else  // (signed in, Online Play off)
        snprintf(head, sizeof head, "Online Play is off"),
            snprintf(body, sizeof body, "Menu (F1 or Back + Start) > Online > Online Play");
    snprintf(g_notice, sizeof g_notice, "%s\n%s", head, body);
    g_notice_until = mono_ms() + 10000;
    pthread_mutex_unlock(&g_al);
    LOG("[nextendo] shown over the game: %s (%s)\n", head, body);
}
void nextendo_show_note(const char *head, const char *body, int ms) {
    pthread_mutex_lock(&g_al);
    snprintf(g_notice, sizeof g_notice, "%s%s%s", head, body && body[0] ? "\n" : "", body ? body : "");
    g_notice_until = mono_ms() + ms;
    pthread_mutex_unlock(&g_al);
    LOG("[net] shown over the game: %s%s%s\n", head, body && body[0] ? " - " : "", body ? body : "");
}
static void result_code(uint32_t r, char *out, size_t n) {
    snprintf(out, n, "%04u-%04u", 2000 + (r & 0x1FF), (r >> 9) & 0x1FFF);
}
HLE_FUNC("_ZN2nn3err9ShowErrorENS_6ResultE", err_show_result) {
    char code[16];
    result_code((uint32_t)c->x[0], code, sizeof code);
    show_error(code);
}
// ShowError(const ErrorResultVariant &): {u32 state: 1 a Result, 2 an ErrorCode {u32 category, u32 number}; at 4 it}
HLE_FUNC("_ZN2nn3err9ShowErrorERKNS0_18ErrorResultVariantE", err_show_variant) {
    const uint32_t *v = (const uint32_t *)(uintptr_t)c->x[0];
    char code[24] = "(none)";
    if (v && v[0] == 1) result_code(v[1], code, sizeof code);
    else if (v && v[0] == 2) snprintf(code, sizeof code, "%04u-%04u", v[1], v[2]);
    show_error(code);
}

RT_ON_RESET(nextendo_reset) {
    pthread_mutex_lock(&g_asl);
    memset(g_async, 0, sizeof g_async);  // (their events belonged to the game torn down)
    pthread_mutex_unlock(&g_asl);
}
