// .nup game files: reading one and unpacking the game from it (runtime/nup.h). Follows SPEC.md v1 of
// github.com/a55uka/nup: the superblock checked, the table of contents checked against its SHA-256 before anything in
// it is trusted, every offset bounds-checked, names taken as labels (never as paths: one with a separator or "." /
// ".." is refused), unknown codecs, kinds and flags refused. zstd frames are decoded by zstd's own decoder
// (runtime/zstd_decoder.c).
#include "nup.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "../third_party/zstd/zstd.h"
#include "gamever.h"
#include "rt.h"

#ifdef _WIN32
#include <direct.h>
#define mkdir_one(p) _mkdir(p)
#else
#define mkdir_one(p) mkdir(p, 0755)
#endif

// ------------------------------------------------------------------ SHA-256 (FIPS 180-4)
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } Sha256;
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(Sha256 *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}
static void sha_init(Sha256 *s) {
    static const uint32_t h0[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, h0, sizeof h0);
    s->len = 0, s->n = 0;
}
static void sha_update(Sha256 *s, const void *data, size_t len) {
    const uint8_t *p = data;
    s->len += len;
    if (s->n) {
        size_t k = 64 - s->n < len ? 64 - s->n : len;
        memcpy(s->buf + s->n, p, k);
        s->n += k, p += k, len -= k;
        if (s->n == 64) sha_block(s, s->buf), s->n = 0;
    }
    for (; len >= 64; p += 64, len -= 64) sha_block(s, p);
    if (len) memcpy(s->buf, p, len), s->n = len;
}
static void sha_final(Sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80, zero = 0, lenb[8];
    sha_update(s, &pad, 1);
    while (s->n != 56) sha_update(s, &zero, 1);
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, lenb, 8);
    for (int i = 0; i < 8; i++)
        out[4 * i] = (uint8_t)(s->h[i] >> 24), out[4 * i + 1] = (uint8_t)(s->h[i] >> 16), out[4 * i + 2] = (uint8_t)(s->h[i] >> 8),
        out[4 * i + 3] = (uint8_t)s->h[i];
}

// ------------------------------------------------------------------ the container
#define NONE 0xFFFFFFFFu
enum { KIND_BASE = 0, KIND_UPDATE = 1, KIND_ADDON = 2 };
typedef struct { uint64_t title_id; uint32_t root, exefs, romfs, version; uint8_t kind, flags; } Package;
typedef struct { uint32_t name_off, name_len, first, count; } Dir;
typedef struct { uint32_t name_off, name_len; uint64_t size, off, csize; uint8_t sha[32]; uint8_t codec; } File;
typedef struct {
    FILE *f;
    uint64_t file_size, blob;
    uint8_t *toc;
    uint64_t toc_size, ndirs, nfiles, nchildren, pool_off, pool_size, children_off;
    uint32_t npkgs;
    Package *pkgs;
} Nup;

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const uint8_t *p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }

