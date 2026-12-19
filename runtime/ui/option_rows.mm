// Settings pages (see option_rows.h) in the menu's look (menu_look.h): option rows on the left - the name, and the value
// on the row's right part - and the selected (controller) or hovered (mouse) row's explanation on a card at the right.
// The selection (a red row with its value on a yellow plate) eases from row to row, and a page slides in as it opens.
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner, NavCursorVisible)

#include "menu_look.h"
#include "option_rows.h"
#include "osk.h"

using namespace look;

static std::string g_desc_hover, g_desc_focus, g_desc_shown, g_desc_first;  // this frame's hovered / selected row's,
static std::string g_name_hover, g_name_focus, g_name_shown, g_name_first;  // the last shown, the page's first
static bool g_next_disabled;
void opt_disable_next(void) { g_next_disabled = true; }
static int g_indent;
void opt_indent(int step) { g_indent = g_indent + step < 0 ? 0 : g_indent + step; }
static bool g_focus_req, g_take_first;  // (opt_focus_first: requested / this page's first row takes it)
void opt_focus_first(bool on) { g_focus_req = on; }
static std::string g_back_to;  // a text row just typed into: the cursor goes back on it
static bool g_held;  // the last row's left / right has been held a while (steppers go faster)

// the page: its rows' layers (fills / the selection / words), the selection's place (eased; in the rows' own
// coordinates, so scrolling moves it along), the page's slide in
static ImDrawListSplitter g_split;
static bool g_have_target, g_hl_shown;
static float g_target_y, g_hl_y, g_hl_alpha;
static float g_page_t = 1;  // (seconds since the page opened, for its slide)
static ImGuiID g_pop_id;    // a value just changed: its plate pops a little
static float g_pop_t = 1;
static float g_rows_w;
enum { CH_FILL, CH_SELECT, CH_WORDS };

// the rows' measures, at the frame's scale
static float row_h(void) { return 38 * k; }
static float label_px(void) { return 25 * k; }
static float value_px(void) { return 23 * k; }
static float gutter(void) { return 16 * k; }  // (left of the rows: the scroll mark)

void opt_begin(const char *id, float scale) {
    (void)scale;
    g_take_first = g_focus_req;
    g_focus_req = false;
    if (g_take_first) ImGui::NavMoveRequestCancel();  // (this frame's Down goes to the first row instead)
    g_indent = 0;
    g_desc_hover.clear(), g_desc_focus.clear(), g_name_hover.clear(), g_name_focus.clear();
    static std::string page;  // another page: its own first row's explanation, the selection placed afresh, a slide in
    if (page != id) page = id, g_desc_shown.clear(), g_name_shown.clear(), g_hl_shown = false, g_page_t = 0;
    g_page_t += ImGui::GetIO().DeltaTime;
    float slide = 1 - fminf(g_page_t / 0.16f, 1.0f);  // (ease-out: the last of it slow)
    slide = slide * slide * slide;
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::PushID(id);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + slide * 40 * k);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 1 - slide * 0.8f);
    ImGui::BeginChild("##rows", ImVec2(avail.x * 0.56f, avail.y), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoScrollbar);
    g_rows_w = ImGui::GetContentRegionAvail().x;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 7 * k));
    g_split.Split(ImGui::GetWindowDrawList(), 3);
    g_split.SetCurrentChannel(ImGui::GetWindowDrawList(), CH_WORDS);
    g_have_target = false;
    g_desc_first.clear(), g_name_first.clear();
}

void opt_section(const char *title) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float px = 25 * k;
    if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1) ImGui::Dummy(ImVec2(0, 8 * k));
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 z = measure(px, title);
    float x = p.x + gutter() + 4 * k, right = p.x + ImGui::GetContentRegionAvail().x;
    draw_text(dl, px, ImVec2(x, p.y), u32(yellow), title);
    float ly = p.y + z.y * 0.55f;
    if (x + z.x + 14 * k < right) dl->AddLine(ImVec2(x + z.x + 14 * k, ly), ImVec2(right, ly), u32(line, 0.7f), fmaxf(1, 1.2f * k));
    ImGui::Dummy(ImVec2(z.x, z.y));
}

// A triangle pointing left (dir -1) or right (+1), its middle at c
static void arrow(ImDrawList *dl, ImVec2 c, float s, int dir, ImU32 col) {
    dl->AddTriangleFilled(ImVec2(c.x + dir * s, c.y), ImVec2(c.x - dir * s * 0.6f, c.y - s), ImVec2(c.x - dir * s * 0.6f, c.y + s), col);
}

