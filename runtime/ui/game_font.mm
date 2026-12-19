// The game's lettering for the menus (game_font.h), after Reluxe's game_font.mm. FontData.szs (Yaz0) is a SARC of BFFNT
// fonts whose glyph sheets are a BNTX texture's layers, BC4 (one channel: the glyph's coverage), block-linear as the GPU
// keeps them, each sheet stored bottom row first.
// 3D World's MarioFont is spread over several of them, so the titles' font is put together here: the letters from
// MarioFont128Solid (its plain letters, without figures), the figures from MarioFont64 (drawn with an outline, taken off
// here; its brackets and percent sign are pictures: a Super Mushroom, a crown, a Fire Flower), the punctuation from
// Baloo 2, sized to match. The body font is nintendo_NTLG_DB_002_Switch_50px, as in the game's buttons and messages.
#include "game_font.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "imgui_internal.h"

extern "C" {
#include "../nvn/glyph_art.h"
#include "../nvn/tegra.h"
#include "../paths.h"
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int be16s(const uint8_t *p) { return (int16_t)(p[0] << 8 | p[1]); }

static bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    bool ok = n > 0 && n < (64l << 20);
    if (ok) out.resize((size_t)n), ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

static bool yaz0(const std::vector<uint8_t> &in, std::vector<uint8_t> &out) {
    const uint8_t *s = in.data();
    size_t n = in.size();
    if (n < 16 || memcmp(s, "Yaz0", 4)) return false;
    size_t size = be32(s + 4), o = 0, i = 16;
    if (size > (256u << 20)) return false;
    out.assign(size, 0);
    while (o < size && i < n) {
        uint8_t code = s[i++];
        for (int b = 0; b < 8 && o < size; b++) {
            if (code & (0x80 >> b)) {
                if (i >= n) return false;
                out[o++] = s[i++];
                continue;
            }
            if (i + 1 >= n) return false;
            uint8_t b1 = s[i], b2 = s[i + 1];
            i += 2;
            size_t dist = (size_t)((b1 & 0xF) << 8 | b2) + 1, len = b1 >> 4;
            if (len == 0) {
                if (i >= n) return false;
                len = (size_t)s[i++] + 0x12;
            } else
                len += 2;
            if (dist > o) return false;
            for (size_t k = 0; k < len && o < size; k++, o++) out[o] = out[o - dist];
        }
    }
    return o == size;
}

static bool sarc_file(const std::vector<uint8_t> &d, const char *name, const uint8_t **at, size_t *size) {
    if (d.size() < 0x20 || memcmp(d.data(), "SARC", 4) || d[6] != 0xFF || d[7] != 0xFE) return false;  // (little-endian)
    uint32_t data = rd32(&d[0xC]), n = rd16(&d[0x1A]), names = 0x20 + n * 16 + 8;
    if (memcmp(&d[0x14], "SFAT", 4) || names > d.size()) return false;
    for (uint32_t k = 0; k < n; k++) {
        const uint8_t *e = &d[0x20 + k * 16];
        size_t p = names + (size_t)(rd32(e + 4) & 0xFFFFFF) * 4, len = strlen(name);
        if (p + len + 1 > d.size() || memcmp(&d[p], name, len + 1)) continue;
        uint64_t a = (uint64_t)data + rd32(e + 8), b = (uint64_t)data + rd32(e + 12);
        if (a >= b || b > d.size()) return false;
        *at = &d[a], *size = (size_t)(b - a);
        return true;
    }
    return false;
}

// the characters the menus set: ASCII, Latin-1, and the typographic dashes, quotes, bullet and ellipsis
static const ImWchar k_ranges[] = {0x20, 0x7E, 0xA0, 0xFF, 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2022,
                                   0x2026, 0x2026, 0};

// One character: its cell's ink (w x h, rows top first), where it starts right of the pen, how far the pen moves on
struct Glyph { ImWchar c; int w, h; float left, adv; std::vector<uint8_t> px; };
// A font's characters at its own size: a line's height, the baseline below the line's top, a capital's height
struct Face { int cell = 0, base = 0, cap = 0; std::vector<Glyph> g; };  // (base: where E stands, its ink's lower edge)

static const Glyph *find(const Face &f, ImWchar c) {
    for (const Glyph &g : f.g) if (g.c == c) return &g;
    return NULL;
}

// One BFFNT font's characters (the menus' ones it has); false: not one this reads
static bool read_face(const uint8_t *f, size_t size, Face *out) {
    if (size < 0x20 || memcmp(f, "FFNT", 4) || f[4] != 0xFF || f[5] != 0xFE) return false;
    uint32_t cw = 0, ch = 0, nsheets = 0, fmt = 0, cols = 0, rows = 0, sw = 0, sh = 0, data = 0;
    struct Width { int8_t left; uint8_t glyph, chr; };
    std::vector<Width> widths;
    std::vector<int> cmap(0x2030, -1);  // (the codes the menus use, all below 0x2030)
    Width defw = {0, 0, 0};
    for (uint32_t off = rd16(f + 6); off + 8 <= size;) {
        const uint8_t *b = f + off;
        uint32_t bs = rd32(b + 4);
        if (bs < 8 || bs > size - off) break;
        if (!memcmp(b, "FINF", 4) && bs >= 0x20) {
            defw = {(int8_t)b[0x10], b[0x11], b[0x12]};
        } else if (!memcmp(b, "TGLP", 4) && bs >= 0x20) {
            cw = b[8], ch = b[9], nsheets = b[10], out->base = (int)rd16(b + 16), fmt = rd16(b + 18);
            cols = rd16(b + 20), rows = rd16(b + 22), sw = rd16(b + 24), sh = rd16(b + 26), data = rd32(b + 28);
        } else if (!memcmp(b, "CWDH", 4) && bs >= 16) {
            uint32_t g0 = rd16(b + 8), g1 = rd16(b + 10);
            if (g1 >= g0 && 16 + 3 * (g1 - g0 + 1) <= bs) {
                if (widths.size() < g1 + 1) widths.resize(g1 + 1, {0, 0, 0});
                for (uint32_t g = g0; g <= g1; g++) widths[g] = {(int8_t)b[16 + 3 * (g - g0)], b[17 + 3 * (g - g0)], b[18 + 3 * (g - g0)]};
            }
        } else if (!memcmp(b, "CMAP", 4) && bs >= 24) {
            uint32_t first = rd32(b + 8), last = rd32(b + 12), meth = rd16(b + 16);
            const uint8_t *body = b + 24;
            if (meth == 0 && bs >= 26) {
                uint32_t g0 = rd16(body);
                for (uint32_t c = first; c <= last && c < cmap.size(); c++) cmap[c] = (int)(g0 + c - first);
            } else if (meth == 1 && last >= first && (uint64_t)24 + 2 * ((uint64_t)last - first + 1) <= bs) {
                for (uint32_t c = first; c <= last && c < cmap.size(); c++) {
                    uint32_t g = rd16(body + 2 * (c - first));
                    if (g != 0xFFFF) cmap[c] = (int)g;
                }
            } else if (meth == 2 && bs >= 28) {
                uint32_t n = rd32(body);
                for (uint32_t i = 0; i < n && 28 + 8 * ((uint64_t)i + 1) <= bs; i++) {
                    uint32_t c = rd32(body + 4 + 8 * i), g = rd16(body + 8 + 8 * i);
                    if (c < cmap.size()) cmap[c] = (int)g;
                }
            }
        }
        off += bs;
    }
    // BC4 sheets (format 12) of whole blocks, the cells in a grid with a texel between them. The sheets are the layers of a
    // BNTX texture at the sheets' offset: its texels from its BRTD block on, a layer every whole GOB block (16 GOBs high)
    uint32_t per = cols * rows, wb = sw / 4, hb = sh / 4;
    if ((uint64_t)data + 0x20 <= size && !memcmp(f + data, "BNTX", 4)) {
        uint32_t at = data;
        while ((uint64_t)at + 0x10 <= size && at < data + 0x10000 && memcmp(f + at, "BRTD", 4)) at += 0x10;
        if ((uint64_t)at + 0x10 > size || memcmp(f + at, "BRTD", 4)) return false;
        data = at + 0x10;
    }
    uint64_t layer = (uint64_t)((wb * 8 + 63) / 64 * 64) * ((hb + 127) / 128 * 128);
    if (fmt != 12 || !cw || !ch || !per || !nsheets || sw % 4 || sh % 4 || (uint64_t)data + nsheets * layer > size) return false;
    out->cell = (int)ch;
    std::vector<std::vector<uint8_t>> sheets(nsheets);  // (decoded as needed: 8-bit coverage, rows as stored)
    std::vector<uint8_t> lin((size_t)wb * hb * 8);
    for (const ImWchar *r = k_ranges; r[0]; r += 2)
        for (uint32_t c = r[0]; c <= r[1]; c++) {
            int g = c < cmap.size() ? cmap[c] : -1;
            if (g < 0 || (uint32_t)g / per >= nsheets) continue;
            Width w = (uint32_t)g < widths.size() && (widths[g].chr || widths[g].glyph) ? widths[g] : defw;
            if (c == ' ') {  // (no ink: just its width)
                out->g.push_back({(ImWchar)c, 0, 0, 0, (float)w.chr, {}});
                continue;
            }
            uint32_t s = (uint32_t)g / per, k = (uint32_t)g % per;
            std::vector<uint8_t> &img = sheets[s];
            if (img.empty()) {
                tegra_deswizzle(f + data + (size_t)(s * layer), lin.data(), wb, hb, 1, 8, 4, 0);
                img.assign((size_t)sw * sh, 0);
                for (uint32_t by = 0; by < hb; by++)
                    for (uint32_t bx = 0; bx < wb; bx++) {
                        uint8_t px[16];
                        glyph_bc4_decode(&lin[((size_t)by * wb + bx) * 8], px);
                        for (int t = 0; t < 16; t++) img[(size_t)(by * 4 + t / 4) * sw + bx * 4 + t % 4] = px[t];
                    }
            }
            int gw = w.glyph ? w.glyph : (int)cw, x0 = (int)(k % cols * (cw + 1) + 1);
            int y0 = (int)sh - (int)(k / cols * (ch + 1) + 1) - (int)ch;  // (stored bottom row first)
            if (x0 + gw > (int)sw || y0 < 0) continue;
            Glyph q = {(ImWchar)c, gw, (int)ch, (float)w.left, (float)w.chr, std::vector<uint8_t>((size_t)gw * ch)};
            for (uint32_t y = 0; y < ch; y++) memcpy(&q.px[(size_t)y * gw], &img[(size_t)(y0 + (int)ch - 1 - (int)y) * sw + x0], (size_t)gw);
            out->g.push_back(std::move(q));
        }
    return !out->g.empty();
}

// a capital's height and where it stands, from E's ink (the fonts' own baselines aren't at the letters' feet)
static void measure_cap(Face *f) {
    const Glyph *e = find(*f, 'E');
    int top = -1, bottom = -1;
    for (int y = 0; e && y < e->h; y++)
        for (int x = 0; x < e->w; x++)
            if (e->px[(size_t)y * e->w + x] > 127) { if (top < 0) top = y; bottom = y; break; }
    f->cap = top >= 0 ? bottom - top + 1 : f->cell * 2 / 3;
    if (top >= 0) f->base = bottom + 1;
}

// g drawn sc times its size: each texel the average of what it covers (smaller), or between its neighbors (larger)
static Glyph scaled(const Glyph &g, float sc) {
    Glyph o = {g.c, 0, 0, g.left * sc, g.adv * sc, {}};
    if (!g.w || !g.h) return o;
    o.w = (int)ceilf(g.w * sc), o.h = (int)ceilf(g.h * sc);
    // one axis at a time: for each texel out, the span of texels in and their weights
    auto axis = [](const std::vector<float> &in, int iw, int ih, int ow, float s) {  // (the result turned: rows <-> columns)
        std::vector<float> out((size_t)ow * ih, 0);
        for (int x = 0; x < ow; x++) {
            float r = fmaxf(0.5f / s, 0.5f), c = (x + 0.5f) / s, a = c - r, b = c + r, sum = 0;
            for (int i = (int)floorf(a); i < (int)ceilf(b); i++) {
                float wt = fminf(b, i + 1.0f) - fmaxf(a, (float)i);
                if (wt <= 0) continue;
                sum += wt;
                if (i < 0 || i >= iw) continue;
                for (int y = 0; y < ih; y++) out[(size_t)x * ih + y] += wt * in[(size_t)y * iw + i];
            }
            for (int y = 0; y < ih && sum > 0; y++) out[(size_t)x * ih + y] /= sum;
        }
        return out;
    };
    std::vector<float> a(g.px.begin(), g.px.end());
    a = axis(a, g.w, g.h, o.w, sc);
    a = axis(a, g.h, o.w, o.h, sc);
    o.px.resize(a.size());
    for (size_t i = 0; i < a.size(); i++) o.px[i] = (uint8_t)(a[i] + 0.5f);
    return o;
}

// ---- the game's faces, read once and kept (each ImGui context sets them in an atlas of its own)
static struct { bool have; Face title, figures, body; } g_faces;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static bool faces_ready(const char *romfs_dir) {
    pthread_mutex_lock(&g_lock);
    if (!g_faces.have && romfs_dir) {
        static const char *const langs[] = {"UsEn", "EuEn", "NSen", "UsEs", "UsFr", "EuDe", "EuEs", "EuFr", "EuIt", "EuNl"};
        std::vector<uint8_t> szs, d;
        for (const char *l : langs)
            if (read_file(std::string(romfs_dir) + "/LocalizedData/" + l + "/LayoutData/FontData.szs", szs)) break;
        const uint8_t *p;
        size_t n;
        Face t, f, b;
        if (!szs.empty() && yaz0(szs, d) && sarc_file(d, "MarioFont128Solid.bffnt", &p, &n) && read_face(p, n, &t) &&
            sarc_file(d, "MarioFont64.bffnt", &p, &n) && read_face(p, n, &f) &&
            sarc_file(d, "nintendo_NTLG_DB_002_Switch_50px.bffnt", &p, &n) && read_face(p, n, &b)) {
            for (Glyph &g : f.g)  // (the outline, at half the channel, off)
                for (uint8_t &v : g.px) v = v <= 140 ? 0 : (uint8_t)((v - 140) * 255 / 115);
            measure_cap(&t), measure_cap(&f), measure_cap(&b);
            g_faces.title = std::move(t), g_faces.figures = std::move(f), g_faces.body = std::move(b);
            g_faces.have = true;
        }
    }
    bool have = g_faces.have;
    pthread_mutex_unlock(&g_lock);
    return have;
}

void game_fonts_prefetch(const char *romfs_dir) {
    static bool once;
    if (once || !romfs_dir) return;
    once = true;
    pthread_t th;
    char *dir = strdup(romfs_dir);
    if (pthread_create(&th, NULL, [](void *a) -> void * { faces_ready((char *)a); free(a); return NULL; }, dir) == 0) pthread_detach(th);
    else free(dir);
}

// ---- an atlas's fonts
struct Pending { int rect; int w, h; std::vector<uint8_t> px; };
struct Resize { ImFont *font; float size; };

// Baloo 2's measures, in ems
struct Baloo { char path[1024]; bool have; float asc, desc, cap; };
static Baloo baloo_font(void) {
    Baloo b = {"", false, 1.05f, 0.524f, 0.607f};
    b.have = rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", b.path, sizeof b.path);
    std::vector<uint8_t> f;
    if (!b.have || !read_file(b.path, f) || f.size() < 12) return b;
    uint32_t head = 0, hhea = 0, os2 = 0, n = (uint32_t)f[4] << 8 | f[5];
    for (uint32_t i = 0; i < n && 12 + 16 * (size_t)(i + 1) <= f.size(); i++) {
        const uint8_t *e = &f[12 + 16 * i];
        uint32_t at = be32(e + 8);
        if ((uint64_t)at + 96 > f.size()) continue;
        if (!memcmp(e, "head", 4)) head = at;
        if (!memcmp(e, "hhea", 4)) hhea = at;
        if (!memcmp(e, "OS/2", 4)) os2 = at;
    }
    float em = head ? (float)be16s(&f[head + 18]) : 0;
    if (em > 0 && hhea) b.asc = be16s(&f[hhea + 4]) / em, b.desc = -be16s(&f[hhea + 6]) / em;
    if (em > 0 && os2 && be16s(&f[os2 + 88]) > 0) b.cap = be16s(&f[os2 + 88]) / em;
    return b;
}

// A font whose lines are `size` tall with the face's baseline and capitals: Baloo 2 drawn to those for every character, the
// game's glyphs then put in over them (cell / base / cap: the face's own measures)
static ImFont *add_base(ImFontAtlas *atlas, const Baloo &b, int cell, int base, int cap, float size, std::vector<Resize> &later) {
    float sc = size / cell, em = cap * sc / b.cap;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.GlyphOffset.y = base * sc - ceilf(b.asc * em);
    ImFont *f = b.have ? atlas->AddFontFromFileTTF(b.path, em * (b.asc + b.desc), &cfg, k_ranges) : NULL;
    if (!f) return atlas->AddFontDefault();
    later.push_back({f, size});  // (FontSize, a line's height: the face's, not Baloo 2's - once the atlas is built)
    return f;
}

static void add_glyph(ImFontAtlas *atlas, ImFont *f, const Glyph &src, float sc, float y, std::vector<Pending> &pend) {
    Glyph g = scaled(src, sc);
    int w = g.w ? g.w : 1, h = g.h ? g.h : 1;
    int r = atlas->AddCustomRectFontGlyph(f, g.c, w, h, g.adv, ImVec2(g.left, y));
    if (g.px.empty()) g.px.assign(1, 0);
    pend.push_back({r, w, h, std::move(g.px)});
}

GameFonts game_fonts_load(ImFontAtlas *atlas, const char *romfs_dir) {
    GameFonts out;
    out.from_game = faces_ready(romfs_dir);
    Baloo baloo = baloo_font();
    std::vector<Pending> pend;
    std::vector<Resize> later;
    const Face &t = g_faces.title, &fig = g_faces.figures, &b = g_faces.body;  // (read once, never changed after)
    int tc = out.from_game ? t.cell : 122, tb = out.from_game ? t.base : 95, tcap = out.from_game ? t.cap : 78;
    int bc = out.from_game ? b.cell : 68, bb = out.from_game ? b.base : 58, bcap = out.from_game ? b.cap : 44;
    static const float tsize[GAME_FONT_TITLES] = {36, 64, 122}, bsize[GAME_FONT_BODIES] = {34, 68};
    for (int i = 0; i < GAME_FONT_TITLES; i++) {
        ImFont *f = out.title[i] = add_base(atlas, baloo, tc, tb, tcap, tsize[i], later);
        if (!out.from_game) continue;
        float sc = tsize[i] / tc;
        for (const Glyph &g : t.g) add_glyph(atlas, f, g, sc, 0, pend);
        float fs = sc * t.cap / fig.cap;  // (its capitals as tall as the letters', on the same baseline)
        for (const char *c = "0123456789QX/"; *c; c++)
            if (const Glyph *g = find(fig, (ImWchar)*c)) add_glyph(atlas, f, *g, fs, t.base * sc - fig.base * fs, pend);
    }
    for (int i = 0; i < GAME_FONT_BODIES; i++) {
        ImFont *f = out.body[i] = add_base(atlas, baloo, bc, bb, bcap, bsize[i], later);
        if (out.from_game)
            for (const Glyph &g : b.g) add_glyph(atlas, f, g, bsize[i] / bc, 0, pend);
    }
    static int said = -1;  // (again after a setup in this session)
    if (said != (int)out.from_game) said = out.from_game, fprintf(stderr, "[menu] lettering: %s\n", out.from_game ? "the game's own (from its files)" : "Baloo 2 (no game files yet)");
    // the atlas built, the game's glyphs put in their places
    atlas->Build();
    for (const Resize &r : later) r.font->FontSize = r.size;
    unsigned char *a8 = atlas->TexPixelsAlpha8;
    unsigned int *rgba = atlas->TexPixelsRGBA32;
    for (const Pending &p : pend) {
        const ImFontAtlasCustomRect *r = atlas->GetCustomRectByIndex(p.rect);
        if (!r || !r->IsPacked()) continue;
        for (int y = 0; y < p.h; y++)
            for (int x = 0; x < p.w; x++) {
                size_t at = (size_t)(r->Y + y) * atlas->TexWidth + r->X + x;
                uint8_t v = p.px[(size_t)y * p.w + x];
                if (a8) a8[at] = v;
                if (rgba) rgba[at] = IM_COL32(255, 255, 255, v);
            }
    }
    return out;
}
