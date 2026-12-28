// The menu's look (2026-12-19, user: "redesigned to be like nsmbu-reluxe"): Reluxe's menu, in 3D World's colors - a red
// tab bar with polka dots and the game's zigzag under it, deep blue rows (the name on the left, the value on the right),
// the selected row red with its value on a yellow plate, yellow section headings, the selected row's explanation on a card
// at the right, the buttons along the bottom. The words are in the game's own lettering (game_font.h): its MarioFont, the
// explanations in the font of its menus. And quick: the selection, the open tab's plate and a page ease to their places in
// about a tenth of a second. Settings in the game (menu.mm) and on the start screen (launcher.mm).
// The start screen's own pages are plain (clean_ui.h); the on-screen keyboard and the dialogs over the game keep the look of
// the game's pause menu (theme.h w3d).
#pragma once
#include <math.h>
#include <string.h>

#include <string>

#include "game_font.h"
#include "imgui.h"
#include "imgui_internal.h"

namespace look {
// The game's colors: the red of its course card and character select, its selected button's; the navy of its pause menu's
// header (#005386), the rows in deeper blues of the same hue; the yellow of its coins and Super Bells
static const ImVec4 red(0.922f, 0.043f, 0.043f, 1);          // the selected row, the card's top
static const ImVec4 red_bar(0.847f, 0.000f, 0.000f, 1);      // the tab bar
static const ImVec4 red_dot(0.965f, 0.220f, 0.200f, 1);      // the bar's polka dots
static const ImVec4 red_dark(0.690f, 0.020f, 0.035f, 1);     // a switch's chosen side
static const ImVec4 yellow(1.000f, 0.839f, 0.149f, 1);       // the selected value's plate, headings
static const ImVec4 yellow_lo(0.973f, 0.706f, 0.071f, 1);    // ... its lower edge
static const ImVec4 backdrop(0.000f, 0.063f, 0.133f, 0.84f); // over the game
static const ImVec4 row_fill(0.012f, 0.212f, 0.353f, 1);     // a row
static const ImVec4 row_hot(0.016f, 0.271f, 0.443f, 1);      // ... under the mouse
static const ImVec4 row_value(0.004f, 0.149f, 0.263f, 1);    // its value's side
static const ImVec4 line(0.055f, 0.420f, 0.643f, 1);         // rows' and cards' edges
static const ImVec4 card(0.004f, 0.118f, 0.212f, 0.97f);     // the explanation's card
static const ImVec4 ink(0.000f, 0.137f, 0.243f, 1);          // words on yellow
static const ImVec4 text(1, 1, 1, 1);
static const ImVec4 dim(0.620f, 0.780f, 0.890f, 1);          // a switch's other side, notes
static const ImVec4 cap_fill(0.902f, 0.961f, 1.000f, 1);     // the buttons' caps along the bottom
static const ImVec4 changed(1.000f, 0.839f, 0.149f, 1);      // a value not the default (on a blue row)
static const ImVec4 good(0.420f, 0.906f, 0.478f, 1), bad(1.000f, 0.463f, 0.408f, 1), warn(1.000f, 0.706f, 0.251f, 1);  // results

inline ImU32 u32(const ImVec4 &c, float alpha = 1) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, c.w * alpha));
}

// the lettering in the ImGui context drawing now (each context loads its own: game_font.h) and the frame's scale
// (1 at 720 lines)
inline GameFonts fonts;
inline float k = 1;
inline bool active = false;  // (its screen is being drawn: the start screen's popups over Settings take this look too)
// the font built nearest above px (a line's height), so words are drawn down a little rather than up
inline ImFont *pick(ImFont *const *f, int n, float px) {
    for (int i = 0; i < n; i++)
        if (f[i] && px <= f[i]->FontSize * 1.1f) return f[i];
    for (int i = n; i-- > 0;)
        if (f[i]) return f[i];
    return ImGui::GetFont();
}
inline ImFont *title_font(float px) { return pick(fonts.title, GAME_FONT_TITLES, px); }  // MarioFont
inline ImFont *body_font(float px) { return pick(fonts.body, GAME_FONT_BODIES, px); }    // the menus' text
inline ImVec2 measure(float px, const char *t, float wrap = 0) { return title_font(px)->CalcTextSizeA(px, FLT_MAX, wrap, t); }
inline void draw_text(ImDrawList *dl, float px, ImVec2 p, ImU32 col, const char *t, float wrap = 0) {
    dl->AddText(title_font(px), px, ImVec2(floorf(p.x), floorf(p.y)), col, t, NULL, wrap);
}
// t cut to w with "..." at its end
inline std::string fit(float px, const std::string &t, float w) {
    if (measure(px, t.c_str()).x <= w) return t;
    std::string s = t;
    while (!s.empty() && measure(px, (s + "...").c_str()).x > w) {
        while (!s.empty() && ((unsigned char)s.back() & 0xC0) == 0x80) s.pop_back();  // (a whole UTF-8 character)
        if (!s.empty()) s.pop_back();
    }
    return s + "...";
}
// t at px, or smaller (down to lo) so that it fits w; what's still too long is cut
inline std::string shrink(float *px, float lo, const std::string &t, float w) {
    float z = measure(*px, t.c_str()).x;
    if (z > w) *px = fmaxf(lo, floorf(*px * w / z));
    return fit(*px, t, w);
}
// how far a quick ease goes this frame (about 90% of the way in a tenth of a second)
inline float ease(void) { return 1.0f - expf(-ImGui::GetIO().DeltaTime * 24.0f); }

