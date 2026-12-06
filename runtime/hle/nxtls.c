// TLS for Online Play through Nextendo Network (runtime/hle/nextendo.h), on Mbed TLS:
//   - nx_https: the account API's requests (nextendo.network), checked against the system's trusted roots
//   - the game's TLS connections (nn::ssl, its C interface nnssl*): Nextendo presents certificates for Nintendo's
//     names, which no root vouches for, so for those names the server's key is checked instead - the SHA-256 of its
//     SubjectPublicKeyInfo must be one of the pins below, before anything is sent; other names: the system's roots
//   - the id token's RS256 signature (nx_jwt), by a key made for this run (the servers read the token's claims)
// LARECOMP_NX_PINS=<base64>,... adds server key pins (when Nextendo changes its key before a release of the port);
// LARECOMP_NX_PINS=any (development) accepts any key and logs it.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "../hle.h"
#include "../kernel.h"
#include "nextendo.h"

#ifndef NET_TLS  // ---------------------------------------------------------------- built without Mbed TLS
int nx_https(const char *method, const char *url, const char *headers, const char *body, size_t body_len, char **out,
             size_t *out_len) {
    (void)method, (void)url, (void)headers, (void)body, (void)body_len, (void)out_len;
    if (out) *out = NULL;
    return -1;
}
bool nx_random(void *buf, size_t n) { (void)buf, (void)n; return false; }
void nx_sha256(const void *data, size_t n, uint8_t out[32]) { (void)data, (void)n; memset(out, 0, 32); }
bool nx_jwt(const char *claims_json, char *out, size_t n) { (void)claims_json, (void)out, (void)n; return false; }
bool nextendo_in_play(void) { return false; }
#else  // ------------------------------------------------------------------------------------------- Mbed TLS
#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

const char *netrelay_roots(int *is_file);  // runtime/hle/netrelay.cpp

// Nextendo Network's CA (its own, self-signed; valid to 2036-06-27): its servers' certificates for Nintendo's names
// are signed by it. Served by Nextendo with its certificates; SHA-256 fingerprint A6:54:C0:EF:...:2E:1A:D2:C6:6D:49.
static const char k_nextendo_ca[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDUzCCAjugAwIBAgIUe2MLLv0r9SUfUu/Y3QCzveSq6eswDQYJKoZIhvcNAQEL\n"
    "BQAwMTEcMBoGA1UEAwwTTmV4dGVuZG8gTmV0d29yayBDQTERMA8GA1UECgwITmV4\n"
    "dGVuZG8wHhcNMjYwNjMwMTk0OTM0WhcNMzYwNjI3MTk0OTM0WjAxMRwwGgYDVQQD\n"
    "DBNOZXh0ZW5kbyBOZXR3b3JrIENBMREwDwYDVQQKDAhOZXh0ZW5kbzCCASIwDQYJ\n"
    "KoZIhvcNAQEBBQADggEPADCCAQoCggEBAMJWnrQ4xsG7V+y0vmzqT9NVLf8yJhbQ\n"
    "gpCEYleo2rV6IwCB499spgdzet7pOV64TSa67maF+wqBSfBJ2k0Vy3ceQCTJAFs3\n"
    "orpWE6GcCIGoj18CSYQgeCm8ih4rNRECTYo/cKlDKeeZ+jL+JKSYc1HngZ78ORie\n"
    "YZMJ0L2liWrbvoKvvYJ0tbOm7Cth9GWcS3IKGv1IB0Kc+qDAa2mVZ6fv7N2DJEGh\n"
    "OMgqTebxrkI04VQk5E35fgO83dgrH/nj1Wt4oYRTOJtj5bQCLpKztggmUxYiTNUo\n"
    "aawGWRKH4nmeBwR7sVM8SVkk77j/FSYFC5ZJRsjgHAmiAAv0lpCBM0sCAwEAAaNj\n"
    "MGEwHQYDVR0OBBYEFAzPy4p77XJCgBJkQXYZ1WQy63FHMB8GA1UdIwQYMBaAFAzP\n"
    "y4p77XJCgBJkQXYZ1WQy63FHMA8GA1UdEwEB/wQFMAMBAf8wDgYDVR0PAQH/BAQD\n"
    "AgEGMA0GCSqGSIb3DQEBCwUAA4IBAQCKt6g4McjcBCEGysAGf0kREMdA/mpPaaId\n"
    "NGACL82AnPP7yeS6lFpAhYTB0nYik2etVGyzSym3WumPNCedIcT/9HmvzBdoXXIi\n"
    "lIzzg3kndbkCrYQgoM6yeV6pPoJY5Xe0iISEUsMZdSJo2CTpL2pnoD4DVmmtz/iK\n"
    "j/x/8+UbhQmAiVEEgfZAqgiwZ79E1639QKtpeWiX7iDopC+mZJtcmDIak/SX4i3k\n"
    "xiEuumNCYO+o9cKzFLUqsbxMHdAE6FIBrurc8grhOawAqpRG/gJgc1uZkmkg4tez\n"
    "ERdWDQSMRaS1/hySxRaKZxh2scmfDlpexIo0hgO5FTxb5tDylvMt\n"
    "-----END CERTIFICATE-----\n";

// And, should a certificate not chain to it, the server keys seen so far (base64 of the SHA-256 of their
// SubjectPublicKeyInfo)
static const char *const k_pins[] = {
    // 3D World's login server (g2b306a00-lp1.s.n.srv.nintendo.net at nex.nextendo.network), seen 2026-12-02
    "0uc4jkjuMM++z761IodPLMa4X3qhEFxXZp88Kqhfsw4=",
    // the Nintendo Switch Online app API's (api-lp1.znc.srv.nintendo.net), seen 2026-12-03
    "ce4DG3ww9j4sWl4l2LBri7HRWhWU49dVPXCSxH0FRh4=",
    NULL,
};

// ---------------------------------------------------------------- random numbers, roots
static pthread_mutex_t g_rng_lock = PTHREAD_MUTEX_INITIALIZER;
static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static bool g_rng_ok;
static void rng_init(void) {
    static bool tried;
    if (tried) return;
    tried = true;
    psa_crypto_init();  // (Mbed TLS 3.6: before any TLS 1.3 or PSA use)
    mbedtls_entropy_init(&g_entropy);
    mbedtls_ctr_drbg_init(&g_drbg);
    static const char pers[] = "3dworldrecomp-nextendo";
    g_rng_ok = !mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy, (const unsigned char *)pers, sizeof pers - 1);
    if (!g_rng_ok) LOG("[nextendo] no random number source: online play is off\n");
}
static int rng(void *p, unsigned char *out, size_t n) {
    (void)p;
    pthread_mutex_lock(&g_rng_lock);
    rng_init();
    int r = g_rng_ok ? mbedtls_ctr_drbg_random(&g_drbg, out, n) : -1;
    pthread_mutex_unlock(&g_rng_lock);
    return r;
}
bool nx_random(void *buf, size_t n) { return !rng(NULL, buf, n); }
void nx_sha256(const void *data, size_t n, uint8_t out[32]) { mbedtls_sha256(data, n, out, 0); }

