// The recomp's own UI - the start screen (launcher.mm), the in-game menu (menu.mm, option_rows.mm, controls_ui.mm), the
// on-screen keyboard (osk.mm) and the achievement popup - in 3D World + Bowser's Fury's own look, from its pause menu (a
// capture, 2026-11-28): a white card with round corners under a navy header whose lower edge is a row of small zigzag
// teeth, the title in white; buttons are pills - white with a light gray edge and gray text, the selected one pure red
// with white text, a little bigger, a cyan crescent either side. namespace w3d: its colors and shapes (k: the UI's scale,
// 1 at 1080 lines); namespace theme: the same colors for ImGui's own widgets and text.
#pragma once
#include <float.h>
#include <math.h>
#include "imgui.h"
#include "imgui_internal.h"  // (CalcItemSize, the current item's flags)

namespace w3d {
static const ImU32 navy = IM_COL32(0, 83, 134, 255), navy_dark = IM_COL32(0, 40, 68, 255), red = IM_COL32(255, 0, 0, 255),
                   cyan = IM_COL32(0, 192, 255, 255), edge = IM_COL32(229, 229, 229, 255), gray = IM_COL32(118, 118, 118, 255),
                   gray_off = IM_COL32(200, 200, 200, 255), ink = IM_COL32(66, 66, 66, 255), white = IM_COL32(255, 255, 255, 255),
                   green = IM_COL32(30, 150, 60, 255), warn = IM_COL32(214, 92, 0, 255), blue = IM_COL32(0, 128, 204, 255),
                   panel = IM_COL32(239, 245, 250, 255);  // (a light blue-gray: the description beside the option rows)

// the header's zigzag: teeth of the header's color pointing down along y, from x0 to x1 (centered)
inline void zigzag(ImDrawList *dl, float x0, float x1, float y, ImU32 col, float k) {
    float p = 15 * k, d = 7 * k;
    int n = (int)((x1 - x0) / p);
    float x = x0 + ((x1 - x0) - n * p) * 0.5f;
    for (int i = 0; i < n; i++, x += p) dl->AddTriangleFilled(ImVec2(x, y - 0.5f), ImVec2(x + p, y - 0.5f), ImVec2(x + p * 0.5f, y + d), col);
}

// the card: a soft shadow, white with round corners; a navy header hh high (0: none) with the zigzag under it
inline void card(ImDrawList *dl, ImVec2 a, ImVec2 b, float hh, float k, float alpha = 1) {
    float r = 30 * k;
    int al = (int)(255 * alpha);
    for (int i = 6; i >= 1; i--) {
        float g = i * 3.5f * k;
        dl->AddRectFilled(ImVec2(a.x - g, a.y - g + 8 * k), ImVec2(b.x + g, b.y + g + 8 * k), IM_COL32(0, 24, 60, (int)(10 * alpha)), r + g);
    }
    dl->AddRectFilled(a, b, IM_COL32(255, 255, 255, al), r);
    if (hh <= 0) return;
    ImU32 nv = IM_COL32(0, 83, 134, al);
    dl->AddRectFilled(a, ImVec2(b.x, a.y + hh), nv, r, ImDrawFlags_RoundCornersTop);
    zigzag(dl, a.x + r * 0.3f, b.x - r * 0.3f, a.y + hh, nv, k);
}

// the header's title: white with a dark edge and a soft shadow under it
inline void title_text(ImDrawList *dl, ImFont *f, float size, ImVec2 p, const char *t, float k) {
    float o = 2.4f * k;
    dl->AddText(f, size, ImVec2(p.x + o, p.y + 2.2f * o), IM_COL32(0, 24, 44, 150), t);
    for (int i = 0; i < 8; i++) dl->AddText(f, size, ImVec2(p.x + cosf(i * 0.7854f) * o, p.y + sinf(i * 0.7854f) * o), navy_dark, t);
    dl->AddText(f, size, p, white, t);
}

// one cyan crescent beside a pill's round end (side -1: left, +1: right): between an arc hugging the end (radius r1
// about c) and a rounder one through the same two points, t thick in the middle
inline void crescent(ImDrawList *dl, ImVec2 c, float r1, float side, float t, ImU32 col) {
    float th = 0.95f, half = r1 * sinf(th), cx = c.x + side * r1 * cosf(th);  // (the chord: vertical, at cx)
    float sag = r1 * (1 - cosf(th)) + t, r2 = (half * half + sag * sag) / (2 * sag);
    ImVec2 c2(cx + side * (sag - r2), c.y);
    float ph = asinf(fminf(half / r2, 1.0f)), base = side < 0 ? 3.14159265f : 0;
    // (a strip of quads between the arcs, unsmoothed - smoothed each, their shared edges showed as seams - then the
    // two arcs drawn over as smooth lines; a concave fill went wrong where the arcs meet)
    const int n = 16;
    ImVec2 out[n + 1], in[n + 1];
    for (int i = 0; i <= n; i++) {
        float f = (float)i / n, ao = base - ph + 2 * ph * f, ai = base - th + 2 * th * f;
        out[i] = ImVec2(c2.x + cosf(ao) * r2, c2.y + sinf(ao) * r2), in[i] = ImVec2(c.x + cosf(ai) * r1, c.y + sinf(ai) * r1);
    }
    ImDrawListFlags fl = dl->Flags;
    dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;
    for (int i = 0; i < n; i++) dl->AddQuadFilled(out[i], out[i + 1], in[i + 1], in[i], col);
    dl->Flags = fl;
    dl->AddPolyline(out, n + 1, col, ImDrawFlags_None, 1.0f);
    dl->AddPolyline(in, n + 1, col, ImDrawFlags_None, 1.0f);
}

// The pill of a button in a..b, without its label: selected (red, a touch bigger; crescents moving out with pulse 0..1
// when crescents), plain (white with a gray edge) or off (paler edge). a / b become the pill as drawn (bigger when
// selected); returns the label's color.
inline ImU32 pill_shape(ImDrawList *dl, ImVec2 &a, ImVec2 &b, bool sel, bool off, float pulse, float k, bool crescents = true) {
    float h = b.y - a.y;
    if (sel && !off) {
        float gx = crescents ? h * 0.10f : 0, gy = crescents ? h * 0.05f : 0;
        a = ImVec2(a.x - gx, a.y - gy), b = ImVec2(b.x + gx, b.y + gy), h = b.y - a.y;
        dl->AddRectFilled(ImVec2(a.x, a.y + 5 * k), ImVec2(b.x, b.y + 5 * k), IM_COL32(110, 0, 0, 55), h * 0.5f);
        dl->AddRectFilled(a, b, red, h * 0.5f);
        if (crescents) {
            float r1 = h * 0.5f + (7 + 4 * pulse) * k, t = 10 * k;
            for (int side = -1; side <= 1; side += 2) {  // (a soft glow under each, as the game's have)
                ImVec2 c(side < 0 ? a.x + h * 0.5f : b.x - h * 0.5f, (a.y + b.y) * 0.5f);
                crescent(dl, ImVec2(c.x, c.y + 3 * k), r1 - 1 * k, (float)side, t + 4 * k, IM_COL32(0, 120, 190, 50));
                crescent(dl, c, r1, (float)side, t, cyan);
            }
        }
        return white;
    }
    float e = 3.5f * k;
    dl->AddRectFilled(a, b, off ? IM_COL32(238, 238, 238, 255) : edge, h * 0.5f);
    dl->AddRectFilled(ImVec2(a.x + e, a.y + e), ImVec2(b.x - e, b.y - e), white, h * 0.5f - e);
    return off ? gray_off : gray;
}

// a pill button's look in a..b with its label centered at font size fs
inline void pill(ImDrawList *dl, ImVec2 a, ImVec2 b, bool sel, bool off, float pulse, float k, ImFont *f, float fs, const char *t) {
    ImU32 tc = pill_shape(dl, a, b, sel, off, pulse, k);
    ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, 0, t);
    dl->AddText(f, fs, ImVec2((a.x + b.x - ts.x) * 0.5f, (a.y + b.y - ts.y) * 0.5f), tc, t);
}

