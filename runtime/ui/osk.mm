// On-screen keyboard (see osk.h). A controller has no keys to type with, and ImGui only starts text entry on a
// gamepad's Y (A on a field did nothing): A on any of our text fields opens this keyboard instead.
//
// One keyboard at a time (only one ImGui UI runs: start screen or in-game overlay, one thread each). It is a modal
// popup at the root of the UI, so the menu behind sees "a popup is open" and B / Esc / L / R don't act on it.
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"
#include "osk.h"
#include "theme.h"

static struct {
    int open;                        // a field's keyboard is up
    ImGuiID field;                   // the field it types for
    char *buf;                       // ... and its buffer (static in every caller: written on OK)
    size_t size;
    ImGuiInputTextFlags flags;
    char text[1024], title[96];      // (a bug report's answers run long: the Report a bug tab)
    bool appearing, nav_kbd_off;
    ImGuiID done_field;              // answered: reported by that field's next ui_input_text
    int done, done_frame;            // 1 OK, -1 cancelled; when (a field gone by then never hears of it)
} s;
static std::atomic<bool> s_cancel_req{false};
static bool s_cancelled_now;

bool osk_is_open(void) { return s.open != 0; }
void osk_cancel(void) { s_cancel_req = true; }

bool ui_text_busy(void) {
    ImGuiContext *g = ImGui::GetCurrentContext();
    return s.open || (g && (g->IO.WantTextInput || g->WantTextInputNextFrame == 1));
}

bool ui_input_text_cancelled(void) { return s_cancelled_now; }

static int s_pointer_frame = -100;
void ui_input_text_pointer(void) { s_pointer_frame = ImGui::GetFrameCount(); }

// (test) LARECOMP_FIELD_FOCUS=<label>:<n>[:edit]: the n-th time field <label> is drawn it gets the nav cursor (a
// controller's A - LARECOMP_HOST_INPUT sdlpad:east - then opens the keyboard); :edit starts typing in it instead.
static int test_focus(const char *label) {
    static const char *spec = getenv("LARECOMP_FIELD_FOCUS");
    static int count;
    if (!spec) return 0;
    const char *c = strchr(spec, ':');
    if (!c || strncmp(spec, label, (size_t)(c - spec)) || label[c - spec]) return 0;
    if (++count != atoi(c + 1)) return 0;
    return strstr(c + 1, ":edit") ? 2 : 1;
}

bool ui_input_text(const char *label, char *buf, size_t size, ImGuiInputTextFlags flags, const char *hint, const char *title) {
    ImGuiContext &g = *GImGui;
    int test = test_focus(label);
    if (test == 2) ImGui::SetKeyboardFocusHere();
    bool r = hint ? ImGui::InputTextWithHint(label, hint, buf, size, flags) : ImGui::InputText(label, buf, size, flags);
    ImGuiID id = ImGui::GetItemID();
    if (test == 1) { ImGui::FocusItem(); ImGui::SetNavCursorVisible(true); }
    // (and in view for the screenshots for a few frames: the focus' own scroll misses on a NavFlattened page)
    static ImGuiID in_view_id;
    static int in_view;
    if (test) in_view_id = id, in_view = 10;
    if (in_view_id == id && in_view > 0 && in_view--) ImGui::SetScrollHereY(0.5f);
    if (test) fprintf(stderr, "[osk] test: %s field %s\n", test == 2 ? "typing in" : "cursor on", label);
    static std::string last;  // (test runs: what the field holds, as it changes)
    const char *tf = getenv("LARECOMP_FIELD_FOCUS");
    if (tf && !strncmp(tf, label, strlen(label)) && tf[strlen(label)] == ':' && last != buf) { last = buf; fprintf(stderr, "[osk] test: %s = \"%s\"%s\n", label, buf, g.ActiveId == id ? " (typing)" : ""); }
    s_cancelled_now = false;
    if (s.done && s.done_field == id && ImGui::GetFrameCount() - s.done_frame <= 1) {
        if (s.done > 0) r = true;
        else s_cancelled_now = true;
        s.done = 0, s.done_field = 0;
    }
    // activated from the controller: A (ImGui's "activate", which leaves a text field alone), Y (its "input"), or a
    // focus request (SetKeyboardFocusHere) while the controller drives the menu. A mouse click or a tap types directly,
    // also one on a row that turns into a field and takes the focus a frame or two later (ui_input_text_pointer).
    bool by_nav = g.NavActivateId == id || (ImGui::IsItemActivated() && g.ActiveIdSource != ImGuiInputSource_Mouse);
    if (by_nav && ImGui::GetFrameCount() - s_pointer_frame <= 4) by_nav = false;
    if (by_nav && g.NavInputSource == ImGuiInputSource_Gamepad && !s.open && !(flags & ImGuiInputTextFlags_ReadOnly)) {
        if (g.ActiveId == id) ImGui::ClearActiveID();
        s.open = 1, s.appearing = true, s.done = 0;
        s.field = id, s.buf = buf, s.size = size, s.flags = flags;
        snprintf(s.text, sizeof s.text, "%s", buf);
        snprintf(s.title, sizeof s.title, "%s", title ? title : hint ? hint : "Enter text");
        r = false;
    }
    return r;
}