static pthread_mutex_t g_roots_lock = PTHREAD_MUTEX_INITIALIZER;
static mbedtls_x509_crt g_roots;
static int g_nroots = -1;
static mbedtls_x509_crt *roots(void) {
    pthread_mutex_lock(&g_roots_lock);
    if (g_nroots < 0) {
        mbedtls_x509_crt_init(&g_roots);
        int is_file = 0;
        const char *r = netrelay_roots(&is_file);
        if (is_file) mbedtls_x509_crt_parse_file(&g_roots, r);
        else if (*r) mbedtls_x509_crt_parse(&g_roots, (const unsigned char *)r, strlen(r) + 1);
        g_nroots = 0;
        for (mbedtls_x509_crt *c = &g_roots; c && c->raw.len; c = c->next) g_nroots++;
        LOG("[nextendo] %d trusted root certificates from the system\n", g_nroots);
    }
    pthread_mutex_unlock(&g_roots_lock);
    return g_nroots > 0 ? &g_roots : NULL;
}

static void b64url(const uint8_t *in, size_t n, char *out, size_t cap) {
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, cap, &olen, in, n)) { if (cap) out[0] = 0; return; }
    size_t k = 0;
    for (size_t i = 0; i < olen; i++) {
        char ch = out[i];
        if (ch == '=') break;
        out[k++] = ch == '+' ? '-' : ch == '/' ? '_' : ch;
    }
    out[k] = 0;
}

// ---------------------------------------------------------------- the account API's HTTPS
static char *http_body(char *resp, size_t len, int *status, size_t *body_len) {
    *status = -1;
    if (len < 12 || strncmp(resp, "HTTP/1.", 7)) return NULL;
    *status = atoi(resp + 9);
    char *hdr_end = strstr(resp, "\r\n\r\n");
    if (!hdr_end) return NULL;
    *hdr_end = 0;
    char *body = hdr_end + 4;
    size_t blen = len - (size_t)(body - resp);
    bool chunked = false;
    for (char *l = strstr(resp, "\r\n"); l; l = strstr(l + 2, "\r\n")) {
        char *v = l + 2;
        if (!strncasecmp(v, "transfer-encoding:", 18) && strstr(v, "chunked")) chunked = true;
    }
    if (chunked) {  // the chunks joined in place
        char *r = body, *w = body, *end = body + blen;
        while (r < end) {
            unsigned long n = strtoul(r, NULL, 16);
            char *crlf = strstr(r, "\r\n");
            if (!crlf || !n) break;
            r = crlf + 2;
            if (r + n > end) n = (unsigned long)(end - r);
            memmove(w, r, n);
            w += n, r += n + 2;
        }
        blen = (size_t)(w - body);
    }
    body[blen] = 0;
    *body_len = blen;
    return body;
}

// Why a request got no answer, in the log (the step and Mbed TLS's code; at most 30 lines a run: presence retries
// every minute while the network is down). path: up to its '?' (no query in the log).
static int64_t ms_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void https_fail(const char *host, const char *path, const char *step, int code) {
    static int nlog;
    if (nlog++ >= 30) return;
    char why[32] = "";
    if (code) snprintf(why, sizeof why, " (Mbed TLS -%#x)", -code);
    LOG("[nextendo] %s%.*s: %s%s%s\n", host, (int)strcspn(path, "?"), path, step, why,
        nlog == 30 ? " - no more of these lines this run" : "");
}

