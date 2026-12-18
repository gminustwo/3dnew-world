// In-game overlay menu built with Dear ImGui (drawn by the Vulkan renderer; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <atomic>
#include <string>
#include <vector>

#include "imgui.h"
#include "option_rows.h"
#include "theme.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp

extern "C" {
#include "../hle.h"
#include "../settings.h"
#include "../nvn/dlss.h"
#include "../nvn/fsr.h"
#include "../hle/wiimote.h"
#include "menu.h"
void input_reset(void);
void controls_bindings_draw(float scale);  // controls_ui.mm
#include "../input_bind.h"
#include "../paths.h"
#include "../mods.h"
#include "../hle/atmocheats.h"
#include "../discord.h"
#include "../report.h"
#include "../savesync.h"
}
// (runtime/ui/achievements_ui.mm)
void achievements_tab(float scale);
bool achievements_popup_active(bool shown);
void achievements_popup_draw(ImVec2 disp, ImFont *font, ImFont *big, float scale);

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
// SDL's text input as the UI needs it (render thread, each frame; menu_apply_window_requests turns it on and off):
// 0 off; 1 a text field is typed in (clicked, tapped, or entered from the keyboard): the system's on-screen keyboard may
// come up (Steam's on a Steam Deck, Android's); 2 our on-screen keyboard or the game's name entry: keys typed on a
// keyboard still go in, the system's keyboard stays down
static std::atomic<int> g_text_mode{0};
static std::atomic<bool> g_want_fullscreen_apply{false};
static std::atomic<int> g_session_fullscreen{-1};
static bool window_fullscreen(void) {
    int fs = g_session_fullscreen.load();
    return fs < 0 ? g_settings.fullscreen : fs != 0;
}

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
    g_open.store(open);
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        static bool opened;  // the controller's cursor: the first tab (Gameplay) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
    g_text_mode = 0;  // (until the next frame says)
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// A confirms, B goes back: the face buttons as the Face buttons setting has them (bind_face_label; by default the
// controller's own labels - bottom / right on an Xbox or PlayStation controller, right / bottom on a Switch one).
// Y isn't ImGui's GamepadFaceLeft: that's ImGui's window-switching key (NavGamepadMenu), which it reads whoever owns
// it - a press armed its menu-layer toggle, and the next keyboard key then failed an assert in NavUpdateWindowing
// (IsKeyDown(ImGuiKey_None)): Y in the menu and then a key on the keyboard ended the game. R3, which ImGui's navigation
// doesn't use, stands for it (the Mods tab reads it).
static ImGuiKey key_from_pad(SDL_JoystickID which, Uint8 b) {
    switch (bind_face_label(which, b)) {
    case BIND_A: return ImGuiKey_GamepadFaceDown;   // activate
    case BIND_B: return ImGuiKey_GamepadFaceRight;  // cancel / back
    case BIND_X: return ImGuiKey_GamepadFaceUp;
    case BIND_Y: return ImGuiKey_GamepadR3;
    default: break;
    }
    switch (b) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + A, B deletes, Start / + OK) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
static bool capturing() { return g_open.load() || g_kbd.load() == 1; }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }

// The keyboard's menu keys (Controls: Menus: accept / back - Space and Left Alt by default) in ImGui's terms, here and
// on the start screen (launcher.mm): accept as Space (activates), back as Escape. A modifier as back (Left Alt) acts as
// it's let go by itself, so Alt+Tab / Alt+Enter aren't also back (and ImGui never sees it: Alt alone would move its
// cursor to a window's menu layer). True: the event is taken - emit got what it means.
bool menu_key_event(const SDL_Event *e, void (*emit)(ImGuiKey key, bool down, void *ctx), void *ctx) {
    static bool back_pending;
    if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) back_pending = false;
    if (e->type != SDL_EVENT_KEY_DOWN && e->type != SDL_EVENT_KEY_UP) return false;
    int sc = e->key.scancode, acc = g_bind_key[BIND_MENU_ACCEPT], back = g_bind_key[BIND_MENU_BACK];
    bool down = e->type == SDL_EVENT_KEY_DOWN;
    if (down && !e->key.repeat && sc != back) back_pending = false;
    if (back > 0 && sc == back) {
        if (sc >= SDL_SCANCODE_LCTRL && sc <= SDL_SCANCODE_RGUI) {
            if (down && !e->key.repeat) back_pending = true;
            else if (!down && back_pending) back_pending = false, emit(ImGuiKey_Escape, true, ctx), emit(ImGuiKey_Escape, false, ctx);
            return true;
        }
        if (sc == SDL_SCANCODE_ESCAPE) return false;  // (Escape itself: as it is)
        emit(ImGuiKey_Escape, down, ctx);
        return true;
    }
    if (acc > 0 && sc == acc && sc != SDL_SCANCODE_SPACE) {
        emit(ImGuiKey_Space, down, ctx);
        return true;
    }
    return false;
}
static void overlay_key(ImGuiKey k, bool down, void *) {
    QEvent q = {};
    q.kind = QEvent::KEY, q.key = k, q.down = down;
    push(q);
}

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down, ls_down, rs_down, z_down;
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    if (g_open.load() && !typing && menu_key_event(e, overlay_key, NULL)) return true;  // (the menu keys as bound)
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        // F1 only: Esc is the game's pause menu, as in a PC shooter (runtime/hle/bindings.c; it also closes this menu,
        // below)
        if (!e->key.repeat && e->key.scancode == SDL_SCANCODE_F1) {
            if (!typing) {
                LOG("[menu] %s by key %s\n", g_open.load() ? "closed" : "opened", SDL_GetScancodeName(e->key.scancode));
                set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            }
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !window_fullscreen();
            g_session_fullscreen = -1;
            g_want_fullscreen_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        // (and the modifier: ImGui's io.KeyCtrl / KeyShift come from these, not from the keys - the Mods tab's
        // Ctrl+Up / Down, shift-selecting in a text field)
        ImGuiKey mod = k == ImGuiKey_LeftCtrl || k == ImGuiKey_RightCtrl ? ImGuiMod_Ctrl
                     : k == ImGuiKey_LeftShift || k == ImGuiKey_RightShift ? ImGuiMod_Shift : ImGuiKey_None;
        if (mod != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = mod; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK) ls_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) rs_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) z_down = down;
        // (Steam keeps the Guide button for its own overlay: both stick presses together are the chord players try; a
        // GameCube controller has neither those nor Back: Start + Z with the GameCube layout on)
        bool chord = (back_down && start_down) || (ls_down && rs_down) || (bind_gamecube_active() && start_down && z_down);
        if (down && !typing && (chord || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
            LOG("[menu] %s by controller %s\n", g_open.load() ? "closed" : "opened",
                e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE ? "Guide" : ls_down && rs_down ? "L3+R3" :
                back_down && start_down ? "Minus+Plus" : "Start+Z");
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = key_from_pad(e->gbutton.which, e->gbutton.button);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    // SDL's text input brings up the system's on-screen keyboard where there's one: on for as long as the menu was open,
    // Steam's keyboard came up on a Steam Deck every time the menu did. Now only while something takes text, and the
    // system's keyboard only for a text field the player clicked or tapped (g_text_mode). SDL reads
    // SDL_HINT_ENABLE_SCREEN_KEYBOARD as text input starts and stops: set before Start, and Stop runs under the hint
    // its Start had, so it takes down what that brought up. (The start screen: ImGui's SDL backend, its own fields.)
    static int text_mode;
    int want = capturing() ? g_text_mode.load() : 0;
    if (want != text_mode) {
        if (text_mode) SDL_StopTextInput(w);
        if (want == 2) SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
        else SDL_ResetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
        if (want) SDL_StartTextInput(w);
        static int said;
        if (said++ < 60)
            LOG("[input] text input %s\n", want == 1 ? "on: a text field (the system's on-screen keyboard may come up)"
                                           : want == 2 ? "on: our on-screen keyboard or the name entry (the system's stays down)"
                                                       : "off");
        text_mode = want;
    }
    static bool first = true;
    if (first || g_want_fullscreen_apply.exchange(false)) {
        if (first) {
            const char *mode = getenv("RECOMPLAUNCHER_MODE");
            if (mode && !strcmp(mode, "bigpicture")) g_session_fullscreen = 1;
        }
        first = false;
        SDL_SetWindowFullscreen(w, window_fullscreen());
    }
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Baloo 2); everything else keeps g_font
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -1;

static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsLight();
    s.WindowRounding = 30; s.ChildRounding = 0; s.TabRounding = 0;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(18, 9); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.PopupBorderSize = 0; s.ScrollbarSize = 16; s.TabBarBorderSize = 0;
    // 3D World's own look (theme.h): ImGui's widgets - the Controls page's sliders and check boxes, fields, the
    // tables - on the white card; the card, the tabs and the option rows are drawn (menu_window_header, tabs_body,
    // option_rows.mm)
    theme::apply(s);
}

static void init(void) {
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/system/fonts/Roboto-Regular.ttf",  // (Android)
                           "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg);
        if (g_font && !g_font_big) { ImFontConfig b = cfg; b.FontNo = 0; g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b); }
    }
    // the menu window itself: Baloo 2 SemiBold, as on the start screen (shipped, OFL), at its Settings window's sizes; the
    // FPS counter, overlays and on-screen keyboard keep the fonts above
    char baloo[1024];
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(baloo, f, sizeof baloo);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(baloo, 39, &cfg);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(baloo, 72, &cfg);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
    style_init();
    vk_imgui_backend_init();
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        }
    }
}

// Section header in the big font.
static void header(const char *t) {
    w3d::heading(t);  // (navy, a light line on from it)
    ImGui::Spacing();
}

static void hint(const char *t) {
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", t);
    ImGui::PopTextWrapPos();
}

// A row with a label on the left and a choice of options on the right (dpad left/right cycles).
// reserve: room kept free right of the combo (a button on the same line)
static bool choice(const char *label, int *value, const char *const *names, int n, float reserve = 0) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    bool changed = false;
    ImGui::SetNextItemWidth(reserve > 0 ? -reserve : -1);
    if (ImGui::BeginCombo("##c", names[*value])) {
        for (int i = 0; i < n; i++) {
            if (ImGui::Selectable(names[i], i == *value)) { *value = i; changed = true; }
            if (i == *value) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemFocused() && !ImGui::IsPopupOpen("##c")) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            *value = (*value + 1) % n; changed = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            *value = (*value + n - 1) % n; changed = true;
        }
    }
    ImGui::PopID();
    return changed;
}

