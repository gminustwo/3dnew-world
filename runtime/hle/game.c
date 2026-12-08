// What the runtime asks about the running game: the renderers' frame logs, frame pacing and the window's framing.
// Super Mario 3D World + Bowser's Fury's main has no symbols of its own (24 exports): its hooks are found by address
// (tools/patches.py; runtime/hle/smooth.c has the game's step, its frames and its cameras). What isn't found yet
// gets the neutral answer: never "in play", no cutscene skipping.
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gamever.h"
#include "../hle.h"
#include "../kernel.h"
#include "../platform.h"
#include "../settings.h"
#include "atmocheats.h"

int g_start_screen;  // runtime/ui/launcher.mm: the start screen is up - before the first boot nothing is loaded

// Where the player is, for the logs: the stage files the game loads (romfs StageData/<name>.szs, seen by
// runtime/services/fs.c as they're read), each logged. The level is the last "...Stage" that isn't a cutscene's
// ("Demo...", often loaded ahead): a course, a world map (CourseSelectStage), Bowser's Fury's field
// (SingleModeOceanStage). A "...Zone" is an area inside a course; Bowser's Fury streams its "...Island"s as the player
// nears them, so those don't change it. ("-": nothing loaded yet)
static char g_stage[64] = "-", g_last[64];
static char g_area[64];  // the last "...Zone" loaded since the level (a few courses are zones: the slot rooms)
static pthread_mutex_t g_place_lock = PTHREAD_MUTEX_INITIALIZER;  // (the Discord status reads them on its thread)
const char *game_level_name(void) { return g_stage; }
// (runtime/hle/presence.c: the Discord status)
void game_place(char *level, size_t ln, char *area, size_t an) {
    pthread_mutex_lock(&g_place_lock);
    snprintf(level, ln, "%s", g_stage);
    snprintf(area, an, "%s", g_area);
    pthread_mutex_unlock(&g_place_lock);
}
void game_stage_file(const char *path) {
    const char *p = strstr(path, "StageData/");
    if (!p) return;
    char name[64];
    snprintf(name, sizeof name, "%s", p + 10);
    char *dot = strrchr(name, '.');
    if (dot) *dot = 0;
    if (!strcmp(name, g_last)) return;
    snprintf(g_last, sizeof g_last, "%s", name);
    size_t n = strlen(name);
    bool level = n > 5 && !strcmp(name + n - 5, "Stage") && strncmp(name, "Demo", 4);
    bool zone = n > 4 && !strcmp(name + n - 4, "Zone");
    pthread_mutex_lock(&g_place_lock);
    if (level) snprintf(g_stage, sizeof g_stage, "%s", name), g_area[0] = 0;
    else if (zone) snprintf(g_area, sizeof g_area, "%s", name);
    pthread_mutex_unlock(&g_place_lock);
    if (level) LOG("[state] loaded level %s\n", name);
    else LOG("[state] loaded %s %s (in %s)\n", zone ? "area" : "stage file", name, g_stage);
}
RT_ON_RESET(stage_reset) {
    pthread_mutex_lock(&g_place_lock);
    snprintf(g_stage, sizeof g_stage, "-");
    g_area[0] = 0;
    pthread_mutex_unlock(&g_place_lock);
    g_last[0] = 0;
}

// Frame rate: the frames presented per second. 3D World steps its simulation once a frame (Bowser's Fury's open
// field presents every other vsync: 30), so more frames than 60 are drawn between its steps (runtime/hle/smooth.c);
// without those hooks (an older game code library, a game version they don't know), in an online room or set to 60,
// it is 60. LARECOMP_FPS=60/90/120/144 overrides the Video tab's choice for tests.
int game_frame_rate_setting(void) {
    static int env = -2;
    if (env == -2) {
        int e = getenv("LARECOMP_FPS") ? atoi(getenv("LARECOMP_FPS")) : -1;
        env = e == 60 || e == 90 || e == 120 || e == 144 ? e : -1;
    }
    return env > 0 ? env : g_settings.frame_rate;
}
int game_frame_rate(void) {
    extern bool smooth_active(void);
    return smooth_active() ? game_frame_rate_setting() : 60;
}

// The simulation's stats (runtime/nvn/vulkan/exec.c renderer_stats): not hooked yet, so presented frames stand in
static _Atomic uint64_t g_ticks_total, g_sim_ns;
uint64_t game_ticks_total(void) { return g_ticks_total; }
uint64_t game_sim_ns(void) { return g_sim_ns; }

// The update thread's work per frame (the FPS overlay: runtime/nvn/vulkan/exec.c vk_pace_frame): not known yet
uint64_t game_update_busy_ns(void) { return 0; }

