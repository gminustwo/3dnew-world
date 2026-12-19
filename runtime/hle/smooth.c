// High frame rates - 90, 120 or 144 frames a second while the game itself still steps 60 times a second (Bowser's
// Fury's field: 30) - and the options that change the game's own step: Wii U movement and physics, the 360-degree
// stick. After Super3D (github.com/vfjoo888/Super3D, games/super3d/game.cpp; MIT, Copyright (c) 2026 vfjoo888:
// third_party/super3d/LICENSE), whose hooks and structure offsets these are.
//
// 3D World steps its whole world once a frame. To draw more frames than that without speeding it up, a frame is either
// a step frame - the game's frame as it is: controllers read, the world stepped, drawn - or, in between, a frame that
// only draws: the controllers' update (sead::ControllerMgr::calc) and the step (GameSystem::movement) are left out, and
// what's drawn is placed between the last two steps by how far the clock is into the next one (alpha):
// - the camera: each of the scene's two look-at cameras (sead::LookAtCamera: position, target, up) between its last two
//   steps, its view matrix made from those; not across a cut (a jump over 10 m or a turn over 30 degrees);
// - the models: each skeleton's world matrices (nn::g3d's SkeletonObj) between its last two steps as al::ModelDrawer
//   draws it, then its bones and shapes made again from them (calcSkeleton / calcShape) for the buffer being drawn;
// - the scene's graphics bookkeeping (LiveActorKit::preDrawGraphics) run again so the cameras' buffers follow, with
//   the light keeper's buffer index kept as the step left it.
// What the drawing changed goes back before the next step, so the game never sees a blended camera or skeleton. The
// uniform data it changes is copied when the frame is translated, so the next frame doesn't wait for the GPU to finish
// this one (gpu_wait; LARECOMP_SMOOTH_SYNC=1: it does, as before).
// In an online room every copy of the game has to step the same: 60 and the game's own options there (as the view's
// 16:9 lock: runtime/hle/netplay.c netplay_view_locked).
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gamever.h"
#include "../hle.h"
#include "../platform.h"
#include "../settings.h"

// The hooked functions, in tools/patches.py SMOOTH_HOOKS' order (each one's first instruction calls rt_hook); their
// addresses, and what else of the game this uses, per game version: runtime/gamever.c
enum { HOOK_FRAME, HOOK_CONTROLLERS, HOOK_STEP, HOOK_DRAWER0, HOOK_COUNT = HOOK_DRAWER0 + 9 };
_Static_assert(HOOK_COUNT == sizeof g_game_versions[0].smooth_hooks / sizeof g_game_versions[0].smooth_hooks[0],
               "hooks");
#define g_v g_ver

static inline bool ok(uint64_t a) { return a >= GUEST_LO && a < GUEST_HI - 64; }
static inline uint64_t ld64(uint64_t a) { uint64_t v; memcpy(&v, (const void *)(uintptr_t)a, 8); return v; }
static inline uint32_t ld32(uint64_t a) { uint32_t v; memcpy(&v, (const void *)(uintptr_t)a, 4); return v; }
static inline uint16_t ld16(uint64_t a) { uint16_t v; memcpy(&v, (const void *)(uintptr_t)a, 2); return v; }
static inline uint8_t ld8(uint64_t a) { return *(const uint8_t *)(uintptr_t)a; }
static inline void st32(uint64_t a, uint32_t v) { memcpy((void *)(uintptr_t)a, &v, 4); }
static inline void st8(uint64_t a, uint8_t v) { *(uint8_t *)(uintptr_t)a = v; }
static inline uint64_t ptr(uint64_t a) { return ok(a) ? ld64(a) : 0; }  // a pointer the game keeps at a, or 0
static inline uint32_t rd32(uint64_t a) { return ok(a) ? ld32(a) : 0; }
static inline uint16_t rd16(uint64_t a) { return ok(a) ? ld16(a) : 0; }
static inline uint8_t rd8(uint64_t a) { return ok(a) ? ld8(a) : 0; }