extern "C" double output_scale_dynamic_factor(void);
extern "C" int texmods_count(void);                                      // runtime/nvn/vulkan/texmods.c
extern "C" const char *texmods_folder(void);
extern "C" int vk_hdr_status(void);  // runtime/nvn/vulkan/hdr.c: 0 no HDR display, 1 available, 2 on now
extern "C" float vk_hdr_ui_nits(void);  // (the same: HUD brightness in nits)
extern "C" void renderer_frame_times(float out[3]);  // runtime/nvn/vulkan/exec.c (Vulkan only)
extern "C" void output_scale_render_size(double *w, double *h);
extern "C" bool netplay_view_locked(void);  // runtime/hle/netplay.c: 16:9 while in an online room
// In an online room (online co-op's or Nextendo's Online Play) the options that change how the game steps are the
// game's own: their rows show that value, grayed out, until the room ends - the player's own choice stays saved.
// room_row: the row's value to show (the setting itself, or the game's own in a room)
template <typename T> static T *room_row(T *setting, T *own) {
    if (!netplay_view_locked()) return setting;
    opt_disable_next();
    return own;
}
static const char k_in_room[] = "\n\nNow: in an online room - the game's own until you leave; your choice comes back then.";

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##video", scale);
    opt_section("Display");
    {   // (runtime/hle/game.c widescreen_allowed / rt_camera_update; the renderers' output_scale reshape; netplay.c
        // netplay_view_locked: 16:9 in an online room)
        const char *aspects[] = {"Unlocked", "Original 16:9"};
        char d[900];
        snprintf(d, sizeof d,
                 "Unlocked: the world fills the window, whatever its shape, instead of black bars. A wider one - an "
                 "ultrawide screen, 21:9 or 32:9 - shows more to the sides; a taller one - the Steam Deck's 16:10, or "
                 "4:3 - shows more above and below. The HUD goes out to the window's edges; the menus and the game's "
                 "movies keep their shape. Original 16:9: the game's own framing, with bars.\n\nIn online co-op and "
                 "Online Play the view is 16:9 while you're in a room: the game runs what's near its view, so every "
                 "player's game has to see the same, or they drift apart and the game ends the session.%s",
                 netplay_view_locked() ? k_in_room : "");
        int own = ASPECT_ORIGINAL;
        opt_choice("Aspect ratio", room_row(&g_settings.aspect, &own), aspects, 2, ASPECT_UNLOCKED, d);
    }
    // (PrimeRecomp's HUD position, Pause screen and Crosshair aren't shown: Metroid Prime's HUD)
    bool fs = window_fullscreen();
    if (opt_toggle("Fullscreen", &fs, false, "Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.")) {
        g_settings.fullscreen = fs;
        g_session_fullscreen = -1;
        g_want_fullscreen_apply.store(true);
    }
    opt_toggle("Show FPS", &g_settings.show_fps, false,
               "Shows the frame rate in the top right corner, and below it what each frame takes, in milliseconds: "
               "RENDER the game's drawing and 3DNewWorld's translation of it (the CPU), GPU the graphics card's "
               "work. The larger is what holds the frame rate back - a frame at 60 fps has 16.7 ms.");
    {   // (runtime/hle/smooth.c: the game still steps 60 times a second, the frames between are placed)
        static const int rates[] = {60, 90, 120, 144};
        static const char *const names[] = {"60 (the Switch's)", "90", "120", "144"};
        int i = 0;
        for (int k = 0; k < 4; k++)
            if (g_settings.frame_rate == rates[k]) i = k;
        char d[900];
        snprintf(d, sizeof d,
                 "Frames a second. The game itself still runs at its own 60 steps a second (Bowser's Fury's open "
                 "field at 30), so its speed, physics and timing stay the Switch's: the frames in between show the "
                 "camera and the characters partway to the next step. Above 60 the world's other moving parts (the "
                 "HUD, effects, things that aren't characters) still move at 60.\n\nA screen at that refresh rate "
                 "shows it best (with V-Sync, 120 on a 60 Hz screen shows 60).\n\nIn online co-op and Online Play the "
                 "game runs at 60 while you're in a room: every player's game has to step the same.%s",
                 netplay_view_locked() ? k_in_room : "");
        int own = 0;
        if (opt_choice("Frame rate", room_row(&i, &own), names, 4, 0, d) && !netplay_view_locked())
            g_settings.frame_rate = rates[i];
    }
    // (runtime/nvn/vulkan/device.c present_mode; the swapchain is remade on a change)
    {   // (Eden's four present modes)
        static const char *const vs[VSYNC_COUNT] = {"Off", "On (Mailbox)", "On (FIFO)", "FIFO Relaxed"};
        int m = g_settings.vsync ? g_settings.vsync_mode : VSYNC_OFF;
        if (opt_choice("V-Sync", &m, vs, VSYNC_COUNT, VSYNC_MAILBOX,
                       "On (Mailbox): no tearing - the screen only ever shows whole frames, the newest one. The best "
                       "choice for most.\n\nOn (FIFO): no tearing, and every frame waits its turn for the screen, as on "
                       "the Switch. If the frame rate drops while you record, stream or have an overlay open, use "
                       "Mailbox.\n\nFIFO Relaxed: as FIFO, but a frame that's late goes to the screen at once - a tear "
                       "instead of a stutter.\n\nOff: each frame goes to the screen the moment it's done - a little less "
                       "input lag, but tearing (a line across the image where two frames meet).", false)) {
            g_settings.vsync_mode = m;
            g_settings.vsync = m != VSYNC_OFF;
        }
    }
    opt_section("HDR");
    {   // (runtime/nvn/vulkan/hdr.c; device.c makes the swapchain again on a change)
        int st = vk_hdr_status();
        char d[900];
        snprintf(d, sizeof d,
                 "High dynamic range: the bright parts of the picture - sunlight on water, lava, fire, Super Stars, "
                 "coins' glints, Fury Bowser's flames - go past the brightness of white menus, up to your display's "
                 "peak, while the rest of the picture looks as it always has. Needs an HDR display with HDR turned on "
                 "in the system's display settings (Windows: Settings > System > Display > Use HDR).\n\n%s",
                 st == 2 ? "On: the game goes to your display as HDR." :
                 st == 1 ? "Your display takes HDR." :
                 "Your display isn't taking HDR right now: turn on HDR in the system's display settings (it applies "
                 "at once).");
        if (st == 0 && !g_settings.hdr) opt_disable_next();
        opt_toggle("HDR", &g_settings.hdr, false, d);
        if (!g_settings.hdr) opt_disable_next();
        opt_int("Peak brightness", &g_settings.hdr_peak, HDR_PEAK_MIN, HDR_PEAK_MAX, 50, 1000, "%d nits",
                "The brightest your display gets, in nits (cd/m2): the game's brightest highlights are made to reach "
                "it and no further, so nothing clips. The Windows HDR Calibration app, or your display's "
                "specifications, tell what it is (often 600 to 1000 for a monitor, 1000 to 2000 for a TV).");
        if (!g_settings.hdr) opt_disable_next();
        opt_int("Paper white", &g_settings.hdr_paper, HDR_PAPER_MIN, HDR_PAPER_MAX, 10, 200, "%d nits",
                "How bright white is - the menus, the HUD, a white wall in daylight: everything up to the game's own "
                "white. 200 suits most rooms; more in a bright room, less in a dark one. The highlights go above it "
                "up to the peak brightness.");
        if (!g_settings.hdr) opt_disable_next();
        {   // (issue #92; hdr.c vk_hdr_ui_nits)
            char f[40];
            snprintf(f, sizeof f, "%%d%%%% (%d nits)", (int)lroundf(vk_hdr_ui_nits()));
            opt_int("HUD brightness", &g_settings.hdr_hud, HDR_HUD_MIN, HDR_HUD_MAX, 5, 100, f,
                    "How bright the HUD is next to the world, as a part of paper white: the lives, coins, timer and "
                    "score, the game's menus and messages, and this menu with them. Lower it when the HUD looks too "
                    "bright over a darker world (in a dark room especially), raise it to make it stand out. The world "
                    "keeps its brightness; at 100% the HUD is as bright as paper white.");
        }
        if (!g_settings.hdr) opt_disable_next();
        opt_int("Wide color", &g_settings.hdr_wide, 0, HDR_WIDE_MAX, 5, 0, "%d%%",
                "Makes the world's colors richer - grass, water, lava, the sky, the suits - out into the wider color "
                "range HDR displays have, past what an ordinary (SDR) screen can show (up to BT.2020 at 100%: your "
                "display shows as much of it as it can). The game has no colors of its own past the ordinary range: "
                "these are made from its colors, so Off keeps the game's look. The more colorful something is, the "
                "more it changes; grays stay gray, nothing gets brighter or darker, and the HUD and menus keep their "
                "colors.",
                "Off");
    }

    opt_section("Rendering");
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then the fixed heights; user
    // 2026-10-11 in LAS Recomp. MPR's own image is 1600 x 900, so LAS's "1x-4x" of 1080p became heights: 4K asked
    // for by the user 2026-10-23; 8K = 4K supersampled on a 4K screen)
    enum { RES_MATCH_AT = 3, NRES = 5 + N_RES_LINES };
    static const char *res[NRES] = {"25%", "50%", "75%", "Match display", "Dynamic"};
    static const int res_mode[5] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC};
    for (int i = 0; i < N_RES_LINES; i++) res[5 + i] = g_res_names[i];
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < 5; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        for (int i = 0; i < N_RES_LINES; i++)
            if (g_settings.res_mode == RES_FIXED && g_settings.res_lines == g_res_lines[i]) ri = 5 + i;
        double rw, rh;
        output_scale_render_size(&rw, &rh);
        char d[700];
        int n = snprintf(d, sizeof d, "How sharp the 3D image is. Match display: your screen's own resolution (a 4K "
                                      "screen renders 4K; a wider screen renders at its own height). Dynamic: as sharp "
                                      "as your GPU keeps at full speed. 1x 1080p: the Switch's own (docked); 1.5x-4x: "
                                      "that many times its lines, as Eden counts its resolution (2x = 4K), whatever the "
                                      "window - more than the screen has is scaled down (supersampling, smoother edges: "
                                      "the Area scaling filter does that best). 75%% / 50%% / 25%%: a share of the "
                                      "display, for slower machines.\n\nRendering at %.0f x %.0f.", rw, rh);
        if (g_settings.res_mode == RES_DYNAMIC)
            snprintf(d + n, sizeof d - n, " Dynamic: %.0f%% of the display right now.", output_scale_dynamic_factor() * 100);
        if (opt_choice("Internal resolution", &ri, res, NRES, RES_MATCH_AT, d, false)) {
            if (ri < 5) g_settings.res_mode = res_mode[ri];
            else g_settings.res_mode = RES_FIXED, g_settings.res_lines = g_res_lines[ri - 5];
        }
    }
    // NVIDIA DLSS (runtime/nvn/dlss.h): offered when 3dworldrecomp_ngx.dll is next to the executable (Windows) or it was
    // built in (Linux); it takes over from the upscaler and anti-aliasing below, which stay for when it can't run
    bool dl_on = false;
    if (dlss_compiled()) {
        bool avail = dlss_available();
        char d[900];
        snprintf(d, sizeof d,
                 "NVIDIA's AI upscaling and anti-aliasing, on GeForce RTX graphics cards. It builds each frame from "
                 "several rendered ones, so a lower internal resolution still looks sharp, and edges are smooth. "
                 "While it's on it replaces the upscaler and anti-aliasing below. At Match display it only "
                 "anti-aliases (DLAA).\n\nTurning and walking stay sharp; things that move on their own (enemies, "
                 "fireballs) can leave faint trails.\n\nDLSS: %s", dlss_status());
        if (!avail && !g_settings.dlss) opt_disable_next();
        opt_toggle("NVIDIA DLSS", &g_settings.dlss, false, d);
        dl_on = g_settings.dlss && avail;
    }
    // AMD FSR 1 next to bilinear, and FSR 3 / FSR 4 where AMD's runtime runs them on this GPU (runtime/nvn/fsr.h): those
    // take over from the anti-aliasing below too, and work at Match display (anti-aliasing only, like DLAA)
    bool fsr_t = false;  // (FSR 3 / 4 takes the frames)
    bool fsr1 = false;   // (FSR 1 chosen, or FSR 3 / 4 in its place: its sharpness applies)
    {
        // (Eden's window adapting filters: exec.c post_process / shaders.c scale_*)
        const char *ups[12];
        int upv[12], nu = 0;
        bool f3 = fsr_available(3), f4 = fsr_available(4);
        ups[nu] = "Bilinear", upv[nu++] = UPSCALE_BILINEAR;
        ups[nu] = "Nearest neighbor", upv[nu++] = UPSCALE_NEAREST;
        ups[nu] = "Bicubic", upv[nu++] = UPSCALE_BICUBIC;
        ups[nu] = "Gaussian", upv[nu++] = UPSCALE_GAUSSIAN;
        ups[nu] = "Lanczos", upv[nu++] = UPSCALE_LANCZOS;
        ups[nu] = "Area", upv[nu++] = UPSCALE_AREA;
        ups[nu] = "AMD FSR 1", upv[nu++] = UPSCALE_FSR1;
        if (f3) ups[nu] = "AMD FSR 3", upv[nu++] = UPSCALE_FSR3;
        if (f4) ups[nu] = "AMD FSR 4", upv[nu++] = UPSCALE_FSR4;
        int eff = g_settings.upscaler;  // (what runs: FSR 4 -> FSR 3 -> FSR 1 where one isn't there, as exec.c tu_kind)
        if (eff == UPSCALE_FSR4 && !f4) eff = UPSCALE_FSR3;
        if (eff == UPSCALE_FSR3 && !f3) eff = UPSCALE_FSR1;
        int ui = 6;
        for (int i = 0; i < nu; i++) if (upv[i] == eff) ui = i;
        fsr_t = !dl_on && (eff == UPSCALE_FSR3 || eff == UPSCALE_FSR4);
        fsr1 = !dl_on && (eff == UPSCALE_FSR1 || eff == UPSCALE_FSR3 || eff == UPSCALE_FSR4);
        char udm[2400];
        size_t n = (size_t)snprintf(udm, sizeof udm,
                 "How the game image is scaled to the window when its resolution isn't the window's (Eden's window "
                 "adapting filter). AMD FSR 1: edge-aware upscaling and sharpening, the sharpest; its sharpness is "
                 "below. Bilinear: plain and soft. Nearest neighbor: blocky, every pixel kept. Bicubic: sharper than "
                 "bilinear. Gaussian: soft and smooth. Lanczos: the sharpest of the plain filters, with a faint halo "
                 "along hard edges. Area: the best for scaling down (an internal resolution above your screen's) - "
                 "each pixel the average of what it covers.");
        if (f3 && n < sizeof udm)
            n += (size_t)snprintf(udm + n, sizeof udm - n,
                 "\n\nAMD FSR 3: builds each frame from several rendered ones, so a lower internal resolution still "
                 "looks sharp and edges are smooth. It replaces the anti-aliasing below, and at Match display it only "
                 "anti-aliases. Runs on any graphics card.");
        if (f4 && n < sizeof udm)
            n += (size_t)snprintf(udm + n, sizeof udm - n,
                 "\n\nAMD FSR 4: the same with AMD's AI model - sharper and steadier, for a little more GPU time. On "
                 "AMD Radeon graphics.");
        if ((f3 || f4) && n < sizeof udm)
            n += (size_t)snprintf(udm + n, sizeof udm - n,
                 "\n\nTurning and walking stay sharp; things that move on their own (enemies, fireballs) can leave faint "
                 "trails. Menus and movies use FSR 1.");
#ifdef _WIN32
        if (n < sizeof udm) n += (size_t)snprintf(udm + n, sizeof udm - n, "\n\nAMD FSR 3 / 4: %s.", fsr_status());
#endif
        if (dl_on) {
            if (n < sizeof udm) snprintf(udm + n, sizeof udm - n, "\n\nNot used while NVIDIA DLSS is on.");
            opt_disable_next();
        } else if (g_settings.res_mode == RES_MATCH && n < sizeof udm) {
            snprintf(udm + n, sizeof udm - n, "\n\nAt Match display the image isn't scaled: only FSR 1's sharpening "
                     "(when Sharpen at native resolution is on)%s does something.", f3 || f4 ? " and FSR 3 / 4 (they anti-alias)" : "");
        }
        if (opt_choice("Scaling filter", &ui, ups, nu, 6, udm, false)) g_settings.upscaler = upv[ui];
    }
    if (!fsr1) opt_disable_next();
    opt_int("FSR sharpness", &g_settings.fsr_sharpness, 0, 100, 5, 90, "%d%%",
            "How much AMD FSR 1 sharpens (its RCAS pass): 100% the most, 0% the least. 90% is AMD's own setting. Eden "
            "calls it FSR Sharpness too.");
    if (!fsr1) opt_disable_next();
    opt_toggle("Sharpen at native resolution", &g_settings.sharpen_native, false,
               "FSR 1's sharpening also when the image isn't scaled - at Match display, or an internal resolution that "
               "fills the window exactly (4K on a 4K screen) - as Eden's FSR filter does at any resolution.");
    if (dl_on || fsr_t) opt_disable_next();
    {   // (Eden's three: exec.c post_process)
        static const char *const aan[] = {"Off", "FXAA", "SMAA"};
        static const int aav[] = {AA_OFF, AA_FXAA, AA_SMAA};
        int ai = 0;
        for (int i = 0; i < 3; i++) if (aav[i] == g_settings.antialias) ai = i;
        char ad[700];
        snprintf(ad, sizeof ad, "Smooths jagged edges of the game image before it is scaled to the window. SMAA finds the edges "
                 "and blends only along them, so textures stay sharp. FXAA: quicker and softer - it blurs a little "
                 "along every edge it finds, fine detail too. Most useful at a lower internal resolution; Eden's "
                 "\"2x SMAA\" is 2x 4K with SMAA.%s",
                 dl_on ? "\n\nNot used while NVIDIA DLSS is on." : fsr_t ? "\n\nNot used while AMD FSR 3 / 4 is on: it anti-aliases." : "");
        if (opt_choice("Anti-aliasing", &ai, aan, 3, 0, ad, false)) g_settings.antialias = aav[ai];
    }
    {
        static const char *const af[] = {"Game's own", "2x", "4x", "8x", "16x"};
        static const int levels[] = {0, 2, 4, 8, 16};
        int ai = 4;
        for (int i = 0; i < 5; i++) if (levels[i] == g_settings.aniso) ai = i;
        if (opt_choice("Texture filtering", &ai, af, 5, 4,
                       "Anisotropic filtering: floors, walls and paths seen at a shallow angle stay sharp into the "
                       "distance instead of blurring. 16x is the sharpest and costs next to nothing on a recent GPU. "
                       "Game's own: the Switch's filtering.", false))
            g_settings.aniso = levels[ai];
    }
    opt_section("Advanced");
    // (runtime/nvn/vulkan/turbo.c. Eden's other advanced and extra graphics options - GPU accuracy, dynamic state,
    // descriptor indexing, unswizzling, buffer history, the rescale and bloom hacks, ASTC decoding, VRAM use, DRAM size,
    // fast GPU time - tune how an emulator turns the Switch's GPU work into the PC's; 3DNewWorld renders the game's
    // work natively, so they have nothing to act on here)
    {
        char d[800];
        snprintf(d, sizeof d,
                 "Keeps your graphics card at its top clocks by giving it a little work of its own all the time, as "
                 "Eden's option does. A light game on a fast card leaves it idle most of each frame, and the card "
                 "clocks down between frames - a busier frame then starts slow. With this on, frame times are "
                 "steadier. It costs power and heat; leave it off on a laptop or a Steam Deck.\n\nOff in online co-op "
                 "and Online Play while you're in a room: a graphics card fault there ends the session for "
                 "everyone.%s", netplay_view_locked() ? k_in_room : "");
        bool own = false;
        opt_toggle("Force maximum GPU clocks", room_row(&g_settings.gpu_max_clocks, &own), false, d);
    }
    // (No "Pre-load shaders" any more: the pre-load always runs and the game waits for it - runtime/nvn/vulkan/exec.c
    // vk_preload_start; the user, 2026-11-28: "make sure shaders are compiled mandatory for this game")
    // (texture mods: the Mods tab; LAS Recomp's "Remove blur" and "Hide Hero Mode icon" are gone: Link's Awakening only)
    // Steam Deck presets (settings.c settings_steam_deck_preset; a Deck's first start takes the full-resolution one).
    // Both set 60 fps: 3D World steps once a frame, and drops to its own 30 fps mode, at full speed, when frames don't
    // fit 60 (exec.c frame pacing) - the "steady 30 fps" name promised a frame rate the preset doesn't set.
    opt_section(settings_on_steam_deck() ? "Steam Deck" : "Steam Deck / handhelds");
    if (opt_button("Preset: full resolution",
                   "Sets the options above for a Steam Deck (or a similar handheld): rendered at the screen's own "
                   "resolution (1280 x 720 on the Deck), 4x texture filtering, no anti-aliasing. 60 fps where the "
                   "handheld keeps up (World 1-1 does on the Deck); where it doesn't, the game switches to its own "
                   "30 fps mode, at full game speed. The sharpest picture."))
        settings_steam_deck_preset(30);
    if (opt_button("Preset: 60 fps",
                   "Sets the options above for 60 fps on a Steam Deck: rendered at 75% of the screen's resolution "
                   "(960 x 540 on the Deck) and scaled up with AMD FSR 1, 2x texture filtering, no anti-aliasing. "
                   "Lighter than the full resolution preset, so 60 holds in more places. Turn on Show FPS to see "
                   "whether it holds 60 where you play."))
        settings_steam_deck_preset(60);
    opt_end();
}