// (test) LARECOMP_TEST_ASPECT=<ratio> LARECOMP_TEST_ASPECT_AT=<frame>: at that presented frame, every 16:9 float
// (0x3FE38E39) in the game's heap and main's data is noted and logged, and from then on each that still holds 16:9 is
// set to <ratio> every frame. LARECOMP_TEST_ASPECT_ONLY=<i>[,<j>...]: only those of the noted ones (bisecting which
// one is the camera's projection). LARECOMP_TEST_ASPECT_STEP=<frames>,<group>: instead, from that frame on, groups of
// <group> of the noted ones in turn, each for <frames> frames (the others back at 16:9), logged as they change.
static void aspect_test(void) {
    static int on = -1;
    static uint64_t at;
    static float want;
    static uint64_t addr[512];
    static int n;
    static int step_frames, step_group, cur_group = -1;
    if (on < 0) {
        on = getenv("LARECOMP_TEST_ASPECT") && getenv("LARECOMP_TEST_ASPECT_AT");
        if (on) want = (float)atof(getenv("LARECOMP_TEST_ASPECT")), at = strtoull(getenv("LARECOMP_TEST_ASPECT_AT"), NULL, 10);
        if (getenv("LARECOMP_TEST_ASPECT_STEP")) sscanf(getenv("LARECOMP_TEST_ASPECT_STEP"), "%d,%d", &step_frames, &step_group);
    }
    if (!on || g_ticks_total < at) return;
    const uint32_t key = 0x3FE38E39u;
    if (g_ticks_total == at && getenv("LARECOMP_TEST_DUMP")) {  // (test) <addr>:<bytes>,...: words as hex and float
        for (const char *p = getenv("LARECOMP_TEST_DUMP"); p && *p;) {
            uint64_t a = strtoull(p, (char **)&p, 16), len = *p == ':' ? strtoull(p + 1, (char **)&p, 16) : 0x100;
            for (uint64_t o = 0; o < len; o += 16) {
                const uint32_t *w = (const uint32_t *)(uintptr_t)(a + o);
                float f[4];
                memcpy(f, w, 16);
                LOG("[aspect-test] %llx +%03llx: %08x %08x %08x %08x | %g %g %g %g\n", (unsigned long long)a,
                    (unsigned long long)o, w[0], w[1], w[2], w[3], f[0], f[1], f[2], f[3]);
            }
            while (*p == ',') p++;
        }
    }
    if (g_ticks_total == at && getenv("LARECOMP_TEST_PTR_TO")) {  // (test) who points just below an address: globals
        uint64_t target = strtoull(getenv("LARECOMP_TEST_PTR_TO"), NULL, 16);  // in main's data, then heap words
        extern uint64_t kernel_heap_size(void);
        uint64_t ranges[2][2] = {{GUEST_WINDOW + 0x1400000, GUEST_WINDOW + 0x1b54000}, {HEAP_BASE, HEAP_BASE + kernel_heap_size()}};
        int shown = 0;
        for (int r = 0; r < 2; r++)
            for (uint64_t a = ranges[r][0]; a + 8 <= ranges[r][1] && shown < 60; a += 8) {
                uint64_t v = *(const uint64_t *)(uintptr_t)a;
                if (v <= target && target - v < 0x4000) {
                    LOG("[aspect-test] %s %llx -> %llx (+%#llx)\n", r ? "heap" : "main", (unsigned long long)a,
                        (unsigned long long)v, (unsigned long long)(target - v));
                    shown++;
                }
            }
    }
    if (step_frames > 0 && step_group > 0 && n > 0) {  // (groups in turn: the noted ones outside the group back at 16:9)
        int g = (int)((g_ticks_total - at) / (uint64_t)step_frames);
        if (g != cur_group) {
            cur_group = g;
            LOG("[aspect-test] frame %llu: group %d (%d..%d)\n", (unsigned long long)g_ticks_total, g, g * step_group,
                g * step_group + step_group - 1);
        }
        uint32_t wbits;
        memcpy(&wbits, &want, 4);
        for (int i = 0; i < n; i++) {
            uint32_t *p = (uint32_t *)(uintptr_t)addr[i];
            bool in = i / step_group == g;
            if (in && *p == key) *p = wbits;
            else if (!in && *p == wbits) *p = key;
        }
        return;
    }
    if (g_ticks_total == at) {
        extern uint64_t kernel_heap_size(void);
        const char *only = getenv("LARECOMP_TEST_ASPECT_ONLY");
        uint64_t ranges[2][2] = {{GUEST_WINDOW + 0x1400000, GUEST_WINDOW + 0x1b54000},  // (main's data and bss)
                                 {HEAP_BASE, HEAP_BASE + kernel_heap_size()}};
        int found = 0;
        for (int r = 0; r < 2; r++)
            for (uint64_t a = ranges[r][0]; a + 4 <= ranges[r][1]; a += 4) {
                if (*(const uint32_t *)(uintptr_t)a != key) continue;
                int i = found++;
                bool pick = !only;
                for (const char *p = only; p && *p;) {
                    if (atoi(p) == i) pick = true;
                    p = strchr(p, ',');
                    if (p) p++;
                }
                LOG("[aspect-test] %d: %llx%s\n", i, (unsigned long long)a, pick ? " (set)" : "");
                if (pick && n < 512) addr[n++] = a;
            }
        LOG("[aspect-test] frame %llu: %d floats of 16:9, %d set to %g\n", (unsigned long long)at, found, n, want);
    }
    for (int i = 0; i < n; i++) {
        uint32_t *p = (uint32_t *)(uintptr_t)addr[i];
        if (*p == key) memcpy(p, &want, 4);
    }
}

