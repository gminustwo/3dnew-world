// The start screen's look (runtime/ui/launcher.mm, 2026-12-18, user: "match exactly like reluxe's"): Reluxe's clean_ui.h, the
// same but for this comment - plain and quiet: a dark window, flat cards with a hairline edge, white headings, gray
// explanations, one red button for what to do next. Inter (OFL, shipped: third_party/fonts/Inter) for the words; the icons
// are drawn here. Settings, there and in the game, has the menu's own look (menu_look.h).
#pragma once
#include <math.h>
#include <string.h>

#include <string>

#include "imgui.h"
#include "imgui_internal.h"
#include "../paths.h"

namespace clean {
static const ImVec4 bg(0.063f, 0.071f, 0.086f, 1);            // the window
static const ImVec4 surface(0.102f, 0.114f, 0.137f, 1);       // cards, secondary buttons
static const ImVec4 surface_hi(0.137f, 0.153f, 0.184f, 1);    // ... under the cursor
static const ImVec4 border(0.176f, 0.196f, 0.231f, 1);        // their hairline edge
static const ImVec4 text(0.929f, 0.937f, 0.949f, 1);
static const ImVec4 text_dim(0.612f, 0.643f, 0.690f, 1);
static const ImVec4 text_faint(0.431f, 0.459f, 0.510f, 1);
static const ImVec4 accent(0.886f, 0.255f, 0.255f, 1);        // Mario's red, a little softer: the one button to press
static const ImVec4 accent_hi(0.937f, 0.341f, 0.341f, 1);
static const ImVec4 accent_lo(0.769f, 0.204f, 0.208f, 1);
static const ImVec4 gold(0.976f, 0.737f, 0.106f, 1);          // the focus ring, the star
static const ImVec4 good(0.298f, 0.765f, 0.400f, 1);
static const ImVec4 bad(0.976f, 0.380f, 0.345f, 1);
static const ImVec4 warn(0.906f, 0.659f, 0.212f, 1);

inline ImU32 u32(const ImVec4 &c, float alpha = -1) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, alpha < 0 ? c.w : alpha));
}
inline ImVec4 mix(const ImVec4 &a, const ImVec4 &b, float t) {
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

// Inter at three weights in the ImGui context drawing now (NULL: ImGui's own): loaded into the start screen's font atlas
// (load_fonts) and set before it draws (use)
inline ImFont *f_regular = nullptr, *f_semibold = nullptr, *f_bold = nullptr;
struct Fonts { ImFont *regular, *semibold, *bold; };
inline void use(const Fonts &f) { f_regular = f.regular, f_semibold = f.semibold, f_bold = f.bold; }
// Inter into this context's atlas, built large and drawn smaller (a 4K window's too): Regular and SemiBold at 48 px,
// Bold at 96 for headings
inline Fonts load_fonts(ImFontAtlas *atlas) {
    static const ImWchar ranges[] = {0x20, 0xFF, 0x2013, 0x2014, 0x2018, 0x201D, 0x2022, 0x2022, 0x2026, 0x2026,
                                     0x2039, 0x203A, 0x2192, 0x2192, 0x2713, 0x2713, 0};
    auto one = [&](const char *file, float px) -> ImFont * {
        char path[1024];
        std::string dev = std::string("third_party/fonts/Inter/") + file;
        if (!rt_resource(file, dev.c_str(), path, sizeof path)) return NULL;
        return atlas->AddFontFromFileTTF(path, px, NULL, ranges);
    };
    return Fonts{one("Inter-Regular.ttf", 48), one("Inter-SemiBold.ttf", 48), one("Inter-Bold.ttf", 96)};
}
inline ImFont *font(ImFont *f) { return f ? f : ImGui::GetFont(); }
inline ImVec2 measure(ImFont *f, float size, const char *t, float wrap = 0) {
    return font(f)->CalcTextSizeA(size, FLT_MAX, wrap, t);
}
inline void draw_text(ImDrawList *dl, ImFont *f, float size, ImVec2 p, ImU32 col, const char *t, float wrap = 0) {
    dl->AddText(font(f), size, ImVec2(floorf(p.x), floorf(p.y)), col, t, NULL, wrap);
}
inline void text_centered(ImDrawList *dl, ImFont *f, float size, float cx, float y, ImU32 col, const char *t, float wrap = 0) {
    ImVec2 z = measure(f, size, t, wrap);
    if (wrap <= 0) { draw_text(dl, f, size, ImVec2(cx - z.x * 0.5f, y), col, t); return; }
    // (each wrapped line centered on its own)
    const char *p = t, *end = t + strlen(t);
    float lh = font(f)->FontSize * size / font(f)->FontSize, yy = y;
    while (p < end) {
        const char *e = font(f)->CalcWordWrapPositionA(size / font(f)->FontSize, p, end, wrap);
        if (e == p) e = p + 1;
        const char *nl = (const char *)memchr(p, '\n', (size_t)(e - p));
        if (nl) e = nl;
        ImVec2 lz = font(f)->CalcTextSizeA(size, FLT_MAX, 0, p, e);
        dl->AddText(font(f), size, ImVec2(floorf(cx - lz.x * 0.5f), floorf(yy)), col, p, e);
        yy += lh * 1.25f;
        p = e;
        while (p < end && (*p == ' ' || *p == '\n')) p++;
    }
}
// A path too long for w: its start and end, "..." between
inline std::string fit(ImFont *f, float size, const std::string &t, float w) {
    if (measure(f, size, t.c_str()).x <= w) return t;
    size_t keep = t.size();
    while (keep > 8) {
        keep -= 2;
        std::string s = t.substr(0, keep / 3) + "\xE2\x80\xA6" + t.substr(t.size() - (keep - keep / 3));
        if (measure(f, size, s.c_str()).x <= w) return s;
    }
    return t.substr(0, 8) + "\xE2\x80\xA6";
}

// ------------------------------------------------------------------ icons, drawn (c: the middle, z: the size)
enum Icon { I_NONE, I_PLAY, I_GEAR, I_CLOSE, I_FOLDER, I_BOX, I_DOWNLOAD, I_CHECK, I_HEART, I_BACK, I_TRASH, I_WARN,
            I_CHAT, I_PEOPLE };
inline void icon(ImDrawList *dl, Icon k, ImVec2 c, float z, ImU32 col) {
    float t = fmaxf(1.2f, z * 0.11f);
    switch (k) {
    case I_PLAY: {
        float h = z * 0.42f;
        dl->AddTriangleFilled(ImVec2(c.x - h * 0.75f, c.y - h), ImVec2(c.x - h * 0.75f, c.y + h), ImVec2(c.x + h, c.y), col);
        break;
    }
    case I_GEAR: {
        float ro = z * 0.46f, ri = z * 0.34f, rh = z * 0.15f;
        const int teeth = 8;
        dl->PathClear();
        for (int i = 0; i < teeth * 4; i++) {  // (a tooth: two points out, two in)
            float a = (i / (float)(teeth * 4)) * 6.2831853f - 3.14159265f / teeth * 0.5f;
            float r = (i % 4 == 1 || i % 4 == 2) ? ro : ri;
            dl->PathLineTo(ImVec2(c.x + cosf(a) * r, c.y + sinf(a) * r));
        }
        dl->PathStroke(col, ImDrawFlags_Closed, t);
        dl->AddCircle(c, rh, col, 16, t);
        break;
    }
    case I_PEOPLE: {  // (two heads and shoulders)
        for (int i = 0; i < 2; i++) {
            float x = c.x + (i ? z * 0.22f : -z * 0.22f), y = c.y - z * 0.16f;
            dl->AddCircleFilled(ImVec2(x, y), z * 0.15f, col, 16);
            dl->PathClear();
            dl->PathArcTo(ImVec2(x, c.y + z * 0.34f), z * 0.21f, 3.14159265f, 6.2831853f, 14);
            dl->PathFillConvex(col);
        }
        break;
    }
    case I_CLOSE: {
        float h = z * 0.3f;
        dl->AddLine(ImVec2(c.x - h, c.y - h), ImVec2(c.x + h, c.y + h), col, t * 1.1f);
        dl->AddLine(ImVec2(c.x + h, c.y - h), ImVec2(c.x - h, c.y + h), col, t * 1.1f);
        break;
    }
    case I_FOLDER: {
        float w = z * 0.86f, h = z * 0.62f, x = c.x - w * 0.5f, y = c.y - h * 0.4f;
        dl->PathClear();
        dl->PathLineTo(ImVec2(x, y + h));
        dl->PathLineTo(ImVec2(x, y - h * 0.18f));
        dl->PathLineTo(ImVec2(x + w * 0.36f, y - h * 0.18f));
        dl->PathLineTo(ImVec2(x + w * 0.46f, y));
        dl->PathLineTo(ImVec2(x + w, y));
        dl->PathLineTo(ImVec2(x + w, y + h));
        dl->PathStroke(col, ImDrawFlags_Closed, t);
        break;
    }
    case I_BOX: {  // a package
        float w = z * 0.78f, h = z * 0.7f;
        ImVec2 a(c.x - w * 0.5f, c.y - h * 0.5f), b(c.x + w * 0.5f, c.y + h * 0.5f);
        dl->AddRect(a, b, col, z * 0.08f, 0, t);
        dl->AddLine(ImVec2(a.x, a.y + h * 0.3f), ImVec2(b.x, a.y + h * 0.3f), col, t);
        dl->AddLine(ImVec2(c.x - w * 0.12f, a.y + h * 0.3f), ImVec2(c.x - w * 0.12f, a.y + h * 0.52f), col, t);
        dl->AddLine(ImVec2(c.x + w * 0.12f, a.y + h * 0.3f), ImVec2(c.x + w * 0.12f, a.y + h * 0.52f), col, t);
        break;
    }
    case I_DOWNLOAD: {
        float h = z * 0.38f;
        dl->AddLine(ImVec2(c.x, c.y - h), ImVec2(c.x, c.y + h * 0.5f), col, t);
        dl->AddLine(ImVec2(c.x - h * 0.55f, c.y), ImVec2(c.x, c.y + h * 0.55f), col, t);
        dl->AddLine(ImVec2(c.x + h * 0.55f, c.y), ImVec2(c.x, c.y + h * 0.55f), col, t);
        dl->AddLine(ImVec2(c.x - h, c.y + h), ImVec2(c.x + h, c.y + h), col, t);
        break;
    }
    case I_CHECK: {
        float h = z * 0.34f;
        dl->AddLine(ImVec2(c.x - h, c.y), ImVec2(c.x - h * 0.3f, c.y + h * 0.7f), col, t * 1.2f);
        dl->AddLine(ImVec2(c.x - h * 0.3f, c.y + h * 0.7f), ImVec2(c.x + h, c.y - h * 0.6f), col, t * 1.2f);
        break;
    }
    case I_HEART: {
        float r = z * 0.2f;
        dl->AddCircleFilled(ImVec2(c.x - r * 0.95f, c.y - r * 0.45f), r, col, 16);
        dl->AddCircleFilled(ImVec2(c.x + r * 0.95f, c.y - r * 0.45f), r, col, 16);
        dl->AddTriangleFilled(ImVec2(c.x - r * 1.92f, c.y - r * 0.25f), ImVec2(c.x + r * 1.92f, c.y - r * 0.25f),
                              ImVec2(c.x, c.y + r * 1.75f), col);
        break;
    }
    case I_BACK: {
        float h = z * 0.32f;
        dl->AddLine(ImVec2(c.x + h, c.y), ImVec2(c.x - h, c.y), col, t);
        dl->AddLine(ImVec2(c.x - h, c.y), ImVec2(c.x - h * 0.2f, c.y - h * 0.8f), col, t);
        dl->AddLine(ImVec2(c.x - h, c.y), ImVec2(c.x - h * 0.2f, c.y + h * 0.8f), col, t);
        break;
    }
    case I_TRASH: {
        float w = z * 0.56f, h = z * 0.6f;
        dl->AddLine(ImVec2(c.x - w * 0.62f, c.y - h * 0.4f), ImVec2(c.x + w * 0.62f, c.y - h * 0.4f), col, t);
        dl->AddLine(ImVec2(c.x - w * 0.18f, c.y - h * 0.55f), ImVec2(c.x + w * 0.18f, c.y - h * 0.55f), col, t);
        dl->PathClear();
        dl->PathLineTo(ImVec2(c.x - w * 0.5f, c.y - h * 0.4f));
        dl->PathLineTo(ImVec2(c.x - w * 0.4f, c.y + h * 0.55f));
        dl->PathLineTo(ImVec2(c.x + w * 0.4f, c.y + h * 0.55f));
        dl->PathLineTo(ImVec2(c.x + w * 0.5f, c.y - h * 0.4f));
        dl->PathStroke(col, 0, t);
        break;
    }
    case I_WARN: {
        float h = z * 0.42f;
        dl->AddTriangle(ImVec2(c.x, c.y - h), ImVec2(c.x - h * 1.1f, c.y + h * 0.8f), ImVec2(c.x + h * 1.1f, c.y + h * 0.8f), col, t);
        dl->AddLine(ImVec2(c.x, c.y - h * 0.35f), ImVec2(c.x, c.y + h * 0.25f), col, t);
        dl->AddCircleFilled(ImVec2(c.x, c.y + h * 0.52f), t * 0.7f, col);
        break;
    }
    case I_CHAT: {
        float w = z * 0.8f, h = z * 0.56f;
        ImVec2 a(c.x - w * 0.5f, c.y - h * 0.6f), b(c.x + w * 0.5f, c.y + h * 0.4f);
        dl->AddRect(a, b, col, h * 0.35f, 0, t);
        dl->AddTriangleFilled(ImVec2(c.x - w * 0.2f, b.y - t), ImVec2(c.x - w * 0.02f, b.y - t), ImVec2(c.x - w * 0.24f, b.y + h * 0.32f), col);
        break;
    }
    default: break;
    }
}

// ------------------------------------------------------------------ cards, buttons
inline void card(ImDrawList *dl, ImVec2 a, ImVec2 b, float s, const ImVec4 &fill = surface, const ImVec4 &edge = border) {
    float r = 10 * s;
    dl->AddRectFilled(a, b, u32(fill), r);
    dl->AddRect(a, b, u32(edge), r, 0, fmaxf(1.0f, 1.0f * s));
}

// The controller's (or the keyboard's) cursor is on the item just made
inline bool nav_on_item() {
    ImGuiContext &g = *ImGui::GetCurrentContext();
    return ImGui::IsItemFocused() && g.NavCursorVisible;
}
inline void focus_ring(ImDrawList *dl, ImVec2 a, ImVec2 b, float r, float s) {
    float g = 3 * s;
    dl->AddRect(ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g), u32(gold), r + g, 0, fmaxf(1.5f, 2 * s));
}