extern "C" bool motion_available(void);  // runtime/hle/motion.c
extern "C" const char *motion_direct(void);
#include "../hle/netplay.h"
#include "../hle/nextendo.h"
extern "C" void upnp_status(char *line, size_t n, char *addr, size_t an);  // runtime/hle/upnp.c

extern "C" const char *discord_status_text(void);  // runtime/discord.c

// Gameplay (runtime/hle/motion.c, smooth.c), live. (PrimeRecomp's cutscene skipping and suit colors aren't shown:
// their hooks are Metroid Prime's, and 3D World's aren't found yet)
static void tab_gameplay(void) {
    opt_begin("##gameplay", ImGui::GetFontSize() / 34);
    opt_section("Camera");
    {   // (runtime/hle/smooth.c smooth_fov_scale: the game's own in an online room)
        const char *room = netplay_view_locked() ? k_in_room : "";
        char d[800];
        snprintf(d, sizeof d,
                 "How much the camera takes in, as a share of the game's own view: above 100%% wider, below "
                 "narrower. The game's cameras change their view as you play, and this scales whatever they "
                 "choose.\n\nIn online co-op and Online Play it is the game's own while you're in a room.%s", room);
        int own = 100;
        opt_int("Field of view", room_row(&g_settings.fov_scale, &own), FOV_SCALE_MIN, FOV_SCALE_MAX, 5, 100, "%d%%", d);
    }
    opt_section("Motion");
    {
        char d[1100], src[96];
        const char *direct = motion_direct();
        if (direct) snprintf(src, sizeof src, "the %s's own gyro, read beside Steam Input", direct);
        else snprintf(src, sizeof src, "%s", motion_available() ? "gyro found" : "no gyro found");
        snprintf(d, sizeof d, "Your controller's gyro is the game's motion sensor, as a Joy-Con's or a Pro "
                              "Controller's is on the Switch: R shows the touch cursor and touches with it, and the "
                              "cursor follows where you point the controller (L recenters it); whatever else the game "
                              "moves by tilting follows it too.\n\n"
                              "A gyro is on the Steam Deck, Steam Controller, DualSense, DualShock 4, Switch Pro "
                              "Controller and Joy-Con (Xbox controllers have none: Stick pointer moves the cursor "
                              "then). Played through Steam Input too: Steam's stand-in controller has no gyro, so the "
                              "real one's is read directly, and Steam keeps the buttons and sticks.\n\nYour controller: "
                              "%s.", src);
        opt_toggle("Gyro", &g_settings.gyro, true, d);
        if (!g_settings.gyro) opt_disable_next();
        opt_toggle("Stick pointer", &g_settings.stick_pointer, true,
                   "Hold R and the left stick moves the touch cursor without touching what it passes over; it "
                   "touches where you stop it, for as long as R stays held. The player stands still meanwhile. "
                   "With or without a gyro. L recenters the cursor.");
        if (!g_settings.gyro || !g_settings.stick_pointer) opt_disable_next();
        opt_slider("Stick pointer speed", &g_settings.stick_pointer_speed, STICK_POINTER_MIN, STICK_POINTER_MAX, 5,
                   60, "%.0f", "How fast the left stick moves the touch cursor at full tilt.");
    }
    opt_section("Discord");
    {   // (runtime/discord.c; the words: runtime/hle/presence.c)
        char d[700];
        snprintf(d, sizeof d,
                 "Your Discord profile shows that you're playing and where - the course (\"World 1-3: Mount "
                 "Beanpole\"), the world map, Bowser's Fury's Lake Lapcat, an online co-op room - and for how long. "
                 "Only the Discord app on this computer is told.\n\nNow: %s", discord_status_text());
        opt_toggle("Discord status", &g_settings.discord, true, d);
    }
    opt_end();
}

// The phone sign-in's panel (in place of the Online tab's description while it waits): Nextendo's sign-in page as a QR
// code (Project Nayuki's encoder: runtime/qrcode.c), black on white with the 4-module margin readers need, and what to
// do. LARECOMP_LOG_QR=1 (testing) logs the code's modules once per text, to check the drawing against.
#include "../../third_party/qrcodegen/qrcodegen.h"
static void draw_phone_qr(float scale) {
    static std::string text;
    static std::vector<uint8_t> qr(qrcodegen_BUFFER_LEN_MAX);
    static bool ok;
    char url[1200];
    if (!nextendo_phone_url(url, sizeof url)) return;
    if (text != url) {
        text = url;
        std::vector<uint8_t> tmp(qrcodegen_BUFFER_LEN_MAX);
        ok = qrcodegen_encodeText(url, tmp.data(), qr.data(), qrcodegen_Ecc_LOW, qrcodegen_VERSION_MIN,
                                  qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true);
        if (ok && getenv("LARECOMP_LOG_QR")) {
            int n = qrcodegen_getSize(qr.data());
            std::string rows;
            for (int y = 0; y < n; y++, rows += '/')
                for (int x = 0; x < n; x++) rows += qrcodegen_getModule(qr.data(), x, y) ? '1' : '0';
            LOG("[qr] %d modules: %s\n", n, rows.c_str());
        }
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(w3d::navy));
    ImGui::TextUnformatted("Scan with your phone");
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, 6 * scale));
    const char *after = "Sign in on the page that opens and allow 3DNewWorld. This finishes by itself, even with the "
                        "menu closed; Cancel stops it.";
    ImVec2 avail = ImGui::GetContentRegionAvail();
    float text_h = ImGui::CalcTextSize(after, NULL, false, avail.x).y + 24 * scale;
    if (!ok) { ImGui::TextUnformatted("The code couldn't be made: use Sign in (the browser) instead."); return; }
    int n = qrcodegen_getSize(qr.data()), total = n + 8;  // (+ the margin)
    float side = fminf(avail.x, avail.y - text_h), m = floorf(side / total);  // (whole pixels a module: crisp)
    if (m < 1) m = 1;
    ImVec2 p = ImGui::GetCursorScreenPos();
    p.x = floorf(p.x + (avail.x - m * total) * 0.5f), p.y = floorf(p.y);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + m * total, p.y + m * total), IM_COL32(255, 255, 255, 255), 12 * scale);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (qrcodegen_getModule(qr.data(), x, y)) {
                ImVec2 a(p.x + (x + 4) * m, p.y + (y + 4) * m);
                dl->AddRectFilled(a, ImVec2(a.x + m, a.y + m), IM_COL32(0, 0, 0, 255));
            }
    ImGui::Dummy(ImVec2(avail.x, m * total + 12 * scale));
    ImGui::TextUnformatted(after);
}