// What a row shows on its value side
enum Kind { K_PLAIN, K_ARROWS, K_SWITCH, K_CHECK, K_RADIO, K_ACTION };

// A row: the name on the left, the value on the right part; selected (the controller's cursor, or the mouse's with no
// cursor showing): red, its value on a yellow plate. Returns 2 when activated (A / a click), -1 / +1 for left / right,
// else 0. (sel: a switch's or a radio's state, else -1)
static int row(const char *label, const std::string &value, bool changed, const char *desc, Kind kind, int sel = -1) {
    ImGui::PushID(label);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float ind = g_indent * 22 * k;
    ImVec2 p = ImGui::GetCursorScreenPos();
    p.x += gutter() + ind;
    float w = g_rows_w - gutter() - ind, h = row_h();
    ImGui::SetCursorScreenPos(p);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the selection is drawn)
    bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    ImGuiID id = ImGui::GetItemID();
    if (g_take_first) {  // (opt_focus_first)
        g_take_first = false;
        ImGui::SetFocusID(id, ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        ImGui::SetScrollY(0);
    }
    if (!g_back_to.empty() && g_back_to == label) {
        g_back_to.clear();
        ImGui::SetFocusID(id, ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
    }
    bool off = g_next_disabled;  // (grayed out: still selectable, so its explanation shows, but it can't change)
    g_next_disabled = false;
    bool pad = ImGui::GetCurrentContext()->NavCursorVisible;
    bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && pad;
    bool lit = foc || (hov && !pad);  // (the selection: the controller's row, or the mouse's)
    float vw = fmaxf(w * 0.36f, 150 * k), vx = p.x + w - vw;  // the value's side
    bool by_mouse = clicked && hov && ImGui::IsMouseReleased(ImGuiMouseButton_Left);
    int step = clicked && !off ? 2 : 0;
    if (by_mouse && !off) {  // (a click on the value's side: the arrow there, or a switch's side)
        float mx = ImGui::GetIO().MousePos.x;
        if (kind == K_ARROWS && mx >= vx) step = mx < vx + vw * 0.33f ? -1 : 1;
        if (kind == K_SWITCH && mx >= vx) step = (mx >= vx + vw * 0.5f) != (sel > 0) ? 2 : 0;
    }
    g_held = false;
    if (foc && !off) {
        bool l = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft) ||
                 ImGui::IsKeyPressed(ImGuiKey_LeftArrow);
        bool r = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight) ||
                 ImGui::IsKeyPressed(ImGuiKey_RightArrow);
        if (kind == K_SWITCH) {  // (left: off, right: on, as the switch's sides)
            if ((l && sel > 0) || (r && sel == 0)) step = 2;
        } else if (l || r)
            step = l ? -1 : 1;
        for (ImGuiKey key : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                             ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            if (ImGui::GetKeyData(key)->DownDuration > 1.0f) g_held = true;
        // left / right belong to the row (navigation would otherwise try to move sideways)
        for (ImGuiKey key : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            ImGui::SetKeyOwner(key, id);
    }
    if (step && lit) g_pop_id = id, g_pop_t = 0;
    std::string d = desc ? desc : "";
    if (foc) g_desc_focus = d, g_name_focus = label;
    if (hov) g_desc_hover = d, g_name_hover = label;
    if (g_desc_first.empty() && !d.empty()) g_desc_first = d, g_name_first = label;
    if (lit) {  // (where the selection goes: in the rows' own coordinates)
        g_have_target = true;
        g_target_y = p.y - ImGui::GetWindowPos().y + ImGui::GetScrollY();
    }

    float a = off ? 0.45f : 1.0f, r = 7 * k, pad_x = 18 * k;
    ImVec2 q(p.x + w, p.y + h);
    // the row: its fill and edge, the value's side darker
    g_split.SetCurrentChannel(dl, CH_FILL);
    dl->AddRectFilled(p, q, u32(hov && !lit ? row_hot : row_fill, a), r);
    dl->AddRectFilled(ImVec2(vx, p.y), q, u32(row_value, a), r, ImDrawFlags_RoundCornersRight);
    dl->AddLine(ImVec2(vx, p.y + 1), ImVec2(vx, q.y - 1), u32(line, 0.8f * a), fmaxf(1, k));
    dl->AddRect(p, q, u32(line, a), r, 0, fmaxf(1, 1.3f * k));
    // the words
    g_split.SetCurrentChannel(dl, CH_WORDS);
    float lpx = label_px(), vpx = value_px(), cy = p.y + h * 0.5f;
    std::string name = shrink(&lpx, 19 * k, label, vx - p.x - pad_x - 12 * k);  // (a long one: a little smaller first)
    ImVec2 lz = measure(lpx, name.c_str());
    if (lit) dl->AddCircleFilled(ImVec2(p.x + 10 * k, cy), 4 * k, u32(yellow, a), 12);
    draw_text(dl, lpx, ImVec2(p.x + pad_x, cy - lz.y * 0.5f), u32(text, a), name.c_str());
    // the value: ink on the yellow plate when selected
    ImU32 vcol = lit ? u32(ink, a) : u32(changed ? look::changed : text, a);
    float as = 6 * k;
    if (kind == K_SWITCH) {  // its two sides, Off and On: the chosen one filled
        const char *side[2] = {"Off", "On"};
        for (int i = 0; i < 2; i++) {
            ImVec2 sa(vx + vw * 0.5f * i + 4 * k, p.y + 4 * k), sb(vx + vw * 0.5f * (i + 1) - 4 * k, q.y - 4 * k);
            bool on = (sel > 0) == (i == 1);
            if (on) dl->AddRectFilled(sa, sb, u32(lit ? red : red_dark, a), 5 * k);
            ImVec2 z = measure(vpx, side[i]);
            draw_text(dl, vpx, ImVec2((sa.x + sb.x - z.x) * 0.5f, cy - z.y * 0.5f), on ? u32(text, a) : lit ? u32(ink, 0.55f * a) : u32(dim, a),
                      side[i]);
        }
    } else if (kind == K_CHECK || kind == K_RADIO) {  // a box (or a ring) at the right, the value before it
        float s = 11 * k;
        ImVec2 c(q.x - pad_x - s, cy);
        ImU32 mark = lit ? u32(ink, a) : u32(yellow, a);
        if (kind == K_CHECK) {
            dl->AddRect(ImVec2(c.x - s, c.y - s), ImVec2(c.x + s, c.y + s), lit ? u32(ink, a) : u32(dim, a), 3 * k, 0, fmaxf(1.5f, 2 * k));
            if (sel > 0) {
                dl->AddLine(ImVec2(c.x - s * 0.55f, c.y), ImVec2(c.x - s * 0.1f, c.y + s * 0.45f), mark, fmaxf(2, 3 * k));
                dl->AddLine(ImVec2(c.x - s * 0.1f, c.y + s * 0.45f), ImVec2(c.x + s * 0.6f, c.y - s * 0.5f), mark, fmaxf(2, 3 * k));
            }
        } else {
            dl->AddCircle(c, s, lit ? u32(ink, a) : u32(dim, a), 20, fmaxf(1.5f, 2 * k));
            if (sel > 0) dl->AddCircleFilled(c, s * 0.55f, mark, 16);
        }
        if (!value.empty()) {
            std::string v = shrink(&vpx, 17 * k, value, vw - pad_x * 2 - s * 2 - 8 * k);
            ImVec2 z = measure(vpx, v.c_str());
            draw_text(dl, vpx, ImVec2(vx + pad_x * 0.7f, cy - z.y * 0.5f), vcol, v.c_str());
        }
    } else if (kind == K_ARROWS) {  // ◂ value ▸
        arrow(dl, ImVec2(vx + 14 * k, cy), as, -1, lit ? u32(ink, a) : u32(text, 0.8f * a));
        arrow(dl, ImVec2(q.x - 14 * k, cy), as, 1, lit ? u32(ink, a) : u32(text, 0.8f * a));
        std::string v = shrink(&vpx, 17 * k, value, vw - 52 * k);
        ImVec2 z = measure(vpx, v.c_str());
        draw_text(dl, vpx, ImVec2(vx + (vw - z.x) * 0.5f, cy - z.y * 0.5f), vcol, v.c_str());
    } else {  // a value as it is (an action's: a ▸ when it has none)
        if (!value.empty()) {
            std::string v = shrink(&vpx, 17 * k, value, vw - 30 * k);
            ImVec2 z = measure(vpx, v.c_str());
            draw_text(dl, vpx, ImVec2(vx + (vw - z.x) * 0.5f, cy - z.y * 0.5f), lit ? vcol : u32(changed ? look::changed : dim, a), v.c_str());
        } else if (kind == K_ACTION)
            arrow(dl, ImVec2(q.x - 14 * k, cy), as, 1, lit ? u32(ink, a) : u32(text, 0.8f * a));
    }
    ImGui::PopID();
    return step;
}

bool opt_toggle(const char *label, bool *v, bool def, const char *desc) {
    if (!row(label, "", *v != def, desc, K_SWITCH, *v)) return false;  // (any step flips it)
    *v = !*v;
    return true;
}

bool opt_check(const char *label, bool on, const char *value, const char *desc, bool upper) {
    (void)upper;
    return row(label, value ? value : "", false, desc, K_CHECK, on) == 2;
}

bool opt_choice(const char *label, int *v, const char *const *names, int n, int def, const char *desc, bool wrap) {
    int cur = *v >= 0 && *v < n ? *v : 0;
    int step = row(label, names[cur], cur != def, desc, K_ARROWS);
    if (!step) return false;
    int nv = cur + (step == 2 ? 1 : step);
    nv = wrap ? (nv + n) % n : nv < 0 ? 0 : nv >= n ? n - 1 : nv;
    if (nv == cur) return false;
    *v = nv;
    return true;
}

bool opt_slider(const char *label, float *v, float lo, float hi, float step, float def, const char *fmt, const char *desc) {
    char buf[32];
    snprintf(buf, sizeof buf, fmt, *v);
    int s = row(label, buf, fabsf(*v - def) > step * 0.01f, desc, K_ARROWS);
    if (!s) return false;
    float eps = step * 0.01f, n = roundf(*v / step) * step + (s == 2 ? step : s * step);
    if (s == 2 && n > hi + eps) n = lo;  // (A / click past the top wraps to the bottom; left / right stop at the ends)
    *v = n < lo ? lo : n > hi ? hi : n;
    return true;
}

bool opt_int(const char *label, int *v, int lo, int hi, int step, int def, const char *fmt, const char *desc,
             const char *lo_name) {
    char buf[48];
    if (lo_name && *v == lo) snprintf(buf, sizeof buf, "%s", lo_name);
    else snprintf(buf, sizeof buf, fmt, *v);
    int s = row(label, buf, *v != def, desc, K_ARROWS);
    if (!s) return false;
    int d = s == 2 ? step : s * step * (g_held && hi - lo > 40 * step ? 10 : 1);
    int n = *v + d;
    if (s == 2 && n > hi) n = lo;  // (A / click past the top wraps; left / right stop at the ends)
    n = n < lo ? lo : n > hi ? hi : n;
    if (n == *v) return false;
    *v = n;
    return true;
}

bool opt_button(const char *label, const char *desc) { return row(label, "", false, desc, K_ACTION) == 2; }

bool opt_radio(const char *label, bool selected, const char *desc) {
    return row(label, "", false, desc, K_RADIO, selected) == 2 && !selected;
}

bool opt_action(const char *label, const char *value, const char *desc, bool upper) {
    (void)upper;
    return row(label, value ? value : "", false, desc, K_ACTION) == 2;
}

static ImGuiID g_text_editing;  // the text row turned into a field (one at a time)
bool opt_text_editing(const char *label) { return g_text_editing && g_text_editing == ImGui::GetID(label); }

bool opt_text(const char *label, char *buf, size_t cap, const char *hint, const char *desc) {
    ImGuiID &editing = g_text_editing;
    static int focus;  // frames left to give it the keyboard focus
    ImGuiID id = ImGui::GetID(label);
    if (editing != id) {
        std::string shown = buf[0] ? buf : (hint ? hint : "");  // (cut short on its row: all of it while it's edited)
        if (row(label, shown, buf[0] != 0, desc, K_PLAIN) == 2) {  // (something typed: yellow, as a changed value)
            editing = id, focus = 2;
            // (clicked or tapped: typed in, though the focus below is a keyboard focus request - see ui_input_text)
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Left)) ui_input_text_pointer();
        }
        return false;
    }
    // being typed into: the row with a field on its value's side
    ImGui::PushID(label);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    p.x += gutter();
    float w = g_rows_w - gutter(), h = row_h(), vw = fmaxf(w * 0.36f, 150 * k), vx = p.x + w - vw, r = 7 * k;
    g_split.SetCurrentChannel(dl, CH_FILL);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), u32(red), r);
    dl->AddRectFilled(ImVec2(vx, p.y), ImVec2(p.x + w, p.y + h), u32(yellow), r, ImDrawFlags_RoundCornersRight);
    g_split.SetCurrentChannel(dl, CH_WORDS);
    ImVec2 lz = measure(label_px(), label);
    draw_text(dl, label_px(), ImVec2(p.x + 18 * k, p.y + (h - lz.y) * 0.5f), u32(text), label);
    ImGui::SetCursorScreenPos(ImVec2(vx + 4 * k, p.y + (h - ImGui::GetFrameHeight()) * 0.5f));
    ImGui::SetNextItemWidth(vw - 8 * k);
    if (focus > 0) ImGui::SetKeyboardFocusHere(), focus--;
    bool done = ui_input_text("##text", buf, cap, ImGuiInputTextFlags_EnterReturnsTrue, hint, label);
    bool field_focused = ImGui::IsItemFocused(), field_active = ImGui::IsItemActive();
    ImGui::SetCursorScreenPos(ImVec2(p.x - gutter(), p.y));
    ImGui::Dummy(ImVec2(w + gutter(), h));
    if (field_focused) g_desc_focus = desc ? desc : "", g_name_focus = label;
    bool ended = done || ui_input_text_cancelled();
    if (ended) g_back_to = label;
    if (ended || (focus == 0 && !field_active && !osk_is_open())) editing = 0;
    ImGui::PopID();
    return done;
}