#define TICK_NS 16666667ull      // a 60 Hz step
#define CUT_DIST_SQ 1000000.0f   // 10 m (100 units a meter): a cut, not a move
#define CUT_MIN_DOT 0.8660254f   // cos(30 degrees)

// ---- the clock (the frame thread)
static bool g_hooked;            // the game code calls rt_hook (built with these patches)
static bool g_run_step = true;   // this frame steps the game
static float g_alpha = 1;        // how far the clock is from the last step to the next (1: at the step)
static uint32_t g_step = 1;      // steps so far
static uint32_t g_frame = 1;     // frames so far
static uint64_t g_prev_ns, g_accum_ns;
static uint64_t g_last_scene, g_last_kit;
static int g_interval = 1;       // the game's present interval (game.c game_pace_present): 2 in Bowser's Fury's field
static _Atomic uint64_t g_steps_total, g_frames_total;
static __thread uint32_t t_pass; // hooks whose next entry is the original's own run (call_original)

static bool locked(void) { extern bool netplay_view_locked(void); return netplay_view_locked(); }

// Drawing more frames than the game steps: the frame rate set above 60, the hooks in, not in an online room
bool smooth_active(void) {
    extern int game_frame_rate_setting(void);
    return g_hooked && g_v && game_frame_rate_setting() > 60 && !locked();
}
void smooth_present_interval(int interval) { g_interval = interval > 0 ? interval : 1; }
uint64_t smooth_steps_total(void) { return g_steps_total; }
uint64_t smooth_frames_total(void) { return g_frames_total; }

static void call_original(Cpu *c, int h) {
    t_pass |= 1u << h;
    guest_call(c, MAIN_BASE + g_v->smooth_hooks[h]);
}
static void call_guest(Cpu *c, uint64_t fn, uint64_t x0, uint64_t x1) {  // c as it was afterwards
    Cpu saved = *c;
    c->x[0] = x0, c->x[1] = x1;
    guest_call(c, MAIN_BASE + fn);
    *c = saved;
}

