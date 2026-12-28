// Ultrawide menus and HUD: the game's 2D layouts (nn::ui2d, 1280x720 each) placed for a window wider than 16:9.
//
// The layouts are drawn through a perspective camera of their own, made once at boot (rt_layout_projection), widened
// here with the window like the game's cameras: a layout's 1280x720 then sits in the window's middle with room at its
// sides (before, the renderer boxed the whole HUD into the 16:9 middle: runtime/nvn/vulkan/exec.c ui_boxed, which
// leaves the layouts alone now that their camera is the window's shape). Each pane's global matrix is worked out by
// Pane::CalculateGlobalMatrix (0x700069d130); right after it stores one (tools/patches.py: its three stores of the
// last row), rt_pane_matrix places the pane:
//   - screen-wide pieces (bars, banners, dimmers, fades, frames: a picture or window at least 95% of the layout's
//     width) are stretched sideways to the window's width;
//   - pieces near a side of the 16:9 screen (the HUD's counters, the World title, the prompts at the bottom right,
//     Snapshot Mode's list) move out to the window's side by the extra width, each group as a whole;
//   - everything else (menus, the player slots, pictures in the middle) stays in the middle;
//   - screen transitions (C_WIPE) have their pictures stretched and their shaped windows grown (the iris);
//   - captures (a drop shadow drawn into a texture of its own) stay put, their picture moved as they would have been.
// Pieces are judged from the top down: a layout's root, and any pane whose content spans the screen (a container
// holding pieces at both sides), has its children judged as groups - children whose rectangles touch or nearly so go
// together (the four player slots along the bottom are one group: in the middle); big ones (half the screen and more)
// alone. A child's rectangle is the union of its pictures, windows and text boxes (a text box by its origin: its
// text sits at that side of it; parts and null panes have sizes that aren't drawn), hidden ones included. A side group
// lies wholly on one side of the middle and reaches into the outer 40% of its half. Moved or stretched, a pane's
// children follow (their matrices are worked out from it, right after). Judged again each frame they're worked out:
// a piece sliding across the middle changes sides on the way (the title screen's logo going to the corner).
// Some screens need a hand (layout_rule): pieces named there go where the table says.
// A window taller than 16:9 (4:3, the Steam Deck's 16:10; issue #5) is the same turned on its side: the layouts' camera
// is made that much taller, and the pieces are judged and placed up and down instead - those near the top or bottom
// of the 16:9 screen go to the window's top or bottom, screen-tall ones (fades, dimmers) are stretched to its height,
// everything else stays in the middle (g_ax: 1).
// Video tab "HUD position" (g_settings.hud): Edges (the window's sides), 21:9 (no further out than a 21:9 window's
// sides), Middle (the 16:9 middle, nothing moved; screen-wide pieces still stretched).
// LARECOMP_LAYOUT_WIDE=0: the layouts left alone (boxed in the 16:9 middle as before). LARECOMP_LOG_LAYOUT=1: each
// group's placement when it changes (=2: also the first calls). LARECOMP_LAYOUT_RULE: see layout_rule.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gamever.h"
#include "../hle.h"
#include "../settings.h"

// nn::ui2d::Pane (v1.2.2 and v1.0.0 alike): its fields
enum {
    P_VT = 0x00, P_PARENT = 0x18, P_KIDS = 0x20 /* sentinel: last at +0x20, first at +0x28 */, P_NODE_NEXT = 0x10,
    P_T = 0x30, P_S = 0x48, P_SIZE = 0x50, P_FLAG = 0x58, P_BASE = 0x5b, P_GLB = 0x70, P_NAME = 0xb0,
};
// The kind, by what the pane's class does: the game builds its layouts through a factory of its own (0x70007ee860)
// with subclasses of nn::ui2d's panes (vtables of their own), which keep their base's implementation of the third
// virtual function (vertex colors: Pane's, Picture's, TextBox's, Window's); a Parts pane keeps Parts' 27th, a Bounding
// pane Bounding's 24th. (Their addresses per game version: runtime/gamever.c)
#define FN(off) (MAIN_BASE + (off))
enum { K_NONE, K_PAN, K_PIC, K_TXT, K_WND, K_PRT, K_BND };
static int pane_kind(uint64_t p) {
    static uint64_t seen_vt[64];
    static int8_t seen_k[64];
    uint64_t vt = *(const uint64_t *)(uintptr_t)(p + P_VT);
    unsigned h = (unsigned)((vt >> 3) * 0x9E3779B1u) & 63;
    if (seen_vt[h] == vt) return seen_k[h];
    int k = K_NONE;
    if (g_ver && vt >= MAIN_BASE && vt < MAIN_BASE + 0x2000000) {
        uint64_t s3 = *(const uint64_t *)(uintptr_t)(vt + 3 * 8), s24 = *(const uint64_t *)(uintptr_t)(vt + 24 * 8),
                 s27 = *(const uint64_t *)(uintptr_t)(vt + 27 * 8);
        k = s3 == FN(g_ver->ui2d_picture) ? K_PIC : s3 == FN(g_ver->ui2d_textbox) ? K_TXT
            : s3 == FN(g_ver->ui2d_window) ? K_WND : s3 != FN(g_ver->ui2d_pane) ? K_NONE
            : s27 == FN(g_ver->ui2d_parts) ? K_PRT : s24 == FN(g_ver->ui2d_bounding) ? K_BND : K_PAN;
    }
    if (k == K_NONE) {
        static int said;
        if (said++ < 16)
            LOG("[layout] pane %s: class not known (vtable %llx)\n", (const char *)(uintptr_t)(p + P_NAME),
                (unsigned long long)vt);
    }
    seen_vt[h] = vt, seen_k[h] = (int8_t)k;
    return k;
}
static inline float rdf(uint64_t a) { return *(const float *)(uintptr_t)a; }
static inline uint64_t rd64(uint64_t a) { return *(const uint64_t *)(uintptr_t)a; }
static inline float *glb(uint64_t p) { return (float *)(uintptr_t)(p + P_GLB); }  // 3x4, rows
static inline const char *pname(uint64_t p) { return (const char *)(uintptr_t)(p + P_NAME); }
static inline bool in_guest(uint64_t a) { return a >= GUEST_LO && a + 0x100 < GUEST_HI; }
#define FIRST_KID(p) rd64((p) + P_KIDS + 8)
#define NEXT_KID(n) rd64((n) + 8)  // (n: a child's list node, the child + 8)