// Online: online co-op (runtime/hle/netplay.c - the game's Local Wireless Play carried over the internet), its own tab
// since v1.1.0's Gameplay tab had it at the bottom (user 2026-12-02)
static void tab_online(void) {
    opt_begin("##online", ImGui::GetFontSize() / 34);
    if (nextendo_built()) {
        // (runtime/hle/nextendo.h: the game's own Online Play - Local/Online > Online Play - through Nextendo Network)
        opt_section("Nextendo Network");
        char st[200], d[2000];
        nextendo_status(st, sizeof st);
        snprintf(d, sizeof d,
                 "The game's own Online Play - Local/Online > Online Play: join a friend's game or make a room - "
                 "through Nextendo Network, a community-run service that stands in for Nintendo's retired servers. "
                 "Nintendo's servers are never contacted.\n\n"
                 "It needs a free Nextendo account (nextendo.network) with its e-mail confirmed and Discord linked. "
                 "Sign in opens Nextendo's page in your browser; your password goes only to Nextendo, and this "
                 "computer keeps the sign-in in nextendo_account.json next to your settings - don't share that file. "
                 "Your friends there are the friends you can play with.\n\n"
                 "Local Wireless Play below is separate and needs no account.\n\nNow: %s.", st);
        bool in = nextendo_signed_in(), busy = nextendo_busy();
        char qr[8];
        bool phone = nextendo_phone_url(qr, sizeof qr);  // (the phone sign-in waits: its QR code in the panel)
        if (!in && !nextendo_has_client_id()) opt_disable_next();
        if (opt_action("Account", busy ? "Cancel" : in ? "Sign out" : "Sign in", d, false)) {
            if (busy) nextendo_cancel();
            else if (in) nextendo_sign_out();
            else nextendo_sign_in();
        }
        if (!in) {  // (a Steam Deck's browser is a bother: user 2026-12-05)
            if (!nextendo_has_client_id() || (busy && !phone)) opt_disable_next();
            if (opt_action("Sign in with your phone", phone ? "Cancel" : "Show code",
                           "Shows a code to scan with your phone's camera: sign in on Nextendo's page there and this "
                           "computer finishes signing in by itself - no browser needed here (handy on a Steam Deck).\n\n"
                           "The page comes back through 3DNewWorld's sign-in helper, which passes the one-time code to "
                           "this copy; the code is useless without a secret that never leaves this computer.", false)) {
                if (phone) nextendo_cancel();
                else nextendo_sign_in_phone();
            }
            if (phone) opt_desc_custom(draw_phone_qr);  // (closing the menu doesn't stop it: the phone can still finish)
        }
        opt_toggle("Online Play", &g_settings.nextendo, true,
                   "On: the game's Online Play goes to Nextendo Network while you're signed in. Off: the game finds "
                   "no internet, as before, and the account stays signed in for later.");
    }
    opt_section("Room");
    {
        // (runtime/hle/netplay.c: the game's Local Wireless Play, carried over the internet - one player hosts; through
        // the port's room service by default, or straight to the host's port)
        char st[400], d[2400], addr[32], rl[8], code[8];
        netplay_status(st, sizeof st);
        bool svc = netplay_has_service();
        int mode = !svc || !strcmp(g_settings.net_mode, "port") ? 2 : !strcmp(g_settings.net_mode, "direct") ? 1 : 0;
        if (svc) {
            static const char *const modes[] = {"Private relay", "Direct first", "Host on my own port"};
            static const char *const keys[] = {"relay", "direct", "port"};
            snprintf(d, sizeof d,
                     "How the players' copies reach each other.\n\n"
                     "Direct first (the default): rooms by a code; the copies talk directly when they can - the least "
                     "lag, most of all between players near each other - and through Cloudflare's relay when they "
                     "can't. The players your copy talks to directly can find out your internet address (the game "
                     "never shows it).\n\n"
                     "Private relay: as Direct first, but play always goes through Cloudflare's relay, so no player "
                     "can find out another's address. Works on any home network; a little more lag (some 30 ms more "
                     "between players near each other).\n\n"
                     "Host on my own port: no room service - the host's router must let the others in, and they type "
                     "the host's address. Also how you play with a copy older than v1.1.0.\n\n"
                     "Private relay and Direct first can meet in a room (between a player on Private relay and any "
                     "other, play goes through the relay); Host on my own port only with itself.\n\nNow: %s.", st);
            if (opt_choice("Connection", &mode, modes, 3, 1, d)) snprintf(g_settings.net_mode, sizeof g_settings.net_mode, "%s", keys[mode]);
        }
        opt_text("Your name", g_settings.net_name, sizeof g_settings.net_name, "Player",
                 "The name the other players see: in the room list and over your character. Up to 10 characters. "
                 "The game reads it when you go into Local Wireless Play.");
        if (mode != 2) {
            netplay_room_code(code, sizeof code);
            snprintf(d, sizeof d,
                     "To join a friend's room: their room code here, then in the game Local/Online > Local Wireless "
                     "Play > Join Game. Empty: the game's room list shows the rooms their hosts made public.\n\n"
                     "To host: in the game, Local/Online > Local Wireless Play > Create Room; then \"Your room code\" "
                     "below is what your friends enter. Every player's play passes through the host's copy, so the "
                     "player with the steadiest connection (cable rather than Wi-Fi), the fastest PC and the shortest "
                     "distance to the others should host.\n\nNow: %s.", st);
            opt_text("Room code", g_settings.net_room, sizeof g_settings.net_room, "a friend's code, or empty", d);
            opt_toggle("Show my room to everyone", &g_settings.net_public, false,
                       "A room you host is listed for every player of this port who joins without a code, not only "
                       "for those you give the code to. From the next room you make.");
            opt_toggle("Join any public room", &g_settings.net_any, false,
                       "With no room code: the game's Join Game list shows only the fullest public room that still has "
                       "space, so one press joins it. Off: every public room is listed.");
            static bool show_code;
            if (!code[0]) show_code = false;
            else {
                if (opt_action("Your room code", show_code ? code : "Show",
                               "The code of the room you're hosting, for your friends. Hidden until you ask, so it stays "
                               "out of screenshots and streams.", false))
                    show_code = !show_code;
                if (opt_button("Copy my room code", "Copies the room code to the clipboard (it isn't drawn here)."))
                    SDL_SetClipboardText(code);
            }
        } else {
            upnp_status(rl, sizeof rl, addr, sizeof addr);
            snprintf(d, sizeof d,
                     "Host on my own port: no room service.\n\n"
                     "To host: in the game, Local/Online > Local Wireless Play > Create Room. Your router is asked to "
                     "open port %d (TCP and UDP) to this PC while the room is open; then \"Copy my address\" here gives "
                     "you what your friends enter. If the router won't, forward that port to this PC by hand - or play "
                     "on one home network, with this PC's local address.\n\n"
                     "To join: enter the host's address here, then Local/Online > Local Wireless Play > Join Game.\n\n"
                     "Now: %s.", g_settings.net_port, st);
            opt_text("Host to join", g_settings.net_join, sizeof g_settings.net_join, "address or address:port", d);
            opt_int("Port for hosting", &g_settings.net_port, 1024, 65535, 1, 41500, "%d", d);
            opt_toggle("Open the port on the router", &g_settings.net_upnp, true,
                       "When you host a room, ask your router (UPnP) to forward the port to this PC, for as long as the "
                       "room is open. Off: forward it on the router yourself.");
            if (addr[0] && opt_button("Copy my address",
                                      "Copies your internet address and port - what your friends enter as \"Host to "
                                      "join\" - to the clipboard. It isn't shown here, so it stays out of screenshots and videos."))
                SDL_SetClipboardText(addr);
        }
    }
    opt_section("In a room");
    {   // the players panel (runtime/hle/netplay.c measures; drawn by players_panel below)
        static const char *const shows[] = {"Off", "When there's lag", "Always"};
        NetPlayer pl[8];
        int n = netplay_players(pl, 8);
        char d[2400], rows[1400] = "";
        int o = 0;
        for (int i = 0; i < n && o < (int)sizeof rows - 160; i++) {
            const NetPlayer *p = &pl[i];
            o += snprintf(rows + o, sizeof rows - o, "\nPlayer %d%s%s: ", p->node + 1, p->node == 0 ? " (host)" : "",
                          p->me ? " (you)" : "");
            if (p->fps >= 0) o += snprintf(rows + o, sizeof rows - o, "%.0f fps, game speed %d%%, %d%% busy", p->fps, p->speed, p->load);
            else o += snprintf(rows + o, sizeof rows - o, "not measured (an older version in the room)");
            if (p->ping >= 0) o += snprintf(rows + o, sizeof rows - o, "; %d ms from you (%s)", p->ping, p->route);
        }
        snprintf(d, sizeof d,
                 "A small panel over the game with every player's frame rate and their distance from you in ms (there "
                 "and back). Every player's copy has to run at full speed (60 fps): one that can't falls behind the "
                 "others, and the game then says the connection is unstable even when it's fine - lower that copy's "
                 "graphics settings. The farther a player, the later their moves arrive.\n\n"
                 "When there's lag: it comes up while a player's game runs below full speed, a copy is near its limit "
                 "(\"busy\" near 100%%) or a player is more than 150 ms away, and goes 10 s after.\n\n%s%s",
                 n ? "Now:" : "Now: not in a room.", rows);
        opt_choice("Players' connection", &g_settings.net_overlay, shows, 3, 1, d);
    }
    opt_end();
}

static void open_mods_folder(void) {
    char *cwd = SDL_GetCurrentDirectory();
    char url[1200];
    snprintf(url, sizeof url, "file:///%s%s", cwd ? cwd : "", mods_folder());
    for (char *c = url; *c; c++) if (*c == '\\') *c = '/';
    SDL_OpenURL(url);
    SDL_free(cwd);
}