// the pulse of the selected pill's crescents, 0..1
inline float pulse(void) { return 0.5f + 0.5f * sinf((float)ImGui::GetTime() * 4.5f); }

// The UI's scale where only ImGui's own state is at hand: the current font as tall as the menus' text at 1080 lines
inline float scale_now(void) { return ImGui::GetFontSize() / 39.0f; }

// A drawn check mark, u wide, at p (its box's top left), t thick
inline void tick(ImDrawList *dl, ImVec2 p, float u, ImU32 col, float t) {
    dl->AddLine(ImVec2(p.x + u * 0.18f, p.y + u * 0.52f), ImVec2(p.x + u * 0.42f, p.y + u * 0.76f), col, t);
    dl->AddLine(ImVec2(p.x + u * 0.42f, p.y + u * 0.76f), ImVec2(p.x + u * 0.84f, p.y + u * 0.26f), col, t);
}

// A check box (s: its side) centered at c: a rounded square, navy and ticked when on; on a selected (red) pill, white;
// off: grayed out
inline void check_box(ImDrawList *dl, ImVec2 c, float s, bool on, bool lit, bool off, float k) {
    ImVec2 a(c.x - s * 0.5f, c.y - s * 0.5f), b(c.x + s * 0.5f, c.y + s * 0.5f);
    float r = s * 0.24f, e = 3 * k;
    ImU32 rim = off ? IM_COL32(222, 222, 222, 255) : lit ? white : IM_COL32(196, 196, 196, 255);
    ImU32 fill = off ? IM_COL32(205, 205, 205, 255) : lit ? white : navy;
    if (on) {
        dl->AddRectFilled(a, b, fill, r);
        tick(dl, a, s, off ? white : lit ? red : white, 3.6f * k);
    } else {
        dl->AddRect(ImVec2(a.x + e * 0.5f, a.y + e * 0.5f), ImVec2(b.x - e * 0.5f, b.y - e * 0.5f), rim, r, 0, e);
    }
}