int nx_https(const char *method, const char *url, const char *headers, const char *body, size_t body_len, char **out,
             size_t *out_len) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (strncmp(url, "https://", 8)) return -1;
    char host[256], port[8] = "443";
    const char *h = url + 8, *path = strchr(h, '/');
    if (!path) path = "/";
    size_t hl = (size_t)(path - h);
    if (hl >= sizeof host) return -1;
    memcpy(host, h, hl), host[hl] = 0;
    char *colon = strchr(host, ':');
    if (colon) { snprintf(port, sizeof port, "%s", colon + 1); *colon = 0; }
    mbedtls_x509_crt *ca = roots();
    if (!ca) { LOG("[nextendo] no trusted roots: the account server can't be reached\n"); return -1; }

    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_net_init(&net), mbedtls_ssl_init(&ssl), mbedtls_ssl_config_init(&conf);
    int status = -1, r0;
    char *resp = NULL;
    size_t rlen = 0, rcap = 0;
    int64_t t0 = ms_now();
    if ((r0 = mbedtls_net_connect(&net, host, port, MBEDTLS_NET_PROTO_TCP))) {
        char what[80];
        snprintf(what, sizeof what, "couldn't connect (after %.1f s)", (ms_now() - t0) / 1000.0);
        https_fail(host, path, what, r0);
        goto done;
    }
    if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) goto done;
    mbedtls_ssl_conf_max_tls_version(&conf, MBEDTLS_SSL_VERSION_TLS1_2);  // (no TLS 1.3 session tickets to handle)
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf, ca, NULL);
    mbedtls_ssl_conf_rng(&conf, rng, NULL);
    // (45 s: Nextendo's server sometimes takes long to answer - a sign-in on 2026-12-05 gave up after 20 s - and
    // Cloudflare in front of it waits up to 100 s; these requests run on their own threads: nothing freezes)
    mbedtls_ssl_conf_read_timeout(&conf, 45000);
    if (mbedtls_ssl_setup(&ssl, &conf) || mbedtls_ssl_set_hostname(&ssl, host)) goto done;
    mbedtls_ssl_set_bio(&ssl, &net, mbedtls_net_send, NULL, mbedtls_net_recv_timeout);
    for (int r; (r = mbedtls_ssl_handshake(&ssl));) {
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            LOG("[nextendo] couldn't connect securely to %s (Mbed TLS %#x, certificate check %#x)\n", host, -r,
                mbedtls_ssl_get_verify_result(&ssl));
            goto done;
        }
    }
    {
        size_t cap = 1024 + (headers ? strlen(headers) : 0) + body_len + strlen(url);
        char *req = malloc(cap);
        if (!req) goto done;
        int n = snprintf(req, cap, "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: 3DNewWorld\r\nAccept: application/json\r\n"
                                   "Connection: close\r\n%s",
                         method, path, host, headers ? headers : "");
        if (body) n += snprintf(req + n, cap - (size_t)n, "Content-Length: %zu\r\n", body_len);
        n += snprintf(req + n, cap - (size_t)n, "\r\n");
        if (body && body_len) memcpy(req + n, body, body_len), n += (int)body_len;
        for (int off = 0; off < n;) {
            int w = mbedtls_ssl_write(&ssl, (const unsigned char *)req + off, (size_t)(n - off));
            if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (w <= 0) { free(req); https_fail(host, path, "couldn't send the request", w); goto done; }
            off += w;
        }
        free(req);
    }
    int64_t t_sent = ms_now();
    int last = 0;
    for (;;) {
        if (rcap - rlen < 4096) {
            size_t nc = rcap ? rcap * 2 : 16384;
            if (nc > (8u << 20)) break;  // (8 MB: no answer of the API is near it)
            char *nr = realloc(resp, nc + 1);
            if (!nr) break;
            resp = nr, rcap = nc;
        }
        int r = mbedtls_ssl_read(&ssl, (unsigned char *)resp + rlen, rcap - rlen);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (r <= 0) { last = r; break; }  // (the end: close_notify, EOF or an error)
        rlen += (size_t)r;
    }
    if (!rlen) {
        char what[80];
        if (last == MBEDTLS_ERR_SSL_TIMEOUT) snprintf(what, sizeof what, "no answer within %.0f s", (ms_now() - t_sent) / 1000.0);
        else snprintf(what, sizeof what, "the server closed the connection without an answer");
        https_fail(host, path, what, last);
    }
    if (resp) {
        resp[rlen] = 0;
        size_t blen = 0;
        char *b = http_body(resp, rlen, &status, &blen);
        if (rlen && status < 0) https_fail(host, path, "an answer that isn't HTTP", last);
        if (b && out) {
            *out = malloc(blen + 1);
            if (*out) memcpy(*out, b, blen + 1);
            if (out_len) *out_len = blen;
        }
    }
done:
    free(resp);
    mbedtls_ssl_close_notify(&ssl);
    mbedtls_net_free(&net), mbedtls_ssl_free(&ssl), mbedtls_ssl_config_free(&conf);
    return status;
}

// ---------------------------------------------------------------- the id token's signature
static pthread_mutex_t g_key_lock = PTHREAD_MUTEX_INITIALIZER;
static mbedtls_pk_context g_key;
static int g_key_state;  // 0 none yet, 1 made, -1 failed
bool nx_jwt(const char *claims, char *out, size_t n) {
    pthread_mutex_lock(&g_key_lock);
    if (!g_key_state) {
        mbedtls_pk_init(&g_key);
        g_key_state = !mbedtls_pk_setup(&g_key, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) &&
                      !mbedtls_rsa_gen_key(mbedtls_pk_rsa(g_key), rng, NULL, 2048, 65537) ? 1 : -1;
    }
    bool ok = g_key_state > 0;
    pthread_mutex_unlock(&g_key_lock);
    if (!ok) return false;
    static const char header[] = "{\"alg\":\"RS256\",\"typ\":\"JWT\"}";
    size_t cl = strlen(claims), cap = 64 + (cl * 4) / 3 + 400;
    char *msg = malloc(cap);
    if (!msg) return false;
    b64url((const uint8_t *)header, sizeof header - 1, msg, cap);
    size_t k = strlen(msg);
    msg[k++] = '.';
    b64url((const uint8_t *)claims, cl, msg + k, cap - k);
    k += strlen(msg + k);
    uint8_t hash[32], sig[512];
    size_t sig_len = 0;
    mbedtls_sha256((const unsigned char *)msg, k, hash, 0);
    pthread_mutex_lock(&g_key_lock);
    int r = mbedtls_pk_sign(&g_key, MBEDTLS_MD_SHA256, hash, 32, sig, sizeof sig, &sig_len, rng, NULL);
    pthread_mutex_unlock(&g_key_lock);
    char s64[700];
    if (!r) b64url(sig, sig_len, s64, sizeof s64);
    bool fits = !r && k + 1 + strlen(s64) + 1 <= n;
    if (fits) snprintf(out, n, "%.*s.%s", (int)k, msg, s64);
    free(msg);
    return fits;
}

// ---------------------------------------------------------------- the game's TLS (nn::ssl)
// Results (module 123, the ssl service's)
#define SSL_RES(d) (123u | ((uint32_t)(d) << 9))
enum { R_INVALID = 112, R_WOULD_BLOCK = 204, R_TIMEOUT = 205, R_CONN_CLOSED = 209, R_FAILED = 1501, R_VERIFY = 1509 };

// What the game says to Nextendo's servers, for the log: one direction of a connection, read as it passes (below)
typedef struct {
    int stage;  // 0 not known yet, 1 HTTP headers, 2 WebSocket frames, 3 PRUDP-Lite alone, -1 not read (not NEX)
    char hdr[1024];
    int hdr_len;
    uint32_t last4;
    uint8_t wh[14];  // a WebSocket frame's header, then its payload's bytes left
    int wh_len, wh_need, wop, kpos;
    bool masked;
    uint8_t key[4];
    uint64_t wleft;
    uint8_t ph[12 + 255];  // a PRUDP-Lite packet's header (12 bytes, its options), then its payload's bytes left
    int ph_len, ph_need, pleft, psize;
    uint8_t pay[48];  // its payload's first bytes
    int pay_len;
    uint8_t msg[48];  // the RMC message being put together: its first bytes (from its first fragment)
    int msg_len;
    bool in_msg, have_last;
    uint16_t last_id;
} NexTap;