// Mods: emulator mods (runtime/mods.c - game files and cheat files made for Ryujinx / yuzu and the Switch, a folder
// each in mods/: switched on and off, in order) and texture mods (runtime/nvn/vulkan/texmods.c)
static void cheat_files_section(void);  // (below: the Mods tab ends with the cheat files)
static void tab_mods(void) {
    if (ImGui::IsWindowAppearing()) mods_scan();  // (the folder as it is when the tab opens)
    opt_begin("##mods", ImGui::GetFontSize() / 34);
    opt_section("Emulator mods");
    static const char *how =
        "Mods made for the Switch emulators (Ryujinx, yuzu and its successors) or a modded Switch: game file mods from "
        "GameBanana and similar sites, and Atmosphere cheat files.\n\nTo add one, open the mods folder (below) and "
        "unpack the mod's archive into a folder of its own there. Its romfs or cheats folder can be right inside that "
        "folder, or where an archive for the Switch's SD card has it (atmosphere\\contents\\010028600EBDA000\\romfs); "
        "3DNewWorld finds it either way. Mods made for your version of Super Mario 3D World + Bowser's Fury "
        "(1.0.0 or 1.2.2: a code mod is made for one).";
    int n = mods_count(), move_from = -1, move_to = -1;  // (a move: after the rows - the row keeps its id, and the cursor)
    if (!n) opt_action("No mods in the mods folder", "", how, false);
    for (int i = 0; i < n; i++) {
        ModInfo m;
        if (!mods_info(i, &m)) break;
        char d[2400], parts[600] = "", value[32];
        if (m.romfs[0]) {
            size_t l = strlen(parts);
            if (m.counted)
                snprintf(parts + l, sizeof parts - l, "Game files: %d - at the game's last start %d of the game's "
                         "files replaced, %d added%s.\n", m.romfs_files, m.replaced, m.added,
                         m.covered ? " (a higher mod has some of the same files: its are used)" : "");
            else snprintf(parts + l, sizeof parts - l, "Game files: %d.\n", m.romfs_files);
        }
        if (m.cheats[0]) {
            size_t l = strlen(parts);
            snprintf(parts + l, sizeof parts - l, "Cheat files: %d (switched in the Cheats tab).\n", m.cheat_files);
        }
        if (m.exefs[0]) {
            size_t l = strlen(parts);
            snprintf(parts + l, sizeof parts - l, "Code patches (.ips, .pchtxt): %d - not used: the game's code is "
                     "compiled ahead of time, from the game files as they are.\n", m.exefs_files);
        }
        snprintf(d, sizeof d, "%s\nA or click: on / off. X (PlayStation: square) or Ctrl+Up: higher; Y (triangle) or "
                 "Ctrl+Down: lower. When two mods have the same game file, the higher one's is used.\n\nChanges are "
                 "used from the game's next start (Quit tab: Quit to Start Screen, then PLAY).",
                 parts);
        snprintf(value, sizeof value, "%d.", i + 1);  // (its place in the order, then its check box)
        if (opt_check(m.name, m.on, value, d, false)) { mods_set_on(i, !m.on); settings_save(); }
        if (ImGui::IsItemFocused()) {
            // (X and Y, as key_from_pad has them: GamepadFaceUp / R3. FaceUp is also ImGui's "activate" - it switched
            // the mod: the row's while it has the cursor)
            ImGui::SetKeyOwner(ImGuiKey_GamepadFaceUp, ImGui::GetItemID());
            ImGuiIO &io = ImGui::GetIO();
            if (io.KeyCtrl)  // (Ctrl+Up / Down move the mod, not the cursor)
                for (ImGuiKey k : {ImGuiKey_UpArrow, ImGuiKey_DownArrow}) ImGui::SetKeyOwner(k, ImGui::GetItemID());
            bool up = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false) || (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_UpArrow, false));
            bool down = ImGui::IsKeyPressed(ImGuiKey_GamepadR3, false) || (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_DownArrow, false));
            int to = up ? i - 1 : down ? i + 1 : i;
            if (to != i && to >= 0 && to < n) move_from = i, move_to = to;
        }
    }
    if (move_from >= 0) { mods_move(move_from, move_to); settings_save(); }
    if (opt_button("Open the mods folder", n ? how : "Opens the mods folder, in 3DNewWorld's folder: where mods go."))
        open_mods_folder();
    opt_section("Texture mods");
    {   // (runtime/nvn/vulkan/texmods.c)
        char d[1100];
        snprintf(d, sizeof d,
                 "Draws image files from the mods folder in place of the game's own textures: texture packs made for "
                 "3DNewWorld. Each file is named after the texture it replaces, the way Dump textures names them "
                 "(tex_<size>_<name>), in any folders under mods. PNG, or DDS (BC1 to BC7: smaller and faster for "
                 "big packs); bigger than the original is fine. Packs for the Wii U game (Cemu's) don't fit the "
                 "Switch version's textures.\n\nFrom the next start. Found: %d replacement texture%s.",
                 texmods_count(), texmods_count() == 1 ? "" : "s");
        if (opt_toggle("Texture mods", &g_settings.texture_mods, true, d)) settings_save();
        if (opt_toggle("Dump textures", &g_settings.dump_textures, false,
                       "For making texture mods: every texture the game loads, as you play, is saved to the "
                       "dump\\textures folder as a PNG named the way the mods folder wants it. Find the one you want to "
                       "change, edit it (any size), and put it in mods.\n\nEach texture is saved once; loading is "
                       "slower while this is on."))
            settings_save();
    }
    cheat_files_section();
    opt_end();
}

// The emulator mods' Atmosphere cheat files (runtime/hle/atmocheats.c): each cheat switched on / off; master cheats
// always on; those that can't run here, with why
static void cheat_files_section(void) {
    if (ImGui::IsWindowAppearing()) { mods_scan(); atmo_cheats_load(); }  // (the files as they are when the tab opens)
    opt_section("Cheat files");
    char how[900];
    snprintf(how, sizeof how,
             "Atmosphere cheat files - the cheats made for a modded Switch and the emulators - in an emulator mod's "
             "cheats folder (above), named %s for your version of the game. Cheats that change memory work; "
             "those that change the game's code can't, as it's compiled ahead of time here.\n\nNew files are read "
             "when this tab opens; cheats run 12 times a second while you play.",
             atmo_cheats_file()[0] ? atmo_cheats_file() : "<build id>.txt");
    int n = atmo_cheats_count();
    if (!n) { opt_action("No cheat files in the mods", "", how, false); return; }
    for (int i = 0; i < n; i++) {
        AtmoCheat c;
        if (!atmo_cheat_info(i, &c)) break;
        char d[1500], label[480];
        snprintf(label, sizeof label, "%s", c.name);
        switch (c.kind) {
        case ATMO_HEADING:
            opt_disable_next();
            opt_action(label, "", how, false);
            continue;
        case ATMO_MASTER:
            snprintf(d, sizeof d, "From %s. A master cheat: always on, as on the Switch (the file's {...} entry).\n\n%s",
                     c.mod, how);
            opt_disable_next();
            opt_action(label, "Always", d, false);
            continue;
        case ATMO_CODE: case ATMO_UNSUPPORTED:
            snprintf(d, sizeof d, "From %s. Can't run here: %s.\n\n%s", c.mod, c.note, how);
            opt_disable_next();
            opt_action(label, "-", d, false);
            continue;
        default:
            snprintf(d, sizeof d, "From %s.\n\n%s", c.mod, how);
            if (opt_check(label, c.on, "", d, false)) { atmo_cheat_set(i, !c.on); settings_save(); }
        }
    }
}

// Cheats: virtual amiibo (runtime/hle/amiibo.c) - a figure touched to player 1's controller for the game to read
extern "C" int amiibo_count(void);
extern "C" const char *amiibo_name(int i);
extern "C" const char *amiibo_what(int i);
extern "C" void amiibo_touch(int i);
extern "C" void amiibo_status(char *out, size_t n);
static void tab_cheats(void) {
    opt_begin("##cheats", ImGui::GetFontSize() / 34);
    opt_section("Movement");
    {   // (runtime/hle/smooth.c step_options / player_hook: the game's own in an online room)
        const char *room = netplay_view_locked() ? k_in_room : "";
        char d[800];
        bool own = false;
        snprintf(d, sizeof d,
                 "Mario and friends run, jump and fall as in the Wii U original: the Switch version made them "
                 "faster. The switch is the game's own.\n\nOff in online co-op and Online Play while you're in a "
                 "room: every player's game has to move the same, or the game ends the session.%s", room);
        opt_toggle("Wii U movement and physics", room_row(&g_settings.wiiu_physics, &own), false, d);
        snprintf(d, sizeof d,
                 "The left stick moves the character in any direction you point it. The game otherwise pulls a "
                 "direction close to one of the eight (up, down, the sides and the diagonals) onto it.\n\nOff in "
                 "online co-op and Online Play while you're in a room: every player's game has to move the same, or "
                 "the game ends the session.%s", room);
        opt_toggle("360-degree movement", room_row(&g_settings.analog_360, &own), false, d);
    }
    opt_section("amiibo");
    char st[128];
    amiibo_status(st, sizeof st);
    for (int i = 0; i < amiibo_count(); i++) {
        char d[900];
        snprintf(d, sizeof d,
                 "%s\n\nPuts a %s amiibo on player 1's controller, as on the Switch: no figure needed. Then, in a "
                 "course or in Bowser's Fury, hold Left on the d-pad (the game's amiibo button): the game reads it as "
                 "you do. Not in local wireless or online play.\n\nNow: %s.", amiibo_what(i), amiibo_name(i), st);
        char label[64];
        snprintf(label, sizeof label, "Scan %s", amiibo_name(i));
        if (opt_button(label, d)) amiibo_touch(i);
    }
    opt_end();
}

extern "C" const char *rumble_output_name(void);  // runtime/hle/rumble.c
extern "C" int audio_output_channels(int *device_ch);  // runtime/services/audio.c

static const char *channels_name(int ch) {
    switch (ch) {
    case 1: return "mono";
    case 2: return "stereo";
    case 3: return "2.1";
    case 4: return "quad";
    case 5: return "4.1";
    case 6: return "5.1";
    case 7: return "6.1";
    case 8: return "7.1";
    }
    return "unknown";
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%",
                   "The game's volume. 100% is the game's own level; above it, louder."))
        g_settings.volume = pct / 100.0f;
    {   // (runtime/services/audio.c out_channels / speaker_layout)
        const char *outs[SPEAKERS_COUNT] = {"Auto", "Stereo", "5.1 surround", "7.1 surround"};
        int dev, out = audio_output_channels(&dev);  // (0 on the start screen: the game's sound isn't open yet)
        char now[200] = "", desc[1000];
        if (out && dev && dev != out)
            snprintf(now, sizeof now, "\n\nPlaying now: %s, mixed to your %s output.", channels_name(out), channels_name(dev));
        else if (out)
            snprintf(now, sizeof now, "\n\nPlaying now: %s.", channels_name(out));
        snprintf(desc, sizeof desc,
                 "The game mixes its sound in 5.1 surround - front, center, rear and subwoofer - as a Switch does for a "
                 "TV or receiver with surround sound. Auto: as your sound output is set up (on Windows: Sound "
                 "settings, the output's speaker setup) - stereo on headphones and most TVs and monitors. Stereo: the "
                 "center and rear folded into the two sides. 5.1 surround: the game's six channels as they are. 7.1 "
                 "surround: the same on eight speakers, each rear channel shared by the side and back speakers (the "
                 "game has no 7.1 mix of its own).%s", now);
        opt_choice("Speakers", &g_settings.speakers, outs, SPEAKERS_COUNT, SPEAKERS_AUTO, desc);
    }
    opt_toggle("Room reverb", &g_settings.reverb, true,
               "The game's echo in caves, ruins and big rooms.");
    // (LAS Recomp's "Movie audio" isn't shown; 3dnewworld.ini movie_audio still mutes the game's movies)
    // (Rumble: the Controls tab, where players look for it - issue #9)
    opt_end();
}