// The round close button's look (a circle of radius r at c): white with a navy X; lit, red with a white X
inline void close_button(ImDrawList *dl, ImVec2 c, float r, bool lit, float k) {
    dl->AddCircleFilled(ImVec2(c.x, c.y + 3 * k), r, IM_COL32(0, 20, 40, 60), 32);
    dl->AddCircleFilled(c, r, lit ? red : white, 32);
    float m = r * 0.42f, t = 4.2f * k;
    ImU32 col = lit ? white : navy;
    dl->AddLine(ImVec2(c.x - m, c.y - m), ImVec2(c.x + m, c.y + m), col, t);
    dl->AddLine(ImVec2(c.x + m, c.y - m), ImVec2(c.x - m, c.y + m), col, t);
}

// A section heading on a white card: navy text, a light line running on from it to x1
inline void heading(const char *t, float x1 = -1) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(navy));
    ImGui::TextUnformatted(t);
    ImGui::PopStyleColor();
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    float k = scale_now(), x0 = b.x + 14 * k, y = (a.y + b.y) * 0.5f + 1 * k;
    if (x1 < 0) x1 = a.x + ImGui::GetContentRegionAvail().x;
    if (x1 > x0) ImGui::GetWindowDrawList()->AddLine(ImVec2(x0, y), ImVec2(x1, y), edge, 2 * k);
}

// How a button() shows besides plain: chosen (one of a set: navy, white text) or warning (light red, red text)
enum { BTN_PLAIN, BTN_ON, BTN_WARN };

