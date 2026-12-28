// Control remapping editor (runtime/input_bind.h), shared by the in-game menu's Controls tab (menu.mm) and the start
// screen's Controls page (launcher.mm): a table of Switch inputs with the controller button and the keys bound to
// each. Select a binding, then press the new button (5 s without one cancels), or hold the new key or keys (a combo:
// E + 1) until the 5 s countdown ends; Esc cancels; a button / keys already in use swap over; right-click puts one
// back to its default. Drawn in whichever ImGui context is current.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "menu_look.h"
#include "option_rows.h"

extern "C" {
#include "../glyphs.h"
#include "../input_bind.h"
#include "../padmap.h"
#include "../settings.h"
}

static const char *keys_name(const int *k, int n, char *buf, size_t size) {  // "E + 1"
    size_t at = 0;
    buf[0] = 0;
    for (int i = 0; i < n && at < size; i++) at += (size_t)snprintf(buf + at, size - at, "%s%s", i ? " + " : "", bind_key_label(k[i]));
    return buf;
}

static bool same_keys(int a, int b) {  // two keyboard bindings on the same keys, in any order
    int ka[BIND_COMBO], kb[BIND_COMBO], na = bind_key_combo(a, ka), nb = bind_key_combo(b, kb);
    if (!na || na != nb) return false;
    for (int i = 0; i < na; i++) {
        bool found = false;
        for (int j = 0; j < nb; j++) found |= ka[i] == kb[j];
        if (!found) return false;
    }
    return true;
}

static void cell(int dev, int slot, int fam, int cap_dev, int cap_slot, int ms_left) {
    char lbl[160], keys[96];
    bool waiting = cap_dev == dev && cap_slot == slot;
    int secs = (ms_left + 999) / 1000;
    if (waiting && dev == BIND_DEV_PAD) snprintf(lbl, sizeof lbl, "%d  Press it##%d_%d", secs, dev, slot);
    else if (waiting) {  // (the keys held so far: what the countdown's end takes)
        int k[BIND_COMBO], n = bind_capture_keys(k);
        if (n) snprintf(lbl, sizeof lbl, "%d  %s##%d_%d", secs, keys_name(k, n, keys, sizeof keys), dev, slot);
        else snprintf(lbl, sizeof lbl, "%d  Hold it##%d_%d", secs, dev, slot);
    } else
        snprintf(lbl, sizeof lbl, "%s##%d_%d", dev == BIND_DEV_PAD ? bind_pad_label(bind_edit_host(slot), fam) :
                                               bind_key_combo_name(slot, keys, sizeof keys), dev, slot);
    // changed from the default: navy text; the same button / keys on two inputs (a hand-edited 3dnewworld.ini): red
    // (the keyboard's menu keys are a set of their own: Space jumping in play and accepting in menus is no clash)
    bool menu_slot = dev == BIND_DEV_KEY && slot >= BIND_PLAY_KEY_COUNT;
    int n = dev == BIND_DEV_PAD ? BIND_PAD_COUNT : menu_slot ? BIND_KEY_COUNT : BIND_PLAY_KEY_COUNT;
    bool dup = false;
    // (two defaults on one button aren't a clash: the GameCube layout's L is the Switch's ZL and L, its R ZR and R)
    for (int i = menu_slot ? BIND_PLAY_KEY_COUNT : 0; i < n; i++)
        dup |= i != slot && (dev == BIND_DEV_PAD ? bind_edit_host(i) == bind_edit_host(slot) && bind_edit_host(slot) > -1 &&
                                                       !(bind_is_default_slot(dev, i) && bind_is_default_slot(dev, slot))
                                                 : same_keys(i, slot));
    // (a button in the menu's look: waiting red, a clash orange; changed from the default, its name in yellow)
    int pushed = 0;
    if (waiting || dup) ImGui::PushStyleColor(ImGuiCol_Button, waiting ? look::red : ImVec4(0.62f, 0.27f, 0.02f, 1)), pushed++;
    if (!waiting && !dup && !bind_is_default_slot(dev, slot)) ImGui::PushStyleColor(ImGuiCol_Text, look::changed), pushed++;
    bool pressed = ImGui::Button(lbl, ImVec2(-FLT_MIN, 0));
    ImGui::PopStyleColor(pushed);
    if (pressed) {
        if (waiting) bind_capture_cancel();
        else bind_capture_begin(dev, slot);
    }
    if (!waiting && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {  // (one binding back to its default)
        bind_capture_cancel();
        bind_reset_slot(dev, slot);
    }
    if (!waiting && !bind_is_default_slot(dev, slot) && ImGui::IsItemHovered()) ImGui::SetTooltip(dev == BIND_DEV_PAD && bind_edit() >= 0 ? "Right-click: as every controller's" : "Right-click: back to the default");
    if (waiting && !ImGui::IsItemVisible()) ImGui::SetScrollHereY(0.5f);  // (a capture started by a test hook)
}

// Controllers SDL has no layout for (runtime/padmap.h): a row for each, and the questions while one is set up
static void setup_rows(void) {
    using look::k;
    padmap_update();
    int step, steps;
    const char *ask, *name;
    bool let_go, ok;
    if (padmap_step(&step, &steps, &ask, &name, &let_go)) {
        char v[64];
        snprintf(v, sizeof v, "%d of %d", step, steps);
        opt_action("Setting up a controller", v, "Press or push what the line below asks for on that controller, then let go.\n\nThe other "
                   "controllers, the keyboard and the mouse work the menu meanwhile.");
        ImGui::Indent(18 * k);
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(look::changed, "%s: %s %s.", name, strstr(ask, "stick all") ? "push" : "press", ask);
        ImGui::TextDisabled("%s", let_go ? "Now let go of everything." : " ");
        ImGui::PopTextWrapPos();
        ImGui::Unindent(18 * k);
        if (opt_action("It has none: skip", "", "The controller has no such button or stick: on to the next question.")) padmap_skip();
        if (opt_action("Cancel the setup", "", "Nothing is changed.")) padmap_cancel();
        return;
    }
    PadmapDevice dev[4];
    int n = padmap_devices(dev, 4);
    for (int i = 0; i < n; i++) {
        ImGui::PushID((int)dev[i].id);
        if (opt_action(dev[i].own ? "Set up again" : "Set up this controller", dev[i].name,
                       dev[i].own ? "This controller's layout was set up here (or comes from gamecontrollerdb.txt in the data folder). Set it "
                                    "up again: a question for each button and stick."
                                  : "3DNewWorld sees this controller, but not which of its buttons is which. Answer a question for each "
                                    "button and stick (about a minute) and it works like any other controller from then on.\n\nThe layout is "
                                    "kept in gamecontrollerdb.txt in the data folder, in the format SDL's games share: a line for it from the "
                                    "community's file of that name works there too."))
            padmap_begin(dev[i].id);
        ImGui::PopID();
    }
    const char *r = padmap_result(&ok);
    if (*r) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(ok ? look::good : look::changed, "%s", r);
        ImGui::PopTextWrapPos();
    }
}