// Save sync (runtime/savesync.h), when it's on, under Quit: where it stands; when this device and another both changed
// the save, the choice - each asked again, as Quit's are; Try again when the server couldn't be reached
static void sync_rows(void) {
    static int ask;  // 0: the two choices; 1: keep this device's?; 2: use the server's?
    RecompSavesStatus st;
    recomp_saves_status(&st);
    if (st.phase == RECOMP_SAVES_OFF) return;
    bool conflict = st.phase == RECOMP_SAVES_CONFLICT;
    if (!conflict || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ask = 0;
    char sides[640] = "", desc[1000];
    if (conflict) savesync_sides(&st, sides, sizeof sides);
    snprintf(desc, sizeof desc, "%s%s%s", st.text, sides[0] ? "\n\n" : "", sides);
    opt_section("Save sync");
    opt_action("Save server", savesync_word(&st), desc);
    if (conflict) {
        char dk[900], du[900];
        snprintf(dk, sizeof dk, "This device's save goes up to the server; the server's stays in its history.\n\n%s", sides);
        snprintf(du, sizeof du, "The server's save replaces this device's, which is kept as a backup%s.\n\n%s",
                 st.booted ? " - the next time the game starts (it has its save already)" : "", sides);
        if (!ask) {
            if (opt_action("Keep this device's save", "", dk)) ask = 1;
            if (opt_action("Use the server's save", "", du)) ask = 2;
        } else {
            if (opt_action(ask == 1 ? "Yes, keep this device's save" : "Yes, use the server's save", "", ask == 1 ? dk : du)) {
                if (ask == 1) recomp_saves_keep_local();
                else recomp_saves_use_server();
                ask = 0;
            }
            if (opt_action("Cancel", "", "Decides later. Nothing goes up to the server until then.")) ask = 0;
        }
    } else if (st.phase == RECOMP_SAVES_OFFLINE || st.phase == RECOMP_SAVES_FAILED) {
        if (opt_action("Try again", "", "Asks the save server again now.")) recomp_saves_retry();
    }
}

// Quit: back to the start screen (the game reboots to it - 3DNewWorld's own since 2026-10-23; e12a7f6 had a
// "Restart Game" here while it was still LAS Recomp's) or out to the desktop. Each asks first (progress since the
// last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: start screen?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? "\n\nProgress since your last save is lost." : "";
    char d1[200], d2[200];
    snprintf(d1, sizeof d1, "Leaves the game for the 3DNewWorld start screen (PLAY starts it again).%s", lost);
    snprintf(d2, sizeof d2, "Closes 3DNewWorld.%s", lost);
    opt_begin("##quit", scale);
    opt_section("Quit");
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already on it)
        if (opt_action("Quit to Start Screen", "", in_game ? d1 : "You're on the start screen.")) ask = 1;
        if (opt_action("Quit to Desktop", "", d2)) ask = 2;
    } else {
        if (opt_action(ask == 1 ? "Yes, quit to Start Screen" : "Yes, quit to Desktop", "", ask == 1 ? d1 : d2)) {
            settings_save();
            if (ask == 1) {
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
        if (opt_action("Cancel", "", "Stays where you are.")) ask = 0;
    }
    sync_rows();
    opt_end();
}

// The controller's sticks: each one's dead zone (runtime/hle/input.c dead_zone), with a picture of where the stick is
// - full tilt the ring, the dead zone the shaded middle, the dot lit once it's past it.
extern "C" bool input_raw_sticks(float out[4]);
static void sticks_section(void) {
    float k = ImGui::GetFontSize() / 34;
    float raw[4];
    bool have = input_raw_sticks(raw);
    static const char *const names[2] = {"Left stick dead zone", "Right stick dead zone"};
    ImDrawList *dl = ImGui::GetWindowDrawList();
    for (int i = 0; i < 2; i++) {
        if (i) ImGui::SameLine(0, 48 * k);
        ImGui::BeginGroup();
        float r = 52 * k, dz = g_settings.deadzone[i];
        ImVec2 o = ImGui::GetCursorScreenPos(), c(o.x + r, o.y + r);
        dl->AddCircleFilled(c, r, w3d::panel);
        dl->AddCircle(c, r, IM_COL32(196, 196, 196, 255), 0, 2.5f * k);
        if (dz > 0) dl->AddCircleFilled(c, fmaxf(r * dz, 2 * k), IM_COL32(190, 214, 232, 255));
        if (i == 0 && g_settings.straight_deg > 0) {  // (the straight-ahead wedges: up and down)
            float a = g_settings.straight_deg * 3.14159265f / 180;
            for (int s = -1; s <= 1; s += 2)
                dl->AddTriangleFilled(c, ImVec2(c.x - r * sinf(a), c.y + s * r * cosf(a)),
                                      ImVec2(c.x + r * sinf(a), c.y + s * r * cosf(a)), IM_COL32(214, 228, 240, 255));
        }
        float m = 0;
        if (have) {
            float x = raw[2 * i], y = raw[2 * i + 1];
            m = sqrtf(x * x + y * y);
            float s = m > 1 ? 1 / m : 1;  // (a square stick's corners: drawn on the ring)
            dl->AddCircleFilled(ImVec2(c.x + x * s * r, c.y - y * s * r), 6 * k,
                                m > dz ? w3d::red : IM_COL32(150, 150, 150, 255));
        }
        ImGui::Dummy(ImVec2(2 * r, 2 * r));
        ImGui::SameLine(0, 16 * k);
        ImGui::BeginGroup();
        ImGui::TextUnformatted(names[i]);
        float pct = roundf(dz * 100);
        char id[16];
        snprintf(id, sizeof id, "##dz%d", i);
        ImGui::SetNextItemWidth(220 * k);
        if (ImGui::SliderFloat(id, &pct, 0, DEADZONE_MAX * 100, "%.0f%%")) g_settings.deadzone[i] = roundf(pct) / 100;
        if (ImGui::IsItemDeactivatedAfterEdit()) settings_save();
        if (have) ImGui::TextColored(theme::text_dim, "Stick at %.0f%%", fminf(m, 1) * 100);
        else ImGui::TextColored(theme::text_dim, "No controller");
        ImGui::EndGroup();
        ImGui::EndGroup();
    }
    hint("A stick inside its dead zone counts as let go: one that rests a little off its middle - most do - no longer "
         "moves Mario or turns the camera. Past it the stick counts up from zero, so full tilt is still full. 5% to "
         "start with; raise it if the dot stays lit with the stick let go, lower it if small moves are lost.");
    // (PrimeRecomp's "Left stick straight ahead" isn't shown: it was for Metroid's Classic controls, where the stick
    // turns Samus; 3dnewworld.ini left_stick_straight still sets it)
}

// Report a bug (runtime/report.c): the Bug report form's questions, the log to send with it, and sending it to the
// project's GitHub Issues under the player's own GitHub account - the log always goes with it (no log, no report).
// The same page on the start screen's Settings and in the game (where this run's log is the one by default).
static std::string when_text(int64_t t) {  // "Nov 21, 18:23"
    time_t tt = (time_t)t;
    struct tm *lt = localtime(&tt);
    char b[64] = "";
    if (lt) strftime(b, sizeof b, "%b %d, %H:%M", lt);
    return b;
}

static void open_file(const char *path) {  // (its own program: a text editor for a log, the file manager for a folder)
    char url[1200];
    snprintf(url, sizeof url, "file://%s%s", path[0] == '/' ? "" : "/", path);
    for (char *c = url; *c; c++) if (*c == '\\') *c = '/';
    SDL_OpenURL(url);
}

static void tab_report(bool in_game) {
    static ReportForm f;  // (kept while 3DNewWorld runs: closing the menu doesn't lose what was typed)
    static bool own_copy, log_ok, setup_filled, shot_test = getenv("LARECOMP_REPORT_TEST") != NULL;
    static int log_sel = -1, was_state = -1;
    if (!setup_filled) {
        report_setup_text(f.setup, sizeof f.setup);
        setup_filled = true;
        if (shot_test) {  // (test: a page filled in, for a screenshot)
            snprintf(f.title, sizeof f.title, "The game froze when the Warp Pipe in World 1-2 took me underground");
            snprintf(f.what, sizeof f.what, "The picture stopped for about five seconds and the sound stuttered.");
            snprintf(f.where, sizeof f.where, "World 1-2, the first green Warp Pipe after the checkpoint flag. Every time.");
        }
    }
    ReportState rs;
    report_state(&rs);
    ReportLog logs[REPORT_LOGS];
    int nlogs = report_logs(logs);
    if (log_sel < 0 || log_sel >= nlogs) log_sel = !in_game && nlogs > 1 ? 1 : 0;  // (the start screen: the run before)
    // the code shown: GitHub's page opens; on the start screen the code goes on the clipboard too, to paste there (SDL's
    // clipboard is the main thread's: the in-game menu is drawn on the render thread)
    static bool clipped;
    if (rs.state == REP_AUTHORIZE && was_state != REP_AUTHORIZE) {
        clipped = !in_game && SDL_SetClipboardText(rs.user_code);
        SDL_OpenURL(rs.verify_url);
    }
    was_state = rs.state;
    float scale = ImGui::GetFontSize() / 34;  // (as the other option-row pages)

    opt_begin("##report", scale);
    opt_section("Your report");
    auto text_row = [&](const char *label, char *buf, size_t cap, const char *desc) {
        std::string d = desc;
        if (buf[0]) d += std::string("\n\nNow: ") + buf;
        opt_text(label, buf, cap, "Not filled in", d.c_str());
    };
    text_row("Title", f.title, sizeof f.title, "The issue's title: a few words on what went wrong, e.g. \"Freeze when "
             "entering 1-2's Warp Pipe\". One problem per report, please.");
    text_row("What happened", f.what, sizeof f.what, "What you saw or heard, and what you expected instead.");
    text_row("Where and how", f.where, sizeof f.where, "Where, and how to make it happen: the course (1-2, Lake Lapcat...) or the "
             "menu, cutscene or start screen, and the moment. Does it happen every time? The steps to get there help a lot.");
    text_row("Your setup", f.setup, sizeof f.setup, "Filled in from what 3DNewWorld knows: your controller, whether you "
             "started it from Steam, your display, the frame rate, HDR, the upscaler, mods and your graphics card. Add your "
             "CPU, the aspect ratio you play at, or anything else that may matter.");

    opt_section("The log");
    for (int i = 0; i < nlogs; i++) {
        char label[160], desc[600];
        long long kb = (logs[i].size + 1023) / 1024;  // (a few bytes: 1 KB, not 0)
        if (logs[i].this_run)
            snprintf(label, sizeof label, "This run's log  (%lld KB)", kb);
        else
            snprintf(label, sizeof label, "%s  (%s, %lld KB)",
                     i == (logs[0].this_run ? 1 : 0) ? "The run before's log" : "An earlier run's log",
                     when_text(logs[i].modified).c_str(), kb);
        std::string which = logs[i].this_run ? "the log of the run you're in now"
                                             : "last written " + when_text(logs[i].modified);
        snprintf(desc, sizeof desc, "%s - %s. Send the log of the run where the problem happened: each start of "
                 "3DNewWorld writes a new log, named by its date and time, and keeps the newest 10, so after a crash or "
                 "a freeze it's the run before's. It's sent along with the report, always, with your home folder written "
                 "as ~ in it.", logs[i].name, which.c_str());
        if (opt_radio(label, log_sel == i, desc)) log_sel = i;
    }
    if (!nlogs) {
        opt_disable_next();
        opt_action("No log found", "", "3DNewWorld couldn't write a log in this run (its logs folder can't be written), "
                   "and there's none from an earlier run. A report can't be sent without one.");
    } else if (opt_action("Open the log", "", "Opens the chosen log, so you can see what's sent.")) {
        open_file(logs[log_sel].path);
    }

    opt_section("Before you send it");
    if (opt_check("My own copy of the game", own_copy, "", "I'm playing my own copy of Super Mario 3D World + "
                  "Bowser's Fury for Nintendo Switch, version 1.0.0 or 1.2.2."))
        own_copy = !own_copy;
    if (opt_check("The log is from the problem's run", log_ok, "", "The log chosen above is from the run where the "
                  "problem happened, not from a later start of 3DNewWorld."))
        log_ok = !log_ok;
    if (opt_check("I looked at the open issues", f.checked_issues, "", "This problem isn't on the open issues yet "
                  "(See the open issues, below, opens them in your browser). If it is, add to that one on GitHub instead."))
        f.checked_issues = !f.checked_issues;
    if (opt_action("See the open issues", "", "Opens the project's issues on GitHub in your browser.")) {
        char url[200];
        snprintf(url, sizeof url, "https://github.com/%s/issues", report_repo());
        SDL_OpenURL(url);
    }

    opt_section("Send it to GitHub");
    bool ready = f.title[0] && f.what[0] && f.where[0] && nlogs && own_copy && log_ok;
    std::string missing;
    if (!f.title[0]) missing += "\n- the title";
    if (!f.what[0]) missing += "\n- what happened";
    if (!f.where[0]) missing += "\n- where and how";
    if (!nlogs) missing += "\n- a log";
    if (!own_copy) missing += "\n- the own-copy check";
    if (!log_ok) missing += "\n- the log check";
    static const char *const sign_desc = "The report goes on the project's GitHub Issues under your own GitHub account, "
        "so GitHub tells you when someone replies, and you can add screenshots or a video to it. Signing in shows a code: "
        "3DNewWorld opens github.com/login/device in your browser (or open it on your phone) - enter the code there and "
        "authorize 3DNewWorld. No GitHub account? Making one is free. The sign-in is kept only until 3DNewWorld closes.";
    if (!report_available()) {
        opt_disable_next();
        opt_action("Sign in with GitHub", "", "Sending from here isn't set up in this build. Use the form on GitHub, "
                   "below: it opens in your browser with your answers filled in, and the log's folder opens beside it, "
                   "to drag the log into the form.");
    } else if (rs.state == REP_SIGNED_OUT) {
        if (opt_action("Sign in with GitHub", "", sign_desc)) report_sign_in();
    } else if (rs.state == REP_CODE) {
        opt_disable_next();
        opt_action("Signing in", "...", "Asking GitHub for a sign-in code.");
        if (opt_action("Cancel sign-in", "", "Stops signing in.")) report_sign_in_cancel();
    } else if (rs.state == REP_AUTHORIZE) {
        char desc[700];
        long left = (long)(rs.code_expires - time(NULL));
        snprintf(desc, sizeof desc, "Go to %s (in your browser, or on your phone), enter this code and authorize "
                 "3DNewWorld.%s It works for %ld more minutes. Select this to open the page again.", rs.verify_url,
                 clipped ? " The code is on the clipboard too." : "", left > 0 ? (left + 59) / 60 : 0);
        if (opt_action("Enter this code on GitHub", rs.user_code, desc)) SDL_OpenURL(rs.verify_url);
        if (opt_action("Cancel sign-in", "", "Stops signing in.")) report_sign_in_cancel();
    } else if (rs.state == REP_SIGNED_IN) {
        std::string d = "Sends the report to the project's GitHub Issues, with the log chosen above: first the log (a "
                        "secret gist on your GitHub account, which the report links), then the report.";
        if (!ready) d = "Fill these in first:" + missing, opt_disable_next();
        if (opt_action("Send the report", "", d.c_str()) && ready && nlogs) {
            snprintf(f.log_path, sizeof f.log_path, "%s", logs[log_sel].path);
            snprintf(f.log_label, sizeof f.log_label, "%s", logs[log_sel].this_run ? "the log of the run it was sent from"
                     : log_sel == 1 ? "the log of the run before the one it was sent from" : "an earlier run's log");
            report_send(&f);
        }
        if (opt_action("Sign out", rs.login[0] ? rs.login : "", "Forgets the GitHub sign-in now (it's forgotten anyway "
                       "when 3DNewWorld closes)."))
            report_sign_out();
    } else if (rs.state == REP_SENDING) {
        opt_disable_next();
        opt_action(rs.step[0] ? rs.step : "Sending...", "", "Sending the log, then the report.");
    } else if (rs.state == REP_SENT) {
        char label[64];
        snprintf(label, sizeof label, "Open issue #%d", rs.issue_number);
        if (opt_action(label, "", "Sent. Opens your report on GitHub: add screenshots or a short video there (drag them "
                       "into a comment), and GitHub tells you when someone replies.") && rs.issue_url[0])
            SDL_OpenURL(rs.issue_url);
        if (opt_action("Write another report", "", "Clears the page for a new report (the setup stays).")) {
            f.title[0] = f.what[0] = f.where[0] = 0;
            f.checked_issues = false, own_copy = log_ok = false;
            report_sent_done();
        }
    }
    if (rs.state != REP_SENT && rs.state != REP_SENDING &&
        opt_action("Use the form on GitHub instead", "", "Opens the Bug report form in your browser with your answers "
                   "filled in, and the log's folder beside it: drag the log into the form's Log box, then submit it there. "
                   "The form needs a GitHub account too.")) {
        char url[8192];
        report_form_url(&f, url, sizeof url);
        SDL_OpenURL(url);
        if (nlogs) {  // (its folder)
            std::string dir = logs[log_sel].path;
            size_t cut = dir.find_last_of("/\\");
            if (cut != std::string::npos) open_file(dir.substr(0, cut).c_str());
        }
    }
    if (rs.state == REP_SENT) {
        ImGui::Dummy(ImVec2(0, 10 * scale));
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(theme::good, "Sent: issue #%d, with the log. Thank you!", rs.issue_number);
        ImGui::PopTextWrapPos();
    } else if (rs.error[0]) {
        ImGui::Dummy(ImVec2(0, 10 * scale));
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(theme::bad, "%s", rs.error);
        ImGui::PopTextWrapPos();
    }
    opt_end();
}

static void tab_about(void) {
    header("Rumble");  // (was on the Audio tab: issue #9 looked for it here)
    {
        bool on = g_settings.rumble;
        if (w3d::checkbox("Rumble", &on)) g_settings.rumble = on, settings_save();
        hint("The game's rumble on the controller (ground pounds, damage...). Off: the controller never rumbles.");
        ImGui::BeginDisabled(!g_settings.rumble);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Rumble strength");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1);
        float rs = roundf(g_settings.rumble_strength * 100);
        if (ImGui::SliderFloat("##rumble_strength", &rs, 0, RUMBLE_STRENGTH_MAX * 100, "%.0f%%"))
            g_settings.rumble_strength = roundf(rs / 10) * 10 / 100.0f;
        if (ImGui::IsItemDeactivatedAfterEdit()) settings_save();
        hint("How strongly the controller rumbles. 100% is the game's own strength (on a controller with two motors - "
             "Xbox, DualShock - the game's gentle rumbles are boosted to be felt); up to 200%.");
        bool hd = g_settings.hd_rumble;
        if (w3d::checkbox("HD rumble", &hd)) g_settings.hd_rumble = hd, settings_save();
        const char *now = rumble_output_name();
        char d[900];
        snprintf(d, sizeof d,
                 "The game's own rumble, as a Switch plays it - two tones at the frequencies the game asks for, from "
                 "soft taps to heavy thuds - on a controller that can play it: a Nintendo Switch Pro Controller or a "
                 "single Joy-Con, or a DualSense connected by USB (its haptics, as PS5 games use them). Others - Xbox, "
                 "DualShock 4, a DualSense on Bluetooth, Joy-Con pairs, Steam Input - rumble with their two motors "
                 "either way. Off: two-motor rumble on every controller. Your controller now: %s.",
                 now ? now : "none connected");
        hint(d);
        ImGui::EndDisabled();
    }
    ImGui::Spacing();
    header("System language");
    {
        // what the game is told the console's language is: its text follows this (runtime/settings.c)
        char autol[64];
        snprintf(autol, sizeof autol, "Auto (%s)", settings_language_name());
        const char *names[N_LANGUAGES];
        names[0] = autol;
        for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
        if (choice("Language", &g_settings.language, names, N_LANGUAGES)) settings_save();
    }
    hint("The game's text language, as its own system setting. Applies when the game restarts: Quit -> Quit to "
         "Start Screen, then Play.");
    ImGui::Spacing();
    header("Mouse camera");  // (runtime/hle/input.c: the mouse's motion as the right stick; issue #10)
    {
        bool on = g_settings.mouse_camera;
        if (g_settings.keyboard_only) ImGui::BeginDisabled();
        if (w3d::checkbox("Mouse camera", &on)) g_settings.mouse_camera = on, settings_save();
        hint("While a course or the world map is on, the window catches the mouse and moving it turns the camera, as "
             "the right stick does. A middle click lets the mouse go - for the game's menus and its touch pointer - and "
             "another takes it back; the F1 menu lets it go too. While it's caught, its buttons and wheel are keys of "
             "the Keyboard table below: bind them there (pick a row's key, then press the mouse button or turn the "
             "wheel). Off with Keyboard only, which keeps the mouse for menus.");
        ImGui::BeginDisabled(!g_settings.mouse_camera || g_settings.keyboard_only);
        static const char *const names[2] = {"Left and right speed", "Up and down speed"};
        float *v[2] = {&g_settings.mouse_sens, &g_settings.mouse_sens_y};
        for (int i = 0; i < 2; i++) {
            ImGui::PushID(i);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(names[i]);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-1);
            float pct = roundf(*v[i] * 100);
            if (ImGui::SliderFloat("##mouse_speed", &pct, MOUSE_SENS_MIN * 100, 500, "%.0f%%"))
                *v[i] = roundf(pct / 5) * 5 / 100.0f;
            if (ImGui::IsItemDeactivatedAfterEdit()) settings_save();
            ImGui::PopID();
        }
        bool ix = g_settings.mouse_invert_x, iy = g_settings.mouse_invert;
        if (w3d::checkbox("Invert left and right", &ix)) g_settings.mouse_invert_x = ix, settings_save();
        if (w3d::checkbox("Invert up and down", &iy)) g_settings.mouse_invert = iy, settings_save();
        hint("How far the camera turns for a move of the mouse, each way on its own (100%: as Super3D has it), and "
             "which way it turns.");
        ImGui::EndDisabled();
        if (g_settings.keyboard_only) ImGui::EndDisabled();
    }
    ImGui::Spacing();
    header("Keyboard");
    {   // (runtime/hle/bindings.c: the keyboard-only layout's own bindings; input.c key_ease)
        bool kbo = g_settings.keyboard_only;
        if (w3d::checkbox("Keyboard only", &kbo)) {
            bind_capture_cancel();
            g_settings.keyboard_only = kbo;
            bind_keyboard_only_set(kbo);
            settings_save();
        }
        hint("Play with the keyboard alone: the mouse is left to point and click in menus, and the keyboard gets a "
             "bindings table of its own, below. By default: W / A / S / D move, the arrows turn the camera, Space "
             "jumps (Enter too), Left Shift held dashes, E is X, Left Ctrl crouches and ground pounds (C too), Q / R "
             "are L / R, 1-4 the d-pad, Esc pauses, Tab the world map. The other table stays as it was, for when it's "
             "off.");
        if (g_settings.keyboard_only) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Camera keys ease in");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-1);
            float ease = g_settings.key_turn_ease;
            if (ImGui::SliderFloat("##ease", &ease, 0, KEY_EASE_MAX, ease <= 0 ? "Off" : "%.2f s"))
                g_settings.key_turn_ease = ease;
            if (ImGui::IsItemDeactivatedAfterEdit()) settings_save();
            hint("A tap of a camera key (the arrows) turns the camera a little, and a key held turns it faster until it "
                 "turns at full speed after this long. Off: full speed at once.");
        }
    }
    // (PrimeRecomp's mouse aim, Spring Ball flick, flick stick, legacy sticks and map-stick options aren't shown: their
    // hooks are Metroid Prime's)
    ImGui::Spacing();
    header("Controller sticks");
    sticks_section();
    // (Wii Remote: Metroid Prime's pointer controls, not shown)
    ImGui::Spacing();
    header("Controls");
    controls_bindings_draw(ImGui::GetFontSize() / 34);
    ImGui::Spacing();
    header("Menu");
    ImGui::TextUnformatted("Open / close this menu:  F1, both sticks pressed in, Back + Start (Start + Z on a GameCube "
                           "controller), or the controller's Home button");
    {   // (the keyboard's menu keys as bound: Controls, Menus: accept / back)
        const char *acc = bind_key_label(g_bind_key[BIND_MENU_ACCEPT]), *back = bind_key_label(g_bind_key[BIND_MENU_BACK]);
        ImGui::Text("Switch tabs:  L / R  (Q / E)        Accept:  A  (%s)        Back:  B  (%s)", acc, back);
        ImGui::Text("In the game's menus:  %s confirms, %s goes back", acc, back);
    }
    ImGui::TextUnformatted("Fullscreen:  F11 / Alt+Enter");
    ImGui::TextUnformatted("Screenshot:  F12, or the controller's Capture / Share button (the screenshots folder)");
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 14, 32, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));  // (the card: osk_card)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(44 * scale, 0));
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    osk_card("Enter your name", g_font_big, scale);
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        if ((int)strlen(g_kbd_text) > g_kbd_max) g_kbd_text[g_kbd_max] = 0;
        ImGui::TextDisabled("Enter  confirm      Esc  cancel      (%d / %d)", (int)strlen(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::Dummy(ImVec2(0, 26 * scale));
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    input_reset();
    g_kbd = 1;
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (getenv("LARECOMP_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("LARECOMP_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are grayed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[13];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {"Prelaunch", -1, true};
    // (ids 2-4 were LAS Recomp's Save Editor, Randomizer and Warp, 5 and 6 its Cheats and Gameplay - now Metroid
    // Prime's; ids stay: test hooks)
    // (Cosmetics, id 7: LAS Recomp's tunic / heart colors - nothing to recolor in Metroid Prime, so not shown)
    // (Mods, id 2: emulator mods and texture mods)
    // (Report a bug, id 10: runtime/report.c - a bug report to GitHub Issues with the log)
    // (Achievements, id 11: runtime/ui/achievements_ui.mm)
    // (Online, id 12: online co-op, tab_online)
    static const char *names[] = {"Video", "Audio", "Mods", "", "", "Cheats", "Gameplay", "", "Controls", "Quit",
                                  "Report a bug", "Achievements", "Online"};
    // Gameplay, Online, Cheats, Video, Audio, Controls, Mods, Report a bug, Quit. (Cheats is 3D World's own: its amiibo.
    // Achievements, id 11, isn't shown: its list is Metroid Prime's until 3D World's own is made. Atmosphere cheat
    // files are on the Mods tab.)
    static const int order[] = {6, 12, 5, 0, 1, 8, 2, 10, 9};
    for (int i : order)  // (Quit: in game only - the start screen has its own QUIT)
        if (i != 9 || !prelaunch) tabs[ntabs++] = {names[i], i, true};
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping grayed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor on the tab bar goes along (left behind, A on it switched straight back; user 2026-10-11)
            if (focused_tab != -99) g_focus_tab = tabs[i].id, g_focus_frames = 0;
        }
    }
    // Down with the cursor on the tab bar: the page's first row (option rows; other pages keep ImGui's own pick)
    bool down_from_tab = focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible && !any_popup &&
                         (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    opt_focus_first(down_from_tab);
    // the tabs as the game's pills (style_init leaves ImGui's own tab shapes clear): drawn under the labels - a second
    // draw channel for the labels, the shapes put in the first as each tab is laid out. ImGui's own label is clear: the
    // label is drawn too, in the pill's color.
    ImDrawList *tdl = ImGui::GetWindowDrawList();
    ImDrawListSplitter tsplit;
    tsplit.Split(tdl, 2);
    tsplit.SetCurrentChannel(tdl, 1);
    float tab_bottom = 0;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[64];
            snprintf(lbl, sizeof lbl, prelaunch ? " %s " : "  %s  ", t.name);  // (ten tabs: tighter, so none is cut short)
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a cyan bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colors go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));  // (the label: drawn below)
            ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0, 0, 0, 0));
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = order[0];  // (no Prelaunch in game: the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            ImGui::PopStyleColor(3);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            {   // its pill: white with a light gray edge; the open page's navy; red while it has the cursor (controller /
                // keyboard focus) or the mouse - as the game's buttons, without the crescents (no room between tabs)
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                a.x += 3 * scale, b.x -= 3 * scale, a.y += 2 * scale, b.y -= 4 * scale;
                bool hot = (lit || ImGui::IsItemHovered()) && t.on;
                tsplit.SetCurrentChannel(tdl, 0);
                ImU32 tc;
                if (open && !hot) tdl->AddRectFilled(a, b, w3d::navy, (b.y - a.y) * 0.5f), tc = w3d::white;
                else tc = w3d::pill_shape(tdl, a, b, hot, !t.on, 0, scale, false);
                tsplit.SetCurrentChannel(tdl, 1);
                const char *name = t.name;
                ImVec2 ts = ImGui::CalcTextSize(name);
                tdl->AddText(ImVec2((a.x + b.x - ts.x) * 0.5f, (a.y + b.y - ts.y) * 0.5f), tc, name);
                if (b.y > tab_bottom) tab_bottom = b.y;
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                g_tab = t.id;
                ImGui::Dummy(ImVec2(0, 8 * scale));
                ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None,  // (the rest of the window: no hint line)
                                  ImGuiWindowFlags_NavFlattened);
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_display(); break;
                case 1: tab_audio(); break;
                case 2: tab_mods(); break;
                case 5: tab_cheats(); break;
                case 6: tab_gameplay(); break;
                case 12: tab_online(); break;
                case 8: tab_about(); break;
                case 9: tab_quit(scale, in_game); break;
                case 10: tab_report(in_game); break;
                case 11: achievements_tab(ImGui::GetFontSize() / 34); break;
                }
                if (t.id == -1 || t.id == 8) {
                    // pages of ImGui's own controls (Prelaunch, Controls): Down with nowhere further down to go - text
                    // after the last control, as Prelaunch's About - scrolls the page instead (a controller couldn't
                    // reach it; user 2026-11-13). The move is ImGui's a frame later: unmoved two frames on, scroll.
                    static ImGuiID down_from;
                    static int down_wait;
                    bool down = ImGui::GetCurrentContext()->NavCursorVisible && !any_popup &&
                                ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                                (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                                 ImGui::IsKeyPressed(ImGuiKey_DownArrow));
                    if (down) down_from = ImGui::GetFocusID(), down_wait = 2;
                    else if (down_wait > 0 && --down_wait == 0 && ImGui::GetFocusID() == down_from &&
                             ImGui::GetScrollY() < ImGui::GetScrollMaxY())
                        ImGui::SetScrollY(fminf(ImGui::GetScrollY() + ImGui::GetWindowHeight() * 0.3f, ImGui::GetScrollMaxY()));
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first(false);  // (a page without option rows: nothing took it)
        ImGui::EndTabBar();
    }
    tsplit.Merge(tdl);
    if (tab_bottom > 0) {  // (a light line under the tabs, across the card)
        float x0 = ImGui::GetWindowPos().x + ImGui::GetStyle().WindowPadding.x;
        float x1 = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
        tdl->AddLine(ImVec2(x0, tab_bottom + 9 * scale), ImVec2(x1, tab_bottom + 9 * scale), w3d::edge, 2 * scale);
    }
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// The settings window's look and header, here and on the start screen (launcher.mm), as the game's pause menu (theme.h
// w3d): the window a white card with round corners under a navy header with the zigzag, the title in the middle of it
// in white, a round close button at its right end. Drawn into the current window (its background left clear), the
// cursor put under the header; true when the close button was pressed.
bool menu_window_header(float scale, ImFont *title_font, const char *title) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = ImGui::GetWindowPos(), b(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
    float hh = 104 * scale, tfs = 62 * scale;
    dl->PushClipRectFullScreen();  // (the card's shadow reaches past the window)
    w3d::card(dl, a, b, hh, scale);
    ImVec2 ts = title_font->CalcTextSizeA(tfs, FLT_MAX, 0, title);
    w3d::title_text(dl, title_font, tfs, ImVec2((a.x + b.x - ts.x) * 0.5f, a.y + (hh - ts.y) * 0.5f - 2 * scale), title, scale);
    dl->PopClipRect();
    // the close button: a circle at the header's right end (B / Esc close too)
    float r = 30 * scale;
    ImVec2 c(b.x - hh * 0.5f - 6 * scale, a.y + hh * 0.5f);
    ImGui::SetCursorScreenPos(ImVec2(c.x - r, c.y - r));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool close = ImGui::InvisibleButton("##close", ImVec2(2 * r, 2 * r), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible);
    w3d::close_button(dl, c, r, hot, scale);
    ImGui::SetCursorScreenPos(ImVec2(a.x + ImGui::GetStyle().WindowPadding.x, a.y + hh + 26 * scale));
    return close;
}