// ImGui::Button in this look: a pill (round keys when it's square), red with white text while it has the cursor or the
// mouse; look: BTN_*; text: the label's color when plain (0: gray). size as ImGui::Button's. True when pressed.
inline bool button(const char *label, ImVec2 size = ImVec2(0, 0), int look = BTN_PLAIN, ImU32 text = 0) {
    ImGuiContext &g = *GImGui;
    const ImGuiStyle &st = ImGui::GetStyle();
    ImVec2 ts = ImGui::CalcTextSize(label, NULL, true);
    float h = ts.y + st.FramePadding.y * 2;
    ImVec2 sz = ImGui::CalcItemSize(size, ts.x + h, h);  // (round ends: half the height either side of the label)
    ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + sz.x, a.y + sz.y);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the pill shows the cursor, not ImGui's box)
    bool pressed = ImGui::InvisibleButton(label, sz, ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool off = (g.LastItemData.ItemFlags & ImGuiItemFlags_Disabled) != 0;
    bool lit = !off && (ImGui::IsItemHovered() || (ImGui::IsItemFocused() && g.NavCursorVisible));
    float k = scale_now();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 tc;
    if (!lit && look == BTN_ON && !off) {
        dl->AddRectFilled(a, b, navy, sz.y * 0.5f), tc = white;
    } else if (!lit && look == BTN_WARN && !off) {
        dl->AddRectFilled(a, b, IM_COL32(255, 222, 222, 255), sz.y * 0.5f), tc = red;
    } else {
        tc = pill_shape(dl, a, b, lit, off, 0, k, false);
        if (!lit && !off && text) tc = text;
    }
    const char *end = ImGui::FindRenderedTextEnd(label);
    ImGui::PushClipRect(a, b, true);
    dl->AddText(ImVec2((a.x + b.x - ts.x) * 0.5f, (a.y + b.y - ts.y) * 0.5f), tc, label, end);
    ImGui::PopClipRect();
    return pressed;
}

// ImGui::Checkbox in this look: a rounded box, navy and ticked when on, its edge red (a light red inside, or red when
// on) while it has the cursor or the mouse; the label after it. True when it changed.
inline bool checkbox(const char *label, bool *v) {
    ImGuiContext &g = *GImGui;
    float fs = ImGui::GetFontSize(), s = fs * 1.05f, k = scale_now();
    ImVec2 ts = ImGui::CalcTextSize(label, NULL, true);
    float h = fmaxf(s, ts.y) + ImGui::GetStyle().FramePadding.y;
    ImVec2 a = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool pressed = ImGui::InvisibleButton(label, ImVec2(s + fs * 0.5f + ts.x, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    if (pressed) *v = !*v;
    bool off = (g.LastItemData.ItemFlags & ImGuiItemFlags_Disabled) != 0;
    bool lit = !off && (ImGui::IsItemHovered() || (ImGui::IsItemFocused() && g.NavCursorVisible));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 ba(a.x, a.y + (h - s) * 0.5f), bb(ba.x + s, ba.y + s);
    float r = s * 0.24f, e = 3 * k;
    if (*v) {
        dl->AddRectFilled(ba, bb, off ? IM_COL32(205, 205, 205, 255) : lit ? red : navy, r);
        tick(dl, ba, s, white, 3.6f * k);
    } else {
        if (lit) dl->AddRectFilled(ba, bb, IM_COL32(255, 228, 228, 255), r);
        dl->AddRect(ImVec2(ba.x + e * 0.5f, ba.y + e * 0.5f), ImVec2(bb.x - e * 0.5f, bb.y - e * 0.5f),
                    off ? IM_COL32(222, 222, 222, 255) : lit ? red : IM_COL32(196, 196, 196, 255), r, 0, e);
    }
    dl->AddText(ImVec2(bb.x + fs * 0.5f, a.y + (h - ts.y) * 0.5f), off ? gray_off : ink, label, ImGui::FindRenderedTextEnd(label));
    return pressed;
}
}  // namespace w3d

namespace theme {
// text and ImGui's own widgets on the white cards
static const ImVec4 heading(0.00f, 0.325f, 0.525f, 1);  // navy: headings
static const ImVec4 accent(0.00f, 0.50f, 0.80f, 1);     // blue: news, a result
static const ImVec4 text(0.26f, 0.26f, 0.26f, 1);       // ink
static const ImVec4 text_dim(0.46f, 0.46f, 0.46f, 1);   // gray
static const ImVec4 good(0.12f, 0.59f, 0.24f, 1);       // "ready", done
static const ImVec4 bad(0.86f, 0.10f, 0.08f, 1);        // failures
static const ImVec4 warn(0.84f, 0.36f, 0.00f, 1);       // a question to think twice about

inline ImU32 u32(const ImVec4 &c, float alpha = -1) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, alpha < 0 ? c.w : alpha));
}

