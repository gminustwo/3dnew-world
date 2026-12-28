// Setting up a controller SDL doesn't know (runtime/padmap.h).
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../padmap.h"

enum { K_BUTTON, K_TRIGGER, K_STICK };
static const struct { const char *field; int kind; const char *ask; } STEP[] = {
    {"a", K_BUTTON, "the bottom face button (A on an Xbox controller, Cross on a PlayStation one)"},
    {"b", K_BUTTON, "the right face button (B, Circle)"},
    {"x", K_BUTTON, "the left face button (X, Square)"},
    {"y", K_BUTTON, "the top face button (Y, Triangle)"},
    {"dpup", K_BUTTON, "up on the d-pad"},
    {"dpright", K_BUTTON, "right on the d-pad"},
    {"dpdown", K_BUTTON, "down on the d-pad"},
    {"dpleft", K_BUTTON, "left on the d-pad"},
    {"leftx", K_STICK, "the left stick all the way to the right"},
    {"lefty", K_STICK, "the left stick all the way down"},
    {"rightx", K_STICK, "the right stick all the way to the right"},
    {"righty", K_STICK, "the right stick all the way down"},
    {"leftshoulder", K_BUTTON, "the left shoulder button (LB, L1)"},
    {"rightshoulder", K_BUTTON, "the right shoulder button (RB, R1)"},
    {"lefttrigger", K_TRIGGER, "the left trigger, all the way (LT, L2)"},
    {"righttrigger", K_TRIGGER, "the right trigger, all the way (RT, R2)"},
    {"start", K_BUTTON, "Start (Menu, Options, Plus)"},
    {"back", K_BUTTON, "Back (View, Select, Share, Minus)"},
    {"leftstick", K_BUTTON, "the left stick in, as a button (L3)"},
    {"rightstick", K_BUTTON, "the right stick in, as a button (R3)"},
    {"guide", K_BUTTON, "the Home button"},
};
#define STEPS ((int)(sizeof STEP / sizeof *STEP))
#define MAX_AXES 32

static struct {
    SDL_Joystick *j;
    SDL_JoystickID id;
    char name[96], guid[40];
    int step;
    char bound[STEPS][16];     // "b3", "h0.4", "+a5", "a0~"
    // the press going on
    int button, hat, hat_dir;  // the first button / hat direction, -1: none
    int rest[MAX_AXES], lo[MAX_AXES], hi[MAX_AXES];
    bool pressed, settle;      // something is down; waiting for everything to be let go before the first step
    uint64_t began;
} g;
static char g_result[256];
static bool g_ok;

// ------------------------------------------------------------------ the file
static bool line_is(const char *line, const char *guid, const char *platform) {  // a mapping of this controller, for here
    if (strncmp(line, guid, strlen(guid)) || line[strlen(guid)] != ',') return false;
    const char *p = strstr(line, "platform:");
    size_t n = strlen(platform);
    return !p || (!strncmp(p + 9, platform, n) && (p[9 + n] == ',' || p[9 + n] == '\r' || p[9 + n] == '\n' || !p[9 + n]));
}

static char *read_file(void) {
    size_t n = 0;
    char *t = SDL_LoadFile(PADMAP_FILE, &n);
    return t;  // (SDL ends it with a 0)
}

static bool file_has(const char *guid) {
    char *t = read_file();
    bool has = false;
    for (char *l = t; l && *l && !has;) {
        has = line_is(l, guid, SDL_GetPlatform());
        l = strchr(l, '\n');
        if (l) l++;
    }
    SDL_free(t);
    return has;
}

// (a test) LARECOMP_TEST_PADS="x,g,g": pretended controllers - g one SDL knows, x one it doesn't
static void test_pads(void) {
    const char *e = getenv("LARECOMP_TEST_PADS");
    for (int i = 1; e && *e; e++) {
        if (*e != 'x' && *e != 'g') continue;
        char name[32];
        snprintf(name, sizeof name, "%s %d", *e == 'g' ? "Test controller" : "Test HID pad", i);
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = *e == 'g' ? SDL_JOYSTICK_TYPE_GAMEPAD : SDL_JOYSTICK_TYPE_UNKNOWN;
        d.vendor_id = *e == 'g' ? 0x1234 : 0, d.product_id = *e == 'g' ? (uint16_t)i : 0;
        d.naxes = 6, d.nbuttons = 15, d.nhats = *e == 'x', d.name = name;
        if (!SDL_AttachVirtualJoystick(&d)) LOG("[input] test pad: %s\n", SDL_GetError());
        i++;
    }
}

void padmap_load(void) {
    test_pads();
    char *t = read_file();
    if (!t) return;
    SDL_free(t);
    int n = SDL_AddGamepadMappingsFromFile(PADMAP_FILE);
    if (n < 0) LOG("[input] %s: %s\n", PADMAP_FILE, SDL_GetError());
    else LOG("[input] %s: %d controller layouts\n", PADMAP_FILE, n);
}

