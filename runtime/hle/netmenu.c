// The game's own Connect and Play menu as the online one. The game's Online Play went through Nintendo's servers (and
// Nextendo Network's, until it closed); its Local Wireless Play is what this port carries over the internet
// (runtime/hle/netplay.c: rooms on the room service). So, in the game's own menu (its layout RCS_PauseNetwork):
//   - Online Play (the top button) opens the online rooms: the game takes it the way it takes Local Wireless Play;
//     Local Wireless Play is grayed out (the button's own Disable look) and the cursor doesn't go to it
//   - the Online Play box has three buttons: Join Game, Create Open Room (listed for everyone), Create Closed Room
//     (joined with its code only: the host sees the code over the game) - a third button added to the layout
//   - Join Game asks, in the game's Online Play password box (unused now): Join an Open Room (the room list holds
//     the fullest open room that has space) or Enter a Room Code (the port's keyboard, then that room in the list)
//   - "Local Wireless Play" in the game's other texts (the character select's badge, the pause menu's End ...)
//     reads as the game's own "Online Play" in every language
// The game files that does it are built at startup from the player's own (the layout and each language's message
// files) into cache/netmenu/romfs, served after every mod's (runtime/services/fs.c). A mod with any of them: the
// menu stays as the game has it. The code side: tools/patches.py NETMENU hooks call rt_netmenu.
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../platform.h"  // (Windows: POSIX mkdir)
#include "../gamever.h"
#include "../hle.h"
#include "../rt.h"
#include "netmenu.h"

volatile int g_netmenu_public = -1;
volatile int g_netmenu_join;
char g_netmenu_code[8];

static uint64_t mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

#define NM_VERSION 1  // the files built (a change rebuilds them for everyone)
#define NM_DIR "cache/netmenu"
#define NM_ROOT NM_DIR "/romfs"

// ------------------------------------------------------------------ small helpers
typedef struct { uint8_t *p; size_t n, cap; } Buf;
static void put(Buf *b, const void *d, size_t n) {
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 256;
        b->p = realloc(b->p, b->cap);
    }
    if (d) memcpy(b->p + b->n, d, n);
    else memset(b->p + b->n, 0, n);
    b->n += n;
}
static void put32(Buf *b, uint32_t v) { put(b, &v, 4); }  // (little-endian hosts only, as the game files)
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static uint8_t *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = sz > 0 ? malloc((size_t)sz) : NULL;
    if (d && fread(d, 1, (size_t)sz, f) != (size_t)sz) free(d), d = NULL;
    fclose(f);
    if (d) *n = (size_t)sz;
    return d;
}
static void mkdirs(const char *path) {  // every folder of path (a file's: up to its last /)
    char p[1100];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
}
static bool write_all(const char *path, const uint8_t *d, size_t n) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    mkdirs(path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(d, 1, n, f) == n;
    ok = fclose(f) == 0 && ok;
    remove(path);
    return ok && rename(tmp, path) == 0;
}

