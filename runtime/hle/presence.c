// The Discord status' words (runtime/discord.c status_now): where the player is, in the game's own words from the
// player's files - read once, from the game's romfs folder (g_romfs_dir: extracted/romfs once set up):
//   SystemData/StageList.szs (Yaz0 > SARC > StageList.byml): the worlds and their courses, in order - a course's
//     number is its place among the world's numbered courses (normal and GamePad-only ones; castles, Toad Houses,
//     Captain Toad's and the rest show an icon in the game, not a number)
//   LocalizedData/<language>/MessageData/SystemMessage.szs > StageName.msbt: each course's name, by stage name
//     ("EnterCatMarioStage" -> "Super Bell Hill"); IslandName.msbt "OpenWater": Bowser's Fury's lake
//   LocalizedData/<language>/MessageData/LayoutMessage.szs > RCS_TopMenu.msbt: the two games' names
// The language is the game's (settings_language). The worlds after 7 are icons in the game: named here.
// "World 1-3: Mount Beanpole" | "Super Mario 3D World"; "World map"; "Lake Lapcat" | "Bowser's Fury"; in an online
// room the second line is "Online co-op, 2 players".
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../settings.h"

void game_place(char *level, size_t ln, char *area, size_t an);  // (runtime/hle/game.c)
int netplay_room_members(void);                                   // (runtime/hle/netplay.c)

typedef struct {
    char stage[64], name[96];
    int world, course;  // (course 0: no number)
} Course;
static Course *g_courses;
static int g_ncourses;
static char g_title_3dw[64] = "Super Mario 3D World", g_title_bf[64] = "Bowser's Fury", g_lake[64] = "Lake Lapcat";
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

// ------------------------------------------------------------------ the formats
static uint8_t *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = sz > 0 && sz < (64 << 20) ? malloc((size_t)sz) : NULL;
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) free(b), b = NULL;
    fclose(f);
    *n = b ? (size_t)sz : 0;
    return b;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t rd32(const uint8_t *p, bool le) { return le ? (uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0] : be32(p); }
static uint32_t rd16(const uint8_t *p, bool le) { return le ? (uint32_t)(p[1] << 8 | p[0]) : (uint32_t)(p[0] << 8 | p[1]); }

// Yaz0 (Nintendo's LZ77)
static uint8_t *yaz0(const uint8_t *in, size_t n, size_t *out_n) {
    if (n < 16 || memcmp(in, "Yaz0", 4)) return NULL;
    size_t size = be32(in + 4), s = 16, o = 0;
    if (size > (64u << 20)) return NULL;
    uint8_t *out = malloc(size ? size : 1);
    if (!out) return NULL;
    while (o < size) {
        if (s >= n) goto bad;
        uint8_t code = in[s++];
        for (int b = 0; b < 8 && o < size; b++, code <<= 1) {
            if (code & 0x80) {
                if (s >= n) goto bad;
                out[o++] = in[s++];
                continue;
            }
            if (s + 1 >= n) goto bad;
            uint32_t b1 = in[s], b2 = in[s + 1];
            s += 2;
            size_t dist = ((b1 & 0xF) << 8 | b2) + 1, len = b1 >> 4;
            if (!len) {
                if (s >= n) goto bad;
                len = in[s++] + 0x12u;
            } else len += 2;
            if (dist > o || len > size - o) goto bad;
            for (size_t i = 0; i < len; i++, o++) out[o] = out[o - dist];
        }
    }
    *out_n = size;
    return out;
bad:
    free(out);
    return NULL;
}

// A SARC archive's file by name: its offset and size
static bool sarc_find(const uint8_t *d, size_t n, const char *want, size_t *at, size_t *len) {
    if (n < 0x20 || memcmp(d, "SARC", 4)) return false;
    bool le = d[6] == 0xFF && d[7] == 0xFE;
    uint32_t data = rd32(d + 0xC, le);
    size_t sfat = rd16(d + 4, le);  // (the header's size: 0x14)
    if (sfat + 12 > n || memcmp(d + sfat, "SFAT", 4)) return false;
    uint32_t count = rd16(d + sfat + 6, le);
    size_t nodes = sfat + 12, names = nodes + 16 * (size_t)count + 8;
    if (names > n) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = d + nodes + 16 * i;
        uint32_t attr = rd32(e + 4, le), s = rd32(e + 8, le), en = rd32(e + 12, le);
        size_t no = names + (size_t)(attr & 0xFFFFFF) * 4;
        if (!(attr >> 24) || no >= n || data + (size_t)en > n || en < s) continue;
        if (strncmp((const char *)d + no, want, n - no)) continue;
        *at = data + s, *len = en - s;
        return true;
    }
    return false;
}