// What happens to a pane: C_WIDEN stretches it (and its children with it) sideways about the screen's middle to the
// window's width; C_ZOOM scales it (and its children) about the screen's middle to the window's width, both ways - a
// picture keeps its shape, its top and bottom cut off
// C_WIPE: a screen transition - its pictures and windows stretched like C_WIDEN, its text moved with them, its shape
// kept
// C_GROW: scaled both ways about its own origin (a transition's window: see rt_pane_matrix)
// C_SPREAD: moved out from the screen's middle as far as the window is wider, its shape kept - what points at the 3D
// scene, which the game sees through a camera as wide as the window: where it is on its 16:9 screen is that far
// across the window
enum { C_NONE, C_MIDDLE, C_DESCEND, C_LEFT, C_RIGHT, C_WIDEN, C_ZOOM, C_WIPE, C_GROW, C_SPREAD };
static const char *const cls_name[] = {"-", "middle", "its parts judged", "left side", "right side", "stretched",
                                       "zoomed to fill", "a transition: its pictures stretched", "grown",
                                       "spread across the window"};

// Hand-placed panes, by name (and their parent's, when given): where the rules guess wrong
typedef struct { const char *parent, *name; int cls; } Rule;
static const Rule rules[] = {
    // the title selection's art (RCS_TopMenu): 3D World's picture and Bowser's Fury's beside it, cut on a zigzag - a
    // 16:9 picture, kept as it is in the middle (stretched it was 1.33 times too wide at 21:9; zoomed to fill, C_ZOOM,
    // a quarter of its height was cut off: the user chose neither, 2026-11-26)
    {"Screen", "3DW", C_MIDDLE},
    {"SingleMode", "TitleScreen", C_MIDDLE},
    // Connect and Play (RCS_PauseNetwork): its two buttons stay over the text below them (taken alone they're a
    // group at the left: they went to the window's side)
    {"MainMenu", "ParButtonFriend", C_MIDDLE},
    {"MainMenu", "ParButtonLocal", C_MIDDLE},
    // the menus' cursor (the cyan brackets about the button chosen): the game puts it on the button, wherever that
    // went - judged by where it is, around a button at the left it went further left than the button
    {NULL, "ParCursor", C_MIDDLE},
    // Bowser's Fury's map (the parchment, the map and its legend printed on it, the island info, the reticle): panned
    // and zoomed by the player, it is one picture - its parts judged each frame as they moved, they went to the sides
    // and back, the parchment jumping and its pieces popping about (the user's recording, 2026-11-27)
    {"RootPane", "AppearPane", C_MIDDLE},
    // the touch cursor (R, aimed by the gyro or the left stick: runtime/hle/motion.c): the game keeps it on its 16:9
    // screen and touches what is under it through the 3D camera, as wide as the window - left in the middle it stopped
    // at the 16:9 picture's sides, short of what it touched
    {NULL, "TouchEffect", C_SPREAD},
    {NULL, NULL, 0},
};
// The same for a taller window only (layout_rule: before the table above)
static const Rule rules_tall[] = {
    // Select a character: each player's panel (Base) and its player squares (Controller, the lit one: which player)
    // hang from the header as on the 16:9 screen, running down behind the bottom bar - judged on their own (the panels
    // slide in from below, taller than the screen) the header went to the window's top, the squares with it, the
    // panels stayed in the middle: they go up together
    {"ParPlayerDRC", "Base", C_RIGHT}, {"ParPlayer1", "Base", C_RIGHT}, {"ParPlayer2", "Base", C_RIGHT},
    {"ParPlayer3", "Base", C_RIGHT}, {"ParPlayerDRC", "Controller", C_RIGHT}, {"ParPlayer1", "Controller", C_RIGHT},
    {"ParPlayer2", "Controller", C_RIGHT}, {"ParPlayer3", "Controller", C_RIGHT},
    // (and the card that covers a panel once its player joined: the character's picture, its name, Cancel)
    {"ParPlayerDRC", "PlayerEntryMini", C_RIGHT}, {"ParPlayer1", "PlayerEntryMini", C_RIGHT},
    {"ParPlayer2", "PlayerEntryMini", C_RIGHT}, {"ParPlayer3", "PlayerEntryMini", C_RIGHT},
    {NULL, NULL, 0},
};
static int g_ax;  // (the axis the pieces are placed along: below)
static int g_rule_tall;  // (the last layout_rule's answer came from rules_tall)
static int layout_rule(uint64_t parent, uint64_t p) {
    g_rule_tall = 0;
    const char *n = pname(p);
    {   // (test) LARECOMP_LAYOUT_RULE=<pane>=<middle|left|right|stretch|zoom|parts|wipe|grow|spread>,...: so instead
        static char names[16][32];
        static int8_t cls[16];
        static int nr = -1;
        if (nr < 0) {
            nr = 0;
            const char *e = getenv("LARECOMP_LAYOUT_RULE");
            static const char *const words[] = {"-",       "middle", "parts", "left", "right",
                                                "stretch", "zoom",   "wipe",  "grow", "spread"};
            for (const char *q = e; q && *q && nr < 16;) {
                const char *eq = strchr(q, '='), *end = strchr(q, ',');
                if (!end) end = q + strlen(q);
                if (!eq || eq > end) break;
                snprintf(names[nr], sizeof names[nr], "%.*s", (int)(eq - q), q);
                for (int w = 0; w < 10; w++)
                    if ((int)strlen(words[w]) == (int)(end - eq - 1) && !strncmp(eq + 1, words[w], (size_t)(end - eq - 1))) cls[nr] = (int8_t)w;
                nr++;
                q = *end ? end + 1 : end;
            }
        }
        for (int i = 0; i < nr; i++)
            if (!strcmp(n, names[i])) return cls[i];
    }
    for (const Rule *r = rules_tall; g_ax && r->name; r++)  // (a taller window's first)
        if (!strcmp(n, r->name) && (!r->parent || !strcmp(pname(parent), r->parent))) return g_rule_tall = 1, r->cls;
    for (const Rule *r = rules; r->name; r++)
        if (!strcmp(n, r->name) && (!r->parent || !strcmp(pname(parent), r->parent))) return r->cls;
    // the screen transitions (WipeCircle, WipeCurtain*, WipeFade*, ...: their top panes are named Wipe..., one Wipw...)
    // cover the screen as they move: their pictures stretched, they cover the window (the level's name on the curtain
    // keeps its shape)
    if (!strncmp(n, "Wip", 3) && !in_guest(rd64(parent + P_PARENT))) return C_WIPE;
    return -1;
}