typedef struct {
    bool used, nonblock, handshaken, pinned, ssl_ready, ended, in_play;
    uint64_t id, ctx;
    intptr_t sock;  // the host socket (taken from the game's descriptors), -1 none
    char host[256];
    uint32_t verify, verify_err;
    char alpn_store[128];
    const char *alpn[9];
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    unsigned char peek[16384];
    int peek_len;
    int64_t opened_ms;
    NexTap tap[2];  // [0] the game's, [1] the server's
} TConn;

// ---------------------------------------------------------------- the game's server traffic, for the log
// Why an online session ended is often an answer from Nextendo's game server, inside the game's TLS: so each call the
// game makes there and each answer is a line (protocol, method, call id; a refusal with its NEX error code; a
// notification with its first bytes). The plaintext is a WebSocket (an HTTP upgrade, then frames, the game's masked)
// carrying PRUDP-Lite packets (12-byte header: 0x80, options size, payload size, ports, fragment id at 7, type |
// flags << 4 at 8, packet id at 10), whose DATA payloads put together are RMC messages (u32 size, a protocol byte -
// 0x80 on a call - then call id and method, or for an answer a success byte and call id and method, or the error and
// call id). Read only: nothing changes on the way, and only those numbers go into the log.
static int g_nex_lines;
static const char *tconn_name(const TConn *t) {
    return t->host[0] >= '0' && t->host[0] <= '9' ? "Nextendo's game server" : "Nextendo's login server";
}
static const char *nex_proto(int p) {
    switch (p) {
    case 3: return "NATTraversal";
    case 10: return "Authentication";
    case 11: return "SecureConnection";
    case 14: return "NotificationEvents";
    case 21: return "MatchMaking";
    case 50: return "MatchMakingExt";
    case 109: return "MatchmakeExtension";
    case 110: return "Utility";
    case 112: return "Ranking";
    case 115: return "DataStore";
    case 122: return "Ranking2";
    default: return "protocol";
    }
}
static const char *nex_error(uint32_t e) {
    switch (e & 0x7FFFFFFF) {
    case 0x00010001: return " (Core::Unknown)";
    case 0x00010002: return " (Core::NotImplemented)";
    case 0x00010006: return " (Core::AccessDenied)";
    case 0x0001000A: return " (Core::InvalidArgument)";
    case 0x0003006B: return " (RendezVous::InvalidPID)";
    case 0x00030073: return " (RendezVous::SessionVoid)";
    case 0x000300C8: return " (RendezVous::SessionFull)";
    case 0x000300D9: return " (RendezVous::PermissionDenied)";
    default: return "";
    }
}
static uint32_t rd32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static bool nex_line_ok(void) {
    if (g_nex_lines == 400) LOG("[nex] (400 lines: no more calls logged this run)\n");
    return g_nex_lines++ < 400;
}
static void nex_rmc(const TConn *t, bool from_server, const uint8_t *m, int n) {
    if (n < 6) return;
    int o = 4, pb = m[o++], proto = pb & 0x7F;
    bool call = pb & 0x80;
    if (proto == 0x7F) {
        if (n < o + 2) return;
        proto = m[o] | m[o + 1] << 8, o += 2;
    }
    const char *who = tconn_name(t);
    char pname[24];
    if (!strcmp(nex_proto(proto), "protocol")) snprintf(pname, sizeof pname, "protocol %d", proto);
    else snprintf(pname, sizeof pname, "%s", nex_proto(proto));
    if (call) {
        if (n < o + 8) return;
        uint32_t id = rd32le(m + o), method = rd32le(m + o + 4);
        if (!nex_line_ok()) return;
        if (!from_server) { LOG("[nex] the game asks %s: %s %u (call %u)\n", who, pname, method, id); return; }
        char hex[3 * 24 + 1] = "";  // (a notification: its first bytes - source, type, parameters)
        int b = o + 8, k = 0;
        for (int i = b; i < n && i < b + 24; i++) k += snprintf(hex + k, sizeof hex - k, "%02x", m[i]);
        LOG("[nex] %s tells the game: %s %u (call %u)%s%s\n", who, pname, method, id, k ? ": " : "", hex);
        return;
    }
    if (n < o + 9) return;
    bool ok = m[o++] != 0;
    if (!nex_line_ok()) return;
    if (ok) {
        uint32_t id = rd32le(m + o), method = rd32le(m + o + 4) & 0x7FFF;
        if (from_server) LOG("[nex] %s answers %s %u (call %u): ok\n", who, pname, method, id);
        else LOG("[nex] the game answers %s's %s %u (call %u): ok\n", who, pname, method, id);
    } else {
        uint32_t err = rd32le(m + o), id = rd32le(m + o + 4);
        if (from_server) LOG("[nex] %s REFUSES %s (call %u): error %#x%s\n", who, pname, id, err, nex_error(err));
        else LOG("[nex] the game refuses %s's %s (call %u): error %#x%s\n", who, pname, id, err, nex_error(err));
    }
}
// A whole PRUDP-Lite packet's header and its payload's first bytes: a DATA packet (not an acknowledgment) adds to the
// RMC message; fragment id 0 ends it
static void prudp_done(const TConn *t, NexTap *p, bool from_server) {
    int type = p->ph[8] & 0xF, flags = (p->ph[8] | p->ph[9] << 8) >> 4, frag = p->ph[7];
    uint16_t id = (uint16_t)(p->ph[10] | p->ph[11] << 8);
    if (type != 2 || (flags & 1) || !p->psize) return;
    if (p->have_last && id == p->last_id) return;  // (sent again)
    p->have_last = true, p->last_id = id;
    if (!p->in_msg) memcpy(p->msg, p->pay, (size_t)p->pay_len), p->msg_len = p->pay_len, p->in_msg = true;
    if (!frag) nex_rmc(t, from_server, p->msg, p->msg_len), p->in_msg = false;
}
static void tap_prudp(const TConn *t, NexTap *p, bool from_server, const uint8_t *b, int n) {
    while (n > 0 && p->stage > 0) {
        if (p->pleft) {  // (a payload)
            int m = n < p->pleft ? n : p->pleft;
            for (int i = 0; i < m && p->pay_len < (int)sizeof p->pay; i++) p->pay[p->pay_len++] = b[i];
            b += m, n -= m, p->pleft -= m;
            if (!p->pleft) prudp_done(t, p, from_server), p->ph_len = 0;
            continue;
        }
        if (!p->ph_len) p->ph_need = 12;
        p->ph[p->ph_len++] = *b++, n--;
        if (p->ph_len == 1 && p->ph[0] != 0x80) {
            static int nlog;
            if (nlog++ < 4) LOG("[nex] %s's traffic isn't PRUDP-Lite as expected: not read further\n", tconn_name(t));
            p->stage = -1;
            return;
        }
        if (p->ph_len == 12) p->ph_need = 12 + p->ph[1];
        if (p->ph_len >= 12 && p->ph_len == p->ph_need) {
            p->psize = p->pleft = p->ph[2] | p->ph[3] << 8, p->pay_len = 0;
            if (!p->pleft) prudp_done(t, p, from_server), p->ph_len = 0;
        }
    }
}
static void tap_ws(const TConn *t, NexTap *p, bool from_server, const uint8_t *b, int n) {
    while (n > 0 && p->stage == 2) {
        if (p->wleft) {  // (a frame's payload: binary and continuation frames carry the packets)
            uint8_t u[512];
            int m = n < (int)sizeof u ? n : (int)sizeof u;
            if ((uint64_t)m > p->wleft) m = (int)p->wleft;
            for (int i = 0; i < m; i++) u[i] = p->masked ? b[i] ^ p->key[p->kpos++ & 3] : b[i];
            if (p->wop == 0 || p->wop == 2) tap_prudp(t, p, from_server, u, m);
            b += m, n -= m, p->wleft -= (uint64_t)m;
            if (!p->wleft) p->wh_len = 0;
            continue;
        }
        if (!p->wh_len) p->wh_need = 2;
        p->wh[p->wh_len++] = *b++, n--;
        if (p->wh_len == 2) {
            int l = p->wh[1] & 0x7F;
            p->masked = (p->wh[1] & 0x80) != 0;
            p->wh_need = 2 + (l == 126 ? 2 : l == 127 ? 8 : 0) + (p->masked ? 4 : 0);
        }
        if (p->wh_len >= 2 && p->wh_len == p->wh_need) {
            int l = p->wh[1] & 0x7F, k = 2;
            uint64_t len = (uint64_t)l;
            if (l == 126) len = (uint64_t)p->wh[2] << 8 | p->wh[3], k = 4;
            if (l == 127) {
                len = 0;
                for (int i = 2; i < 10; i++) len = len << 8 | p->wh[i];
                k = 10;
            }
            if (p->masked) memcpy(p->key, p->wh + k, 4);
            p->wop = p->wh[0] & 0xF, p->kpos = 0, p->wleft = len;
            if (p->wop == 8 && nex_line_ok())
                LOG("[nex] %s closes the game's WebSocket\n", from_server ? tconn_name(t) : "the game");
            if (!len) p->wh_len = 0;
        }
    }
}
// The bytes of one direction (from_server: what the game reads), in order
static void tap(TConn *t, bool from_server, const uint8_t *b, int n) {
    NexTap *p = &t->tap[from_server];
    if (!t->pinned || n <= 0 || p->stage < 0) return;
    if (!p->stage) p->stage = b[0] == 0x80 ? 3 : (b[0] == 'G' || b[0] == 'H') ? 1 : -1;
    while (n > 0 && p->stage == 1) {  // (the HTTP upgrade: its headers end at an empty line)
        if (p->hdr_len < (int)sizeof p->hdr - 1) p->hdr[p->hdr_len++] = (char)*b;
        p->last4 = p->last4 << 8 | *b++, n--;
        if (p->last4 != 0x0d0a0d0a) continue;
        p->hdr[p->hdr_len] = 0;
        bool ws = strstr(p->hdr, "ebsocket") || strstr(p->hdr, "EBSOCKET");
        if (from_server && strncmp(p->hdr + 9 * (p->hdr_len > 9), "101", 3)) {
            static int nlog;
            if (nlog++ < 12) LOG("[tls] %s answers the game: %.*s\n", t->host, (int)strcspn(p->hdr, "\r\n"), p->hdr);
        }
        p->stage = ws ? 2 : -1;
    }
    if (n > 0 && p->stage == 2) tap_ws(t, p, from_server, b, n);
    else if (n > 0 && p->stage == 3) tap_prudp(t, p, from_server, b, n);
}
// Online Play through Nextendo: from the game's connection to Nextendo's game server (named by its address; the game
// opens it for Online Play's rooms and closes it when it leaves them) to its end. Every player's game has to step the
// same there, as in a Local Wireless room: the view's 16:9 and the game's own options (runtime/hle/netplay.c
// netplay_view_locked) - a PC with the 360-degree stick on and a Steam Deck's 16:10 view ended every session the
// moment a player moved (2026-12-05: the game's "An error has occurred", its report "network_error").
static _Atomic int g_in_play;
bool nextendo_in_play(void) { return atomic_load(&g_in_play) > 0; }
static void in_play(TConn *t, bool on) {
    if (on == t->in_play) return;
    t->in_play = on;
    int was = on ? atomic_fetch_add(&g_in_play, 1) : atomic_fetch_sub(&g_in_play, 1);
    if (on && was == 0) {
        LOG("[net] Online Play (Nextendo): the view is 16:9 and the game's own options until it ends (every player's "
            "game must step the same)\n");
        netplay_lock_note(true);
    }
    if (!on && was == 1) {
        LOG("[net] Online Play ended: the view and options are as set again\n");
        netplay_lock_note(false);
    }
}