// a key cap or a controller button along the bottom: its name on a light plate ("up" / "down" / "left" / "right": an
// arrow drawn instead, "circle" and "cross": PlayStation's). Returns its width; draw false: only that.
inline float cap(ImDrawList *dl, ImVec2 p, float h, const char *name, bool draw = true) {
    float px = h * 0.80f;
    int dir = !strcmp(name, "up") ? 0 : !strcmp(name, "right") ? 1 : !strcmp(name, "down") ? 2 : !strcmp(name, "left") ? 3 : -1;
    bool ring = !strcmp(name, "circle"), cross = !strcmp(name, "cross");
    float w = dir >= 0 || ring || cross ? h : fmaxf(h, measure(px, name).x + h * 0.5f);
    if (!draw) return w;
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), u32(cap_fill), h * 0.22f);
    ImVec2 m(p.x + w * 0.5f, p.y + h * 0.5f);
    if (dir >= 0) {
        static const float dx[4] = {0, 1, 0, -1}, dy[4] = {-1, 0, 1, 0};
        float s = h * 0.26f, fx = dx[dir], fy = dy[dir];  // (the tip that way, the base across)
        dl->AddTriangleFilled(ImVec2(m.x + fx * s, m.y + fy * s), ImVec2(m.x - fx * s * 0.7f - fy * s, m.y - fy * s * 0.7f + fx * s),
                              ImVec2(m.x - fx * s * 0.7f + fy * s, m.y - fy * s * 0.7f - fx * s), u32(ink));
    } else if (ring) {
        dl->AddCircle(m, h * 0.28f, u32(ink), 20, fmaxf(1.5f, h * 0.09f));
    } else if (cross) {
        float s = h * 0.24f, t = fmaxf(1.5f, h * 0.09f);
        dl->AddLine(ImVec2(m.x - s, m.y - s), ImVec2(m.x + s, m.y + s), u32(ink), t);
        dl->AddLine(ImVec2(m.x + s, m.y - s), ImVec2(m.x - s, m.y + s), u32(ink), t);
    } else {
        ImVec2 z = measure(px, name);
        draw_text(dl, px, ImVec2(p.x + (w - z.x) * 0.5f, p.y + (h - z.y) * 0.5f), u32(ink), name);
    }
    return w;
}

// ImGui's own widgets in the menu (the Controls page's bindings, text fields) in its colors
inline void apply(ImGuiStyle &st, float s) {
    ImVec4 *c = st.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(backdrop.x, backdrop.y, backdrop.z, 1);
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = card;
    c[ImGuiCol_Border] = line;
    c[ImGuiCol_Text] = text;
    c[ImGuiCol_TextDisabled] = dim;
    c[ImGuiCol_FrameBg] = row_value;
    c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_FrameBgActive] = row_hot;
    c[ImGuiCol_Button] = row_fill;
    c[ImGuiCol_ButtonHovered] = row_hot;
    c[ImGuiCol_ButtonActive] = red;
    c[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_HeaderHovered] = row_hot;
    c[ImGuiCol_HeaderActive] = red;
    c[ImGuiCol_CheckMark] = yellow;
    c[ImGuiCol_SliderGrab] = yellow;
    c[ImGuiCol_SliderGrabActive] = yellow_lo;
    c[ImGuiCol_NavCursor] = yellow;
    c[ImGuiCol_Separator] = line;
    c[ImGuiCol_TextSelectedBg] = ImVec4(red.x, red.y, red.z, 0.5f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = yellow;
    c[ImGuiCol_ScrollbarGrabHovered] = c[ImGuiCol_ScrollbarGrabActive] = yellow_lo;
    c[ImGuiCol_TableHeaderBg] = row_value;
    c[ImGuiCol_TableRowBg] = ImVec4(card.x, card.y, card.z, 0.80f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(row_value.x, row_value.y, row_value.z, 0.86f);
    c[ImGuiCol_TableBorderStrong] = c[ImGuiCol_TableBorderLight] = line;
    st.WindowRounding = st.PopupRounding = 10 * s;
    st.ChildRounding = 0;
    st.FrameRounding = st.GrabRounding = 6 * s;
    st.WindowBorderSize = st.PopupBorderSize = 1.5f;
    st.FrameBorderSize = 0;
    st.WindowPadding = ImVec2(18 * s, 16 * s);
    st.FramePadding = ImVec2(10 * s, 5 * s);
    st.ItemSpacing = ImVec2(10 * s, 7 * s);
    st.ItemInnerSpacing = ImVec2(8 * s, 6 * s);
    st.CellPadding = ImVec2(5 * s, 3 * s);
    st.ScrollbarSize = 6 * s;
    st.ScrollbarRounding = 3 * s;
    st.GrabMinSize = 10 * s;
    st.DisabledAlpha = 0.45f;
}
}  // namespace look

// The whole screen in the menu's look (runtime/ui/menu.mm), in the current ImGui context.
// Settings: the tabs and their pages (in_game false: the start screen's, whose own first tab, Prelaunch, prelaunch draws).
// icons: the device's button names (glyphs.h ICONS_*). True when it's to close.
bool menu_settings_screen(ImVec2 ds, bool in_game, void (*prelaunch)(float), int icons, const GameFonts &fonts);