void opt_end(void) {
    ImGuiWindow *win = ImGui::GetCurrentWindow();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // the selection: a red row with a yellow plate on its value's side, eased to the selected row (or the mouse's)
    g_split.SetCurrentChannel(dl, CH_SELECT);
    float e = ease();
    if (g_have_target) {
        if (!g_hl_shown) g_hl_y = g_target_y, g_hl_shown = true;  // (a page's first: there at once)
        g_hl_y += (g_target_y - g_hl_y) * e;
        g_hl_alpha += (1 - g_hl_alpha) * e;
    } else
        g_hl_alpha += (0 - g_hl_alpha) * e;
    if (g_hl_shown && g_hl_alpha > 0.02f) {
        float x = win->Pos.x + gutter() - win->Scroll.x, y = win->Pos.y + g_hl_y - win->Scroll.y;
        float w = g_rows_w - gutter(), h = row_h(), vw = fmaxf(w * 0.36f, 150 * k), vx = x + w - vw, r = 7 * k;
        dl->AddRectFilled(ImVec2(x, y), ImVec2(vx, y + h), u32(red, g_hl_alpha), r, ImDrawFlags_RoundCornersLeft);
        g_pop_t += ImGui::GetIO().DeltaTime;
        float pop = 1 + 0.07f * powf(fmaxf(0, 1 - g_pop_t / 0.14f), 2);
        ImVec2 c(vx + vw * 0.5f, y + h * 0.5f), half(vw * 0.5f * pop + 1 * k, h * 0.5f * pop + 1 * k);
        ImVec2 a(c.x - half.x, c.y - half.y), b(c.x + half.x, c.y + half.y);
        dl->AddRectFilled(ImVec2(a.x - 3 * k, a.y - 3 * k), ImVec2(b.x + 3 * k, b.y + 3 * k), u32(ink, g_hl_alpha), r + 3 * k);
        dl->AddRectFilled(ImVec2(a.x - 1.5f * k, a.y - 1.5f * k), ImVec2(b.x + 1.5f * k, b.y + 1.5f * k), u32(text, g_hl_alpha), r + 1.5f * k);
        dl->AddRectFilledMultiColor(a, b, u32(yellow, g_hl_alpha), u32(yellow, g_hl_alpha), u32(yellow_lo, g_hl_alpha),
                                    u32(yellow_lo, g_hl_alpha));
    }
    g_split.Merge(dl);
    // the scroll mark: a yellow bar along the rows' left, as long as the part shown
    if (win->ScrollMax.y > 0) {
        float top = win->Pos.y + 4 * k, bottom = win->Pos.y + win->Size.y - 4 * k, len = bottom - top;
        float vis = win->Size.y / (win->Size.y + win->ScrollMax.y), at = win->Scroll.y / win->ScrollMax.y;
        float x = win->Pos.x + 4 * k;
        dl->AddRectFilled(ImVec2(x, top), ImVec2(x + 3 * k, bottom), u32(line, 0.5f), 2 * k);
        float t0 = top + (len - len * vis) * at;
        dl->AddRectFilled(ImVec2(x, t0), ImVec2(x + 3 * k, t0 + len * vis), u32(yellow), 2 * k);
    }
    ImGui::PopStyleVar();
    if (const char *t = getenv("LARECOMP_OPT_SCROLL")) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(t));  // (test)
    ImGui::EndChild();
    // the explanation: the controller's row while its cursor shows, else the mouse's, else the last shown
    bool pad = ImGui::GetCurrentContext()->NavCursorVisible;
    if (pad && !g_desc_focus.empty()) g_desc_shown = g_desc_focus, g_name_shown = g_name_focus;
    else if (!g_desc_hover.empty()) g_desc_shown = g_desc_hover, g_name_shown = g_name_hover;
    else if (!g_desc_focus.empty()) g_desc_shown = g_desc_focus, g_name_shown = g_name_focus;
    else if (g_desc_shown.empty()) g_desc_shown = g_desc_first, g_name_shown = g_name_first;
    ImGui::SameLine(0, 0);
    ImVec2 p = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
    if (!g_desc_shown.empty() && avail.x > 120 * k) {  // a card at the right, its top a little down (the game above it)
        float gap = 26 * k, x0 = p.x + gap, x1 = p.x + avail.x, y0 = p.y + avail.y * 0.14f, y1 = p.y + avail.y, r = 10 * k;
        dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), u32(card), r);
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y0 + 6 * k), u32(red), r, ImDrawFlags_RoundCornersTop);
        dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), u32(line), r, 0, fmaxf(1, 1.3f * k));
        float pad_x = 22 * k, tw = x1 - x0 - pad_x * 2, y = y0 + 20 * k, tpx = 28 * k;
        draw_text(dl, tpx, ImVec2(x0 + pad_x, y), u32(text), g_name_shown.c_str(), tw);
        y += measure(tpx, g_name_shown.c_str(), tw).y + 8 * k;
        // (its words in the game's menu font: 21 px, down to 16 for a long one; longer still, it scrolls: the right stick,
        // the wheel over it, or by itself after a moment)
        const char *d = g_desc_shown.c_str();
        float room = y1 - 14 * k - y, dpx = 21 * k, dh = 0;
        for (;; dpx -= k) {
            dh = body_font(dpx)->CalcTextSizeA(dpx, FLT_MAX, tw, d).y;
            if (dh <= room || dpx <= 16 * k) break;
        }
        static std::string scroll_of;
        static float scroll, still;
        if (scroll_of != g_name_shown) scroll_of = g_name_shown, scroll = still = 0;
        if (dh > room) {
            ImGuiIO &io = ImGui::GetIO();
            float most = dh - room, was = scroll;
            if (ImGui::IsMouseHoveringRect(ImVec2(x0, y0), ImVec2(x1, y1), false)) scroll -= io.MouseWheel * dpx * 3;
            scroll += (ImGui::GetKeyData(ImGuiKey_GamepadRStickDown)->AnalogValue - ImGui::GetKeyData(ImGuiKey_GamepadRStickUp)->AnalogValue) *
                      io.DeltaTime * dpx * 18;
            if (scroll != was) still = -6;  // (moved by hand: left there a while)
            else if ((still += io.DeltaTime) > 4) scroll += io.DeltaTime * dpx * 0.9f;
            if (scroll > most && still > 4) still = -4, scroll = most;  // (at its end for a moment, then from the top)
            else if (scroll >= most && still > 0 && was >= most) scroll = 0;
            scroll = scroll < 0 ? 0 : scroll > most ? most : scroll;
            float top = y, len = room;  // (how far down it is)
            dl->AddRectFilled(ImVec2(x1 - 9 * k, top), ImVec2(x1 - 6 * k, top + len), u32(line, 0.5f), 2 * k);
            float at = top + len * scroll / dh;
            dl->AddRectFilled(ImVec2(x1 - 9 * k, at), ImVec2(x1 - 6 * k, at + len * room / dh), u32(yellow), 2 * k);
        }
        dl->PushClipRect(ImVec2(x0, y), ImVec2(x1, y1 - 10 * k), true);
        dl->AddText(body_font(dpx), dpx, ImVec2(floorf(x0 + pad_x), floorf(y - scroll)), u32(text, 0.94f), d, NULL, tw);
        dl->PopClipRect();
    }
    ImGui::Dummy(ImVec2(avail.x, avail.y));
    ImGui::PopStyleVar();  // (the page's slide: its alpha)
    ImGui::PopID();
}