// The end of one of the game's connections to Nextendo, once: who ended it and after how long
static void tconn_end(TConn *t, const char *how, int code) {
    if (!t->pinned || !t->handshaken || t->ended) return;
    t->ended = true;
    static int nlog;
    if (nlog++ >= 40) return;
    double s = (double)(ms_now() - t->opened_ms) / 1000.0;
    if (code) LOG("[tls] the game's connection to %s (%s) %s after %.1f s (Mbed TLS %#x)\n", tconn_name(t), t->host, how, s, -code);
    else LOG("[tls] the game's connection to %s (%s): %s after %.1f s\n", tconn_name(t), t->host, how, s);
}
enum { MAX_TCONN = 16 };
static TConn g_tc[MAX_TCONN];
static pthread_mutex_t g_tl = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_next_id = 1;

static TConn *conn_of(uint64_t obj) {  // the connection an nnsslSslConnection holds (its first 8 bytes: our id)
    if (!obj) return NULL;
    uint64_t id = *(uint64_t *)(uintptr_t)obj;
    pthread_mutex_lock(&g_tl);
    TConn *t = NULL;
    for (int i = 0; i < MAX_TCONN && !t; i++)
        if (g_tc[i].used && g_tc[i].id == id) t = &g_tc[i];
    pthread_mutex_unlock(&g_tl);
    return t;
}