static bool file_put(const char *mapping) {  // this controller's line replaced, the others kept
    char *t = read_file();
    FILE *f = fopen(PADMAP_FILE ".tmp", "wb");
    if (!f) { SDL_free(t); return false; }
    for (char *l = t; l && *l;) {
        char *end = strchr(l, '\n');
        size_t n = end ? (size_t)(end - l) + 1 : strlen(l);
        if (!line_is(l, g.guid, SDL_GetPlatform())) {
            fwrite(l, 1, n, f);
            if (!end) fputc('\n', f);
        }
        l += n;
    }
    fprintf(f, "%s\n", mapping);
    bool ok = !ferror(f);
    ok &= fclose(f) == 0;
    SDL_free(t);
    return ok && SDL_RenamePath(PADMAP_FILE ".tmp", PADMAP_FILE);
}

// ------------------------------------------------------------------ the controllers
static void guid_of(SDL_JoystickID id, char *out, int n) { SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), out, n); }

int padmap_devices(PadmapDevice *out, int max) {
    static PadmapDevice dev[8];
    static int n;
    static uint64_t at;
    uint64_t now = SDL_GetTicks();
    if (!at || now - at > 1000) {  // (looked up once a second, not each frame)
        at = now ? now : 1;
        n = 0;
        int cnt = 0;
        SDL_JoystickID *ids = SDL_GetJoysticks(&cnt);
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; ids && i < cnt && n < 8; i++) {
                char guid[40];
                guid_of(ids[i], guid, sizeof guid);
                bool known = SDL_IsGamepad(ids[i]);
                if (known != (pass == 1) || (known && !file_has(guid))) continue;
                const char *name = SDL_GetJoystickNameForID(ids[i]);
                dev[n].id = ids[i], dev[n].own = known;
                snprintf(dev[n++].name, sizeof dev[0].name, "%s", name && *name ? name : "Controller without a name");
            }
        SDL_free(ids);
    }
    int m = n < max ? n : max;
    memcpy(out, dev, (size_t)m * sizeof *dev);
    return m;
}

// ------------------------------------------------------------------ the questions
static void press_clear(void) {
    g.button = g.hat = -1;
    g.pressed = false;
    g.began = 0;
    int n = SDL_GetNumJoystickAxes(g.j);
    for (int i = 0; i < n && i < MAX_AXES; i++) g.lo[i] = g.hi[i] = SDL_GetJoystickAxis(g.j, i);
}

bool padmap_begin(uint32_t id) {
    padmap_cancel();
    memset(&g, 0, sizeof g);
    g_result[0] = 0;
    g.j = SDL_OpenJoystick(id);
    if (!g.j) {
        g_ok = false;
        snprintf(g_result, sizeof g_result, "This controller can't be opened: %s", SDL_GetError());
        LOG("[input] controller setup: %s\n", g_result);
        return false;
    }
    g.id = id;
    const char *name = SDL_GetJoystickName(g.j);
    snprintf(g.name, sizeof g.name, "%s", name && *name ? name : "Controller");
    guid_of(id, g.guid, sizeof g.guid);
    for (int i = 0; i < SDL_GetNumJoystickAxes(g.j) && i < MAX_AXES; i++) g.rest[i] = SDL_GetJoystickAxis(g.j, i);
    press_clear();
    g.settle = true;
    LOG("[input] controller setup: %s (%s), %d buttons, %d axes, %d hats\n", g.name, g.guid, SDL_GetNumJoystickButtons(g.j),
        SDL_GetNumJoystickAxes(g.j), SDL_GetNumJoystickHats(g.j));
    return true;
}

static void end(void) {
    SDL_CloseJoystick(g.j);
    g.j = NULL;
}
void padmap_cancel(void) {
    if (!g.j) return;
    LOG("[input] controller setup: canceled at step %d\n", g.step + 1);
    snprintf(g_result, sizeof g_result, "Canceled: %s isn't set up.", g.name);
    g_ok = false;
    end();
}