static bool g_any_spread;  // a pane was placed C_SPREAD (its descendants are looked at then: rt_pane_matrix)

// The touch cursor (TouchEffect) on the game's 16:9 screen: -1..1 from the middle to the sides, y up; when it was last
// placed (game ticks). For the stick pointer (runtime/hle/motion.c): at a side, pushing on stops turning.
static volatile float g_touch_x, g_touch_y;
static volatile uint64_t g_touch_tick;
// (a window no wider than 16:9: nothing is placed, the cursor found by name)
static void touch_note(uint64_t p) {
    if (!in_guest(p) || strcmp(pname(p), "TouchEffect") != 0) return;
    uint64_t root = p;
    for (int i = 0; i < 64 && in_guest(rd64(root + P_PARENT)); i++) root = rd64(root + P_PARENT);
    float W2 = rdf(root + P_SIZE) * 0.5f, H2 = rdf(root + P_SIZE + 4) * 0.5f;
    extern uint64_t game_ticks_total(void);
    const float *m = glb(p);
    if (W2 > 100 && H2 > 100) g_touch_x = m[3] / W2, g_touch_y = m[7] / H2, g_touch_tick = game_ticks_total() + 1;
}
bool layout_touch_cursor(float *x, float *y) {
    extern uint64_t game_ticks_total(void);
    uint64_t t = g_touch_tick;
    if (!t || game_ticks_total() + 1 > t + 3) return false;
    *x = g_touch_x, *y = g_touch_y;
    return true;
}
// Decisions, by pane address (a pane freed and another built there: told apart by its parent and vtable)
typedef struct {
    uint64_t pane, parent, vt;
    uint64_t kids_tick;  // when its children were last judged (+1)
    int8_t cls;
} Slot;
#define NSLOT 16384
static Slot slots[NSLOT];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Slot *slot_of(uint64_t p, bool make) {
    uint64_t h = (p >> 4) * 0x9E3779B97F4A7C15ull;
    uint64_t parent = rd64(p + P_PARENT), vt = rd64(p + P_VT);
    for (int i = 0; i < 64; i++) {
        Slot *s = &slots[(h + i) & (NSLOT - 1)];
        if (s->pane == p) {
            if (s->parent != parent || s->vt != vt) memset(s, 0, sizeof *s), s->pane = p, s->parent = parent, s->vt = vt;
            return s;
        }
        if (!s->pane) {
            if (!make) return NULL;
            s->pane = p, s->parent = parent, s->vt = vt;
            return s;
        }
    }
    if (!make) return NULL;
    Slot *s = &slots[h & (NSLOT - 1)];  // (full: the first one reused)
    memset(s, 0, sizeof *s), s->pane = p, s->parent = parent, s->vt = vt;
    return s;
}