// The players panel (Settings > Online > Players' connection): each player's frame rate and distance from this
// copy, lower left (the game's course HUD keeps to the top and the lower right), and in a line what holds the room
// back when something does: a copy below full speed falls behind (the game then says the connection is unstable), a far
// player's moves arrive late
static void players_panel(ImGuiIO &io, float scale) {
    NetPlayer pl[8];
    int n = netplay_players(pl, 8);
    if (n < 2) return;
    const ImVec4 white(1, 1, 1, 1), dim(0.78f, 0.86f, 0.93f, 1), warn(1, 0.80f, 0.25f, 1), bad(1, 0.42f, 0.38f, 1);
    char hint[160] = "";
    for (int i = 0; i < n && !hint[0]; i++)  // (the first cause found: a copy at its limit, then a far player)
        if (pl[i].load >= 95 && pl[i].fps >= 0)
            snprintf(hint, sizeof hint, pl[i].me ? "Your copy can't keep full speed: lower the graphics settings"
                                                 : "Player %d's copy can't keep full speed", pl[i].node + 1);
    for (int i = 0; i < n && !hint[0]; i++)
        if (pl[i].ping > 150) snprintf(hint, sizeof hint, "Player %d is far away: their moves arrive late", pl[i].node + 1);
    for (int i = 0; i < n && !hint[0]; i++)
        if (pl[i].speed >= 0 && pl[i].speed < 95)
            snprintf(hint, sizeof hint, pl[i].me ? "Your game runs at %d%% speed" : "Player %d's game runs at %d%% speed",
                     pl[i].me ? pl[i].speed : pl[i].node + 1, pl[i].speed);
    ImGui::SetNextWindowPos(ImVec2(16 * scale, io.DisplaySize.y - 16 * scale), 0, ImVec2(0, 1));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0.325f, 0.525f, 0.72f));  // (navy, white text: as the FPS box)
    ImGui::PushStyleColor(ImGuiCol_Text, white);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14 * scale, 8 * scale));
    ImGui::Begin("##players", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PopStyleVar(2);
    ImGui::SetWindowFontScale(0.72f);
    if (ImGui::BeginTable("##pl", 3, ImGuiTableFlags_SizingFixedFit, ImVec2(0, 0))) {
        for (int i = 0; i < n; i++) {
            const NetPlayer *p = &pl[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextColored(p->me ? white : dim, "P%d %.12s%s", p->node + 1, p->me ? "You" : p->name[0] ? p->name : "Player",
                               p->node == 0 ? " (host)" : "");
            ImGui::TableNextColumn();
            if (p->fps < 0) ImGui::TextColored(dim, "  -- fps");
            else ImGui::TextColored(p->load >= 95 ? bad : p->speed >= 0 && p->speed < 95 ? warn : white, "  %.0f fps", p->fps);
            ImGui::TableNextColumn();
            if (p->me) ImGui::TextColored(dim, "  ");
            else if (p->ping < 0) ImGui::TextColored(dim, "  -- ms");
            else ImGui::TextColored(p->ping > 150 ? bad : p->ping > 100 ? warn : white, "  %d ms", p->ping);
        }
        ImGui::EndTable();
    }
    if (hint[0]) ImGui::TextColored(warn, "%s", hint);
    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();
    ImGui::PopStyleColor(2);
}

// A screenshot was saved (runtime/nvn/vulkan/device.c, after the frame it shows): a note for 2 s from the next frame
static std::atomic<uint64_t> g_shot_note_until;
extern "C" void menu_screenshot_saved(void) { g_shot_note_until = SDL_GetTicks() + 2000; }

void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
    bool open = g_open.load();
    bool kbd = g_kbd.load() == 1;
    bool popup = achievements_popup_active(!open && !kbd);  // (one just earned: over the game, not over the menu)
    bool players = netplay_overlay_on();
    char notice[320];
    bool note = nextendo_notice(notice, sizeof notice);  // (an error the game showed: runtime/hle/nextendo.c)
    bool shotnote = SDL_GetTicks() < g_shot_note_until;  // (menu_screenshot_saved)
    if (!open && !kbd && !g_settings.show_fps && !popup && !players && !note && !shotnote) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        return;
    }
    if (!g_inited) init();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window
    float scale = (float)(th / 1080.0);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale;

    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();

    if (g_settings.show_fps) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0.325f, 0.525f, 0.72f));  // (navy, white text)
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.78f, 0.86f, 0.93f, 1));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale, 8 * scale));
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(3);
        ImGui::Text("%.0f fps", io.Framerate);