// The Controls page's rows for the controller (option_rows.h): face buttons, the GameCube layout, the game's button icons
extern "C" void controls_choices(void) {
    setup_rows();
    {   // face buttons (bind_set_face_buttons swaps the bindings below to or from Xbox)
        static const char *const lay[FACE_COUNT] = {"As labeled", "Nintendo", "Xbox"};
        int v = g_settings.face_buttons;
        if (opt_choice("Face buttons", &v, lay, FACE_COUNT, 0,
                       "As labeled (the default): in menus the button marked A (Cross) confirms and B (Circle) goes back, on any "
                       "controller; in play they're the bindings below, by position as on a Switch controller.\n\n"
                       "Nintendo: by position everywhere, as on a Switch - the right button is A in menus too, the bottom one "
                       "B.\n\nXbox: A is the bottom button everywhere, in menus and in play.")) {
            bind_capture_cancel();
            bind_set_face_buttons(v);
            settings_save();
        }
    }
    {   // (runtime/hle/bindings.c, input.c gamecube_update, game.c gamecube_frame)
        static const char *const gl[GC_LAYOUT_COUNT] = {"Auto", "Off", "On"};
        static const int order[GC_LAYOUT_COUNT] = {GC_LAYOUT_AUTO, GC_LAYOUT_OFF, GC_LAYOUT_ON};
        int v = 0;
        for (int i = 0; i < GC_LAYOUT_COUNT; i++) if (order[i] == g_settings.gamecube) v = i;
        char d[900];
        snprintf(d, sizeof d,
                 "A GameCube controller's buttons where a Switch controller has them - A and B jump, X and Y dash, L and R crouch, "
                 "Start pauses, Z is the world map's Minus; Start + Z opens this menu -, the GameCube's button icons, and bindings "
                 "of its own below: the other controllers' stay as they are.\n\nAuto: when the controller is one SDL knows as a "
                 "GameCube controller (most GameCube controller adapters, Switch 2's GameCube controller). On: whatever the "
                 "controller - for an adapter that shows up as an ordinary controller.\n\nNow: %s.",
                 bind_gamecube_active() ? "on" : "off");
        if (opt_choice("GameCube layout", &v, gl, GC_LAYOUT_COUNT, 0, d)) {
            bind_capture_cancel();
            g_settings.gamecube = order[v];
            settings_save();
        }
    }
    {   // the game's prompts drawn as this controller's (runtime/hle/glyphs.c)
        static const char *const set[ICONS_COUNT] = {"Auto", "Switch", "Xbox", "PlayStation", "Keyboard", "Wii Remote", "GameCube"};
        static const char *const now[ICONS_COUNT] = {"", "Switch", "Xbox", "PlayStation", "keyboard and mouse", "Wii Remote", "GameCube"};
        char d[500];
        snprintf(d, sizeof d,
                 "Whose buttons the game's prompts show, as you've bound them.\n\nAuto: those of whatever you used last.\n\n"
                 "Now: %s.", now[glyphs_current() % ICONS_COUNT]);
        if (opt_choice("Button icons", &g_settings.button_icons, set, ICONS_COUNT, ICONS_AUTO, d)) settings_save();
    }
}