// a, or a pane it is in below the root, was placed C_SPREAD
static bool spread_inside(uint64_t a, uint64_t root) {
    bool in = false;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 64 && in_guest(a) && a != root && !in; i++, a = rd64(a + P_PARENT)) {
        Slot *s = slot_of(a, false);
        in = s && s->cls == C_SPREAD;
    }
    pthread_mutex_unlock(&lock);
    return in;
}

// A rectangle in the root's units (the layout's 1280x720, its middle at 0)
typedef struct { float x0, x1, y0, y1; bool any; } Ext;
static void ext_rect(Ext *e, float x0, float x1, float y0, float y1) {
    if (!e->any) e->x0 = x0, e->x1 = x1, e->y0 = y0, e->y1 = y1, e->any = true;
    else e->x0 = fminf(e->x0, x0), e->x1 = fmaxf(e->x1, x1), e->y0 = fminf(e->y0, y0), e->y1 = fmaxf(e->y1, y1);
}
// The pane's own rectangle, its origin at (ox, oy) and its scale (sx, sy)
static void own_rect(uint64_t p, float ox, float oy, float sx, float sy, float r[4]) {
    float w = rdf(p + P_SIZE) * fabsf(sx), h = rdf(p + P_SIZE + 4) * fabsf(sy);
    uint8_t b = *(const uint8_t *)(uintptr_t)(p + P_BASE);
    int bh = b & 3, bv = (b >> 2) & 3;  // (0 middle, 1 left / top, 2 right / bottom)
    r[0] = bh == 1 ? ox : bh == 2 ? ox - w : ox - w * 0.5f;
    r[1] = r[0] + w;
    r[3] = bv == 1 ? oy : bv == 2 ? oy + h : oy + h * 0.5f;
    r[2] = r[3] - h;
}
static bool is_visual(int k) { return k == K_PIC || k == K_TXT || k == K_WND; }
// Where a child's origin is in its parent's frame: its translation from the parent's middle, or from a side of it
static void kid_origin(uint64_t parent, uint64_t kid, float *x, float *y) {
    uint8_t b = *(const uint8_t *)(uintptr_t)(kid + P_BASE);
    int ph = (b >> 4) & 3, pv = (b >> 6) & 3;
    *x = rdf(kid + P_T) + (ph == 1 ? -0.5f : ph == 2 ? 0.5f : 0) * rdf(parent + P_SIZE);
    *y = rdf(kid + P_T + 4) + (pv == 1 ? 0.5f : pv == 2 ? -0.5f : 0) * rdf(parent + P_SIZE + 4);
}
// The visible content of p's subtree (p's origin at (ox, oy), its scale (sx, sy)); rotations left out
// (hidden panes count too: shown later without their matrices worked out again, they'd come up unplaced)
static void subtree_ext(uint64_t p, float ox, float oy, float sx, float sy, Ext *e, int depth) {
    if (depth > 24) return;
    int k = pane_kind(p);
    if (is_visual(k)) {
        float r[4];
        own_rect(p, ox, oy, sx, sy, r);
        // (a text box is often much wider than its text, which sits at the box's origin side: by its origin)
        if (k == K_TXT) r[0] = ox - 8, r[1] = ox + 8;
        ext_rect(e, r[0], r[1], r[2], r[3]);
    }
    int n = 0;
    for (uint64_t nd = FIRST_KID(p); nd != p + P_KIDS && in_guest(nd) && n < 512; nd = NEXT_KID(nd), n++) {
        uint64_t c = nd - 8;
        float cx, cy;
        kid_origin(p, c, &cx, &cy);
        subtree_ext(c, ox + sx * cx, oy + sy * cy, sx * rdf(c + P_S), sy * rdf(c + P_S + 4), e, depth + 1);
    }
}

static bool has_kids(uint64_t p) {
    uint64_t nd = FIRST_KID(p);
    return nd != p + P_KIDS && in_guest(nd);
}

static int log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_LAYOUT") ? atoi(getenv("LARECOMP_LOG_LAYOUT")) : 0;
    return on;
}