#ifndef __APPLE__
        float ms[3];  // (game update / render thread / GPU per frame: runtime/nvn/vulkan/exec.c vk_pace_frame)
        renderer_frame_times(ms);
        if (ms[1] >= 0) {
            ImGui::SetWindowFontScale(0.6f);
            ImGui::TextDisabled("game %.1f  render %.1f", ms[0], ms[1]);
            if (ms[2] >= 0) ImGui::TextDisabled("GPU %.1f ms", ms[2]);
            ImGui::SetWindowFontScale(1.0f);
        }
#endif
        ImGui::End();
    }
    if (players && !open) players_panel(io, scale);
    if (note && !open) {  // the game's error, as its own dialogs look: a white card, the code in its red
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.17f), 0, ImVec2(0.5f, 0));
        ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(io.DisplaySize.x * 0.8f, io.DisplaySize.y * 0.6f));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(1, 1, 1, 0.97f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.84f, 0, 0, 1));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 22 * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 3 * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32 * scale, 18 * scale));
        ImGui::Begin("##notice", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        ImGui::PushFont(g_menu_font);
        ImGui::PushTextWrapPos(io.DisplaySize.x * 0.7f);
        const char *nl = strchr(notice, '\n');
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.84f, 0, 0, 1));
        ImGui::TextUnformatted(notice, nl);
        ImGui::PopStyleColor();
        if (nl) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.30f, 0.30f, 0.30f, 1));
            ImGui::TextUnformatted(nl + 1);
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
        ImGui::PopFont();
        ImGui::End();
    }
    if (shotnote) {  // a screenshot saved (F12 / Capture): a navy pill at the top, as the FPS one
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 16 * scale), 0, ImVec2(0.5f, 0));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0.325f, 0.525f, 0.85f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 22 * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24 * scale, 8 * scale));
        ImGui::Begin("##shotnote", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                             ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        ImGui::TextUnformatted("Screenshot saved (screenshots folder)");
        ImGui::PopStyleColor();
        ImGui::End();
    }

    if (open) {
        // dim the game behind the menu (a little blue, as the game's pause menu's blur)
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 18, 44, 130));
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;  // (all the height: a slim margin)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));  // (drawn below: menu_window_header's card)
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleColor();
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // (B / Esc close it too. "Title screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home; user
        // 2026-10-11.)
        if (menu_window_header(scale, g_font_big, "Settings")) set_open(false);

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (popup && !open && !kbd) achievements_popup_draw(io.DisplaySize, g_menu_font, g_menu_font_big, scale);
    if (kbd) keyboard_draw(io, scale);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
    // (a field being typed in draws its cursor and asks for the IME: PlatformImeData.WantVisible, what ImGui's SDL
    // backend goes by. Not the frame a controller's A opened our keyboard over a field: osk_is_open by then)
    g_text_mode = kbd ? 2 : !open ? 0 : osk_is_open() ? 2 : GImGui->PlatformImeData.WantVisible ? 1 : 0;
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);  // inside the window image's rendering
}