// The Switch presents at the display's vsync times the window's present interval and blocks until then; the host
// waits for the frame's deadline the same way (runtime/nvn/objects.c nvnQueuePresentTexture). A frame later than a
// few periods starts the schedule over instead of rushing to catch up. The present is also the game's one known
// per-frame point on its own thread: the mods' Atmosphere cheats run there (runtime/hle/atmocheats.c).
static uint64_t g_next_present;  // (the pacing's schedule: the next present's deadline)
void game_pace_present(int interval) {
    static int once;
    if (!once++) {
        extern KThread *kernel_current_thread(void);
        KThread *t = kernel_current_thread();
        LOG("[pace] frames presented by thread %x\n", t ? t->handle : 0);
    }
    atmo_cheats_frame();
    aspect_test();
    rt_heap_check("present", NULL, (unsigned)g_ticks_total);
    // (drawing between the game's steps: every frame at the frame rate, the game's own interval sets its step instead)
    extern void smooth_present_interval(int);
    extern bool smooth_active(void);
    smooth_present_interval(interval);
    int fps = game_frame_rate();
    if (smooth_active()) interval = 1;
    uint64_t next = g_next_present;
    uint64_t period = (uint64_t)(1e9 * (interval > 0 ? interval : 1) / fps), now = plat_now_ns();
    if (!next || now > next + 4 * period) next = now;
    else plat_sleep_until_ns(next);
    // (idle, not work: the frame pacing's busy time - runtime/nvn/vulkan/exec.c vk_pace_frame - leaves it out)
    extern __thread uint64_t g_blocked_ns, g_blocked_pace_ns;
    g_blocked_ns += plat_now_ns() - now, g_blocked_pace_ns += plat_now_ns() - now;
    next += period;
    g_next_present = next;
    g_ticks_total++;
    g_sim_ns += period;
}
// When the next frame is due on screen (0: none yet): runtime/hle/smooth.c places its frames by it
uint64_t game_present_due_ns(void) { return g_next_present; }

// Cutscene skipping (LARECOMP_SKIP_CINEMATICS): not hooked yet
int rt_skip_cinematics(void) { return 0; }

// Field of view: the game's own until its camera is found
int rt_fov(void) { return g_settings.fov; }

// In play (not a menu, the map, a cutscene or loading): not known yet, so never - the menus' face buttons and keys
// (runtime/hle/input.c) and the mouse left alone
bool game_in_play(void) { return false; }
bool game_played_recently(uint64_t frames) { (void)frames; return false; }

// The game's own screens (Prime's in-game GUI states): none known
uint64_t game_screens_seen_ns(void) { return 0; }
void game_gui_screen(int *now, int *before) { *now = *before = 0; }
bool game_message_screen(void) { return false; }
bool game_map_screen(void) { return false; }

// (Prime's arm cannon field of view: no such draw here)
float rt_gun_view_scale(void) { return 1.0f; }

// The player object, for debug tools: not known yet
uint64_t game_player(void) { return 0; }

// Ultrawide (Video tab "Aspect ratio"): with a window wider than 16:9 the renderer makes the game's screen-shaped
// targets that much wider (runtime/nvn/output_scale.c reshape) and the game's cameras see that much more to the sides.
// Every perspective projection the game sets up goes through its set, 0x7000738630 (near s0, far s1, vertical field of
// view s2, aspect s3; sead's PerspectiveProjection: the aspect at +0xb0), or its constructor with the same four,
// 0x7000738550: 3D World's cameras hand theirs to it each frame (the camera class at vtable 0x7001404090 keeps them at
// +0x124 / +0x128, its "CameraAspect" parameter - found by setting every 16:9 float in memory to 21:9 and narrowing
// down the one that widened the view), Bowser's Fury's camera too (vtable 0x7001405ee0: near, far, aspect, field of
// view at +0xc8). Before both (their first instruction calls rt_projection_aspect: tools/patches.py) a 16:9 aspect
// becomes 16:9 times the window's extra width (output_scale_shape: 1 at 16:9 or with Original 16:9); the vertical field
// of view stays, so the view widens. Other aspect ratios (cameras for pictures of their own) are left alone.
// LARECOMP_NO_WIDE=1: 16:9 always. In an online room 16:9 too (runtime/hle/netplay.c netplay_view_locked: every
// player's game has to see the same, or they drift apart) - the 3D view, the HUD and the screen's shape alike, as
// Original 16:9 does.
bool widescreen_setting(void) {  // (what the Video tab asks for)
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_WIDE") != NULL;
    return g_settings.aspect == ASPECT_UNLOCKED && !off;
}
bool widescreen_allowed(void) {
    extern bool netplay_view_locked(void);
    return widescreen_setting() && !netplay_view_locked();
}