// Captures: the game draws a pane with "CaptureOn" in its user data (its own class, 0x70007e3220: a drop shadow's
// texts, say) into a texture of its own through an orthographic camera over its size (its Calculate, 0x70007e3f20),
// and a picture with "CaptureUseName" (PicCaptureUse04 for Capture04, PicCaptureText01 for CaptureText01) shows that
// texture where the capture was. Moved, a capture's content leaves that camera's view (Snapshot Mode's shadows came
// out beside their texts): a capture is never moved - its own placement and what its ancestors' did are taken back
// out of its matrix - and its picture is placed as the capture would have been (shifted with it; the picture's
// ancestors are moved as usual).
static bool is_capture(uint64_t p) { return g_ver && rd64(p + P_VT) == MAIN_BASE + g_ver->capture_vt; }
typedef struct { uint64_t root; char name[25]; int8_t cls; } CapCls;
static CapCls caps[64];
static int ncaps;
static void capture_noted(uint64_t root, uint64_t p, int cls) {
    int i = 0;
    while (i < ncaps && !(caps[i].root == root && !strcmp(caps[i].name, pname(p)))) i++;
    if (i == 64) i = (int)(root >> 4) & 63;  // (full: one written over)
    else if (i == ncaps) ncaps++;
    caps[i].root = root, caps[i].cls = (int8_t)cls;
    snprintf(caps[i].name, sizeof caps[i].name, "%s", pname(p));
}
static int capture_shown(uint64_t root, uint64_t p) {  // the class of the capture picture p shows, or -1
    const char *n = pname(p);
    char want[32];
    if (!strncmp(n, "PicCaptureUse", 13)) snprintf(want, sizeof want, "Capture%s", n + 13);
    else if (!strncmp(n, "PicCapture", 10)) snprintf(want, sizeof want, "%s", n + 3);
    else return -1;
    for (int i = 0; i < ncaps; i++)
        if (caps[i].root == root && !strcmp(caps[i].name, want)) return caps[i].cls;
    return -1;
}

// The axis the pieces are placed along: 0 across (a wider window), 1 up and down (a taller one). C_LEFT / C_RIGHT are
// then the bottom / the top, C_WIDEN stretches up and down, C_SPREAD spreads up and down. (g_ax: declared above)
static inline float e_lo(const Ext *e) { return g_ax ? e->y0 : e->x0; }
static inline float e_hi(const Ext *e) { return g_ax ? e->y1 : e->x1; }