static int bio_send(void *p, const unsigned char *b, size_t n) {
    TConn *t = p;
    int r = hn_io_send(t->sock, b, n, !t->nonblock, 60000);
    if (r >= 0) return r;
    return r == -11 ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
}
static int bio_recv(void *p, unsigned char *b, size_t n) {
    TConn *t = p;
    int r = hn_io_recv(t->sock, b, n, !t->nonblock, 60000);
    if (r >= 0) return r;  // (0: the server closed it)
    return r == -11 ? MBEDTLS_ERR_SSL_WANT_READ : r == -110 ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_NET_RECV_FAILED;
}

static mbedtls_x509_crt g_nx_ca;
static int g_nx_ca_state;  // 0 not loaded yet, 1 loaded, -1 failed
static mbedtls_x509_crt *nx_ca(void) {
    pthread_mutex_lock(&g_roots_lock);
    if (!g_nx_ca_state) {
        mbedtls_x509_crt_init(&g_nx_ca);
        g_nx_ca_state = mbedtls_x509_crt_parse(&g_nx_ca, (const unsigned char *)k_nextendo_ca, sizeof k_nextendo_ca) ? -1 : 1;
        if (g_nx_ca_state < 0) LOG("[tls] Nextendo's CA certificate didn't load\n");
    }
    pthread_mutex_unlock(&g_roots_lock);
    return g_nx_ca_state > 0 ? &g_nx_ca : NULL;
}

static bool pin_ok(const mbedtls_x509_crt *crt, char *seen, size_t n) {
    unsigned char der[4096];
    mbedtls_pk_context *pk = (mbedtls_pk_context *)&crt->pk;
    int len = mbedtls_pk_write_pubkey_der(pk, der, sizeof der);  // (written at the buffer's end)
    if (len <= 0) return false;
    uint8_t h[32];
    mbedtls_sha256(der + sizeof der - len, (size_t)len, h, 0);
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)seen, n, &olen, h, 32)) return false;
    seen[olen] = 0;
    for (int i = 0; k_pins[i]; i++)
        if (!strcmp(seen, k_pins[i])) return true;
    const char *e = getenv("LARECOMP_NX_PINS");
    if (e && !strcmp(e, "any")) return true;
    for (const char *q = e; q && *q;) {
        const char *end = strchr(q, ',');
        size_t l = end ? (size_t)(end - q) : strlen(q);
        if (l == olen && !strncmp(q, seen, l)) return true;
        q = end ? end + 1 : q + l;
    }
    return false;
}

static uint32_t tls_setup(TConn *t) {
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    t->ssl_ready = true;
    // Nextendo's servers: by a Nintendo name (the login server) or by their address (the game server the login hands
    // out, named by its IP) - the key is checked
    uint32_t redirected_ip;
    t->pinned = nextendo_redirect(t->host, &redirected_ip) || nextendo_is_server(hn_io_peer(t->sock));
    if (mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT))
        return SSL_RES(R_FAILED);
    mbedtls_ssl_conf_max_tls_version(&t->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_rng(&t->conf, rng, NULL);
    if (t->pinned) {  // (checked after: signed by Nextendo's CA - whatever name it's for - or a pinned key)
        mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
        if (nx_ca()) mbedtls_ssl_conf_ca_chain(&t->conf, nx_ca(), NULL);
    }
    else {
        mbedtls_x509_crt *ca = roots();
        mbedtls_ssl_conf_authmode(&t->conf, ca && (t->verify & 1) ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_OPTIONAL);
        if (ca) mbedtls_ssl_conf_ca_chain(&t->conf, ca, NULL);
    }
    if (t->alpn[0]) mbedtls_ssl_conf_alpn_protocols(&t->conf, t->alpn);
    if (mbedtls_ssl_setup(&t->ssl, &t->conf)) return SSL_RES(R_FAILED);
    if (t->host[0] && mbedtls_ssl_set_hostname(&t->ssl, t->host)) return SSL_RES(R_FAILED);
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
    return 0;
}

static uint32_t mbed_res(int r) {
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return SSL_RES(R_WOULD_BLOCK);
    if (r == MBEDTLS_ERR_SSL_TIMEOUT) return SSL_RES(R_TIMEOUT);
    if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == MBEDTLS_ERR_NET_CONN_RESET) return SSL_RES(R_CONN_CLOSED);
    return SSL_RES(R_FAILED);
}

static void in_play(TConn *t, bool on);
static void tconn_free(TConn *t) {
    in_play(t, false);
    if (t->ssl_ready) mbedtls_ssl_free(&t->ssl), mbedtls_ssl_config_free(&t->conf);
    if (t->sock >= 0) hn_io_close(t->sock);
    memset(t, 0, sizeof *t);
}