static bool seek(FILE *f, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(f, (long long)off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

static void nup_close(Nup *n) {
    if (n->f) fclose(n->f);
    free(n->toc), free(n->pkgs);
    memset(n, 0, sizeof *n);
}

#define FAIL(...) do { snprintf(why, why_size, __VA_ARGS__); nup_close(n); return false; } while (0)
static bool nup_open(Nup *n, const char *path, char *why, size_t why_size) {
    memset(n, 0, sizeof *n);
    n->f = fopen(path, "rb");
    if (!n->f) FAIL("The .nup file can't be opened (%s).", strerror(errno));
    uint8_t sb[0x80];
    if (fread(sb, 1, sizeof sb, n->f) != sizeof sb || memcmp(sb, "NUP", 3)) FAIL("This isn't a .nup file.");
    if (sb[3] != 1) FAIL("This .nup file is of a newer format version (%u) than 3DWorldRecomp reads (1).", sb[3]);
    uint16_t header_size = u16(sb + 4);
    uint64_t toc_off = u64(sb + 8);
    n->toc_size = u64(sb + 0x10);
    n->blob = u64(sb + 0x38);
    n->file_size = u64(sb + 0x40);
    n->npkgs = u32(sb + 0x48);
    uint32_t flags = u32(sb + 0x4c);
    struct stat st;
    if (stat(path, &st) != 0 || (uint64_t)st.st_size != n->file_size)
        FAIL("The .nup file is %s than it says it is: cut short in a copy or download?",
             stat(path, &st) == 0 && (uint64_t)st.st_size < n->file_size ? "shorter" : "longer");
    if (header_size < 0x80 || toc_off != header_size || flags || !n->npkgs || (n->blob & 15) ||
        n->toc_size < 0x30 || n->toc_size > (512ull << 20) || toc_off + n->toc_size > n->blob || n->blob > n->file_size)
        FAIL("This .nup file's header isn't valid.");
    n->toc = malloc(n->toc_size);
    if (!n->toc || !seek(n->f, toc_off) || fread(n->toc, 1, n->toc_size, n->f) != n->toc_size)
        FAIL("This .nup file's table of contents can't be read.");
    Sha256 s;
    uint8_t h[32];
    sha_init(&s), sha_update(&s, n->toc, n->toc_size), sha_final(&s, h);
    if (memcmp(h, sb + 0x18, 32)) FAIL("This .nup file is damaged: its table of contents doesn't match its checksum.");
    const uint8_t *t = n->toc;
    if (memcmp(t, "TOC", 3) || t[3] != 1 || u32(t + 4) != n->npkgs) FAIL("This .nup file's table of contents isn't valid.");
    n->ndirs = u64(t + 8), n->nfiles = u64(t + 0x10), n->pool_off = u64(t + 0x18), n->pool_size = u64(t + 0x20);
    uint64_t end = 0x30 + (uint64_t)n->npkgs * 0x40 + n->ndirs * 0x18 + n->nfiles * 0x50;
    if (n->ndirs > (1u << 24) || n->nfiles > (1u << 24) || end > n->pool_off || n->pool_off + n->pool_size > n->toc_size)
        FAIL("This .nup file's table of contents isn't valid.");
    n->children_off = end;
    n->nchildren = (n->pool_off - end) / 4;
    n->pkgs = calloc(n->npkgs, sizeof *n->pkgs);
    if (!n->pkgs) FAIL("Out of memory.");
    for (uint32_t i = 0; i < n->npkgs; i++) {
        const uint8_t *p = t + 0x30 + 0x40ull * i;
        Package *k = &n->pkgs[i];
        k->title_id = u64(p), k->root = u32(p + 8), k->exefs = u32(p + 0xc), k->romfs = u32(p + 0x10);
        k->version = u32(p + 0x14), k->kind = p[0x18], k->flags = p[0x19];
        if (k->kind >= 5 || (k->flags & ~1u) || k->root >= n->ndirs || (k->exefs != NONE && k->exefs >= n->ndirs) ||
            (k->romfs != NONE && k->romfs >= n->ndirs))
            FAIL("This .nup file holds a package of a kind 3DWorldRecomp doesn't know.");
    }
    return true;
}
#undef FAIL

static bool get_dir(const Nup *n, uint32_t i, Dir *d) {
    if (i >= n->ndirs) return false;
    const uint8_t *p = n->toc + 0x30 + 0x40ull * n->npkgs + 0x18ull * i;
    d->name_off = u32(p), d->name_len = u32(p + 4), d->first = u32(p + 8), d->count = u32(p + 0xc);
    return (uint64_t)d->first + d->count <= n->nchildren;
}
static bool get_file(const Nup *n, uint64_t i, File *f) {
    if (i >= n->nfiles) return false;
    const uint8_t *p = n->toc + 0x30 + 0x40ull * n->npkgs + 0x18ull * n->ndirs + 0x50ull * i;
    f->name_off = u32(p), f->name_len = u32(p + 4), f->size = u64(p + 8), f->off = u64(p + 0x10), f->csize = u64(p + 0x18);
    memcpy(f->sha, p + 0x20, 32);
    f->codec = p[0x40];
    if (f->codec > 1) return false;
    if (f->csize && (f->off < n->blob || f->off + f->csize > n->file_size || f->off + f->csize < f->off)) return false;
    return f->codec == 1 || f->csize == f->size;
}
static uint32_t child(const Nup *n, uint64_t slot) { return u32(n->toc + n->children_off + 4 * slot); }
// a node's name: a label - false when it's no plain file or folder name (a separator, "." / "..", empty, too long)
static bool node_name(const Nup *n, uint32_t off, uint32_t len, char *out, size_t out_size) {
    if (!len || len >= out_size || (uint64_t)off + len > n->pool_size) return false;
    memcpy(out, n->toc + n->pool_off + off, len);
    out[len] = 0;
    if (strchr(out, '/') || strchr(out, '\\') || strchr(out, ':') || strlen(out) != len || !strcmp(out, ".") ||
        !strcmp(out, ".."))
        return false;
    return true;
}
// a file named name right in dir (its index), or -1
static int64_t find_file(const Nup *n, uint32_t dir, const char *name) {
    Dir d;
    if (!get_dir(n, dir, &d)) return -1;
    for (uint32_t k = 0; k < d.count; k++) {
        uint32_t id = child(n, d.first + k);
        if (id < n->ndirs) continue;
        File f;
        char nm[256];
        if (get_file(n, id - n->ndirs, &f) && node_name(n, f.name_off, f.name_len, nm, sizeof nm) && !strcmp(nm, name))
            return (int64_t)(id - n->ndirs);
    }
    return -1;
}

// A file's bytes, from the start up to want (or the whole of it when want is 0) into out (cap bytes): how many
static size_t read_head(Nup *n, const File *f, uint8_t *out, size_t cap) {
    if (!f->size || !seek(n->f, f->off)) return 0;
    if (f->codec == 0) return fread(out, 1, (size_t)(f->size < cap ? f->size : cap), n->f);
    ZSTD_DCtx *z = ZSTD_createDCtx();
    uint8_t in[65536];
    uint64_t left = f->csize;
    ZSTD_outBuffer ob = {out, cap, 0};
    while (left && ob.pos < ob.size) {
        size_t k = fread(in, 1, left < sizeof in ? (size_t)left : sizeof in, n->f);
        if (!k) break;
        left -= k;
        ZSTD_inBuffer ib = {in, k, 0};
        while (ib.pos < ib.size && ob.pos < ob.size)
            if (ZSTD_isError(ZSTD_decompressStream(z, &ob, &ib))) { ob.pos = 0, left = 0; break; }
    }
    ZSTD_freeDCtx(z);
    return ob.pos;
}

// The game version of a package's exefs main (runtime/gamever.h), or -1
static int package_version(Nup *n, const Package *k) {
    if (k->exefs == NONE) return -1;
    int64_t m = find_file(n, k->exefs, "main");
    File f;
    uint8_t head[0x60];
    if (m < 0 || !get_file(n, (uint64_t)m, &f) || read_head(n, &f, head, sizeof head) != sizeof head) return -1;
    if (memcmp(head, "NSO0", 4)) return -1;
    for (int v = 0; v < GAMEVER_COUNT; v++)
        if (!memcmp(head + 0x40, g_game_versions[v].build_id, 8)) return v;
    return -1;
}

bool nup_versions(const char *path, char *out, size_t out_size, char *why, size_t why_size) {
    Nup n;
    if (!nup_open(&n, path, why, why_size)) return false;
    out[0] = 0;
    for (uint32_t i = 0; i < n.npkgs; i++) {
        if (n.pkgs[i].kind != KIND_BASE && n.pkgs[i].kind != KIND_UPDATE) continue;
        int v = package_version(&n, &n.pkgs[i]);
        if (v < 0) continue;
        size_t l = strlen(out);
        snprintf(out + l, out_size - l, "%s%s", l ? ", " : "", g_game_versions[v].name);
    }
    nup_close(&n);
    return true;
}

// ------------------------------------------------------------------ unpacking
typedef struct { char *path; uint64_t file; int prio; } Entry;
typedef struct { Entry *v; size_t n, cap; bool bad; } Entries;

static void add_entry(Entries *e, const char *path, uint64_t file, int prio) {
    if (e->n == e->cap) {
        size_t cap = e->cap ? e->cap * 2 : 4096;
        Entry *v = realloc(e->v, cap * sizeof *v);
        if (!v) { e->bad = true; return; }
        e->v = v, e->cap = cap;
    }
    e->v[e->n].path = strdup(path);
    e->v[e->n].file = file, e->v[e->n].prio = prio;
    if (!e->v[e->n].path) e->bad = true;
    e->n++;
}
// every file under dir, as <prefix><its path>
static void walk(const Nup *n, uint32_t dir, const char *prefix, int prio, Entries *e, int depth) {
    Dir d;
    if (depth > 64 || !get_dir(n, dir, &d)) { e->bad = true; return; }
    for (uint32_t k = 0; k < d.count && !e->bad; k++) {
        uint32_t id = child(n, d.first + k);
        char nm[256], path[2048];
        if (id < n->ndirs) {
            Dir s;
            if (!get_dir(n, id, &s) || !node_name(n, s.name_off, s.name_len, nm, sizeof nm)) { e->bad = true; return; }
            snprintf(path, sizeof path, "%s%s/", prefix, nm);
            walk(n, id, path, prio, e, depth + 1);
        } else {
            File f;
            if (!get_file(n, id - n->ndirs, &f) || !node_name(n, f.name_off, f.name_len, nm, sizeof nm)) { e->bad = true; return; }
            snprintf(path, sizeof path, "%s%s", prefix, nm);
            add_entry(e, path, id - n->ndirs, prio);
        }
    }
}
static int cmp_entry(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    int c = strcmp(x->path, y->path);
    return c ? c : y->prio - x->prio;  // (the same path: the higher priority first)
}

static void mkdirs_for(const char *path) {  // every folder above path's last part
    char p[4096];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/' || *s == '\\') {
            char c = *s;
            *s = 0;
            mkdir_one(p);
            *s = c;
        }
}

// One file: its bytes from the container into out, checked against its size and SHA-256
static bool unpack_file(Nup *n, const File *f, const char *out, uint64_t *done, uint64_t total,
                        void (*progress)(uint64_t, uint64_t), char *why, size_t why_size) {
    mkdirs_for(out);
    FILE *o = fopen(out, "wb");
    if (!o) { snprintf(why, why_size, "%s can't be written (%s).", out, strerror(errno)); return false; }
    Sha256 s;
    sha_init(&s);
    static uint8_t in[1 << 20], buf[1 << 20];
    uint64_t left = f->csize, written = 0;
    bool ok = !f->csize || seek(n->f, f->off);
    ZSTD_DCtx *z = f->codec == 1 ? ZSTD_createDCtx() : NULL;
    while (ok && left) {
        size_t k = fread(in, 1, left < sizeof in ? (size_t)left : sizeof in, n->f);
        if (!k) { ok = false; break; }
        left -= k;
        if (!z) {
            sha_update(&s, in, k);
            ok = fwrite(in, 1, k, o) == k, written += k;
        } else {
            ZSTD_inBuffer ib = {in, k, 0};
            while (ok && ib.pos < ib.size) {
                ZSTD_outBuffer ob = {buf, sizeof buf, 0};
                size_t r = ZSTD_decompressStream(z, &ob, &ib);
                if (ZSTD_isError(r)) { ok = false; break; }
                sha_update(&s, buf, ob.pos);
                ok = fwrite(buf, 1, ob.pos, o) == ob.pos, written += ob.pos;
            }
        }
        if (progress) progress(*done + written, total);
    }
    if (z) ZSTD_freeDCtx(z);
    if (fclose(o) != 0) ok = false;
    uint8_t h[32];
    sha_final(&s, h);
    if (!ok || written != f->size || memcmp(h, f->sha, 32)) {
        remove(out);
        snprintf(why, why_size, "The .nup file is damaged: %s doesn't unpack to what it should (%s).", out,
                 !ok ? "read or write error" : written != f->size ? "wrong size" : "wrong checksum");
        return false;
    }
    *done += written;
    return true;
}

bool nup_unpack(const char *path, const char *dest, void (*progress)(uint64_t, uint64_t), char *version,
                size_t version_size, char *why, size_t why_size) {
    if (version_size) version[0] = 0;
    Nup n;
    if (!nup_open(&n, path, why, why_size)) return false;
    // the package to run: the newest base or update whose main this port runs; an update's romfs goes over the base's
    int pick = -1, pick_ver = -1, base = -1;
    for (uint32_t i = 0; i < n.npkgs; i++) {
        const Package *k = &n.pkgs[i];
        if (k->kind == KIND_BASE && base < 0) base = (int)i;
        if (k->kind != KIND_BASE && k->kind != KIND_UPDATE) continue;
        int v = package_version(&n, k);
        LOG("[nup] package %u: %s %016llx version %u (%u.%u.%u)%s: %s\n", i, k->kind == KIND_BASE ? "base" : "update",
            (unsigned long long)k->title_id, k->version, k->version >> 16, (k->version >> 8) & 255, k->version & 255,
            k->flags & 1 ? ", standalone" : "", v >= 0 ? g_game_versions[v].name : "not a version this port runs");
        if (v >= 0 && (pick < 0 || k->version > n.pkgs[pick].version)) pick = (int)i, pick_ver = v;
    }
    if (pick < 0) {
        snprintf(why, why_size, "This .nup file holds no version of Super Mario 3D World + Bowser's Fury that "
                                "3DWorldRecomp runs (1.0.0 or 1.2.2).");
        nup_close(&n);
        return false;
    }
    const Package *k = &n.pkgs[pick];
    if (k->kind == KIND_UPDATE && (k->flags & 1) && k->romfs == NONE) {
        snprintf(why, why_size, "This .nup file holds an update without the game it updates: pack the base game in too.");
        nup_close(&n);
        return false;
    }
    Entries e = {0};
    char pre[64];
    snprintf(pre, sizeof pre, "exefs/");
    walk(&n, k->exefs, pre, 1, &e, 0);  // (the program: the chosen package's own exefs, whole)
    snprintf(pre, sizeof pre, "romfs/");
    if (k->kind == KIND_UPDATE && base >= 0 && n.pkgs[base].romfs != NONE) walk(&n, n.pkgs[base].romfs, pre, 0, &e, 0);
    if (k->romfs != NONE) walk(&n, k->romfs, pre, 1, &e, 0);
    if (e.bad) {
        snprintf(why, why_size, "This .nup file's table of contents isn't valid.");
        for (size_t i = 0; i < e.n; i++) free(e.v[i].path);
        free(e.v), nup_close(&n);
        return false;
    }
    qsort(e.v, e.n, sizeof *e.v, cmp_entry);
    uint64_t total = 0, done = 0;
    size_t files = 0;
    for (size_t i = 0; i < e.n; i++) {
        if (i && !strcmp(e.v[i].path, e.v[i - 1].path)) continue;  // (shadowed by the update's)
        File f;
        if (get_file(&n, e.v[i].file, &f)) total += f.size, files++;
    }
    LOG("[nup] unpacking %s (package %d%s): %zu files, %.1f GB\n", g_game_versions[pick_ver].name, pick,
        k->kind == KIND_UPDATE && base >= 0 ? ", its romfs over the base's" : "", files, total / 1e9);
    bool ok = true;
    for (size_t i = 0; i < e.n && ok; i++) {
        if (i && !strcmp(e.v[i].path, e.v[i - 1].path)) continue;
        File f;
        char out[4096];
        snprintf(out, sizeof out, "%s/%s", dest, e.v[i].path);
        ok = get_file(&n, e.v[i].file, &f) && unpack_file(&n, &f, out, &done, total, progress, why, why_size);
        if (!ok && !why[0]) snprintf(why, why_size, "This .nup file's table of contents isn't valid.");
    }
    for (size_t i = 0; i < e.n; i++) free(e.v[i].path);
    free(e.v);
    nup_close(&n);
    if (ok) {
        snprintf(version, version_size, "%s", g_game_versions[pick_ver].name);
        LOG("[nup] unpacked %s: %.1f GB\n", version, done / 1e9);
    }
    return ok;
}
