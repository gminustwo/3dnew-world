// Online Play through Nextendo Network (issue #13): the game's own Online Play - its NEX login, matchmaking and Pia
// sessions - reaches Nextendo's servers (nextendo.network) instead of Nintendo's retired ones. The game is unchanged;
// the runtime supplies what a Switch linked to Nextendo would:
//   - the player's Nextendo account: OAuth 2.0 sign-in in the system browser (PKCE, a loopback redirect), its tokens in
//     <data root>/nextendo_account.json; the game's network service account and its id token, an RS256 JWT signed
//     here whose "nnex" claim carries the account's game token (nextendo.c)
//   - name lookups: Nintendo's server names resolve to Nextendo's server (and its second NAT-check address), sockets
//     on the host's for the internet (hostnet.c)
//   - TLS for the game's connections on Mbed TLS: Nextendo presents certificates for Nintendo's names, so its server
//     key is pinned instead of a certificate chain checked (nxtls.c); HTTPS for the account API, checked against the
//     system's roots
// Clean-room: written from Nextendo's public developer pages and the behavior of its public servers; no Nextendo client
// code (Ryujinx-Nextendo, Citron-Nextendo, Prelude) is used. No console keys, certificates or Nintendo servers.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------- nextendo.c: the account
bool nextendo_built(void);                 // this build has the Nextendo client (Mbed TLS)
bool nextendo_has_client_id(void);         // and an OAuth application id to sign in with
bool nextendo_signed_in(void);             // a Nextendo account is signed in
bool nextendo_online(void);                // signed in and on: the game's Online Play goes to Nextendo
bool nextendo_busy(void);                  // signing in (the browser is open) or out
void nextendo_sign_in(void);               // opens Nextendo's sign-in page; the rest happens on its own thread
void nextendo_sign_in_phone(void);         // the same with a phone: the menu shows nextendo_phone_url as a QR code
bool nextendo_phone_url(char *out, size_t n); // the QR code's text while the phone sign-in waits (false: none)
void nextendo_cancel(void);                // stops waiting for the browser
void nextendo_sign_out(void);              // forgets the account's tokens (on this computer)
void nextendo_status(char *out, size_t n); // one line for the menu
// DNS: a Nintendo server name -> the Nextendo address it goes to (host order); false: not one of theirs
bool nextendo_redirect(const char *name, uint32_t *ip);
bool nextendo_is_server(uint32_t ip);      // one of Nextendo's addresses (host order), while online
// A UDP port to or from ip (host order) as the game's NAT check should see it: Nextendo's NAT-check ports 10025 and
// 10125 swapped while its main address answers only on 10125 (nextendo.c); any other port or address unchanged
uint16_t nextendo_nat_port(uint32_t ip, uint16_t port);
void nextendo_activity(void);              // the game used an internet socket: presence is kept while it does
bool nextendo_notice(char *out, size_t n); // an error the game just showed (its code and what it means), for a while
// The game asked for the internet (Online Play) and isn't online: why, and where to sign in, over the game for a while
// (a Switch would show its own connection screen; without one the game just went back to its menu)
void nextendo_offline_notice(void);
// A note over the game for ms (as the error notes): a head line and a line under it (body may be NULL)
void nextendo_show_note(const char *head, const char *body, int ms);
// An online room starts (on) or ends: which of the player's settings it sets aside, over the game (netplay.c)
void netplay_lock_note(bool on);
// In Online Play's rooms (the game connected to Nextendo's game server, nxtls.c): every player's game must step the
// same, so the view and the options that change the game's step are the game's own (netplay.c netplay_view_locked)
bool nextendo_in_play(void);

// ---------------------------------------------------------------- hostnet.c: the game's internet sockets
// Descriptors after runtime/hle/netplay.c's virtual ones (Local Wireless Play's, 3..66). Each call returns a value
// >= 0, or -errno with the Switch's numbers (Linux's); netplay.c's nn::socket functions call these for them.
enum { HN_FD_BASE = 67, HN_MAX = 64 };
bool hn_is(int fd);
int hn_socket(int type, int proto);
int hn_bind(int fd, uint32_t ip, uint16_t port);           // (ip / port: host order)
int hn_connect(int fd, uint32_t ip, uint16_t port);
int hn_listen(int fd, int backlog);
int hn_accept(int fd, uint32_t *ip, uint16_t *port);
int hn_send(int fd, const void *buf, size_t len, int flags, bool to, uint32_t ip, uint16_t port);
int hn_recv(int fd, void *buf, size_t len, int flags, uint32_t *ip, uint16_t *port);
int hn_shutdown(int fd, int how);
int hn_close(int fd);
int hn_setsockopt(int fd, int level, int name, const void *val, uint32_t len);
int hn_getsockopt(int fd, int level, int name, void *val, uint32_t *len);
int hn_fcntl(int fd, int cmd, int arg);
int hn_sockname(int fd, bool peer, uint32_t *ip, uint16_t *port);
int hn_poll(uint8_t *fds, int n, int timeout_ms);          // the Switch's pollfd array ({int fd; short ev, rev})
int hn_poll_now(uint8_t *fds, int n);                      // (one look, no wait: a poll mixing both kinds)
// A name -> IPv4 address (host order), with the Nextendo redirect: 0, or -1
int hn_resolve(const char *name, uint32_t *ip);
uint32_t hn_local_ip(void);                                 // this computer's address toward the internet, 0 unknown
// For TLS on a game socket (nxtls.c): the socket, shared with the game's descriptor (which the game keeps polling and
// closes itself, as on a Switch), and its I/O - block: wait up to timeout_ms (< 0: no limit); -errno. hn_io_close: the
// TLS connection is done with it (closed once the game's descriptor is too).
intptr_t hn_share(int fd);
int hn_io_send(intptr_t h, const void *b, size_t n, bool block, int timeout_ms);
int hn_io_recv(intptr_t h, void *b, size_t n, bool block, int timeout_ms);
void hn_io_close(intptr_t h);
uint32_t hn_io_peer(intptr_t h);           // the address it's connected to (host order), 0 none

// ---------------------------------------------------------------- nxtls.c: HTTPS and the game's TLS
// One HTTPS request to url (headers: "Name: value\r\n" lines, or NULL): the HTTP status, or -1 (no answer). *out gets
// the body (malloc'd, NUL-terminated; free it), if out isn't NULL.
int nx_https(const char *method, const char *url, const char *headers, const char *body, size_t body_len, char **out,
             size_t *out_len);
bool nx_random(void *buf, size_t n);                        // cryptographic random bytes
void nx_sha256(const void *data, size_t n, uint8_t out[32]);
// The id token: an RS256 JWT of these claims (a JSON object), signed by a key made for this run
bool nx_jwt(const char *claims_json, char *out, size_t n);

#ifdef __cplusplus
}
#endif