// ---- the cameras
typedef struct { float x, y, z; } Vec3;
static Vec3 vsub(Vec3 a, Vec3 b) { return (Vec3){a.x - b.x, a.y - b.y, a.z - b.z}; }
static float vdot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static Vec3 vcross(Vec3 a, Vec3 b) {
    return (Vec3){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
static Vec3 vnorm(Vec3 v) { float l = sqrtf(vdot(v, v)); return l > 1e-6f ? (Vec3){v.x / l, v.y / l, v.z / l} : v; }
static Vec3 vlerp(Vec3 a, Vec3 b, float t) {
    return (Vec3){a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

// sead::LookAtCamera: +0x08 the 3x4 view matrix (rows), +0x38 position, +0x44 target, +0x50 up
#define CAM_STATE 0x08
#define CAM_STATE_SIZE (0x5c - 0x08)
typedef struct {
    uint64_t cam;
    bool valid, applied;
    Vec3 prev_pos, prev_at, prev_up, pos, at, up;
    uint8_t saved[CAM_STATE_SIZE];
} CameraSlot;
static CameraSlot g_cams[2];

static Vec3 ldvec(uint64_t a) { Vec3 v; memcpy(&v, (const void *)(uintptr_t)a, sizeof v); return v; }
static void write_look_at(uint64_t cam, Vec3 pos, Vec3 at, Vec3 up) {
    Vec3 z = vnorm(vsub(pos, at)), x = vnorm(vcross(up, z)), y = vcross(z, x);
    float m[3][4] = {{x.x, x.y, x.z, -vdot(x, pos)}, {y.x, y.y, y.z, -vdot(y, pos)}, {z.x, z.y, z.z, -vdot(z, pos)}};
    memcpy((void *)(uintptr_t)(cam + 0x08), m, sizeof m);
    memcpy((void *)(uintptr_t)(cam + 0x38), &pos, sizeof pos);
    memcpy((void *)(uintptr_t)(cam + 0x44), &at, sizeof at);
    memcpy((void *)(uintptr_t)(cam + 0x50), &up, sizeof up);
}
static void camera_restore(void) {
    for (int i = 0; i < 2; i++)
        if (g_cams[i].applied && ok(g_cams[i].cam)) {
            memcpy((void *)(uintptr_t)(g_cams[i].cam + CAM_STATE), g_cams[i].saved, CAM_STATE_SIZE);
            g_cams[i].applied = false;
        }
}
static void camera_reset(void) { camera_restore(); memset(g_cams, 0, sizeof g_cams); }
// the scene's camera info: kit +0x28 the camera director, its +0x28 the info, whose +0x20 / +0x28 are the cameras
static uint64_t camera_info(uint64_t kit) { uint64_t d = ptr(kit + 0x28); return d ? ptr(d + 0x28) : 0; }
static void camera_capture(uint64_t kit) {
    uint64_t info = camera_info(kit);
    if (!info) return;
    for (int i = 0; i < 2; i++) {
        uint64_t cam = ptr(info + 0x20 + 8ull * i);
        CameraSlot *s = &g_cams[i];
        if (!ok(cam)) { memset(s, 0, sizeof *s); continue; }
        Vec3 pos = ldvec(cam + 0x38), at = ldvec(cam + 0x44), up = ldvec(cam + 0x50);
        if (s->valid && s->cam == cam) s->prev_pos = s->pos, s->prev_at = s->at, s->prev_up = s->up;
        else s->prev_pos = pos, s->prev_at = at, s->prev_up = up;
        s->cam = cam, s->pos = pos, s->at = at, s->up = up, s->valid = true;
    }
}
static void camera_apply(uint64_t kit, float alpha) {
    if (alpha >= 0.999f) return;
    uint64_t info = camera_info(kit);
    if (!info) return;
    for (int i = 0; i < 2; i++) {
        uint64_t cam = ptr(info + 0x20 + 8ull * i);
        CameraSlot *s = &g_cams[i];
        if (!ok(cam) || !s->valid || s->cam != cam) continue;
        Vec3 d = vsub(s->pos, s->prev_pos);
        if (vdot(d, d) > CUT_DIST_SQ) continue;
        if (vdot(vnorm(vsub(s->prev_at, s->prev_pos)), vnorm(vsub(s->at, s->pos))) < CUT_MIN_DOT) continue;
        if (!s->applied) memcpy(s->saved, (const void *)(uintptr_t)(cam + CAM_STATE), CAM_STATE_SIZE), s->applied = true;
        write_look_at(cam, vlerp(s->prev_pos, s->pos, alpha), vlerp(s->prev_at, s->at, alpha),
                      vnorm(vlerp(s->prev_up, s->up, alpha)));
    }
}

// ---- the models: each skeleton's world matrices at its last two steps (a table by skeleton, emptied each scene)
typedef struct {
    uint64_t skel;        // 0: free
    uint32_t step, drawn_frame, bones;
    bool moving, applied;
    uint64_t world;       // where its world matrices are
    float *prev, *curr, *saved;  // bones x 16 each
} Skel;
#define NSKEL 8192
static Skel g_skels[NSKEL];
static int g_nskels;
static Skel *g_blended[NSKEL];
static int g_nblended;
static pthread_mutex_t g_skel_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_skels_full_said;

static Skel *skel_find(uint64_t skel) {
    uint32_t h = (uint32_t)((skel >> 4) * 0x9E3779B1u) & (NSKEL - 1);
    for (int n = 0; n < NSKEL; n++, h = (h + 1) & (NSKEL - 1)) {
        if (g_skels[h].skel == skel) return &g_skels[h];
        if (!g_skels[h].skel) {
            if (g_nskels >= NSKEL * 3 / 4) {
                if (!g_skels_full_said)
                    g_skels_full_said = true, LOG("[smooth] over %d skeletons in a scene: the rest not blended\n", g_nskels);
                return NULL;
            }
            g_nskels++;
            g_skels[h].skel = skel;
            return &g_skels[h];
        }
    }
    return NULL;
}
static uint64_t g_blended_sum;  // (the stats line: skeletons blended, all frames)
static void models_restore(void) {
    pthread_mutex_lock(&g_skel_lock);
    g_blended_sum += g_nblended;
    for (int i = 0; i < g_nblended; i++) {
        Skel *s = g_blended[i];
        if (s->applied && ok(s->world))
            memcpy((void *)(uintptr_t)s->world, s->saved, s->bones * 64ull), s->applied = false;
    }
    g_nblended = 0;
    pthread_mutex_unlock(&g_skel_lock);
}
static void models_reset(void) {
    models_restore();
    pthread_mutex_lock(&g_skel_lock);
    for (int i = 0; i < NSKEL; i++) free(g_skels[i].prev), free(g_skels[i].curr), free(g_skels[i].saved);
    memset(g_skels, 0, sizeof g_skels);
    g_nskels = 0;
    g_skels_full_said = false;
    pthread_mutex_unlock(&g_skel_lock);
}

// al::ModelKeeper +0x18 its controller: +0x08 the model object (+0x38 its SkeletonObj: +0 the skeleton resource, whose
// +0x38 is the bone count; +0x20 the world matrices), +0x38 where the buffer index being calculated is
static void blend_keeper(Cpu *c, uint64_t keeper, int32_t draw_idx) {
    uint64_t ctrl = ptr(keeper + 0x18);
    uint64_t model = ctrl ? ptr(ctrl + 0x08) : 0, idx_at = ctrl ? ptr(ctrl + 0x38) : 0;
    uint64_t skel = model ? ptr(model + 0x38) : 0;
    if (!model || !ok(idx_at) || !skel) return;
    uint64_t res = ptr(skel), world = ptr(skel + 0x20);
    if (!res || !ok(world)) return;
    uint32_t bones = rd16(res + 0x38);
    if (!bones || bones > 512 || !ok(world + bones * 64ull)) return;
    size_t bytes = bones * 64ull;
    Skel *h = skel_find(skel);
    if (!h) return;
    if (h->step == g_step && (!h->moving || h->drawn_frame == g_frame)) return;
    if (h->step != g_step) {  // the first draw since a step: its matrices then
        bool continuous = h->step && h->step + 1 == g_step && h->bones == bones;
        if (h->bones != bones) {
            free(h->prev), free(h->curr), free(h->saved);
            h->prev = malloc(bytes), h->curr = malloc(bytes), h->saved = malloc(bytes);
            h->bones = bones;
            if (!h->prev || !h->curr || !h->saved) { h->bones = 0, h->step = 0; return; }  // (tried again next time)
        }
        if (continuous) { float *t = h->prev; h->prev = h->curr; h->curr = t; }
        memcpy(h->curr, (const void *)(uintptr_t)world, bytes);
        h->moving = false;
        if (!continuous) memcpy(h->prev, h->curr, bytes);
        else {
            float dx = h->curr[12] - h->prev[12], dy = h->curr[13] - h->prev[13], dz = h->curr[14] - h->prev[14];
            if (dx * dx + dy * dy + dz * dz <= CUT_DIST_SQ)  // (the root bone's move: over 10 m is a warp)
                for (uint32_t k = 0; k < bones * 16; k++)
                    if (fabsf(h->curr[k] - h->prev[k]) > 1e-5f) { h->moving = true; break; }
        }
        h->step = g_step;
    }
    if (!h->moving || h->drawn_frame == g_frame) return;
    float a = g_alpha < 0 ? 0 : g_alpha > 1 ? 1 : g_alpha;
    if (a < 0.999f) {
        float *dst = (float *)(uintptr_t)world;
        if (!h->applied) {
            memcpy(h->saved, dst, bytes);
            h->world = world, h->applied = true;
            if (g_nblended < NSKEL) g_blended[g_nblended++] = h;
        }
        for (uint32_t k = 0; k < bones * 16; k++) dst[k] = h->prev[k] + (h->curr[k] - h->prev[k]) * a;
    }
    uint32_t calc_idx = ld32(idx_at), want = draw_idx >= 0 ? (uint32_t)draw_idx : calc_idx;
    if (a < 0.999f || want != calc_idx) {
        call_guest(c, g_v->calc_skeleton, model, want);
        call_guest(c, g_v->calc_shape, model, want);
        if (a < 0.999f && want != calc_idx) {
            call_guest(c, g_v->calc_skeleton, model, calc_idx);
            call_guest(c, g_v->calc_shape, model, calc_idx);
        }
    }
    h->drawn_frame = g_frame;
}

// al::ModelDrawer: +0x18 its graphics info (+0xb8 a holder whose +0x10 is the draw context: +0xb0 the buffer index
// drawn), +0x24 / +0x28 its models (count, ModelKeeper*[]), +0x30 its groups ({count, ModelGroup*[]}: each +0x48 /
// +0x50 count and ModelKeeper*[])
static void drawer_hook(Cpu *c) {
    uint64_t drawer = c->x[0];
    if (!smooth_active() || !ok(drawer)) return;
    static int on = -1;
    if (on < 0) on = !(getenv("LARECOMP_SMOOTH_MODELS") && atoi(getenv("LARECOMP_SMOOTH_MODELS")) == 0);
    if (!on) return;
    int32_t draw_idx = -1;
    uint64_t gfx = ptr(drawer + 0x18), holder = gfx ? ptr(gfx + 0xb8) : 0, ctx = holder ? ptr(holder + 0x10) : 0;
    if (ok(ctx)) draw_idx = (int32_t)ld32(ctx + 0xb0);
    pthread_mutex_lock(&g_skel_lock);
    int32_t n = (int32_t)ld32(drawer + 0x24);
    uint64_t items = ptr(drawer + 0x28);
    if (n > 0 && n <= 4096 && ok(items))
        for (int32_t m = 0; m < n; m++) blend_keeper(c, ptr(items + 8ull * m), draw_idx);
    uint64_t groups = ptr(drawer + 0x30);
    int32_t ng = (int32_t)rd32(groups);
    uint64_t gitems = groups ? ptr(groups + 8) : 0;
    if (ng > 0 && ng <= 256 && ok(gitems))
        for (int32_t g = 0; g < ng; g++) {
            uint64_t grp = ptr(gitems + 8ull * g);
            int32_t gn = (int32_t)rd32(grp + 0x48);
            uint64_t gm = grp ? ptr(grp + 0x50) : 0;
            if (gn > 0 && gn <= 4096 && ok(gm))
                for (int32_t m = 0; m < gn; m++) blend_keeper(c, ptr(gm + 8ull * m), draw_idx);
        }
    pthread_mutex_unlock(&g_skel_lock);
}

// ---- the options that change the step
static float g_snap_orig[2];
static bool g_orig_read;
static int said_wiiu = -1, said_any = -1;  // (as written into this boot's memory)
static void read_originals(void) {
    if (g_orig_read) return;
    g_orig_read = true;
    for (int i = 0; i < 2; i++) memcpy(&g_snap_orig[i], (const void *)(uintptr_t)(MAIN_BASE + g_v->stick_snap[i]), 4);
}
static void write_float(uint64_t off, float v) { memcpy((void *)(uintptr_t)(MAIN_BASE + off), &v, 4); }

// Each step: the options as set (the game's own in an online room), logged as they change
static void step_options(void) {
    read_originals();
    bool lock = locked();
    bool wiiu = g_settings.wiiu_physics && !lock, any = g_settings.analog_360 && !lock;
    st8(MAIN_BASE + g_v->wiiu_physics, wiiu);
    if (said_wiiu != wiiu) {
        LOG("[smooth] Wii U movement and physics %s%s\n", wiiu ? "on" : "off",
            lock && g_settings.wiiu_physics ? " (online room)" : "");
        said_wiiu = wiiu;
    }
    if (said_any != any) {
        for (int i = 0; i < 2; i++) write_float(g_v->stick_snap[i], any ? 0.0f : g_snap_orig[i]);
        LOG("[smooth] 360-degree stick %s%s\n", any ? "on" : "off",
            lock && g_settings.analog_360 ? " (online room)" : "");
        said_any = any;
    }
}

// The field of view (Video tab): the projection set's vertical angle (s2) times the setting, for the game's cameras'
// own calls (runtime/hle/game.c rt_projection_aspect) - each frame, from the camera's own angle
float smooth_fov_scale(uint64_t lr) {
    if (!g_v || g_settings.fov_scale == 100 || locked()) return 1;
    for (int i = 0; i < 3; i++)
        if (lr == MAIN_BASE + g_v->camera_lr[i]) return g_settings.fov_scale / 100.0f;
    return 1;
}

// With a field of view under 100% the game's off-screen test keeps the game's own view (tools/patches.py clip_frustum:
// after x20's frustum is made; +0x30 the half width over the distance, +0x34 sqrt(1 + its square), +0x38 / +0x3c the same
// for the height). What's outside it stands still, and the game counts on what its own view shows: in 3-5 the pipe into
// the gold room comes out just over the top of the screen - at 90% that end was out of sight, stood still, and Mario
// never came out of it, the clock stopped (issue #44). Over 100% the wider view is right: more is seen.
void rt_clip_frustum(Cpu *c) {
    if (!g_v || g_settings.fov_scale >= 100 || locked() || !ok(c->x[20])) return;
    float t[4];  // half width, its length, half height, its length
    memcpy(t, (const void *)(uintptr_t)(c->x[20] + 0x30), sizeof t);
    if (!(t[0] > 0) || !(t[2] > 0)) return;
    float half = atanf(t[2]) * 100 / g_settings.fov_scale;
    float h = tanf(half > 1.4f ? 1.4f : half);
    if (!(h > t[2])) return;
    t[0] *= h / t[2], t[2] = h;
    t[1] = sqrtf(1 + t[0] * t[0]), t[3] = sqrtf(1 + h * h);
    memcpy((void *)(uintptr_t)(c->x[20] + 0x30), t, sizeof t);
}

// Green stars and stamps as on the Wii U (discussion #47): lost with a life unless a checkpoint flag was reached after
// them. The game still keeps what was taken as of the last checkpoint (the flag copies it there, losing a life copies it
// back), but the Switch version adds each star and stamp there the moment it's taken. With the option on that second
// note is left as it was (tools/patches.py star_kept / stamp_kept, before its store). 0 a star: x8 the note's address,
// w9 its new value. 1 a stamp: x0 + 0x19 taken, + 0x1a the note; w8 goes to both.
void rt_star_kept(Cpu *c, int what) {
    bool on = g_settings.checkpoint_stars && !locked();
    static int nlog;
    if (nlog++ < 40)
        LOG("[state] a %s taken: %s\n", what ? "stamp" : "green star", on ? "kept from the next checkpoint on" : "kept");
    if (!on) return;
    if (what == 0 && ok(c->x[8])) c->x[9] = rd32(c->x[8]);
    if (what == 1 && ok(c->x[0])) c->x[8] = 1 | (uint64_t)*(const uint8_t *)(uintptr_t)(c->x[0] + 0x1a) << 8;
}

// ---- the scene (al's GameSystem +0x10 its sequence, whose +0x78 is the scene: +0x80 alive, +0x90 its LiveActorKit)
static void scene_changed(uint64_t scene) {
    uint64_t vt = ptr(scene);
    static int n;
    if (n++ < 200)
        LOG("[state] scene %llx (class main+%llx)\n", (unsigned long long)scene,
            (unsigned long long)(vt >= MAIN_BASE ? vt - MAIN_BASE : vt));
}

// LiveActorKit::preDrawGraphics again for a frame that only draws (the cameras' buffers follow the blended camera);
// its graphics +0xb8 light keeper's impl (+0x8) +0x174c buffer index kept as the step left it
static void pre_draw(Cpu *c, uint64_t kit) {
    uint64_t gfx = ptr(kit + 0x20), lk = gfx ? ptr(gfx + 0xb8) : 0, li = lk ? ptr(lk + 0x8) : 0;
    uint32_t keep = rd32(li + 0x174c);
    call_guest(c, g_v->pre_draw_graphics, kit, 0);
    if (ok(li)) st32(li + 0x174c, keep);
}

// Each frame waited here for the GPU to finish the last one, for the game's buffers it reads in place. What a frame
// that only draws changes doesn't need it: uniform data (cameras, skeletons, lights) is copied at translation, before
// the next frame starts, and those frames write no vertex data (Steam Deck, 1-1: the same 840 written pages and 3.3 MB
// of vertex refreshes per 2 s at 90 fps as at 60). The wait held the CPU and the GPU to taking turns: 90 fps on a
// Steam Deck ran at ~60, the game at 0.69x speed. LARECOMP_SMOOTH_SYNC=1: the wait as before.
static void gpu_wait(void) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_SMOOTH_SYNC") && atoi(getenv("LARECOMP_SMOOTH_SYNC")) != 0;
    extern void renderer_sync(void);
    if (on) renderer_sync();
}

// (test) LARECOMP_SMOOTH_TRACE=<from>,<count>: from that step on, each frame's kind, alpha and the camera as drawn
static void trace(uint64_t kit, bool stepped) {
    static int on = -1;
    static uint64_t from, count, n;
    if (on < 0) {
        const char *e = getenv("LARECOMP_SMOOTH_TRACE");
        on = e && sscanf(e, "%llu,%llu", (unsigned long long *)&from, (unsigned long long *)&count) == 2;
    }
    if (!on || g_steps_total < from || n >= count) return;
    n++;
    uint64_t info = kit ? camera_info(kit) : 0, cam = info ? ptr(info + 0x20) : 0;
    Vec3 p = ok(cam) ? ldvec(cam + 0x38) : (Vec3){0, 0, 0}, a = ok(cam) ? ldvec(cam + 0x44) : (Vec3){0, 0, 0};
    LOG("[smooth] trace frame %u %s alpha %.3f camera %.2f %.2f %.2f -> %.2f %.2f %.2f\n", g_frame,
        stepped ? "step" : "draw", g_alpha, p.x, p.y, p.z, a.x, a.y, a.z);
}

// A scene of the game's going (a course, the world map, the title's...): its LiveActorKit stepped lately - the mouse
// camera (runtime/hle/input.c) catches the mouse then, but not on the title screen
static _Atomic uint64_t g_live_ns;
bool game_scene_live(void) {
    extern const char *game_level_name(void);
    const char *lv = game_level_name();
    return plat_now_ns() - atomic_load(&g_live_ns) < 300000000ull && !(lv && !strncmp(lv, "TitleDemo", 9));
}

static int step_hook(Cpu *c) {
    bool smooth = smooth_active();
    if (smooth) gpu_wait();
    camera_restore();
    models_restore();
    uint64_t seq = ptr(c->x[0] + 0x10), scene = seq ? ptr(seq + 0x78) : 0;
    bool alive = rd8(scene + 0x80) != 0;
    uint64_t kit = alive ? ptr(scene + 0x90) : 0;
    if (kit) atomic_store(&g_live_ns, plat_now_ns());
    if (scene != g_last_scene) {
        camera_reset();
        models_reset();
        g_last_scene = scene, g_last_kit = 0;
        if (scene) scene_changed(scene);
    }
    // (a new scene's first frame steps: its shadows, lights and cameras are set up by its first step)
    if (!g_run_step && kit && kit != g_last_kit) g_run_step = true, g_accum_ns = 0, g_alpha = 1;
    if (g_run_step) {
        step_options();
        call_original(c, HOOK_STEP);
        g_steps_total++;
        if (kit) g_last_kit = kit;
        if (smooth && kit) {
            camera_capture(kit);
            camera_apply(kit, g_alpha);
            if (g_alpha < 0.999f) pre_draw(c, kit);
        }
        trace(kit, true);
        return 1;
    }
    if (kit) camera_apply(kit, g_alpha), pre_draw(c, kit);
    trace(kit, false);
    return 1;
}

static int frame_hook(void) {
    if (!g_hooked)
        g_hooked = true, LOG("[smooth] game %s: frames drawn between the game's steps when over 60 fps\n",
                             g_v ? g_v->name : "?");
    // (the frame's time: when it is due on screen by the pacing's schedule - or now, when it runs late - so that the
    // frames' places are as evenly spaced as their presents, whatever each frame's work)
    extern uint64_t game_present_due_ns(void);
    uint64_t now = plat_now_ns(), due = game_present_due_ns();
    if (due > now) now = due;
    g_frame++;
    g_frames_total++;
    {   // every 30 s: frames and steps a second, skeletons blended a frame
        static uint64_t t0, f0, s0, b0;
        uint64_t real = plat_now_ns();
        if (!t0) t0 = real, f0 = g_frames_total, s0 = g_steps_total, b0 = g_blended_sum;
        else if (real - t0 >= 30000000000ull) {
            double sec = (real - t0) / 1e9;
            uint64_t df = g_frames_total - f0, ds = g_steps_total - s0;
            LOG("[smooth] %.1f frames a second, the game %.1f steps a second (its present interval %d), %.1f skeletons "
                "blended a frame\n", df / sec, ds / sec, g_interval, df ? (double)(g_blended_sum - b0) / df : 0.0);
            t0 = real, f0 = g_frames_total, s0 = g_steps_total, b0 = g_blended_sum;
        }
    }
    if (!smooth_active()) {
        if (g_last_scene && (g_cams[0].applied || g_cams[1].applied || g_nblended)) camera_restore(), models_restore();
        g_run_step = true, g_alpha = 1, g_prev_ns = now, g_accum_ns = 0;
        g_step++;
        return 0;
    }
    uint64_t tick = TICK_NS * (uint64_t)g_interval;
    if (!g_prev_ns) {
        g_run_step = true, g_alpha = 1;
    } else {
        uint64_t dt = now > g_prev_ns ? now - g_prev_ns : 0;
        if (dt > 100000000ull) dt = tick;  // (a hitch or a pause: one step, not a burst)
        g_accum_ns += dt;
        if (g_accum_ns >= tick) {
            g_accum_ns -= tick;
            if (g_accum_ns >= 2 * tick) g_accum_ns = tick;
            g_run_step = true;
        } else {
            g_run_step = false;
        }
        g_alpha = (float)((double)g_accum_ns / (double)tick);
    }
    g_prev_ns = now;
    if (g_run_step) g_step++;
    return 0;
}

int rt_hook(Cpu *c, int h) {
    if (t_pass >> h & 1) { t_pass &= ~(1u << h); return 0; }
    if (!g_v) return 0;
    switch (h) {
    case HOOK_FRAME: return frame_hook();
    case HOOK_CONTROLLERS: return !g_run_step;  // (left out on a frame that only draws: the step reads them)
    case HOOK_STEP: return step_hook(c);
    default: drawer_hook(c); return 0;
    }
}

RT_ON_RESET(smooth_reset) {
    camera_reset();
    models_reset();
    g_hooked = false, g_run_step = true, g_alpha = 1, g_prev_ns = g_accum_ns = 0;
    g_last_scene = g_last_kit = 0;
    g_orig_read = false;
    said_wiiu = said_any = -1;
}