int osk_keys(char *text, size_t cap, int max_chars, bool appearing, float scale, ImFont *big, bool upper_first) {
    static bool upper = true;
    if (appearing) upper = upper_first;
    ImGuiIO &io = ImGui::GetIO();
    // B deletes: owning it keeps ImGui's nav cancel (which drops the cursor off the keys) from seeing it
    ImGuiID own = ImGui::GetID("##oskkeys");
    ImGui::SetKeyOwner(ImGuiKey_GamepadFaceRight, own);
    if (max_chars <= 0 || max_chars > (int)cap - 1) max_chars = (int)cap - 1;
    int len = (int)strlen(text), r = 0;
    auto add = [&](char ch) { if (len < max_chars) text[len++] = ch, text[len] = 0; };
    auto del = [&]() { if (len > 0) text[--len] = 0; };

    // typed on a keyboard while it's up: straight into the text
    for (ImWchar c : io.InputQueueCharacters) if (c >= 0x20 && c < 0x7f) add((char)c);
    io.InputQueueCharacters.resize(0);
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace)) del();
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)) r = 1;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) r = -1;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false)) r = 1;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, ImGuiInputFlags_Repeat, own)) del();

    {   // the text so far, on a light panel (as the option rows' descriptions), the cursor a red bar after it
        ImGui::PushFont(big);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        float w = ImGui::GetContentRegionAvail().x, pad = 18 * scale;
        ImVec2 a = ImGui::GetCursorScreenPos();
        dl->ChannelsSplit(2);
        dl->ChannelsSetCurrent(1);
        ImGui::SetCursorScreenPos(ImVec2(a.x + pad, a.y + pad * 0.6f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + w - 2 * pad);  // (long text: on several lines, within the panel)
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(w3d::ink));
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImVec2 e = ImGui::GetItemRectMax(), t0 = ImGui::GetItemRectMin();
        {   // the cursor, blinking: after the last line's end (the lines as ImGui wraps them)
            ImFont *f = ImGui::GetFont();
            float fs = ImGui::GetFontSize(), wrap = w - 2 * pad;
            const char *end = text + strlen(text), *line = text;
            int n = 0;
            for (;;) {
                const char *at = f->CalcWordWrapPositionA(fs / f->FontSize, line, end, wrap);
                if (at >= end || at == line) break;
                line = at, n++;
                while (*line == ' ') line++;
            }
            float cx = t0.x + f->CalcTextSizeA(fs, FLT_MAX, 0, line, end).x + 3 * scale, cy = t0.y + n * fs;
            if (fmod(ImGui::GetTime(), 1.0) < 0.6) dl->AddRectFilled(ImVec2(cx, cy + fs * 0.1f), ImVec2(cx + 4 * scale, cy + fs * 0.9f), w3d::red);
        }
        dl->ChannelsSetCurrent(0);
        dl->AddRectFilled(a, ImVec2(a.x + w, e.y + pad * 0.6f), w3d::panel, 20 * scale);
        dl->ChannelsMerge();
        ImGui::SetCursorScreenPos(ImVec2(a.x, e.y + pad * 0.6f));
        ImGui::Dummy(ImVec2(w, 10 * scale));
        ImGui::PopFont();
    }
    // QWERTY, the digits above, on a grid of 10 (as the consoles' own keyboards: a controller steps straight up and down)
    static const char *rows_u[] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL'", "ZXCVBNM-.!"};
    static const char *rows_l[] = {"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm-.!"};
    const char **rows = upper ? rows_u : rows_l;
    const int first_row = 1;  // (the cursor starts on Q)
    // the keys: round, as the game's pause menu's icon buttons; the wide ones pills (theme.h w3d::button). Centered.
    float k = 70 * scale, gap = ImGui::GetStyle().ItemSpacing.x, row_w = 10 * k + 9 * gap;
    float x0 = ImGui::GetCursorPosX() + fmaxf((ImGui::GetContentRegionAvail().x - row_w) * 0.5f, 0);
    for (int row = 0; row < 4; row++) {
        ImGui::SetCursorPosX(x0);
        for (int i = 0; rows[row][i]; i++) {
            if (i) ImGui::SameLine();
            char lbl[8] = {rows[row][i], 0};
            if (appearing && row == first_row && i == 0) {  // (cursor shown: else the first A only reveals it)
                ImGui::SetKeyboardFocusHere();
                ImGui::SetNavCursorVisible(true);
            }
            if (w3d::button(lbl, ImVec2(k, k))) add(rows[row][i]);
        }
    }
    float u = (row_w - 4 * gap) / 11;  // (the bottom row as wide as the keys': 2 + 3 + 2 + 2 + 2 units)
    ImGui::SetCursorPosX(x0);
    if (w3d::button(upper ? "abc" : "ABC", ImVec2(u * 2, k))) upper = !upper;
    ImGui::SameLine();
    if (w3d::button("Space", ImVec2(u * 3, k)) && len > 0) add(' ');
    ImGui::SameLine();
    if (w3d::button("Delete", ImVec2(u * 2, k))) del();
    ImGui::SameLine();
    if (w3d::button("Cancel", ImVec2(u * 2, k))) r = -1;
    ImGui::SameLine();
    if (w3d::button("OK", ImVec2(u * 2, k), w3d::BTN_ON)) r = 1;
    ImGui::Dummy(ImVec2(0, 4 * scale));
    ImGui::SetCursorPosX(x0);
    ImGui::TextDisabled("A  type      B  delete      Start / +  OK      (%d / %d)", len, max_chars);
    return r;
}