void rt_projection_aspect(Cpu *c) {
    extern double output_scale_shape(void);
    float a;
    uint32_t bits = (uint32_t)c->v[3];
    memcpy(&a, &bits, 4);
    const float base = 16.0f / 9.0f;
    {   // (test) LARECOMP_LOG_PROJ=1: each caller's first projection (its return address, near, far, fov, aspect)
        static int on = -1;
        static uint64_t seen[64];
        static int nseen;
        if (on < 0) on = getenv("LARECOMP_LOG_PROJ") != NULL;
        bool known = false;
        for (int i = 0; i < nseen; i++) known |= seen[i] == c->x[30];
        if (on && !known && nseen < 64) {
            seen[nseen++] = c->x[30];
            float f[3];
            for (int k = 0; k < 3; k++) { uint32_t b = (uint32_t)c->v[k]; memcpy(&f[k], &b, 4); }
            LOG("[wide] projection set from lr %llx: near %g far %g fov %g aspect %g (frame %llu)\n",
                (unsigned long long)c->x[30], f[0], f[1], f[2], a, (unsigned long long)g_ticks_total);
        }
    }
    // Not the HUD's: the layouts are drawn through a 16:9 perspective camera of their own (15 degrees, near 1, far
    // 10000), set from 0x70009701f0 (1.2.2; runtime/gamever.c layout_projection_lr) - widened, Bowser's Fury's HUD
    // filled the window and its power-up stock, parked off the 16:9 screen's left edge, came into view.
    // (LARECOMP_LOG_PROJ=1 logged every caller: 3D World's camera at 0x70009022e0 / 0x70009023b4, Bowser's Fury's at
    // 0x700099e98c - gamever.c camera_lr; the others pass 1:1 views or what's already wide.)
    // (It's made once, at boot, before the window's shape is known: runtime/hle/layout.c widens it where it's kept.)
    {   // the field of view (Video tab): the game's cameras' own angle times the setting (runtime/hle/smooth.c)
        extern float smooth_fov_scale(uint64_t lr);
        float k = smooth_fov_scale(c->x[30]);
        if (k != 1) {
            float fov;
            uint32_t b = (uint32_t)c->v[2];
            memcpy(&fov, &b, 4);
            float lo = fov < 3.2f ? 0.1f : 5.0f, hi = fov < 3.2f ? 2.6f : 150.0f;  // (radians, or degrees)
            fov *= k;
            fov = fov < lo ? lo : fov > hi ? hi : fov;
            memcpy(&b, &fov, 4);
            c->v[2] = b;
            static float said;
            if (k != said) LOG("[smooth] field of view %.0f%% of the game's\n", k * 100), said = k;
        }
    }
    if (g_ver && c->x[30] == MAIN_BASE + g_ver->layout_projection_lr) return;
    if (fabsf(a - base) > 1e-4f || !widescreen_allowed()) return;
    float shape = (float)output_scale_shape(), want = base * shape;
    if (want == a) return;
    memcpy(&bits, &want, 4);
    c->v[3] = bits;  // (a scalar write: the rest of the register cleared, as the game's own fmov would)
    if (shape < 1) {  // (taller than 16:9: the vertical field of view widened, so the sides stay where they were)
        float fov;
        uint32_t b = (uint32_t)c->v[2];
        memcpy(&fov, &b, 4);
        bool deg = fov >= 3.2f;  // (radians, or degrees)
        float r = deg ? fov * 3.14159265f / 180 : fov;
        r = 2 * atanf(tanf(r / 2) / shape);
        if (r > 2.8f) r = 2.8f;
        fov = deg ? r * 180 / 3.14159265f : r;
        memcpy(&b, &fov, 4);
        c->v[2] = b;
    }
    static float logged;
    if (want != logged) LOG("[wide] projections 16:9 -> %.3f:1\n", want), logged = want;
}

void game_hooks_init(void) {  // (each boot, after dispatch_init)
    gamever_init();  // (which version: the addresses everything below uses)
    extern void motion_hooks_init(void);  // runtime/hle/motion.c
    motion_hooks_init();
}