// UTF-16 -> UTF-8, the message's control tags (0x0E: group, type, its parameters' size, them; 0x0F: a closing tag)
// left out; whitespace at the ends trimmed
static void utf16_text(const uint8_t *p, size_t n, bool le, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i + 1 < n && o + 4 < cap;) {
        uint32_t c = rd16(p + i, le);
        if (c == 0) break;
        if (c == 0x0E) {
            if (i + 8 > n) break;
            i += 8 + rd16(p + i + 6, le);
            continue;
        }
        if (c == 0x0F) { i += 6; continue; }
        i += 2;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
            uint32_t lo = rd16(p + i, le);
            if (lo >= 0xDC00 && lo < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00), i += 2;
        }
        if (c >= 0xE000 && c < 0xF900) continue;  // (the private use area: button glyphs)
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) out[o++] = (char)(0xC0 | c >> 6), out[o++] = (char)(0x80 | (c & 0x3F));
        else if (c < 0x10000)
            out[o++] = (char)(0xE0 | c >> 12), out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)), out[o++] = (char)(0x80 | (c & 0x3F));
        else
            out[o++] = (char)(0xF0 | c >> 18), out[o++] = (char)(0x80 | ((c >> 12) & 0x3F)),
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)), out[o++] = (char)(0x80 | (c & 0x3F));
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '\n')) o--;
    out[o] = 0;
}

// An MSBT (MsgStdBn) message by label: each label in turn to found(label, text)
typedef void (*MsgFn)(const char *label, const char *text, void *ctx);
static void msbt_each(const uint8_t *b, size_t n, MsgFn found, void *ctx) {
    if (n < 0x20 || memcmp(b, "MsgStdBn", 8)) return;
    bool le = b[8] == 0xFF && b[9] == 0xFE, utf16 = b[0xC] == 1;
    uint32_t sections = rd16(b + 0xE, le);
    const uint8_t *lbl = NULL, *txt = NULL;
    size_t lbl_n = 0, txt_n = 0, p = 0x20;
    for (uint32_t s = 0; s < sections && p + 16 <= n; s++) {
        uint32_t size = rd32(b + p + 4, le);
        if (p + 16 + size > n) break;
        if (!memcmp(b + p, "LBL1", 4)) lbl = b + p + 16, lbl_n = size;
        if (!memcmp(b + p, "TXT2", 4)) txt = b + p + 16, txt_n = size;
        p = (p + 16 + size + 15) & ~(size_t)15;
    }
    if (!lbl || !txt || lbl_n < 4 || txt_n < 4) return;
    uint32_t groups = rd32(lbl, le), msgs = rd32(txt, le);
    for (uint32_t g = 0; g < groups && 12 + 8 * (size_t)g <= lbl_n; g++) {
        uint32_t cnt = rd32(lbl + 4 + 8 * g, le), q = rd32(lbl + 8 + 8 * g, le);
        for (uint32_t k = 0; k < cnt && q < lbl_n; k++) {
            uint32_t len = lbl[q];
            if (q + 1 + len + 4 > lbl_n) return;
            char label[80];
            snprintf(label, sizeof label, "%.*s", (int)len, (const char *)lbl + q + 1);
            uint32_t idx = rd32(lbl + q + 1 + len, le);
            q += 1 + len + 4;
            if (idx >= msgs || 8 + 4 * (size_t)idx > txt_n) continue;
            uint32_t a = rd32(txt + 4 + 4 * idx, le), e = idx + 1 < msgs ? rd32(txt + 8 + 4 * idx, le) : (uint32_t)txt_n;
            if (a >= txt_n || e > txt_n || e < a) continue;
            char text[200];
            if (utf16) utf16_text(txt + a, e - a, le, text, sizeof text);
            else snprintf(text, sizeof text, "%.*s", (int)(e - a), (const char *)txt + a);
            found(label, text, ctx);
        }
    }
}

// BYML: just what StageList.byml needs - dictionaries, arrays, strings and ints
typedef struct {
    const uint8_t *b;
    size_t n;
    bool le;
    uint32_t keys, strs;  // (the key and string tables' offsets)
} Byml;