// ImGui's colors in this look (the in-game menu's style, the start screen's)
inline void apply(ImGuiStyle &s) {
    ImVec4 *c = s.Colors;
    ImVec4 white(1, 1, 1, 1), red(1, 0, 0, 1), navy(0, 0.325f, 0.525f, 1);
    c[ImGuiCol_WindowBg] = white;
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = white;
    c[ImGuiCol_Text] = text;
    c[ImGuiCol_TextDisabled] = text_dim;
    c[ImGuiCol_TextSelectedBg] = ImVec4(0, 0.75f, 1, 0.35f);
    c[ImGuiCol_FrameBg] = ImVec4(0.93f, 0.93f, 0.93f, 1);
    c[ImGuiCol_FrameBgHovered] = ImVec4(1, 0.90f, 0.90f, 1);
    c[ImGuiCol_FrameBgActive] = ImVec4(1, 0.83f, 0.83f, 1);
    c[ImGuiCol_Button] = ImVec4(0.93f, 0.93f, 0.93f, 1);
    c[ImGuiCol_ButtonHovered] = ImVec4(1, 0.88f, 0.88f, 1);
    c[ImGuiCol_ButtonActive] = ImVec4(1, 0.80f, 0.80f, 1);
    c[ImGuiCol_Header] = ImVec4(1, 0.90f, 0.90f, 1);
    c[ImGuiCol_HeaderHovered] = ImVec4(1, 0.86f, 0.86f, 1);
    c[ImGuiCol_HeaderActive] = ImVec4(1, 0.80f, 0.80f, 1);
    c[ImGuiCol_Tab] = c[ImGuiCol_TabHovered] = c[ImGuiCol_TabSelected] = ImVec4(0, 0, 0, 0);  // (drawn: menu.mm tabs_body)
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_TabDimmedSelected] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_CheckMark] = navy;
    c[ImGuiCol_SliderGrab] = red;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.80f, 0, 0, 1);
    c[ImGuiCol_NavCursor] = red;
    c[ImGuiCol_Separator] = ImVec4(0.90f, 0.90f, 0.90f, 1);
    c[ImGuiCol_Border] = ImVec4(0.85f, 0.85f, 0.85f, 1);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.80f, 0.80f, 0.80f, 1);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.68f, 0.68f, 0.68f, 1);
    c[ImGuiCol_ScrollbarGrabActive] = navy;
    c[ImGuiCol_TableHeaderBg] = navy;
    c[ImGuiCol_TableRowBgAlt] = ImVec4(0, 0.325f, 0.525f, 0.045f);
    c[ImGuiCol_TableBorderLight] = c[ImGuiCol_TableBorderStrong] = ImVec4(0.90f, 0.90f, 0.90f, 1);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0.06f, 0.14f, 0.55f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = white;
    s.FrameRounding = 24, s.GrabRounding = 24, s.PopupRounding = 18, s.ScrollbarRounding = 12;
}
}  // namespace theme