// ------------------------------------------------------------------ Yaz0
static uint8_t *yaz0_dec(const uint8_t *d, size_t n, size_t *out_n) {
    if (n < 16 || memcmp(d, "Yaz0", 4)) {  // (stored as is)
        uint8_t *o = malloc(n ? n : 1);
        memcpy(o, d, n);
        *out_n = n;
        return o;
    }
    size_t len = be32(d + 4), s = 16, p = 0;
    uint8_t *o = malloc(len ? len : 1);
    while (p < len && s < n) {
        uint8_t code = d[s++];
        for (int b = 0; b < 8 && p < len; b++) {
            if (code & (0x80 >> b)) {
                if (s >= n) goto bad;
                o[p++] = d[s++];
                continue;
            }
            if (s + 1 >= n) goto bad;
            uint8_t b1 = d[s], b2 = d[s + 1];
            s += 2;
            size_t dist = (((size_t)b1 & 15) << 8 | b2) + 1, cnt = b1 >> 4;
            if (!cnt) {
                if (s >= n) goto bad;
                cnt = (size_t)d[s++] + 0x12;
            } else cnt += 2;
            if (dist > p) goto bad;
            while (cnt-- && p < len) o[p] = o[p - dist], p++;
        }
    }
    if (p == len) { *out_n = len; return o; }
bad:
    free(o);
    return NULL;
}
static void yaz0_store(Buf *out, const uint8_t *d, size_t n) {  // (the game reads it as any Yaz0: no compression)
    uint8_t h[16] = {'Y', 'a', 'z', '0', (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    put(out, h, 16);
    for (size_t i = 0; i < n; i += 8) {
        size_t k = n - i < 8 ? n - i : 8;
        uint8_t flags = (uint8_t)(0xFF << (8 - k));
        put(out, &flags, 1);
        put(out, d + i, k);
    }
}

// ------------------------------------------------------------------ SARC (little-endian)
typedef struct { const uint8_t *d; size_t n; uint32_t data_off; int cnt; size_t nodes, names; } Sarc;
static bool sarc_open(Sarc *s, const uint8_t *d, size_t n) {
    if (n < 0x20 || memcmp(d, "SARC", 4) || d[6] != 0xFF || d[7] != 0xFE) return false;
    s->d = d, s->n = n;
    s->data_off = rd32(d + 0xC);
    s->cnt = rd16(d + 0x14 + 6);
    s->nodes = 0x14 + 12;
    s->names = s->nodes + 16 * (size_t)s->cnt + 8;
    return s->names <= n && s->data_off <= n;
}
static const char *sarc_name(const Sarc *s, int i) {
    uint32_t attr = rd32(s->d + s->nodes + 16 * (size_t)i + 4);
    if (!(attr & 0x01000000)) return "";
    size_t p = s->names + (size_t)(attr & 0xFFFFFF) * 4;
    return p < s->n ? (const char *)s->d + p : "";
}
static bool sarc_file(const Sarc *s, const char *name, const uint8_t **p, size_t *len) {
    for (int i = 0; i < s->cnt; i++) {
        if (strcmp(sarc_name(s, i), name)) continue;
        uint32_t a = rd32(s->d + s->nodes + 16 * (size_t)i + 8), b = rd32(s->d + s->nodes + 16 * (size_t)i + 12);
        if ((size_t)s->data_off + b > s->n || a > b) return false;
        *p = s->d + s->data_off + a, *len = b - a;
        return true;
    }
    return false;
}
typedef struct { const char *name; const uint8_t *d; size_t n; } Repl;
// A copy with some files' contents replaced; every file keeps its alignment (its offset's low bits, up to 0x2000)
static void sarc_replace(Buf *out, const Sarc *s, const Repl *r, int nr) {
    int *order = malloc(sizeof(int) * (size_t)(s->cnt ? s->cnt : 1));
    for (int i = 0; i < s->cnt; i++) order[i] = i;
    for (int i = 1; i < s->cnt; i++)  // (by data offset: insertion sort, archives are small)
        for (int j = i; j > 0 && rd32(s->d + s->nodes + 16 * (size_t)order[j] + 8) <
                                      rd32(s->d + s->nodes + 16 * (size_t)order[j - 1] + 8); j--) {
            int t = order[j]; order[j] = order[j - 1]; order[j - 1] = t;
        }
    out->n = 0;
    put(out, s->d, s->data_off);
    for (int k = 0; k < s->cnt; k++) {
        int i = order[k];
        size_t node = s->nodes + 16 * (size_t)i;
        uint32_t a = rd32(s->d + node + 8), b = rd32(s->d + node + 12);
        const uint8_t *src = s->d + s->data_off + a;
        size_t len = b - a;
        for (int q = 0; q < nr; q++)
            if (!strcmp(sarc_name(s, i), r[q].name)) src = r[q].d, len = r[q].n;
        size_t abs = (size_t)s->data_off + a, al = 1;
        while (al < 0x2000 && abs % (al * 2) == 0) al *= 2;
        put(out, NULL, (al - out->n % al) % al);
        uint32_t na = (uint32_t)(out->n - s->data_off), nb = (uint32_t)(na + len);
        memcpy(out->p + node + 8, &na, 4);
        memcpy(out->p + node + 12, &nb, 4);
        put(out, src, len);
    }
    uint32_t total = (uint32_t)out->n;
    memcpy(out->p + 8, &total, 4);
    free(order);
}

// ------------------------------------------------------------------ MSBT (little-endian, UTF-16)
typedef struct { const char *label; const uint8_t *raw; size_t n; } Msg;
static bool msbt_get(const uint8_t *d, size_t n, const char *label, const uint8_t **raw, size_t *len) {
    if (n < 0x20 || memcmp(d, "MsgStdBn", 8)) return false;
    const uint8_t *lbl = NULL, *txt = NULL;
    size_t lbl_n = 0, txt_n = 0;
    for (size_t p = 0x20, k = 0; k < rd16(d + 0xE) && p + 16 <= n; k++) {
        size_t sz = rd32(d + p + 4);
        if (p + 16 + sz > n) return false;
        if (!memcmp(d + p, "LBL1", 4)) lbl = d + p + 16, lbl_n = sz;
        if (!memcmp(d + p, "TXT2", 4)) txt = d + p + 16, txt_n = sz;
        p = (p + 16 + sz + 15) & ~(size_t)15;
    }
    if (!lbl || !txt || lbl_n < 4 || txt_n < 4) return false;
    uint32_t nb = rd32(lbl), msgs = rd32(txt);
    size_t ll = strlen(label);
    for (uint32_t g = 0; g < nb && 12 + 8 * (size_t)g <= lbl_n; g++) {
        uint32_t cnt = rd32(lbl + 4 + 8 * g), q = rd32(lbl + 8 + 8 * g);
        for (uint32_t i = 0; i < cnt && q < lbl_n; i++) {
            uint8_t l = lbl[q];
            if ((size_t)q + 5 + l > lbl_n) return false;
            uint32_t idx = rd32(lbl + q + 1 + l);
            if (l == ll && !memcmp(lbl + q + 1, label, l)) {
                if (idx >= msgs || 8 + 4 * (size_t)idx > txt_n) return false;
                uint32_t a = rd32(txt + 4 + 4 * idx), e = idx + 1 < msgs ? rd32(txt + 8 + 4 * idx) : (uint32_t)txt_n;
                if (a > e || e > txt_n) return false;
                *raw = txt + a, *len = e - a;
                return true;
            }
            q += 5 + l;
        }
    }
    return false;
}
static uint32_t label_hash(const char *s, uint32_t n) {
    uint32_t h = 0;
    for (; *s; s++) h = h * 0x492 + (uint8_t)*s;
    return h % n;
}
// A copy with messages changed (set) and added (add: each a new label with like's style); false if it isn't one
static bool msbt_edit(Buf *out, const uint8_t *d, size_t n, const Msg *set, int nset, const Msg *add, const char *like,
                      int nadd) {
    if (n < 0x20 || memcmp(d, "MsgStdBn", 8) || d[8] != 0xFF || d[9] != 0xFE) return false;
    int nsec = rd16(d + 0xE);
    if (nsec > 16) return false;
    struct { const uint8_t *hdr, *body; size_t n; } sec[16];
    int lbl = -1, txt = -1, tsy = -1;
    for (size_t p = 0x20, k = 0; (int)k < nsec; k++) {
        if (p + 16 > n) return false;
        size_t sz = rd32(d + p + 4);
        if (p + 16 + sz > n) return false;
        sec[k].hdr = d + p, sec[k].body = d + p + 16, sec[k].n = sz;
        if (!memcmp(d + p, "LBL1", 4)) lbl = (int)k;
        if (!memcmp(d + p, "TXT2", 4)) txt = (int)k;
        if (!memcmp(d + p, "TSY1", 4)) tsy = (int)k;
        p = (p + 16 + sz + 15) & ~(size_t)15;
    }
    if (lbl < 0 || txt < 0) return false;
    // the labels, by bucket
    const uint8_t *L = sec[lbl].body;
    uint32_t nb = rd32(L);
    if (nb == 0 || 4 + 8 * (size_t)nb > sec[lbl].n) return false;
    typedef struct { char name[64]; uint32_t idx; int bucket; } Lab;
    int nlab = 0, cap = 64;
    Lab *lab = malloc(sizeof(Lab) * (size_t)cap);
    for (uint32_t g = 0; g < nb; g++) {
        uint32_t cnt = rd32(L + 4 + 8 * g), q = rd32(L + 8 + 8 * g);
        for (uint32_t i = 0; i < cnt; i++) {
            if (q >= sec[lbl].n) goto bad;
            uint8_t l = L[q];
            if ((size_t)q + 5 + l > sec[lbl].n || l >= 64) goto bad;
            if (nlab == cap) cap *= 2, lab = realloc(lab, sizeof(Lab) * (size_t)cap);
            memcpy(lab[nlab].name, L + q + 1, l);
            lab[nlab].name[l] = 0;
            lab[nlab].idx = rd32(L + q + 1 + l);
            lab[nlab].bucket = (int)g;
            nlab++;
            q += 5 + l;
        }
    }
    // the messages
    const uint8_t *T = sec[txt].body;
    uint32_t nmsg = rd32(T);
    if (4 + 4 * (size_t)nmsg > sec[txt].n) goto bad;
    const uint8_t **mp = malloc(sizeof(*mp) * (nmsg + (size_t)nadd + 1));
    size_t *ml = malloc(sizeof(*ml) * (nmsg + (size_t)nadd + 1));
    for (uint32_t i = 0; i < nmsg; i++) {
        uint32_t a = rd32(T + 4 + 4 * i), e = i + 1 < nmsg ? rd32(T + 8 + 4 * i) : (uint32_t)sec[txt].n;
        if (a > e || e > sec[txt].n) { free(mp), free(ml); goto bad; }
        mp[i] = T + a, ml[i] = e - a;
    }
    int found = 0;
    for (int k = 0; k < nset; k++)
        for (int i = 0; i < nlab; i++)
            if (!strcmp(lab[i].name, set[k].label) && lab[i].idx < nmsg) mp[lab[i].idx] = set[k].raw, ml[lab[i].idx] = set[k].n, found++;
    uint32_t like_idx = 0;
    for (int i = 0; like && i < nlab; i++)
        if (!strcmp(lab[i].name, like)) like_idx = lab[i].idx;
    uint32_t total = nmsg;
    for (int k = 0; k < nadd; k++) {
        bool have = false;
        for (int i = 0; i < nlab; i++) have |= !strcmp(lab[i].name, add[k].label);
        if (have) continue;
        if (nlab == cap) cap *= 2, lab = realloc(lab, sizeof(Lab) * (size_t)cap);
        snprintf(lab[nlab].name, sizeof lab[nlab].name, "%s", add[k].label);
        lab[nlab].idx = total;
        lab[nlab].bucket = (int)label_hash(add[k].label, nb);
        nlab++;
        mp[total] = add[k].raw, ml[total] = add[k].n;
        total++;
    }
    // rebuild: the header, then each section (LBL1, TXT2 and TSY1 made again), 16-aligned with 0xAB
    Buf nl = {0}, nt = {0}, ns = {0};
    put32(&nl, nb);
    Buf entries = {0};
    for (uint32_t g = 0; g < nb; g++) {
        uint32_t cnt = 0, off = (uint32_t)(4 + 8 * nb + entries.n);
        for (int i = 0; i < nlab; i++) {
            if (lab[i].bucket != (int)g) continue;
            uint8_t l = (uint8_t)strlen(lab[i].name);
            put(&entries, &l, 1);
            put(&entries, lab[i].name, l);
            put32(&entries, lab[i].idx);
            cnt++;
        }
        put32(&nl, cnt);
        put32(&nl, off);
    }
    put(&nl, entries.p, entries.n);
    put32(&nt, total);
    uint32_t o = 4 + 4 * total;
    for (uint32_t i = 0; i < total; i++) put32(&nt, o), o += (uint32_t)ml[i];
    for (uint32_t i = 0; i < total; i++) put(&nt, mp[i], ml[i]);
    if (tsy >= 0) {
        put(&ns, sec[tsy].body, sec[tsy].n);
        for (uint32_t i = nmsg; i < total; i++)
            put(&ns, 4 * (size_t)like_idx + 4 <= sec[tsy].n ? sec[tsy].body + 4 * like_idx : (const uint8_t *)"\0\0\0\0", 4);
    }
    out->n = 0;
    put(out, d, 0x20);
    for (int k = 0; k < nsec; k++) {
        const Buf *b = k == lbl ? &nl : k == txt ? &nt : k == tsy ? &ns : NULL;
        const uint8_t *body = b ? b->p : sec[k].body;
        uint32_t sz = (uint32_t)(b ? b->n : sec[k].n);
        put(out, sec[k].hdr, 4);
        put32(out, sz);
        put(out, sec[k].hdr + 8, 8);
        put(out, body, sz);
        while (out->n % 16) put(out, "\xAB", 1);
    }
    uint32_t fsz = (uint32_t)out->n;
    memcpy(out->p + 0x12, &fsz, 4);
    free(nl.p), free(nt.p), free(ns.p), free(entries.p), free(mp), free(ml), free(lab);
    return found == nset;
bad:
    free(lab);
    return false;
}

// UTF-8 -> the message's UTF-16, in the model's style: its leading tags (the colors CJK texts open with; not ruby,
// which belongs to the model's own words) and its closing color tag kept around the new words
static void styled(Buf *out, const uint8_t *model, size_t mn, const char *text) {
    out->n = 0;
    size_t i = 0;
    while (i + 8 <= mn && rd16(model + i) == 0x0E) {
        uint16_t grp = rd16(model + i + 2), typ = rd16(model + i + 4), ln = rd16(model + i + 6);
        if ((grp == 0 && typ == 0) || i + 8 + ln > mn) break;
        put(out, model + i, 8 + (size_t)ln);
        i += 8 + (size_t)ln;
    }
    bool lead = i > 0;
    for (const uint8_t *s = (const uint8_t *)text; *s;) {
        uint32_t cp = *s++;
        if (cp >= 0xC0) {
            int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : 1;
            cp &= 0x3F >> more;
            while (more-- && (*s & 0xC0) == 0x80) cp = cp << 6 | (*s++ & 0x3F);
        }
        uint16_t u = cp < 0x10000 ? (uint16_t)cp : 0xFFFD;
        put(out, &u, 2);
    }
    size_t body = mn >= 2 && !rd16(model + mn - 2) ? mn - 2 : mn;
    if (lead)  // (the last tag, if it ends the model: a color's reset)
        for (size_t k = 0; k + 8 <= body; k += 2)
            if (rd16(model + k) == 0x0E && k + 8 + rd16(model + k + 6) == body && rd16(model + k + 2) == 0 &&
                rd16(model + k + 4) == 1) {
                put(out, model + k, body - k);
                break;
            }
    put(out, "\0", 2);
}

// ------------------------------------------------------------------ the words
// Create Open Room, Create Closed Room, Join an Open Room, Enter a Room Code, the Join Game box's note (two lines)
// - the game's own where it has them: Online Play, Join Game (that box's header), End Online Play
typedef struct { const char *folder; const char *w[5]; } Words;
static const Words WORDS[] = {
    {"UsEn", {"Create Open Room", "Create Closed Room", "Join an Open Room", "Enter a Room Code",
              "Anyone can join an open room. For a closed room,\nenter the code its host gives you."}},
    {"EuDe", {"Offenen Raum erstellen", "Privaten Raum erstellen", "Offenem Raum beitreten", "Raumcode eingeben",
              "Einem offenen Raum kann jeder beitreten. F\xc3\xbcr einen\nprivaten Raum gib den Code seines Gastgebers ein."}},
    {"EuEs", {"Crear partida abierta", "Crear partida cerrada", "Unirse a una abierta", "Introducir un c\xc3\xb3" "digo",
              "Cualquiera puede unirse a una partida abierta. Para\nuna cerrada, introduce el c\xc3\xb3" "digo de su anfitri\xc3\xb3n."}},
    {"UsEs", {"Crear partida abierta", "Crear partida cerrada", "Unirse a una abierta", "Ingresar un c\xc3\xb3" "digo",
              "Cualquiera puede unirse a una partida abierta. Para\nuna cerrada, ingresa el c\xc3\xb3" "digo de su anfitri\xc3\xb3n."}},
    {"EuFr", {"Cr\xc3\xa9" "er un groupe ouvert", "Cr\xc3\xa9" "er un groupe ferm\xc3\xa9", "Rejoindre un groupe ouvert",
              "Saisir un code", "Tout le monde peut rejoindre un groupe ouvert.\nPour un groupe ferm\xc3\xa9, saisissez le code de l'h\xc3\xb4te."}},
    {"UsFr", {"Cr\xc3\xa9" "er un groupe ouvert", "Cr\xc3\xa9" "er un groupe ferm\xc3\xa9", "Rejoindre un groupe ouvert",
              "Entrer un code", "Tout le monde peut rejoindre un groupe ouvert.\nPour un groupe ferm\xc3\xa9, entrez le code de l'h\xc3\xb4te."}},
    {"EuIt", {"Crea stanza aperta", "Crea stanza chiusa", "Unisciti a una aperta", "Inserisci un codice",
              "Chiunque pu\xc3\xb2 unirsi a una stanza aperta. Per una\nchiusa, inserisci il codice di chi la ospita."}},
    {"EuNl", {"Open kamer maken", "Gesloten kamer maken", "Naar een open kamer", "Kamercode invoeren",
              "Iedereen kan meedoen in een open kamer. Voor een\ngesloten kamer voer je de code van de host in."}},
    {"EuPt", {"Criar sala aberta", "Criar sala fechada", "Entrar numa sala aberta", "Introduzir um c\xc3\xb3" "digo",
              "Qualquer pessoa pode entrar numa sala aberta.\nPara uma fechada, introduz o c\xc3\xb3" "digo do anfitri\xc3\xa3o."}},
    {"EuRu", {"\xd0\xa1\xd0\xbe\xd0\xb7\xd0\xb4\xd0\xb0\xd1\x82\xd1\x8c \xd0\xbe\xd1\x82\xd0\xba\xd1\x80\xd1\x8b\xd1\x82\xd1\x83\xd1\x8e \xd0\xb3\xd1\x80\xd1\x83\xd0\xbf\xd0\xbf\xd1\x83",
              "\xd0\xa1\xd0\xbe\xd0\xb7\xd0\xb4\xd0\xb0\xd1\x82\xd1\x8c \xd0\xb7\xd0\xb0\xd0\xba\xd1\x80\xd1\x8b\xd1\x82\xd1\x83\xd1\x8e \xd0\xb3\xd1\x80\xd1\x83\xd0\xbf\xd0\xbf\xd1\x83",
              "\xd0\x92 \xd0\xbe\xd1\x82\xd0\xba\xd1\x80\xd1\x8b\xd1\x82\xd1\x83\xd1\x8e \xd0\xb3\xd1\x80\xd1\x83\xd0\xbf\xd0\xbf\xd1\x83",
              "\xd0\x92\xd0\xb2\xd0\xb5\xd1\x81\xd1\x82\xd0\xb8 \xd0\xba\xd0\xbe\xd0\xb4 \xd0\xb3\xd1\x80\xd1\x83\xd0\xbf\xd0\xbf\xd1\x8b",
              "\xd0\x92 \xd0\xbe\xd1\x82\xd0\xba\xd1\x80\xd1\x8b\xd1\x82\xd1\x83\xd1\x8e \xd0\xb3\xd1\x80\xd1\x83\xd0\xbf\xd0\xbf\xd1\x83 \xd0\xbc\xd0\xbe\xd0\xb6\xd0\xb5\xd1\x82 \xd0\xb2\xd0\xbe\xd0\xb9\xd1\x82\xd0\xb8 \xd0\xbb\xd1\x8e\xd0\xb1\xd0\xbe\xd0\xb9. \xd0\x94\xd0\xbb\xd1\x8f \xd0\xb7\xd0\xb0\xd0\xba\xd1\x80\xd1\x8b\xd1\x82\xd0\xbe\xd0\xb9\n"
              "\xd0\xb2\xd0\xb2\xd0\xb5\xd0\xb4\xd0\xb8\xd1\x82\xd0\xb5 \xd0\xba\xd0\xbe\xd0\xb4, \xd0\xba\xd0\xbe\xd1\x82\xd0\xbe\xd1\x80\xd1\x8b\xd0\xb9 \xd0\xb4\xd0\xb0\xd1\x81\xd1\x82 \xd0\xb5\xd1\x91 \xd1\x85\xd0\xbe\xd0\xb7\xd1\x8f\xd0\xb8\xd0\xbd."}},
    {"JpJa", {"\xe3\x82\xaa\xe3\x83\xbc\xe3\x83\x97\xe3\x83\xb3\xe3\x81\xaa \xe3\x81\xb8\xe3\x82\x84\xe3\x82\x92 \xe3\x81\xa4\xe3\x81\x8f\xe3\x82\x8b",
              "\xe3\x81\xaa\xe3\x81\x84\xe3\x81\x97\xe3\x82\x87\xe3\x81\xae \xe3\x81\xb8\xe3\x82\x84\xe3\x82\x92 \xe3\x81\xa4\xe3\x81\x8f\xe3\x82\x8b",
              "\xe3\x82\xaa\xe3\x83\xbc\xe3\x83\x97\xe3\x83\xb3\xe3\x81\xaa \xe3\x81\xb8\xe3\x82\x84\xe3\x81\xab \xe3\x81\x84\xe3\x81\x8f",
              "\xe3\x81\xb8\xe3\x82\x84\xe3\x81\xae \xe3\x82\xb3\xe3\x83\xbc\xe3\x83\x89\xe3\x82\x92 \xe3\x81\x84\xe3\x82\x8c\xe3\x82\x8b",
              "\xe3\x82\xaa\xe3\x83\xbc\xe3\x83\x97\xe3\x83\xb3\xe3\x81\xaa \xe3\x81\xb8\xe3\x82\x84\xe3\x81\xab\xe3\x81\xaf \xe3\x81\xa0\xe3\x82\x8c\xe3\x81\xa7\xe3\x82\x82 \xe3\x81\xaf\xe3\x81\x84\xe3\x82\x8c\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82\n"
              "\xe3\x81\xaa\xe3\x81\x84\xe3\x81\x97\xe3\x82\x87\xe3\x81\xae \xe3\x81\xb8\xe3\x82\x84\xe3\x81\xab\xe3\x81\xaf \xe3\x83\x9b\xe3\x82\xb9\xe3\x83\x88\xe3\x81\xae \xe3\x82\xb3\xe3\x83\xbc\xe3\x83\x89\xe3\x82\x92 \xe3\x81\x84\xe3\x82\x8c\xe3\x81\xbe\xe3\x81\x99\xe3\x80\x82"}},
    {"KRko", {"\xea\xb3\xb5\xea\xb0\x9c \xeb\xb0\xa9 \xeb\xa7\x8c\xeb\x93\xa4\xea\xb8\xb0",
              "\xeb\xb9\x84\xea\xb3\xb5\xea\xb0\x9c \xeb\xb0\xa9 \xeb\xa7\x8c\xeb\x93\xa4\xea\xb8\xb0",
              "\xea\xb3\xb5\xea\xb0\x9c \xeb\xb0\xa9\xec\x97\x90 \xec\xb0\xb8\xea\xb0\x80\xed\x95\x98\xea\xb8\xb0",
              "\xeb\xb0\xa9 \xec\xbd\x94\xeb\x93\x9c \xec\x9e\x85\xeb\xa0\xa5\xed\x95\x98\xea\xb8\xb0",
              "\xea\xb3\xb5\xea\xb0\x9c \xeb\xb0\xa9\xec\x97\x90\xeb\x8a\x94 \xeb\x88\x84\xea\xb5\xac\xeb\x82\x98 \xec\xb0\xb8\xea\xb0\x80\xed\x95\xa0 \xec\x88\x98 \xec\x9e\x88\xec\x8a\xb5\xeb\x8b\x88\xeb\x8b\xa4.\n"
              "\xeb\xb9\x84\xea\xb3\xb5\xea\xb0\x9c \xeb\xb0\xa9\xec\x9d\x80 \xed\x98\xb8\xec\x8a\xa4\xed\x8a\xb8\xec\x97\x90\xea\xb2\x8c \xeb\xb0\x9b\xec\x9d\x80 \xec\xbd\x94\xeb\x93\x9c\xeb\xa5\xbc \xec\x9e\x85\xeb\xa0\xa5\xed\x95\x98\xec\x84\xb8\xec\x9a\x94."}},
    {"CNzh", {"\xe5\x88\x9b\xe5\xbb\xba\xe5\x85\xac\xe5\xbc\x80\xe6\x88\xbf\xe9\x97\xb4",
              "\xe5\x88\x9b\xe5\xbb\xba\xe9\x9d\x9e\xe5\x85\xac\xe5\xbc\x80\xe6\x88\xbf\xe9\x97\xb4",
              "\xe5\x8a\xa0\xe5\x85\xa5\xe5\x85\xac\xe5\xbc\x80\xe6\x88\xbf\xe9\x97\xb4",
              "\xe8\xbe\x93\xe5\x85\xa5\xe6\x88\xbf\xe9\x97\xb4\xe4\xbb\xa3\xe7\xa0\x81",
              "\xe4\xbb\xbb\xe4\xbd\x95\xe4\xba\xba\xe9\x83\xbd\xe5\x8f\xaf\xe4\xbb\xa5\xe5\x8a\xa0\xe5\x85\xa5\xe5\x85\xac\xe5\xbc\x80\xe6\x88\xbf\xe9\x97\xb4\xe3\x80\x82\n"
              "\xe8\xa6\x81\xe5\x8a\xa0\xe5\x85\xa5\xe9\x9d\x9e\xe5\x85\xac\xe5\xbc\x80\xe6\x88\xbf\xe9\x97\xb4\xef\xbc\x8c\xe8\xaf\xb7\xe8\xbe\x93\xe5\x85\xa5\xe6\x88\xbf\xe4\xb8\xbb\xe5\x91\x8a\xe8\xaf\x89\xe4\xbd\xa0\xe7\x9a\x84\xe4\xbb\xa3\xe7\xa0\x81\xe3\x80\x82"}},
    {"TWzh", {"\xe5\x89\xb5\xe5\xbb\xba\xe5\x85\xac\xe9\x96\x8b\xe6\x88\xbf\xe9\x96\x93",
              "\xe5\x89\xb5\xe5\xbb\xba\xe9\x9d\x9e\xe5\x85\xac\xe9\x96\x8b\xe6\x88\xbf\xe9\x96\x93",
              "\xe5\x8a\xa0\xe5\x85\xa5\xe5\x85\xac\xe9\x96\x8b\xe6\x88\xbf\xe9\x96\x93",
              "\xe8\xbc\xb8\xe5\x85\xa5\xe6\x88\xbf\xe9\x96\x93\xe4\xbb\xa3\xe7\xa2\xbc",
              "\xe4\xbb\xbb\xe4\xbd\x95\xe4\xba\xba\xe9\x83\xbd\xe5\x8f\xaf\xe4\xbb\xa5\xe5\x8a\xa0\xe5\x85\xa5\xe5\x85\xac\xe9\x96\x8b\xe6\x88\xbf\xe9\x96\x93\xe3\x80\x82\n"
              "\xe8\xa6\x81\xe5\x8a\xa0\xe5\x85\xa5\xe9\x9d\x9e\xe5\x85\xac\xe9\x96\x8b\xe6\x88\xbf\xe9\x96\x93\xef\xbc\x8c\xe8\xab\x8b\xe8\xbc\xb8\xe5\x85\xa5\xe6\x88\xbf\xe4\xb8\xbb\xe5\x91\x8a\xe8\xa8\xb4\xe4\xbd\xa0\xe7\x9a\x84\xe4\xbb\xa3\xe7\xa2\xbc\xe3\x80\x82"}},
};
static const Words *words_for(const char *folder) {
    for (size_t i = 0; i < sizeof WORDS / sizeof *WORDS; i++)
        if (!strcmp(WORDS[i].folder, folder)) return &WORDS[i];
    return &WORDS[0];  // (EuEn, NSen and any other: English)
}

// ------------------------------------------------------------------ the files
#define P "RCS_PauseNetwork_"
static const char *const LANGS[] = {"CNzh", "EuDe", "EuEn", "EuEs", "EuFr", "EuIt", "EuNl", "EuPt",
                                    "EuRu", "JpJa", "KRko", "NSen", "TWzh", "UsEn", "UsEs", "UsFr"};

// a message archive (an .szs of .msbt files) with some of its files edited: edit(name, data) -> new data or NULL
typedef bool (*EditFn)(const char *name, const uint8_t *d, size_t n, Buf *out, void *ctx);
static bool edit_archive(const char *src, const char *dst, const char *const *names, int nn, EditFn fn, void *ctx) {
    size_t rn, n;
    uint8_t *raw = read_all(src, &rn);
    if (!raw) return false;
    uint8_t *d = yaz0_dec(raw, rn, &n);
    free(raw);
    Sarc s;
    bool ok = d && sarc_open(&s, d, n);
    Buf outs[8] = {{0}};
    Repl rep[8];
    int nr = 0;
    for (int i = 0; ok && i < nn && i < 8; i++) {
        const uint8_t *p;
        size_t len;
        if (!sarc_file(&s, names[i], &p, &len)) { ok = false; break; }
        if (!fn(names[i], p, len, &outs[nr], ctx)) { ok = false; break; }
        rep[nr] = (Repl){names[i], outs[nr].p, outs[nr].n};
        nr++;
    }
    if (ok) {
        Buf sarc = {0}, yaz = {0};
        sarc_replace(&sarc, &s, rep, nr);
        yaz0_store(&yaz, sarc.p, sarc.n);
        ok = write_all(dst, yaz.p, yaz.n);
        free(sarc.p), free(yaz.p);
    }
    for (int i = 0; i < nr; i++) free(outs[i].p);
    free(d);
    return ok;
}

typedef struct { const Words *w; } LangCtx;
static bool edit_layout_msgs(const char *name, const uint8_t *d, size_t n, Buf *out, void *vctx) {
    const Words *w = ((LangCtx *)vctx)->w;
    if (!strcmp(name, "GuideWindowParts.msbt")) {  // the character select's badge: Online Play's
        const uint8_t *m;
        size_t ml;
        if (!msbt_get(d, n, "GuideWindowParts_FriendMatch", &m, &ml)) return false;
        Msg set = {"GuideWindowParts_LocalMatch", m, ml};
        return msbt_edit(out, d, n, &set, 1, NULL, NULL, 0);
    }
    const uint8_t *host, *join, *info;
    size_t hl, jl, il;
    if (!msbt_get(d, n, P "ButtonHost", &host, &hl) || !msbt_get(d, n, P "ButtonJoin", &join, &jl) ||
        !msbt_get(d, n, P "HostStartInfo", &info, &il))
        return false;
    Buf t[5] = {{0}};
    styled(&t[0], host, hl, w->w[0]);
    styled(&t[1], host, hl, w->w[1]);
    styled(&t[2], host, hl, w->w[2]);
    styled(&t[3], host, hl, w->w[3]);
    styled(&t[4], info, il, w->w[4]);
    Msg set[] = {{P "ButtonHost", t[0].p, t[0].n},
                 {P "HostStartHeader", join, jl},  // (the Join Game box: the game's own words)
                 {P "ButtonHostStart", t[2].p, t[2].n},
                 {P "ButtonHostStartPasscode", t[3].p, t[3].n},
                 {P "HostStartInfo", t[4].p, t[4].n}};
    Msg add = {P "ButtonHostC", t[1].p, t[1].n};
    bool ok = msbt_edit(out, d, n, set, 5, &add, P "ButtonHost", 1);
    for (int i = 0; i < 5; i++) free(t[i].p);
    return ok;
}
static bool edit_system_msgs(const char *name, const uint8_t *d, size_t n, Buf *out, void *vctx) {
    (void)vctx;
    const char *from = !strcmp(name, "PauseMenu.msbt") ? "NetworkDisconnectFriend" : P "HostGuestFriend";
    const char *to = !strcmp(name, "PauseMenu.msbt") ? "NetworkDisconnectLocal" : P "HostGuestLocal";
    const uint8_t *m;
    size_t ml;
    if (!msbt_get(d, n, from, &m, &ml)) return false;
    Msg set = {to, m, ml};
    return msbt_edit(out, d, n, &set, 1, NULL, NULL, 0);
}

// The layout: the Online Play box's third button, a copy of Create Room's 70 units lower (its text: ButtonHostC)
static bool edit_bflyt(const uint8_t *d, size_t n, Buf *out) {
    if (n < 0x14 || memcmp(d, "FLYT", 4) || d[4] != 0xFF || d[5] != 0xFE) return false;
    size_t p = rd16(d + 6);
    int nsec = rd16(d + 0x10);
    for (int k = 0; k < nsec && p + 8 <= n; k++) {
        uint32_t sz = rd32(d + p + 4);
        if (sz < 8 || p + sz > n) return false;
        if (!memcmp(d + p, "prt1", 4) && sz > 0x60 && !strcmp((const char *)d + p + 12, "ParButtonHostClosed"))
            return false;  // (already there)
        if (!memcmp(d + p, "prt1", 4) && sz > 0x60 && !strncmp((const char *)d + p + 12, "ParButtonHost", 24)) {
            Buf sec = {0};
            put(&sec, d + p, sz);
            memset(sec.p + 12, 0, 24);
            memcpy(sec.p + 12, "ParButtonHostClosed", 19);
            float y;
            memcpy(&y, sec.p + 8 + 0x28, 4);
            y -= 70;
            memcpy(sec.p + 8 + 0x28, &y, 4);
            bool id = false;
            for (size_t q = 0; q + 12 <= sz; q++)
                if (!memcmp(sec.p + q, "ButtonHost\0\0", 12)) { memcpy(sec.p + q, "ButtonHostC\0", 12); id = true; break; }
            if (!id) { free(sec.p); return false; }
            out->n = 0;
            put(out, d, p + sz);
            put(out, sec.p, sec.n);
            put(out, d + p + sz, n - p - sz);
            uint16_t cnt = (uint16_t)(nsec + 1);
            uint32_t fsz = (uint32_t)out->n;
            memcpy(out->p + 0x10, &cnt, 2);
            memcpy(out->p + 0xC, &fsz, 4);
            free(sec.p);
            return true;
        }
        p += sz;
    }
    return false;
}
static bool build_layout(const char *src, const char *dst) {
    size_t rn, n;
    uint8_t *raw = read_all(src, &rn);
    if (!raw) return false;
    uint8_t *d = yaz0_dec(raw, rn, &n);
    free(raw);
    Sarc s, in;
    const uint8_t *ly, *fl;
    size_t lyn, fln;
    bool ok = d && sarc_open(&s, d, n) && sarc_file(&s, "layout.lyarc", &ly, &lyn) && sarc_open(&in, ly, lyn) &&
              sarc_file(&in, "blyt/RCS_PauseNetwork.bflyt", &fl, &fln);
    Buf flyt = {0}, inner = {0}, outer = {0}, yaz = {0};
    if (ok) ok = edit_bflyt(fl, fln, &flyt);
    if (ok) {
        Repl r1 = {"blyt/RCS_PauseNetwork.bflyt", flyt.p, flyt.n};
        sarc_replace(&inner, &in, &r1, 1);
        Repl r2 = {"layout.lyarc", inner.p, inner.n};
        sarc_replace(&outer, &s, &r2, 1);
        yaz0_store(&yaz, outer.p, outer.n);
        ok = write_all(dst, yaz.p, yaz.n);
    }
    free(flyt.p), free(inner.p), free(outer.p), free(yaz.p), free(d);
    return ok;
}

// ------------------------------------------------------------------ building them (startup)
static bool g_built;
static int g_files;            // how many files were built
static volatile int g_served;  // the RomFS serves them all (no mod over any): 1; 0 not (yet)

// the stamp: this version and the sizes and times of the files they come from
static void stamp_of(char *out, size_t cap, const char *romfs) {
    size_t k = (size_t)snprintf(out, cap, "netmenu %d\n", NM_VERSION);
    char path[1200];
    struct stat sb;
    snprintf(path, sizeof path, "%s/LayoutData/RCS_PauseNetwork.szs", romfs);
    if (!stat(path, &sb) && k < cap) k += (size_t)snprintf(out + k, cap - k, "%lld %lld\n", (long long)sb.st_size, (long long)sb.st_mtime);
    for (size_t i = 0; i < sizeof LANGS / sizeof *LANGS && k < cap; i++)
        for (int f = 0; f < 2 && k < cap; f++) {
            snprintf(path, sizeof path, "%s/LocalizedData/%s/MessageData/%s", romfs, LANGS[i],
                     f ? "SystemMessage.szs" : "LayoutMessage.szs");
            if (!stat(path, &sb)) k += (size_t)snprintf(out + k, cap - k, "%s %d %lld %lld\n", LANGS[i], f, (long long)sb.st_size, (long long)sb.st_mtime);
        }
}

void netmenu_build(void) {
    g_built = false, g_files = 0, g_served = 0;
    if (!g_romfs_dir || getenv("LARECOMP_NETMENU_OFF")) return;
    char stamp[4096], old[4096] = "", path[1200], src[1200];
    stamp_of(stamp, sizeof stamp, g_romfs_dir);
    FILE *f = fopen(NM_DIR "/stamp", "rb");
    if (f) { size_t r = fread(old, 1, sizeof old - 1, f); old[r] = 0; fclose(f); }
    int files = 1;
    for (size_t i = 0; i < sizeof LANGS / sizeof *LANGS; i++) {
        snprintf(src, sizeof src, "%s/LocalizedData/%s/MessageData/LayoutMessage.szs", g_romfs_dir, LANGS[i]);
        struct stat sb;
        if (!stat(src, &sb)) files += 2;
    }
    if (!strcmp(stamp, old)) {
        g_built = true, g_files = files;
        LOG("[netmenu] the online menu's game files: %d, built before (%s)\n", files, NM_ROOT);
        return;
    }
    uint64_t t0 = mono_ms();
    remove(NM_DIR "/stamp");
    snprintf(src, sizeof src, "%s/LayoutData/RCS_PauseNetwork.szs", g_romfs_dir);
    bool ok = build_layout(src, NM_ROOT "/LayoutData/RCS_PauseNetwork.szs");
    if (!ok) LOG("[netmenu] the network menu's layout isn't the one this knows: the menu stays the game's\n");
    int built = ok;
    for (size_t i = 0; ok && i < sizeof LANGS / sizeof *LANGS; i++) {
        snprintf(src, sizeof src, "%s/LocalizedData/%s/MessageData/LayoutMessage.szs", g_romfs_dir, LANGS[i]);
        struct stat sb;
        if (stat(src, &sb)) continue;
        LangCtx ctx = {words_for(LANGS[i])};
        static const char *const lnames[] = {"RCS_PauseNetwork.msbt", "GuideWindowParts.msbt"};
        snprintf(path, sizeof path, NM_ROOT "/LocalizedData/%s/MessageData/LayoutMessage.szs", LANGS[i]);
        if (!edit_archive(src, path, lnames, 2, edit_layout_msgs, &ctx)) {
            LOG("[netmenu] %s's LayoutMessage.szs isn't the one this knows: the menu stays the game's\n", LANGS[i]);
            ok = false;
            break;
        }
        snprintf(src, sizeof src, "%s/LocalizedData/%s/MessageData/SystemMessage.szs", g_romfs_dir, LANGS[i]);
        snprintf(path, sizeof path, NM_ROOT "/LocalizedData/%s/MessageData/SystemMessage.szs", LANGS[i]);
        static const char *const snames[] = {"RCS_PauseNetwork.msbt", "PauseMenu.msbt"};
        if (!edit_archive(src, path, snames, 2, edit_system_msgs, NULL)) {
            LOG("[netmenu] %s's SystemMessage.szs isn't the one this knows: the menu stays the game's\n", LANGS[i]);
            ok = false;
            break;
        }
        built += 2;
    }
    if (!ok) return;
    f = fopen(NM_DIR "/stamp", "wb");
    if (f) { fputs(stamp, f); fclose(f); }
    g_built = true, g_files = built;
    LOG("[netmenu] the online menu's game files built: %d in %llu ms (%s)\n", built,
        (unsigned long long)(mono_ms() - t0), NM_ROOT);
}

const char *netmenu_romfs_root(void) { return g_built ? NM_ROOT : NULL; }
void netmenu_served(int replaced, int covered) {
    g_served = g_built && replaced == g_files && covered == 0;
    if (g_built && !g_served)
        LOG("[netmenu] a mod has some of the network menu's files (%d of %d served): the menu stays the game's\n",
            replaced, g_files);
    else if (g_served)
        LOG("[netmenu] the game's Connect and Play menu is the online one (Online Play: open and closed rooms)\n");
}
bool netmenu_active(void) { return g_served != 0; }

// ------------------------------------------------------------------ the hooks (tools/patches.py NETMENU)
enum {
    NM_LOCAL_BUTTON = 1,  // the Local Wireless Play button was made (arg: it)
    NM_SELF_LINK,         // Online Play's cursor link (x1: it; x2, x3: up, down - Local Wireless Play): to itself
    NM_ADD_CLOSED,        // the Online Play box's buttons were made: the third one too
    NM_MAIN_SHOWN,        // Connect and Play shows (appears, or its wait starts): Local Wireless Play grayed out
    NM_FRIEND_MODE,       // Online Play picked: the mode the game takes (0 Local Wireless Play's, 1 its Online Play)
    NM_HOST_PICK,         // a Create button picked: x1 = "Host" (Create Closed Room: our button's name, closed)
    NM_JOIN_PICK,         // Join Game picked: x1 = the room list's nerve (made the Join Game box's)
    NM_JOIN_HOW,          // the Join Game box's button picked: 1 = done here (the room list next, or the box again)
};

static uint64_t g_local_button;  // (the menu being built's: one Connect and Play at a time)
static uint64_t s_join, s_host, s_closed, s_pane, s_passcode;  // guest strings (the reboot wipes guest memory)
RT_ON_RESET(netmenu_reset) { g_local_button = 0; s_join = 0; }

static uint64_t gstr(const char *s) {
    size_t n = strlen(s) + 1;
    uint64_t a = (uint64_t)(uintptr_t)hle_alloc(n);
    memcpy((void *)(uintptr_t)a, s, n);
    return a;
}
static void strings(void) {
    if (s_join) return;
    s_host = gstr("Host"), s_closed = gstr("Closed"), s_pane = gstr("ParButtonHostClosed"), s_passcode = gstr("Passcode");
    s_join = gstr("Join");
}
#define FN(off) (MAIN_BASE + (off))
static uint64_t call(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                     uint64_t a5, uint64_t a6) {
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3, c->x[4] = a4, c->x[5] = a5, c->x[6] = a6;
    guest_call(c, FN(fn));
    return c->x[0];
}

int menu_keyboard_titled(const char *title, const char *initial, int max_len, char *out, int cap);  // (runtime/ui/menu.mm)

int rt_netmenu(Cpu *c, int what, uint64_t arg) {
    if (!g_ver) return what == NM_FRIEND_MODE ? 1 : 0;
    const NetMenuAddrs *a = &g_ver->netmenu;
    if (what == NM_LOCAL_BUTTON) { g_local_button = arg; return 0; }
    if (what == NM_FRIEND_MODE) return netmenu_active() ? 0 : 1;
    if (!netmenu_active()) return 0;
    if (what == NM_SELF_LINK) { c->x[2] = c->x[3] = c->x[1]; return 0; }
    uint64_t saved[19];
    memcpy(saved, c->x, sizeof saved);
    int r = 0;
    strings();
    switch (what) {
    case NM_ADD_CLOSED: {  // (x19: the menu, x20: its layout - both versions)
        uint64_t menu = c->x[19], layout = c->x[20], group = LD64(menu + 0x150);
        uint64_t b = call(c, a->op_new, 0x130, 0, 0, 0, 0, 0, 0);
        call(c, a->button_ctor, b, layout, s_closed, s_pane, menu, 0, 0);
        call(c, a->group_add, group, menu, b, 0, 0, 0, 0);
        call(c, a->group_link, group, s_join, s_closed, s_host, 0, 0, 1);  // (up, down)
        call(c, a->group_link, group, s_host, s_join, s_closed, 0, 0, 1);
        call(c, a->group_link, group, s_closed, s_host, s_join, 0, 0, 1);
        break;
    }
    case NM_MAIN_SHOWN:
        if (g_local_button) call(c, a->button_disable, g_local_button, 0, 0, 0, 0, 0, 0);
        break;
    case NM_HOST_PICK: {  // (x0: the box's buttons, x1: "Host")
        uint64_t group = saved[0];  // (any of the box's buttons picked: this runs before the game asks which)
        bool closed = call(c, a->group_decided, group, s_closed, 0, 0, 0, 0, 0) & 1;
        bool open = !closed && (call(c, a->group_decided, group, s_host, 0, 0, 0, 0, 0) & 1);
        memcpy(c->x, saved, sizeof saved);
        if (closed) c->x[1] = s_closed;
        if (closed || open) {
            g_netmenu_public = closed ? 0 : 1;
            LOG("[netmenu] Create %s Room\n", closed ? "Closed" : "Open");
        }
        return 0;
    }
    case NM_JOIN_PICK:  // (x1: the room list's nerve, made the Join Game box's)
        memcpy(c->x, saved, sizeof saved);
        c->x[1] = FN(a->nerve_hoststart);
        return 0;
    case NM_JOIN_HOW: {  // (x0: the menu, x1: the box's buttons)
        uint64_t menu = saved[0], group = saved[1];
        bool code = call(c, a->group_decided, group, s_passcode, 0, 0, 0, 0, 0) & 1;
        char typed[32] = "";
        if (code) {
            LOG("[netmenu] Join Game: Enter a Room Code\n");
            if (!menu_keyboard_titled("Enter a Room Code", g_netmenu_code, 6, typed, sizeof typed)) {
                LOG("[netmenu] (no code entered)\n");
                call(c, a->set_nerve, menu, FN(a->nerve_hoststart), 0, 0, 0, 0, 0);  // (the box again)
                r = 1;
                break;
            }
            int k = 0;
            for (const char *s = typed; *s && k < 7; s++)
                if ((*s >= '0' && *s <= '9') || (*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z'))
                    g_netmenu_code[k++] = (char)(*s >= 'a' ? *s - 0x20 : *s);
            g_netmenu_code[k] = 0;
            g_netmenu_join = 2;
            LOG("[netmenu] room code entered (%d characters)\n", k);
        } else {
            g_netmenu_join = 1;
            LOG("[netmenu] Join Game: Join an Open Room\n");
        }
        call(c, a->group_end1, group, 0, 0, 0, 0, 0, 0);
        call(c, a->group_end2, group, 0, 0, 0, 0, 0, 0);
        call(c, a->set_nerve, menu, FN(a->nerve_search), 0, 0, 0, 0, 0);
        r = 1;
        break;
    }
    }
    memcpy(c->x, saved, sizeof saved);
    return r;
}

// ------------------------------------------------------------------ a note over the game
static pthread_mutex_t g_note_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_note[320];
static uint64_t g_note_until;
void net_note_quiet(const char *head, const char *body, int ms) {
    pthread_mutex_lock(&g_note_lock);
    snprintf(g_note, sizeof g_note, "%s%s%s", head, body && body[0] ? "\n" : "", body ? body : "");
    g_note_until = mono_ms() + (uint64_t)ms;
    pthread_mutex_unlock(&g_note_lock);
}
void net_note_show(const char *head, const char *body, int ms) {
    net_note_quiet(head, body, ms);
    LOG("[net] shown over the game: %s%s%s\n", head, body && body[0] ? " - " : "", body ? body : "");
}
bool net_note(char *out, size_t n) {
    pthread_mutex_lock(&g_note_lock);
    bool on = g_note[0] && mono_ms() < g_note_until;
    if (on) snprintf(out, n, "%s", g_note);
    pthread_mutex_unlock(&g_note_lock);
    return on;
}

// ------------------------------------------------------------------ the game's error screens
// nn::err::ShowError: on a Switch the system's error screen, with its code ("2618-0006"); not here (no such applet:
// the game waited for it forever) - the code goes in the log and over the game for a few seconds, with what it means
// for the codes players meet, and the game goes on as when the player closes that screen.
static void show_error(const char *code) {
    const char *why = !strncmp(code, "2618-", 5) ? "No connection to the other player: either side's network or firewall"
                                                 : "";
    LOG("[net] the game shows error %s%s%s\n", code, why[0] ? ": " : "", why);
    char head[40];
    snprintf(head, sizeof head, "Error %s", code);
    net_note_quiet(head, why, 10000);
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