static void finish(void) {
    if (!g.bound[0][0] || !g.bound[1][0]) {
        g_ok = false;
        snprintf(g_result, sizeof g_result, "%s isn't set up: the menus need the bottom and the right face button.", g.name);
        end();
        return;
    }
    char m[1024], name[96];
    snprintf(name, sizeof name, "%s", g.name);
    for (char *c = name; *c; c++) if (*c == ',' || *c == '\n' || *c == '\r') *c = ' ';
    size_t at = (size_t)snprintf(m, sizeof m, "%s,%s,", g.guid, name);
    for (int i = 0; i < STEPS; i++)
        if (g.bound[i][0] && at < sizeof m) at += (size_t)snprintf(m + at, sizeof m - at, "%s:%s,", STEP[i].field, g.bound[i]);
    if (at < sizeof m) snprintf(m + at, sizeof m - at, "platform:%s,", SDL_GetPlatform());
    LOG("[input] controller setup: %s\n", m);
    SDL_JoystickID id = g.id;
    if (SDL_AddGamepadMapping(m) < 0) {
        g_ok = false;
        snprintf(g_result, sizeof g_result, "%s isn't set up: %s", g.name, SDL_GetError());
        end();
        return;
    }
    bool saved = file_put(m);
    if (!saved) LOG("[input] %s can't be written\n", PADMAP_FILE);
    g_ok = true;
    snprintf(g_result, sizeof g_result, saved ? "%s is set up." : "%s is set up until you close 3DNewWorld (its layout couldn't be saved).", g.name);
    // it's a controller now: said as if it had just been plugged in (the ones listening ignore one they have)
    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_GAMEPAD_ADDED;
    e.gdevice.timestamp = SDL_GetTicksNS();
    e.gdevice.which = id;
    end();
    if (SDL_IsGamepad(id)) SDL_PushEvent(&e);
}

static void next(void) {
    press_clear();
    if (++g.step >= STEPS) finish();
}
void padmap_skip(void) {
    if (g.j && !g.settle) next();
}

// One button or axis has answered already: the same again is a finger still on it, or the wrong button
static bool taken(const char *b) {
    for (int i = 0; i < g.step; i++) if (!strcmp(g.bound[i], b)) return true;
    return false;
}

void padmap_update(void) {
    if (!g.j) return;
    if (!SDL_JoystickConnected(g.j)) {
        g_ok = false;
        snprintf(g_result, sizeof g_result, "%s was disconnected.", g.name);
        end();
        return;
    }
    int nb = SDL_GetNumJoystickButtons(g.j), nh = SDL_GetNumJoystickHats(g.j), na = SDL_GetNumJoystickAxes(g.j);
    if (na > MAX_AXES) na = MAX_AXES;
    bool down = false;
    for (int i = 0; i < nb; i++)
        if (SDL_GetJoystickButton(g.j, i)) { down = true; if (g.button < 0) g.button = i; }
    for (int i = 0; i < nh; i++) {
        int d = SDL_GetJoystickHat(g.j, i);
        if (d) { down = true; if (g.hat < 0) g.hat = i, g.hat_dir = d & -d; }
    }
    int far = -1, best = 0;
    for (int i = 0; i < na; i++) {
        int v = SDL_GetJoystickAxis(g.j, i);
        if (v < g.lo[i]) g.lo[i] = v;
        if (v > g.hi[i]) g.hi[i] = v;
        // (a trigger that read 0 until it was first touched rests at the far end)
        if (v < -30000 && g.rest[i] > -8000 && g.hi[i] > 16000 && STEP[g.step].kind == K_TRIGGER) g.rest[i] = v;
        if (abs(v - g.rest[i]) > 10000) down = true;
        int most = g.hi[i] - g.rest[i] > g.rest[i] - g.lo[i] ? g.hi[i] - g.rest[i] : g.rest[i] - g.lo[i];
        if (most > 18000 && most > best) best = most, far = i;
    }
    if (g.settle) {  // (the button that started the setup, or a hand on a stick)
        if (down) return;
        g.settle = false;
        press_clear();
        return;
    }
    if (down) { g.pressed = true; return; }
    if (!g.pressed) return;
    // let go: what it was
    int kind = STEP[g.step].kind;
    char b[16] = "";
    if (far >= 0 && (kind != K_BUTTON || (g.button < 0 && g.hat < 0))) {
        bool pos = g.hi[far] - g.rest[far] > g.rest[far] - g.lo[far];
        bool whole = kind == K_STICK || abs(g.rest[far]) > 24000;  // (a trigger that rests at one end)
        if (whole) snprintf(b, sizeof b, "a%d%s", far, pos ? "" : "~");
        else snprintf(b, sizeof b, "%ca%d", pos ? '+' : '-', far);
    } else if (kind != K_STICK && g.button >= 0) snprintf(b, sizeof b, "b%d", g.button);
    else if (kind != K_STICK && g.hat >= 0) snprintf(b, sizeof b, "h%d.%d", g.hat, g.hat_dir);
    if (!b[0] || taken(b)) { press_clear(); return; }
    snprintf(g.bound[g.step], sizeof g.bound[0], "%s", b);
    next();
}

bool padmap_step(int *step, int *steps, const char **ask, const char **name, bool *let_go) {
    if (!g.j) return false;
    *step = g.step + 1, *steps = STEPS, *ask = STEP[g.step].ask, *name = g.name, *let_go = g.settle || g.pressed;
    return true;
}
const char *padmap_result(bool *ok) {
    *ok = g_ok;
    return g_result;
}

bool padmap_event(const SDL_Event *e) {
    if (!g.j) return false;
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: return e->gbutton.which == g.id;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: return e->gaxis.which == g.id;
    default: return false;
    }
}