enum Kind { PRIMARY, SECONDARY, GHOST, DANGER, DANGER_SOLID };
// A button at p (screen), size z: an icon (optional) and a label, centered. Returns true when pressed. A disabled one
// stays where it is, faded, and can't be reached.
inline bool button(const char *id, const char *label, ImVec2 p, ImVec2 z, Kind kind, float s, Icon ic = I_NONE,
                   bool enabled = true, float font_size = 0) {
    ImGui::SetCursorScreenPos(p);
    ImGui::PushID(id);
    if (!enabled) ImGui::BeginDisabled();
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (drawn here: focus_ring)
    bool hit = ImGui::InvisibleButton("##b", z, ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = enabled && (ImGui::IsItemHovered() || nav_on_item()), held = enabled && ImGui::IsItemActive();
    bool ring = enabled && nav_on_item();
    if (!enabled) ImGui::EndDisabled();
    ImGui::PopID();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = p, b(p.x + z.x, p.y + z.y);
    float r = fminf(10 * s, z.y * 0.5f);
    ImVec4 fill, edge, fg;
    switch (kind) {
    case PRIMARY:
        fill = held ? accent_lo : hot ? accent_hi : accent, edge = fill, fg = ImVec4(1, 1, 1, 1);
        break;
    case DANGER_SOLID:
        fill = held ? accent_lo : hot ? accent_hi : accent, edge = fill, fg = ImVec4(1, 1, 1, 1);
        break;
    case DANGER:
        fill = hot ? ImVec4(bad.x, bad.y, bad.z, 0.16f) : surface, edge = hot ? bad : border, fg = bad;
        break;
    case GHOST:
        fill = hot ? surface_hi : ImVec4(0, 0, 0, 0), edge = fill, fg = hot ? text : text_dim;
        break;
    default:
        fill = held ? surface : hot ? surface_hi : surface, edge = hot ? mix(border, text_faint, 0.6f) : border, fg = text;
        break;
    }
    float alpha = enabled ? 1.0f : 0.4f;
    if (fill.w > 0) dl->AddRectFilled(a, b, u32(fill, fill.w * alpha), r);
    if (edge.w > 0 && kind != PRIMARY && kind != DANGER_SOLID) dl->AddRect(a, b, u32(edge, alpha), r, 0, fmaxf(1.0f, s));
    if (ring) focus_ring(dl, a, b, r, s);
    float fs = font_size > 0 ? font_size : 15 * s;
    ImVec2 tz = label && *label ? measure(f_semibold, fs, label) : ImVec2(0, fs);
    float iz = ic != I_NONE ? fs * 1.05f : 0, gap = ic != I_NONE && label && *label ? fs * 0.5f : 0;
    float x = (a.x + b.x - tz.x - iz - gap) * 0.5f, cy = (a.y + b.y) * 0.5f;
    ImU32 col = u32(fg, alpha);
    if (ic != I_NONE) icon(dl, ic, ImVec2(x + iz * 0.5f, cy), iz, col);
    if (label && *label) draw_text(dl, f_semibold, fs, ImVec2(x + iz + gap, cy - tz.y * 0.5f), col, label);
    return hit && enabled;
}
// A round icon button (the top bar's): z its side; tip: said beside it while it's under the cursor
inline bool icon_button(const char *id, Icon ic, ImVec2 p, float z, float s, const char *tip, bool enabled = true) {
    ImGui::SetCursorScreenPos(p);
    ImGui::PushID(id);
    if (!enabled) ImGui::BeginDisabled();
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool hit = ImGui::InvisibleButton("##i", ImVec2(z, z), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = enabled && (ImGui::IsItemHovered() || nav_on_item()), ring = enabled && nav_on_item();
    if (!enabled) ImGui::EndDisabled();
    ImGui::PopID();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 c(p.x + z * 0.5f, p.y + z * 0.5f);
    dl->AddCircleFilled(c, z * 0.5f, u32(hot ? surface_hi : surface), 32);
    if (ring) dl->AddCircle(c, z * 0.5f + 3 * s, u32(gold), 32, fmaxf(1.5f, 2 * s));
    icon(dl, ic, c, z * 0.46f, u32(hot ? text : text_dim, enabled ? 1.0f : 0.4f));
    if (hot && tip && *tip) {  // (its name, under it)
        float fs = 12.5f * s;
        ImVec2 tz = measure(f_semibold, fs, tip);
        ImVec2 ta(c.x - tz.x * 0.5f - 8 * s, p.y + z + 8 * s), tb(c.x + tz.x * 0.5f + 8 * s, p.y + z + 8 * s + tz.y + 8 * s);
        float over = tb.x - (ImGui::GetIO().DisplaySize.x - 8 * s);  // (kept inside the window)
        if (over > 0) ta.x -= over, tb.x -= over;
        ImDrawList *fg = ImGui::GetForegroundDrawList();
        fg->AddRectFilled(ta, tb, u32(surface_hi), 6 * s);
        fg->AddRect(ta, tb, u32(border), 6 * s, 0, fmaxf(1.0f, s));
        draw_text(fg, f_semibold, fs, ImVec2(ta.x + 8 * s, ta.y + 4 * s), u32(text), tip);
    }
    return hit && enabled;
}
// A switch at p (its size: 40 x 22 at s 1)
inline bool toggle(const char *id, ImVec2 p, bool *v, float s, bool enabled = true) {
    ImVec2 z(40 * s, 22 * s);
    ImGui::SetCursorScreenPos(p);
    ImGui::PushID(id);
    if (!enabled) ImGui::BeginDisabled();
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool hit = ImGui::InvisibleButton("##t", z, ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = enabled && (ImGui::IsItemHovered() || nav_on_item()), ring = enabled && nav_on_item();
    if (!enabled) ImGui::EndDisabled();
    float *k = ImGui::GetStateStorage()->GetFloatRef(ImGui::GetID("##k"), *v ? 1.0f : 0.0f);
    ImGui::PopID();
    if (hit && enabled) *v = !*v;
    *k += ((*v ? 1.0f : 0.0f) - *k) * fminf(1, ImGui::GetIO().DeltaTime * 16);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = p, b(p.x + z.x, p.y + z.y);
    float alpha = enabled ? 1.0f : 0.4f;
    dl->AddRectFilled(a, b, u32(mix(hot ? surface_hi : border, accent, *k), alpha), z.y * 0.5f);
    float r = z.y * 0.5f - 3 * s;
    dl->AddCircleFilled(ImVec2(a.x + z.y * 0.5f + (z.x - z.y) * *k, (a.y + b.y) * 0.5f), r, u32(text, alpha), 24);
    if (ring) focus_ring(dl, a, b, z.y * 0.5f, s);
    return hit && enabled;
}
inline void progress(ImDrawList *dl, ImVec2 a, ImVec2 b, float f, float s) {
    float r = (b.y - a.y) * 0.5f;
    dl->AddRectFilled(a, b, u32(border), r);
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    if (f > 0) dl->AddRectFilled(a, ImVec2(a.x + fmaxf((b.x - a.x) * f, (b.y - a.y)), b.y), u32(accent), r);
    (void)s;
}

// The look of ImGui's own windows and widgets on the start screen: its popups, text fields
inline void apply(ImGuiStyle &st, float s) {
    ImVec4 *c = st.Colors;
    c[ImGuiCol_WindowBg] = bg;
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = surface;
    c[ImGuiCol_Border] = border;
    c[ImGuiCol_Text] = text;
    c[ImGuiCol_TextDisabled] = text_dim;
    c[ImGuiCol_FrameBg] = ImVec4(0.078f, 0.086f, 0.106f, 1);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.094f, 0.102f, 0.122f, 1);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.094f, 0.102f, 0.122f, 1);
    c[ImGuiCol_Button] = surface_hi;
    c[ImGuiCol_ButtonHovered] = mix(surface_hi, text_faint, 0.35f);
    c[ImGuiCol_ButtonActive] = surface;
    c[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_HeaderActive] = ImVec4(1, 1, 1, 0.10f);
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = accent_hi;
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_Separator] = border;
    c[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.35f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.62f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = bg;
    // (the rest the in-game menu's own style - theme.h, light - would leave: menu.mm draws its menu in this look too)
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = border;
    c[ImGuiCol_ScrollbarGrabHovered] = text_faint;
    c[ImGuiCol_ScrollbarGrabActive] = text_dim;
    c[ImGuiCol_TableHeaderBg] = surface;
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_TableBorderStrong] = c[ImGuiCol_TableBorderLight] = border;
    c[ImGuiCol_SeparatorHovered] = c[ImGuiCol_SeparatorActive] = text_faint;
    c[ImGuiCol_PlotHistogram] = accent;
    for (ImGuiCol t : {ImGuiCol_Tab, ImGuiCol_TabHovered, ImGuiCol_TabSelected, ImGuiCol_TabSelectedOverline, ImGuiCol_TabDimmed,
                       ImGuiCol_TabDimmedSelected, ImGuiCol_TabDimmedSelectedOverline})
        c[t] = ImVec4(0, 0, 0, 0);  // (tabs: drawn as pills - menu.mm; ImGui's own line under them too)
    st.WindowRounding = st.PopupRounding = 14 * s;
    st.FrameRounding = 8 * s;
    st.WindowBorderSize = st.PopupBorderSize = 1;
    st.FrameBorderSize = 1;
    st.FramePadding = ImVec2(12 * s, 9 * s);
    st.ItemSpacing = ImVec2(10 * s, 10 * s);
}
}  // namespace clean