// close it (and give the keyboard back to ImGui's navigation)
static void finish(int result) {
    if (result > 0 && s.buf && s.size) {
        if (s.flags & ImGuiInputTextFlags_CharsUppercase)
            for (char *p = s.text; *p; p++) *p = (char)toupper((unsigned char)*p);
        snprintf(s.buf, s.size, "%s", s.text);
    }
    s.done = result, s.done_field = s.field, s.done_frame = ImGui::GetFrameCount();
    s.open = 0, s.buf = NULL;
    if (s.nav_kbd_off) ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    s.nav_kbd_off = false;
}

void osk_draw(ImFont *big, float scale) {
    bool cancel = s_cancel_req.exchange(false);
    if (!s.open) return;
    ImGuiIO &io = ImGui::GetIO();
    ImGuiContext &g = *GImGui;
    if (!ImGui::IsPopupOpen("##osk")) {
        ImGui::OpenPopup("##osk");
        s.appearing = true;
        // keys typed while it's up are text: Space / Enter / arrows must not also press the focused key
        if (io.ConfigFlags & ImGuiConfigFlags_NavEnableKeyboard) { io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard; s.nav_kbd_off = true; }
    }
    g.WantTextInputNextFrame = 1;  // (typing stays on: the backends keep text input enabled; ui_text_busy)
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0, 0, 0, 0));  // (osk_card draws it)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(44 * scale, 0));
    bool shown = ImGui::BeginPopupModal("##osk", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    if (!shown) {
        finish(-1);
        return;
    }
    osk_card(s.title, big, scale);
    int max = (int)(s.size < sizeof s.text ? s.size : sizeof s.text) - 1;
    int r = cancel ? -1 : osk_keys(s.text, sizeof s.text, max, s.appearing, scale, big);
    s.appearing = false;
    if (r) {
        ImGui::CloseCurrentPopup();
        finish(r);
    }
    ImGui::Dummy(ImVec2(0, 26 * scale));
    ImGui::EndPopup();
}

void osk_card(const char *title, ImFont *title_font, float scale) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = ImGui::GetWindowPos(), b(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
    float hh = 96 * scale, tfs = 50 * scale;
    dl->PushClipRectFullScreen();  // (the shadow reaches past the window)
    w3d::card(dl, a, b, hh, scale);
    ImVec2 ts = title_font->CalcTextSizeA(tfs, FLT_MAX, 0, title);
    w3d::title_text(dl, title_font, tfs, ImVec2((a.x + b.x - ts.x) * 0.5f, a.y + (hh - ts.y) * 0.5f), title, scale);
    dl->PopClipRect();
    ImGui::Dummy(ImVec2(0, hh + 18 * scale));
}