static const char *byml_table(const Byml *y, uint32_t table, uint32_t i) {
    if (!table || table + 4 > y->n || y->b[table] != 0xC2) return NULL;
    uint32_t count = rd32(y->b + table, y->le) >> 8;
    if (!y->le) count = be32(y->b + table) & 0xFFFFFF;
    if (i >= count || table + 8 + 4 * (size_t)i > y->n) return NULL;
    uint32_t off = table + rd32(y->b + table + 4 + 4 * i, y->le);
    return off < y->n ? (const char *)y->b + off : NULL;
}
static uint32_t byml_count(const Byml *y, uint32_t node) {
    return y->le ? rd32(y->b + node, true) >> 8 : be32(y->b + node) & 0xFFFFFF;
}
// A dictionary's entry by key: its type and value (false: none)
static bool byml_get(const Byml *y, uint32_t node, const char *key, uint8_t *type, uint32_t *val) {
    if (node + 4 > y->n || y->b[node] != 0xC1) return false;
    uint32_t count = byml_count(y, node);
    for (uint32_t i = 0; i < count && node + 4 + 8 * (size_t)i + 8 <= y->n; i++) {
        const uint8_t *e = y->b + node + 4 + 8 * i;
        uint32_t ki = y->le ? (uint32_t)(e[0] | e[1] << 8 | e[2] << 16) : (uint32_t)(e[0] << 16 | e[1] << 8 | e[2]);
        const char *k = byml_table(y, y->keys, ki);
        if (k && !strcmp(k, key)) {
            *type = e[3], *val = rd32(e + 4, y->le);
            return true;
        }
    }
    return false;
}
// An array's item i: its type and value
static bool byml_item(const Byml *y, uint32_t node, uint32_t i, uint8_t *type, uint32_t *val) {
    if (node + 4 > y->n || y->b[node] != 0xC0) return false;
    uint32_t count = byml_count(y, node);
    size_t vals = node + 4 + ((count + 3) & ~3u);
    if (i >= count || vals + 4 * (size_t)i + 4 > y->n) return false;
    *type = y->b[node + 4 + i], *val = rd32(y->b + vals + 4 * i, y->le);
    return true;
}

// ------------------------------------------------------------------ reading them
static const char *lang_dir(void) {
    static const struct { const char *code, *dir; } map[] = {
        {"en-US", "UsEn"}, {"ja", "JpJa"}, {"es", "EuEs"}, {"fr", "EuFr"}, {"de", "EuDe"}, {"it", "EuIt"},
        {"nl", "EuNl"}, {"ko", "KRko"}, {"zh-CN", "CNzh"}, {"zh-Hant", "TWzh"}};
    const char *l = settings_language();
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(l, map[i].code)) return map[i].dir;
    return "UsEn";
}

// a file inside an archive in the romfs, decompressed: the archive's buffer (to free) and where the file is in it
static uint8_t *romfs_member(const char *archive, const char *member, size_t *at, size_t *len) {
    char path[1100];
    snprintf(path, sizeof path, "%s/%s", g_romfs_dir ? g_romfs_dir : "extracted/romfs", archive);
    size_t n = 0, dn = 0;
    uint8_t *raw = read_all(path, &n);
    uint8_t *d = raw ? yaz0(raw, n, &dn) : NULL;
    free(raw);
    if (d && sarc_find(d, dn, member, at, len)) return d;
    free(d);
    return NULL;
}

static void on_stage_name(const char *label, const char *text, void *ctx) {
    (void)ctx;
    for (int i = 0; i < g_ncourses; i++)
        if (!strcmp(g_courses[i].stage, label)) snprintf(g_courses[i].name, sizeof g_courses[i].name, "%s", text);
}
static void on_island(const char *label, const char *text, void *ctx) {
    (void)ctx;
    if (!strcmp(label, "OpenWater") && *text) snprintf(g_lake, sizeof g_lake, "%s", text);
}
static void on_top_menu(const char *label, const char *text, void *ctx) {
    (void)ctx;
    if (!*text) return;
    if (!strcmp(label, "RCS_TopMenu_3DWorldPlay")) snprintf(g_title_3dw, sizeof g_title_3dw, "%s", text);
    if (!strcmp(label, "RCS_TopMenu_SingleModePlay")) snprintf(g_title_bf, sizeof g_title_bf, "%s", text);
}