// Judges p's children (p: a layout's root, or a pane whose content spans the screen); p's matrix is this frame's.
// W2: the layout's half size along the axis (g_ax: its width, or its height); (rx, rs) / (ry, rsy): the root's
// position and scale in global units.
#define MAXK 96
static void judge_kids(uint64_t root, uint64_t p, float W2, float rx, float rs, float ry, float rsy) {
    uint64_t kid[MAXK];
    Ext ex[MAXK];
    int n = 0;
    const float *m = glb(p);
    float ox = (m[3] - rx) / rs, oy = (m[7] - ry) / rsy, sx = m[0] / rs, sy = m[5] / rsy;
    for (uint64_t nd = FIRST_KID(p); nd != p + P_KIDS && in_guest(nd) && n < MAXK; nd = NEXT_KID(nd)) {
        uint64_t c = nd - 8;
        float cx, cy;
        kid_origin(p, c, &cx, &cy);
        kid[n] = c;
        memset(&ex[n], 0, sizeof ex[n]);
        subtree_ext(c, ox + sx * cx, oy + sy * cy, sx * rdf(c + P_S), sy * rdf(c + P_S + 4), &ex[n], 0);
        n++;
    }
    // groups: children whose rectangles touch (within GAP); big ones (half the screen's width and more: backgrounds,
    // bands behind a row of things) apart, each judged alone
    const float GAP = 24, SPAN = 0.95f * 2 * W2, BIG = W2;
    int grp[MAXK];
    for (int i = 0; i < n; i++) grp[i] = i;
    for (int i = 0; i < n; i++) {
        if (!ex[i].any || e_hi(&ex[i]) - e_lo(&ex[i]) >= BIG) continue;
        for (int j = i + 1; j < n; j++) {
            if (!ex[j].any || e_hi(&ex[j]) - e_lo(&ex[j]) >= BIG) continue;
            float dx = fmaxf(ex[i].x0 - ex[j].x1, ex[j].x0 - ex[i].x1), dy = fmaxf(ex[i].y0 - ex[j].y1, ex[j].y0 - ex[i].y1);
            if (dx < GAP && dy < GAP) {
                int a = grp[i], b = grp[j];
                for (int q = 0; q < n; q++) if (grp[q] == b) grp[q] = a;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        uint64_t c = kid[i];
        int cls = C_NONE;
        if (ex[i].any) {
            Ext g = {0};
            int members = 0;
            for (int j = 0; j < n; j++)
                if (grp[j] == grp[i] && ex[j].any) ext_rect(&g, ex[j].x0, ex[j].x1, ex[j].y0, ex[j].y1), members++;
            int k = pane_kind(c);
            // (stretched: a picture or window made screen-wide - its own width, not one an animation scales up for a
            // moment: the map's X speech bubble pops in from big, and stretched for those frames it came out an oval
            // that snapped round, its X beside it)
            float g0 = e_lo(&g), g1 = e_hi(&g);
            if (g1 - g0 >= SPAN)
                cls = has_kids(c) ? C_DESCEND
                      : (k == K_PIC || k == K_WND) && rdf(c + P_SIZE + 4 * g_ax) >= SPAN ? C_WIDEN : C_MIDDLE;
            // (up and down: three quarters of it or more on one side of the middle - a column of counters at the top
            // left reaching down past the screen's middle, the green stars' frame under the coins, still goes up with
            // the lives above it; the player panels of Select a character, a little more below the middle than above,
            // stay put)
            else if (g_ax && g1 > 0.6f * W2 && g1 >= 0.75f * (g1 - g0)) cls = C_RIGHT;
            else if (g_ax && g0 < -0.6f * W2 && -g0 >= 0.75f * (g1 - g0)) cls = C_LEFT;
            else if (!g_ax && g1 < 0 && g0 < -0.6f * W2) cls = C_LEFT;
            else if (!g_ax && g0 > 0 && g1 > 0.6f * W2) cls = C_RIGHT;
            // (alone and reaching a side of the screen: what it holds is judged - the title selection's footer holds
            // the OK prompt at the bottom right, its band and texts in the middle)
            else if (members == 1 && has_kids(c) && (g0 <= -0.9f * W2 || g1 >= 0.9f * W2)) cls = C_DESCEND;
            else cls = C_MIDDLE;
        }
        int r = layout_rule(p, c);
        // (a taller window's rules are for pieces on the 16:9 screen: parked below it - the cards of players who
        // haven't joined, waiting to slide in - they're placed by where they are, further down, out of sight)
        if (r >= 0 && g_rule_tall && ex[i].any && ex[i].y1 < -W2) r = -1;
        if (r >= 0) cls = r;
        if (is_capture(c)) {
            capture_noted(root, c, cls);
            cls = C_MIDDLE;
        } else if (pane_kind(c) == K_PIC) {
            int cc = capture_shown(root, c);
            if (cc == C_LEFT || cc == C_RIGHT || cc == C_MIDDLE) cls = cc;
        }
        Slot *s = slot_of(c, true);
        // (placed otherwise now: its matrix worked out again next time, with its children's - flag 0x10, as when its
        // translation changes)
        if (s->cls != cls) *(uint8_t *)(uintptr_t)(c + P_FLAG) |= 0x10;
        if (cls == C_SPREAD) g_any_spread = true;
        if (s->cls != cls && log_on())
            LOG("[layout] %s / %s: %s (x %.0f .. %.0f, y %.0f .. %.0f)%s\n", pname(p), pname(c),
                g_ax && cls == C_LEFT ? "bottom" : g_ax && cls == C_RIGHT ? "top" : cls_name[cls], ex[i].x0, ex[i].x1,
                ex[i].y0, ex[i].y1, r >= 0 ? " (by name)" : "");
        s->cls = (int8_t)cls;
    }
}

bool layout_wide(void) {
    static int v = -1;
    if (v < 0) v = !getenv("LARECOMP_LAYOUT_WIDE") || atoi(getenv("LARECOMP_LAYOUT_WIDE")) != 0;
    extern bool widescreen_allowed(void);
    return v && widescreen_allowed();
}

// The layouts' camera: a 16:9 perspective projection made once at boot (0x7000970170) and kept in nn::ui2d's DrawInfo
// (+0x10, a 4x4 by rows). Its first row is the field of view over the aspect; set again for the window's shape
// whenever that changes (checked as panes are placed: each frame a layout is worked out), the 1280x720 layouts then
// sit in the window's middle with room at their sides.
#define MAX_DI 8
static uint64_t di_at[MAX_DI];
static float di_row0[MAX_DI][4], di_row1[MAX_DI][4], di_k[MAX_DI];  // (the first row times the aspect it was made
static int n_di;                                                       // with, the second as made; the shape set)
// k: the window's shape against 16:9 - wider (k > 1): the first row narrowed, the view wider; taller (k < 1): the
// second row, the view taller
static void layout_projection_update(float k) {
    for (int i = 0; i < n_di; i++) {
        if (di_k[i] == k) continue;
        float *pm = (float *)(uintptr_t)(di_at[i] + 0x10), a = (16.0f / 9.0f) * (k > 1 ? k : 1);
        for (int j = 0; j < 4; j++) pm[j] = di_row0[i][j] / a, pm[4 + j] = di_row1[i][j] * (k < 1 ? k : 1);
        di_k[i] = k;
        LOG("[layout] the layouts' camera %s (%.3f:1)\n",
            k > 1.005f ? "widened with the window" : k < 0.995f ? "made taller with the window" : "at 16:9",
            (16.0f / 9.0f) * k);
    }
}
void rt_layout_projection(Cpu *c) {  // (tools/patches.py: just after the DrawInfo (x19) got its projection)
    uint64_t di = c->x[19];
    const float *pm = (const float *)(uintptr_t)(di + 0x10);
    if (!(fabsf(pm[0]) > 1e-9f)) return;
    float a0 = pm[5] / pm[0];
    int i = 0;
    while (i < n_di && di_at[i] != di) i++;
    if (i == MAX_DI) return;
    if (i == n_di) n_di++;
    di_at[i] = di;
    for (int j = 0; j < 4; j++) di_row0[i][j] = pm[j] * a0, di_row1[i][j] = pm[4 + j];
    di_k[i] = 1;
    LOG("[layout] the layouts' camera noted (DrawInfo %llx, made at %.3f:1)\n", (unsigned long long)di, a0);
}

// After Pane::CalculateGlobalMatrix stores pane x0's matrix (tools/patches.py)
// The presented frame one of the game's screen transitions (a pane named Wipe..., or its parts) was last worked out in:
// textures.c keeps_last_scene
_Atomic uint64_t g_wipe_frame;
static void note_wipe(uint64_t p) {
    extern uint64_t renderer_present_count(void);
    if (!in_guest(p)) return;
    uint64_t parent = rd64(p + P_PARENT);
    if (in_guest(parent) && !memcmp(pname(parent), "Wip", 3)) g_wipe_frame = renderer_present_count() + 1;
}

static void pane_matrix(Cpu *c) {
    extern double output_scale_shape(void);
    extern uint64_t game_ticks_total(void);
    float shape = layout_wide() ? (float)output_scale_shape() : 1;
    if (shape > 0.995f && shape < 1.005f) shape = 1;
    layout_projection_update(shape);
    if (shape == 1) { touch_note(c->x[0]); return; }
    float k = shape > 1 ? shape : 1 / shape;  // (how much more room there is along the axis)
    g_ax = shape < 1;
    uint64_t p = c->x[0];
    if (!in_guest(p)) return;
    // the root (its children judged against its size) and the parent
    uint64_t parent = rd64(p + P_PARENT), root = p;
    for (int i = 0; i < 64 && in_guest(rd64(root + P_PARENT)); i++) root = rd64(root + P_PARENT);
    float W2 = rdf(root + P_SIZE + 4 * g_ax) * 0.5f;  // (half its width, or its height: along the axis)
    if (!(W2 > 60 && W2 < 4000)) return;
    const float *rm = glb(root);
    float rx = rm[3], rs = rm[0], ry = rm[7], rsy = rm[5];
    if (!(fabsf(rs) > 1e-6f) || !(fabsf(rsy) > 1e-6f)) return;
    uint64_t tick = game_ticks_total() + 1;
    {   // (debug) LARECOMP_LOG_LAYOUT=2: the first calls
        static int n;
        if (log_on() >= 2 && n < 300) {
            n++;
            LOG("[layout] call %s (kind %d) parent %s root %s W2 %.0f root m %.3f %.3f %.3f %.3f k %.3f\n", pname(p),
                pane_kind(p), in_guest(parent) ? pname(parent) : "-", pname(root), W2, rs, rx, rsy, ry, k);
        }
    }
    pthread_mutex_lock(&lock);
    // p's children judged now if it is the root or itself judged a container of both sides (each frame it's worked out)
    if (p == root) judge_kids(root, p, W2, rx, rs, ry, rsy), slot_of(p, true)->kids_tick = tick;
    int cls = C_NONE;
    if (in_guest(parent)) {
        Slot *ps = slot_of(parent, false);
        bool parent_judges = parent == root || (ps && ps->cls == C_DESCEND);
        if (parent_judges) {
            if (!ps) ps = slot_of(parent, true);
            if (ps->kids_tick != tick) judge_kids(root, parent, W2, rx, rs, ry, rsy), ps->kids_tick = tick;
            Slot *s = slot_of(p, false);
            cls = s ? s->cls : C_NONE;
        }
    }
    if (cls == C_DESCEND) {
        Slot *s = slot_of(p, true);
        if (s->kids_tick != tick) judge_kids(root, p, W2, rx, rs, ry, rsy), s->kids_tick = tick;
    }
    // In a transition (C_WIPE above, with no picture, window or text between: those carry the stretch to what they
    // hold): a picture stretched, a text box moved with them, a window grown. The shaped wipes (WipeCircle - the iris
    // closing on the player -, WipeKinoko, WipeMystery, WipeFairy, WipeMiss, WipeCasino) are one window each, a black
    // square 1600-2170 across with the shape's hole in its middle (its size animated through the texture), centred
    // on the player: as wide as a 16:9 screen and more, not a wider window - its sides showed the scene beside the
    // closing iris. Grown both ways (stretched, the hole would be an oval) it covers the window, the hole that much
    // bigger.
    bool text_moved = false;
    if (cls == C_NONE || cls == C_WIPE) {
        int kp = cls == C_WIPE ? K_NONE : pane_kind(p);
        if (kp == K_PIC || kp == K_WND || kp == K_TXT) {
            for (uint64_t a = parent; in_guest(a) && a != root; a = rd64(a + P_PARENT)) {
                Slot *s = slot_of(a, false);
                if (s && s->cls == C_WIPE) {
                    if (kp == K_TXT) text_moved = true;
                    else cls = kp == K_WND ? C_GROW : C_WIDEN;
                    break;
                }
                int ka = pane_kind(a);
                if (ka == K_PIC || ka == K_WND || ka == K_TXT) break;
            }
        }
    }
    // a capture: what its ancestors' placement moved it by taken back out (they're only shifted: a capture inside a
    // stretched pane isn't known)
    float undo = 0;
    // (along the axis: T the translation's index in the 3x4 matrix, C the basis column, o / sc the root's position and
    // scale; HUD position's 21:9 limit is for wider windows)
    const int T = g_ax ? 7 : 3, C = g_ax ? 1 : 0;
    const float o = g_ax ? ry : rx, sc = g_ax ? rsy : rs;
    if (is_capture(p)) {
        int place = g_settings.hud;
        float full = W2 * (k - 1);
        float e = place == HUD_MIDDLE ? 0 : place == HUD_21_9 && !g_ax ? fminf(full, W2 * ((21.0f / 9) / (16.0f / 9) - 1)) : full;
        for (uint64_t a = parent; in_guest(a) && a != root; a = rd64(a + P_PARENT)) {
            Slot *s = slot_of(a, false);
            if (s && s->cls == C_LEFT) undo += e;
            else if (s && s->cls == C_RIGHT) undo -= e;
        }
    }
    pthread_mutex_unlock(&lock);
    if (undo != 0) glb(p)[T] += undo * sc;
    if (text_moved) {
        float *m = glb(p);
        m[T] = o + (m[T] - o) * k;
        return;
    }
    if (cls == C_SPREAD) {  // (about the screen's middle, 0: the touch cursor's layout moves its root, rx with it)
        float *m = glb(p);
        float HW = rdf(root + P_SIZE) * 0.5f, HH = rdf(root + P_SIZE + 4) * 0.5f;
        if (HW > 0 && HH > 0) g_touch_x = m[3] / HW, g_touch_y = m[7] / HH, g_touch_tick = tick;
        m[T] *= k;
        return;
    }
    // inside a C_SPREAD pane (the game may move a child of it): its own offset from its parent spread too - worked
    // out from its parent's matrix, already placed, it is where the spread puts it then
    if (g_any_spread && cls == C_NONE && in_guest(parent) && spread_inside(parent, root)) {
        float *m = glb(p);
        m[T] += (k - 1) * (m[T] - glb(parent)[T]);
        return;
    }
    if (cls != C_LEFT && cls != C_RIGHT && cls != C_WIDEN && cls != C_ZOOM && cls != C_GROW) return;
    float *m = glb(p);
    if (cls == C_GROW) {
        for (int r = 0; r < 3; r++) m[r * 4] *= k, m[r * 4 + 1] *= k;
        return;
    }
    float full = W2 * (k - 1);  // (the window's extra half width - or height -, layout units)
    if (cls == C_WIDEN || cls == C_ZOOM) {  // stretched / scaled about the screen's middle to the window's size
        for (int r = 0; r < 3; r++) m[r * 4 + C] *= k;
        m[T] = o + (m[T] - o) * k;
        if (cls == C_ZOOM) {
            const int T2 = g_ax ? 3 : 7, C2 = g_ax ? 0 : 1;
            const float o2 = g_ax ? rx : ry;
            for (int r = 0; r < 3; r++) m[r * 4 + C2] *= k;
            m[T2] = o2 + (m[T2] - o2) * k;
        }
        return;
    }
    int place = g_settings.hud;
    float e = place == HUD_MIDDLE ? 0 : place == HUD_21_9 && !g_ax ? fminf(full, W2 * ((21.0f / 9) / (16.0f / 9) - 1)) : full;
    m[T] += (cls == C_LEFT ? -e : e) * sc;
}

// (debug) LARECOMP_LOG_PANES=<from>:<to> (presented frames): each pane whose matrix this moves or stretches then -
// its name, its parent's, the change
void rt_pane_matrix(Cpu *c) {
    static long from = -2, to;
    if (from == -2) {
        from = -1;
        const char *e = getenv("LARECOMP_LOG_PANES");
        if (e) sscanf(e, "%ld:%ld", &from, &to);
    }
    uint64_t p = c->x[0];
    note_wipe(p);
    extern uint64_t vk_frame_counter(void);
    // (off unless asked for: from -1 and a frame of -1 passed the range check, and every pane the layouts moved was
    // logged - 28,000 lines in an evening's log)
    long f = from >= 0 ? (long)vk_frame_counter() : -1;
    if (from < 0 || f < from || f > to || !in_guest(p)) { pane_matrix(c); return; }
    float before[12];
    memcpy(before, glb(p), sizeof before);
    pane_matrix(c);
    const float *m = glb(p);
    static int all = -1;
    if (all < 0) all = getenv("LARECOMP_LOG_PANES_ALL") != NULL;
    if (all) {
        uint64_t parent = rd64(p + P_PARENT);
        LOG("[panes] %ld all %s / %s (kind %d, %.0f x %.0f): row0 %.3f %.3f %.3f %.1f row1 %.3f %.3f %.3f %.1f row2 %.3f %.3f %.3f %.1f\n",
            f, in_guest(parent) ? pname(parent) : "-", pname(p), pane_kind(p), rdf(p + P_SIZE), rdf(p + P_SIZE + 4), m[0], m[1], m[2], m[3], m[4], m[5], m[6],
            m[7], m[8], m[9], m[10], m[11]);
    }
    if (memcmp(before, m, sizeof before)) {
        uint64_t parent = rd64(p + P_PARENT);
        LOG("[panes] %ld %s / %s: x %.1f -> %.1f, sx %.3f -> %.3f\n", f, in_guest(parent) ? pname(parent) : "-", pname(p),
            before[3], m[3], before[0], m[0]);
    }
}