#define W_OK_PTR(p) ((p) >= GUEST_LO && (p) < GUEST_HI)
HLE_FUNC("nnsslInitialize", ssl_init) { c->x[0] = 0; }
HLE_FUNC("nnsslInitializeWithConcurrencyLimit", ssl_init2) { c->x[0] = 0; }
HLE_FUNC("nnsslFinalize", ssl_fini) { c->x[0] = 0; }
// Context::Create(this, SslVersion): our id in the object
HLE_FUNC("_ZN2nn3ssl7Context6CreateENS1_10SslVersionE", ssl_ctx_create) {
    pthread_mutex_lock(&g_tl);
    uint64_t id = g_next_id++;
    pthread_mutex_unlock(&g_tl);
    if (c->x[0]) *(uint64_t *)(uintptr_t)c->x[0] = id;
    c->x[0] = 0;
}
HLE_FUNC("nnsslContextCreate", ssl_ctx_create2) {
    pthread_mutex_lock(&g_tl);
    uint64_t id = g_next_id++;
    pthread_mutex_unlock(&g_tl);
    if (c->x[0]) *(uint64_t *)(uintptr_t)c->x[0] = id;
    c->x[0] = 0;
}
// ImportServerPki(this, u64 *id, cert, size, format): the game's own CA certificates - Nintendo's, not Nextendo's;
// kept out (the pins check Nextendo's key)
HLE_FUNC("_ZN2nn3ssl7Context15ImportServerPkiEPmPKcjNS0_17CertificateFormatE", ssl_import_pki) {
    static uint64_t next = 1;
    if (W_OK_PTR(c->x[1])) *(uint64_t *)(uintptr_t)c->x[1] = next++;
    c->x[0] = 0;
}
HLE_FUNC("nnsslContextDestroy", ssl_ctx_destroy) { c->x[0] = 0; }
HLE_FUNC("nnsslContextGetContextId", ssl_ctx_id) {
    if (W_OK_PTR(c->x[1]) && c->x[0]) *(uint64_t *)(uintptr_t)c->x[1] = *(uint64_t *)(uintptr_t)c->x[0];
    c->x[0] = 0;
}
// ConnectionCreate(conn, ctx)
HLE_FUNC("nnsslConnectionCreate", ssl_conn_create) {
    pthread_mutex_lock(&g_tl);
    TConn *t = NULL;
    for (int i = 0; i < MAX_TCONN && !t; i++)
        if (!g_tc[i].used) t = &g_tc[i];
    if (t) {
        memset(t, 0, sizeof *t);
        t->used = true, t->id = g_next_id++, t->sock = -1;
        t->ctx = c->x[1] ? *(uint64_t *)(uintptr_t)c->x[1] : 0;
        *(uint64_t *)(uintptr_t)c->x[0] = t->id;
    }
    pthread_mutex_unlock(&g_tl);
    c->x[0] = t ? 0 : SSL_RES(R_FAILED);
}
HLE_FUNC("nnsslConnectionDestroy", ssl_conn_destroy) {
    TConn *t = conn_of(c->x[0]);
    if (t) {
        tconn_end(t, "closed by the game", 0);
        pthread_mutex_lock(&g_tl);
        tconn_free(t);
        pthread_mutex_unlock(&g_tl);
    }
    c->x[0] = 0;
}
HLE_FUNC("nnsslConnectionGetConnectionId", ssl_conn_id) {
    TConn *t = conn_of(c->x[0]);
    if (W_OK_PTR(c->x[1])) *(uint64_t *)(uintptr_t)c->x[1] = t ? t->id : 0;
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}
// SetSocketDescriptor(conn, fd): the connection uses the socket; the game keeps its descriptor (it polls it)
HLE_FUNC("nnsslConnectionSetSocketDescriptor", ssl_conn_sock) {
    TConn *t = conn_of(c->x[0]);
    intptr_t s = t ? hn_share((int)c->x[1]) : -1;
    if (t && s >= 0) {
        if (t->sock >= 0) hn_io_close(t->sock);
        t->sock = s;
    }
    c->x[0] = t && s >= 0 ? 0 : SSL_RES(R_INVALID);
}
HLE_FUNC("nnsslConnectionSetHostName", ssl_conn_host) {
    TConn *t = conn_of(c->x[0]);
    if (t && c->x[1]) {
        size_t n = (size_t)(uint32_t)c->x[2];
        if (n >= sizeof t->host) n = sizeof t->host - 1;
        memcpy(t->host, (const char *)(uintptr_t)c->x[1], n);
        t->host[n] = 0;
    }
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}
HLE_FUNC("nnsslConnectionSetVerifyOption", ssl_conn_verify) {
    TConn *t = conn_of(c->x[0]);
    if (t) t->verify = (uint32_t)c->x[1];
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}
HLE_FUNC("nnsslConnectionSetIoMode", ssl_conn_iomode) {  // 1 blocking, 2 non-blocking
    TConn *t = conn_of(c->x[0]);
    if (t) t->nonblock = (uint32_t)c->x[1] == 2;
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}
HLE_FUNC("nnsslConnectionSetSessionCacheMode", ssl_conn_cache) { c->x[0] = conn_of(c->x[0]) ? 0 : SSL_RES(R_INVALID); }
HLE_FUNC("nnsslConnectionSetOption", ssl_conn_option) { c->x[0] = conn_of(c->x[0]) ? 0 : SSL_RES(R_INVALID); }
// SetNextAlpnProto(conn, protos, len): the wire format (length-prefixed names)
HLE_FUNC("nnsslConnectionSetNextAlpnProto", ssl_conn_alpn) {
    TConn *t = conn_of(c->x[0]);
    if (t && c->x[1]) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)c->x[1];
        uint32_t n = (uint32_t)c->x[2], i = 0;
        size_t w = 0;
        int k = 0;
        while (i < n && k < 8 && w + p[i] + 1 < sizeof t->alpn_store) {
            uint8_t l = p[i++];
            if (i + l > n) break;
            memcpy(t->alpn_store + w, p + i, l);
            t->alpn[k++] = t->alpn_store + w;
            w += l, t->alpn_store[w++] = 0, i += l;
        }
        t->alpn[k] = NULL;
    }
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}
// GetNextAlpnProto(conn, u32 *state, u8 *out, u32 *out_len, u32 cap): state 1 negotiated, 0 none
HLE_FUNC("nnsslConnectionGetNextAlpnProto", ssl_conn_alpn_get) {
    TConn *t = conn_of(c->x[0]);
    const char *a = t && t->handshaken ? mbedtls_ssl_get_alpn_protocol(&t->ssl) : NULL;
    uint32_t cap = (uint32_t)c->x[4], n = a ? (uint32_t)strlen(a) : 0;
    if (n > cap) n = cap;
    if (W_OK_PTR(c->x[1])) *(uint32_t *)(uintptr_t)c->x[1] = a ? 1 : 0;
    if (a && W_OK_PTR(c->x[2])) memcpy((void *)(uintptr_t)c->x[2], a, n);
    if (W_OK_PTR(c->x[3])) *(uint32_t *)(uintptr_t)c->x[3] = n;
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}
// DoHandshakeWithCertBuffer(conn, u32 *cert_size, u32 *cert_count)
HLE_FUNC("nnsslConnectionDoHandshakeWithCertBuffer", ssl_conn_handshake) {
    TConn *t = conn_of(c->x[0]);
    if (W_OK_PTR(c->x[1])) *(uint32_t *)(uintptr_t)c->x[1] = 0;
    if (W_OK_PTR(c->x[2])) *(uint32_t *)(uintptr_t)c->x[2] = 0;
    if (!t || t->sock < 0) { c->x[0] = SSL_RES(R_INVALID); return; }
    if (!t->ssl_ready) {
        uint32_t r = tls_setup(t);
        if (r) { c->x[0] = r; return; }
    }
    int r;
    while ((r = mbedtls_ssl_handshake(&t->ssl)) && !t->nonblock &&
           (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)) {}
    static int nlog;
    if (r) {
        uint32_t res = mbed_res(r);
        if (res != SSL_RES(R_WOULD_BLOCK) && nlog++ < 12)
            LOG("[tls] the game's connection to %s failed in its handshake (Mbed TLS %#x)\n", t->host, -r);
        c->x[0] = res;
        return;
    }
    char seen[64] = "";
    const mbedtls_x509_crt *peer = mbedtls_ssl_get_peer_cert(&t->ssl);
    uint32_t flags = mbedtls_ssl_get_verify_result(&t->ssl);
    bool by_ca = t->pinned && peer && nx_ca() && !(flags & ~(uint32_t)MBEDTLS_X509_BADCERT_CN_MISMATCH);
    bool ok = t->pinned ? by_ca || (peer && pin_ok(peer, seen, sizeof seen)) : !(t->verify & 1) || !flags;
    if (by_ca) snprintf(seen, sizeof seen, "signed by Nextendo's CA");
    t->verify_err = ok ? 0 : SSL_RES(R_VERIFY);
    if (nlog++ < 12)
        LOG("[tls] the game's connection to %s: %s%s%s\n", t->host, ok ? "secure" : "REFUSED - the server isn't Nextendo's",
            t->pinned ? (by_ca ? "; " : "; server key ") : "", t->pinned ? seen : "");
    if (!ok) { c->x[0] = SSL_RES(R_VERIFY); return; }
    t->handshaken = true, t->opened_ms = ms_now();
    if (t->pinned && t->host[0] >= '0' && t->host[0] <= '9') in_play(t, true);  // (the game server: Online Play)
    c->x[0] = 0;
}
HLE_FUNC("nnsslConnectionGetVerifyCertError", ssl_conn_verr) {
    TConn *t = conn_of(c->x[0]);
    if (W_OK_PTR(c->x[1])) *(uint32_t *)(uintptr_t)c->x[1] = t ? t->verify_err : 0;
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}
// Read / Peek (conn, buf, int *out, u32 len)
static void tls_read(Cpu *c, bool peek) {
    TConn *t = conn_of(c->x[0]);
    int *outn = W_OK_PTR(c->x[2]) ? (int *)(uintptr_t)c->x[2] : NULL;
    if (outn) *outn = 0;
    if (!t || !t->handshaken) { c->x[0] = SSL_RES(R_INVALID); return; }
    uint8_t *buf = (uint8_t *)(uintptr_t)c->x[1];
    uint32_t len = (uint32_t)c->x[3];
    if (!t->peek_len) {
        int r;
        while ((r = mbedtls_ssl_read(&t->ssl, t->peek, sizeof t->peek)) < 0 && !t->nonblock &&
               (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)) {}
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == 0) {  // (the end: 0 bytes)
            tconn_end(t, "ended by the server", 0);
            c->x[0] = 0;
            return;
        }
        if (r < 0) {
            uint32_t res = mbed_res(r);
            if (res != SSL_RES(R_WOULD_BLOCK)) tconn_end(t, "broke while reading", r);
            c->x[0] = res;
            return;
        }
        t->peek_len = r;
        tap(t, true, t->peek, r);
    }
    int n = t->peek_len < (int)len ? t->peek_len : (int)len;
    memcpy(buf, t->peek, (size_t)n);
    if (!peek) memmove(t->peek, t->peek + n, (size_t)(t->peek_len - n)), t->peek_len -= n;
    if (outn) *outn = n;
    c->x[0] = 0;
}
HLE_FUNC("nnsslConnectionRead", ssl_conn_read) { tls_read(c, false); }
HLE_FUNC("nnsslConnectionPeek", ssl_conn_peek) { tls_read(c, true); }
HLE_FUNC("nnsslConnectionWrite", ssl_conn_write) {
    TConn *t = conn_of(c->x[0]);
    int *outn = W_OK_PTR(c->x[2]) ? (int *)(uintptr_t)c->x[2] : NULL;
    if (outn) *outn = 0;
    if (!t || !t->handshaken) { c->x[0] = SSL_RES(R_INVALID); return; }
    if (ENV("LARECOMP_NX_FAKE")) {  // (testing without an account: its made-up token never leaves)
        static int nlog;
        if (nlog++ < 4) LOG("[tls] (test, no account) the game's %u bytes to %s not sent\n", (uint32_t)c->x[3], t->host);
        c->x[0] = SSL_RES(R_CONN_CLOSED);
        return;
    }
    int r;
    while ((r = mbedtls_ssl_write(&t->ssl, (const unsigned char *)(uintptr_t)c->x[1], (uint32_t)c->x[3])) < 0 &&
           !t->nonblock && (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)) {}
    if (r < 0) {
        uint32_t res = mbed_res(r);
        if (res != SSL_RES(R_WOULD_BLOCK)) tconn_end(t, "broke while sending", r);
        c->x[0] = res;
        return;
    }
    tap(t, false, (const uint8_t *)(uintptr_t)c->x[1], r);
    if (outn) *outn = r;
    c->x[0] = 0;
}
HLE_FUNC("nnsslConnectionPending", ssl_conn_pending) {
    TConn *t = conn_of(c->x[0]);
    int n = t && t->handshaken ? t->peek_len + (int)mbedtls_ssl_get_bytes_avail(&t->ssl) : 0;
    if (W_OK_PTR(c->x[1])) *(int *)(uintptr_t)c->x[1] = n;
    c->x[0] = t ? 0 : SSL_RES(R_INVALID);
}

RT_ON_RESET(nxtls_reset) {
    pthread_mutex_lock(&g_tl);
    for (int i = 0; i < MAX_TCONN; i++)
        if (g_tc[i].used) tconn_free(&g_tc[i]);
    pthread_mutex_unlock(&g_tl);
}
#endif