static void load(void) {
    size_t at, len;
    uint8_t *d = romfs_member("SystemData/StageList.szs", "StageList.byml", &at, &len);
    if (d && len > 16 && (!memcmp(d + at, "YB", 2) || !memcmp(d + at, "BY", 2))) {
        Byml y = {d + at, len, d[at] == 'Y', 0, 0};
        y.keys = rd32(y.b + 4, y.le), y.strs = rd32(y.b + 8, y.le);
        uint32_t root = rd32(y.b + 12, y.le), worlds = 0, cnt = 0;
        uint8_t t;
        if (root < y.n && byml_get(&y, root, "WorldList", &t, &worlds) && t == 0xC0) {
            uint32_t nw = byml_count(&y, worlds);
            for (uint32_t w = 0; w < nw; w++) {
                uint32_t world, list;
                if (!byml_item(&y, worlds, w, &t, &world) || t != 0xC1) continue;
                if (!byml_get(&y, world, "StageList", &t, &list) || t != 0xC0) continue;
                cnt += byml_count(&y, list);
            }
            g_courses = calloc(cnt ? cnt : 1, sizeof *g_courses);
            for (uint32_t w = 0; g_courses && w < nw; w++) {
                uint32_t world, list, numbered = 0;
                if (!byml_item(&y, worlds, w, &t, &world) || t != 0xC1) continue;
                if (!byml_get(&y, world, "StageList", &t, &list) || t != 0xC0) continue;
                uint32_t ns = byml_count(&y, list);
                for (uint32_t s = 0; s < ns && g_ncourses < (int)cnt; s++) {
                    uint32_t st, v;
                    if (!byml_item(&y, list, s, &t, &st) || t != 0xC1) continue;
                    const char *name = byml_get(&y, st, "StageName", &t, &v) && t == 0xA0 ? byml_table(&y, y.strs, v) : NULL;
                    const char *type = byml_get(&y, st, "StageType", &t, &v) && t == 0xA0 ? byml_table(&y, y.strs, v) : NULL;
                    if (!name) continue;
                    // numbered: "通常" (a normal course) and "DRC専用" (the Wii U GamePad's own, numbered on the Switch too)
                    bool num = type && (!strcmp(type, "\xe9\x80\x9a\xe5\xb8\xb8") || !strncmp(type, "DRC", 3));
                    Course *c = &g_courses[g_ncourses++];
                    snprintf(c->stage, sizeof c->stage, "%s", name);
                    c->world = (int)w + 1, c->course = num ? (int)++numbered : 0;
                }
            }
        }
    }
    free(d);
    char arc[128];
    snprintf(arc, sizeof arc, "LocalizedData/%s/MessageData/SystemMessage.szs", lang_dir());
    if ((d = romfs_member(arc, "StageName.msbt", &at, &len))) msbt_each(d + at, len, on_stage_name, NULL);
    free(d);
    if ((d = romfs_member(arc, "IslandName.msbt", &at, &len))) msbt_each(d + at, len, on_island, NULL);
    free(d);
    snprintf(arc, sizeof arc, "LocalizedData/%s/MessageData/LayoutMessage.szs", lang_dir());
    if ((d = romfs_member(arc, "RCS_TopMenu.msbt", &at, &len))) msbt_each(d + at, len, on_top_menu, NULL);
    free(d);
    int named = 0;
    for (int i = 0; i < g_ncourses; i++) named += g_courses[i].name[0] != 0;
    LOG("[discord] the game's course list: %d courses (%d named, in %s)%s\n", g_ncourses, named, lang_dir(),
        g_ncourses ? "" : " - not readable: the status names no courses");
}

// ------------------------------------------------------------------ the status
static const Course *find(const char *stage) {
    for (int i = 0; stage && *stage && i < g_ncourses; i++)
        if (!strcmp(g_courses[i].stage, stage)) return &g_courses[i];
    return NULL;
}

static void world_label(int w, char *out, size_t cap) {
    static const char *const icons[] = {"Bowser", "Star", "Mushroom", "Flower", "Crown"};  // (worlds 8-12: icons)
    if (w >= 8 && w <= 12) snprintf(out, cap, "World %s", icons[w - 8]);
    else snprintf(out, cap, "World %d", w);
}

// false: nothing to say (no game going yet)
bool game_presence(char *details, size_t dcap, char *state, size_t scap) {
    pthread_once(&g_once, load);
    char level[64], area[64];
    game_place(level, sizeof level, area, sizeof area);
    details[0] = state[0] = 0;
    if (!level[0] || !strcmp(level, "-")) return false;
    const Course *c = find(area);  // (a course can be a "...Zone": the slot rooms)
    if (!c) c = find(level);
    bool fury = !strncmp(level, "SingleMode", 10);
    if (!strncmp(level, "TitleDemo", 9)) snprintf(details, dcap, "Title screen");
    else if (fury) snprintf(details, dcap, "%s", g_lake), snprintf(state, scap, "%s", g_title_bf);
    else if (!strcmp(level, "CourseSelectStage") && !c) snprintf(details, dcap, "World map"), snprintf(state, scap, "%s", g_title_3dw);
    else if (c) {
        char w[32];
        world_label(c->world, w, sizeof w);
        if (c->course && c->name[0]) snprintf(details, dcap, "%s-%d: %s", w, c->course, c->name);
        else if (c->name[0]) snprintf(details, dcap, "%s: %s", w, c->name);
        else if (c->course) snprintf(details, dcap, "%s-%d", w, c->course);
        else snprintf(details, dcap, "%s", w);
        snprintf(state, scap, "%s", g_title_3dw);
    } else snprintf(details, dcap, "%s", g_title_3dw);  // (an ending, a staff roll: not a course)
    int members = netplay_room_members();
    if (members > 1) snprintf(state, scap, "Online co-op, %d players", members);
    else if (members == 1) snprintf(state, scap, "Online co-op, waiting for players");
    return true;
}