// The bindings: a table in the rows' column, between them
extern "C" void controls_bindings_draw(void) {
    using look::k;
    int fam = bind_label_family();
    static const char *const fam_name[] = {"Nintendo", "Xbox", "PlayStation", "GameCube"};
    // whose bindings: every controller's, or one connected controller's own (bindings.c g_own)
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    static char label[5][120];
    const char *names[5] = {"All controllers"};
    int own[5] = {-1}, cnt = 1, cur = 0;
    for (int i = 0; ids && i < n && cnt < 5; i++) {
        int o = bind_own_of(ids[i]);
        bool listed = o < 0;
        for (int j = 1; j < cnt; j++) listed |= own[j] == o;  // (two of a kind share theirs)
        if (listed) continue;
        const char *pn = SDL_GetGamepadNameForID(ids[i]);
        snprintf(label[cnt], sizeof label[cnt], "%s%s", pn && *pn ? pn : "A controller", bind_own_any(o) ? " (its own)" : "");
        names[cnt] = label[cnt];
        if (o == bind_edit()) cur = cnt;
        own[cnt++] = o;
    }
    SDL_free(ids);
    if (!cur && bind_edit() >= 0) bind_capture_cancel(), bind_edit_set(-1);  // (it was disconnected)
    char d[1300];
    snprintf(d, sizeof d,
             "Whose buttons the table below sets.\n\nAll controllers: every controller goes by these. One controller: the buttons "
             "you change are that kind of controller's own, whichever player has it, and the rest stay as every controller's. Two "
             "of the same kind share them, and so do all the ones Steam Input is on for (it shows them to games as one kind).\n\n"
             "Select a binding below, then press the new button (%s button names). For the keyboard, hold the new key, or up to "
             "three together (a combo, such as Shift + 1 while 1 alone is another binding), until the 5-second countdown ends; if "
             "you let go first, the last keys you held together count. Esc cancels.\n\nA button or keys already in use swap with the "
             "old ones. Right-click a binding to put it back; changed ones are yellow.", fam_name[fam % 4]);
    if (n <= 0) opt_action("Controller", "None connected", d);
    else if (opt_choice("Bindings for", &cur, names, cnt, 0, d)) bind_capture_cancel(), bind_edit_set(own[cur]);
    ImGui::Indent(18 * k);

    int cd, cs, ms;
    bind_capture_active(&cd, &cs, &ms);
    // a finished capture: say what happened, keep 3dnewworld.ini current
    static int seen_serial = -1;
    static char msg[400];
    int rdev, rslot, rother, serial;
    int kind = bind_last_result(&rdev, &rslot, &rother, &serial);
    if (seen_serial < 0) seen_serial = serial;
    if (serial != seen_serial) {
        seen_serial = serial;
        char now[96] = "", other[96] = "";
        if (rslot >= 0) {
            if (rdev == BIND_DEV_PAD) snprintf(now, sizeof now, "%s", bind_pad_label(bind_edit_host(rslot), fam));
            else bind_key_combo_name(rslot, now, sizeof now);
        }
        if (rother >= 0) {
            if (rdev == BIND_DEV_PAD) snprintf(other, sizeof other, "%s", bind_pad_label(bind_edit_host(rother), fam));
            else bind_key_combo_name(rother, other, sizeof other);
        }
        if (kind == 5 && rdev == BIND_DEV_PAD && bind_edit() >= 0) snprintf(msg, sizeof msg, "This controller has every controller's bindings again.");
        else if (kind == 5) snprintf(msg, sizeof msg, "%s bindings reset to the defaults.", rdev == BIND_DEV_PAD ? "Controller"
                                : bind_keyboard_only_active() ? "Keyboard-only" : "Keyboard");
        else if (kind == 1) snprintf(msg, sizeof msg, "%s is now %s.", bind_input_name(rslot), now);
        else if (kind == 2)
            snprintf(msg, sizeof msg, "%s is now %s; %s moved to %s (swapped).", bind_input_name(rslot), now,
                     bind_input_name(rother), other);
        else if (kind == 3) snprintf(msg, sizeof msg, "Canceled: %s unchanged.", bind_input_name(rslot));
        else if (kind == 4) snprintf(msg, sizeof msg, "Nothing pressed: %s unchanged.", bind_input_name(rslot));
        if ((kind == 1 || kind == 2) && rdev == BIND_DEV_KEY) {  // a combo's first keys bound by themselves too
            int k[BIND_COMBO], nk = bind_key_combo(rslot, k);
            for (int j = 0; j + 1 < nk; j++)
                for (int i = 0; i < BIND_PLAY_KEY_COUNT; i++) {  // (the menu keys don't act in play)
                    int o[BIND_COMBO];
                    if (i == rslot || bind_key_combo(i, o) != 1 || o[0] != k[j]) continue;
                    size_t at = strlen(msg);
                    snprintf(msg + at, sizeof msg - at, " Note: %s by itself is still %s%s%s%s, so that's pressed too as %s starts.",
                             bind_key_label(k[j]), bind_input_name(i), *bind_input_action(i) ? " (" : "",
                             bind_input_action(i), *bind_input_action(i) ? ")" : "", now);
                }
        }
        if (kind == 1 || kind == 2 || kind == 5) settings_save();
    }
    if (msg[0]) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(look::good, "%s", msg);
        ImGui::PopTextWrapPos();
    }

    if (ImGui::BeginTable("##binds", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) {
        ImGui::TableSetupColumn("Switch", ImGuiTableColumnFlags_WidthStretch, 0.95f);
        ImGui::TableSetupColumn("In the game", ImGuiTableColumnFlags_WidthStretch, 1.3f);
        ImGui::TableSetupColumn(bind_edit() >= 0 ? "This controller" : "Controller", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        // (Keyboard only, Controls tab: the keyboard-only layout's own bindings - bindings.c)
        ImGui::TableSetupColumn(bind_keyboard_only_active() ? "Keyboard only" : "Keyboard / mouse", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        // in the order a player thinks of them: face buttons, shoulders, Plus / Minus, d-pad, sticks, beams
        // (PrimeRecomp's four beam keys, BIND_BEAM_*, aren't shown: nothing in 3D World)
        static const int order[] = {BIND_A, BIND_B, BIND_X, BIND_Y, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_PLUS,
                                    BIND_MINUS, BIND_UP, BIND_DOWN, BIND_LEFT, BIND_RIGHT, BIND_LSTICK, BIND_RSTICK,
                                    BIND_LS_UP, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT, BIND_RS_UP, BIND_RS_DOWN,
                                    BIND_RS_LEFT, BIND_RS_RIGHT, BIND_MENU_ACCEPT, BIND_MENU_BACK};
        for (int slot : order) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(bind_input_name(slot));
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", bind_input_action(slot));
            ImGui::TableNextColumn();
            if (slot < BIND_PAD_COUNT) cell(BIND_DEV_PAD, slot, fam, cd, cs, ms);
            else ImGui::TextDisabled(slot < BIND_RS_UP ? "Left stick" : slot < BIND_BEAM_POWER ? "Right stick" :
                                     slot < BIND_MENU_ACCEPT ? "X held, then the d-pad" :
                                     slot == BIND_MENU_ACCEPT ? "The button labeled A" : "The button labeled B");
            ImGui::TableNextColumn();
            cell(BIND_DEV_KEY, slot, fam, cd, cs, ms);
        }
        ImGui::EndTable();
    }
    ImGui::Unindent(18 * k);
    if (bind_is_default(BIND_DEV_PAD)) opt_disable_next();
    if (opt_action(bind_edit() >= 0 ? "Use every controller's bindings" : "Reset controller to defaults", "",
                   bind_edit() >= 0 ? "This controller's own bindings are dropped: it goes by those of \"All controllers\" again."
                                    : "Every button of the controller's column back to its default.")) {
        bind_capture_cancel();
        bind_reset(BIND_DEV_PAD);
    }
    char kd[900];
    snprintf(kd, sizeof kd,
             "Every key of the keyboard's column back to its default.\n\nBindings apply to the game in play only, except Menus: accept "
             "/ back - the keys that confirm and go back in every menu (%s and %s now; Enter and Esc work there too). On a controller, "
             "menus go by the buttons labeled A and B (as Face buttons places them). This menu always opens with F1, or both of the "
             "controller's sticks pressed in, Back + Start held together, or its Home / Guide button - so this page can't be locked out.",
             bind_key_label(g_bind_key[BIND_MENU_ACCEPT]), bind_key_label(g_bind_key[BIND_MENU_BACK]));
    if (bind_is_default(BIND_DEV_KEY)) opt_disable_next();
    if (opt_action(bind_keyboard_only_active() ? "Reset keyboard only to defaults" : "Reset keyboard to defaults", "", kd)) {
        bind_capture_cancel();
        bind_reset(BIND_DEV_KEY);
    }
}
