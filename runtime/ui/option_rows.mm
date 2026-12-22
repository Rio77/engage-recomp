// Two-pane settings pages (see option_rows.h): rows on the left, the selected / hovered row's description on the right.
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner, NavCursorVisible)

#include "option_rows.h"
#include "osk.h"
#include "theme.h"

static float g_scale = 1;
static std::string g_desc_hover, g_desc_focus, g_desc_shown;
static std::string g_desc_first;
static std::string g_desc_page_default;  // opt_page_desc: shown whenever no row is selected or hovered
static std::string g_desc_page_id;

static std::string utf8_upper(const char *src) {
    std::string out;
    if (!src) return out;
    for (size_t i = 0; src[i];) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80) {
            out.push_back((char)toupper(c));
            i++;
        } else if (c == 0xC3 && src[i + 1]) {
            unsigned char b = (unsigned char)src[i + 1];
            out.push_back((char)c);
            out.push_back((char)((b >= 0xA0 && b <= 0xBE && b != 0xB7) ? (b - 0x20) : b));
            i += 2;
        } else {
            out.push_back((char)c);
            i++;
        }
    }
    return out;
}

static bool g_next_disabled;
void opt_disable_next(void) { g_next_disabled = true; }
static int g_indent;
static bool g_focus_req, g_take_first;
void opt_focus_first(bool on) { g_focus_req = on; }
static bool g_held;
void opt_indent(int step) { g_indent = g_indent + step < 0 ? 0 : g_indent + step; }

void opt_begin(const char *id, float scale) {
    g_scale = scale;
    g_take_first = g_focus_req;
    g_focus_req = false;
    if (g_take_first) ImGui::NavMoveRequestCancel();
    g_indent = 0;
    g_desc_hover.clear(), g_desc_focus.clear();
    if (id && g_desc_page_id != id) { g_desc_page_id = id; g_desc_shown.clear(); }
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::PushID(id);
    ImGui::BeginChild("##rows", ImVec2(avail.x * 0.56f, avail.y), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 3 * scale));
    g_desc_first.clear();
    g_desc_page_default.clear();
}

void opt_page_desc(const char *desc) { g_desc_page_default = desc ? desc : ""; }

void opt_section(const char *title) {
    const ThemePalette &th = theme_current();
    std::string t = utf8_upper(title);
    if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1) ImGui::Dummy(ImVec2(0, 7 * g_scale));
    ImVec2 p = ImGui::GetCursorScreenPos();
    float fs = ImGui::GetFontSize(), w = ImGui::GetContentRegionAvail().x;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float dr = 3.0f * g_scale, cy = p.y + fs * 0.52f;
    theme_diamond(dl, ImVec2(p.x + dr + 2.0f * g_scale, cy), dr, th.gold_u32);
    float tx = p.x + dr * 2.0f + 9.0f * g_scale;
    dl->AddText(ImVec2(tx, p.y), th.gold_u32, t.c_str());
    float tw = ImGui::CalcTextSize(t.c_str()).x;
    float lx0 = tx + tw + 10.0f * g_scale, lx1 = p.x + w;
    if (lx1 > lx0 + 8.0f * g_scale)
        dl->AddRectFilledMultiColor(ImVec2(lx0, cy - 0.75f * g_scale), ImVec2(lx1, cy + 0.75f * g_scale),
                                    th.gold_soft_u32, (th.gold_u32 & 0x00FFFFFFu) | 0x10000000u,
                                    (th.gold_u32 & 0x00FFFFFFu) | 0x10000000u, th.gold_soft_u32);
    ImGui::Dummy(ImVec2(0, fs * 1.05f));
}

static int row(const char *label, const std::string &value, bool changed, const char *desc, bool upper = true,
               bool arrows = false, bool dropdown = false) {
    const char *hash3 = strstr(label, "###");
    const char *id_str = hash3 ? hash3 : label;
    std::string vis = hash3 ? std::string(label, (size_t)(hash3 - label)) : std::string(label);
    ImGui::PushID(id_str);
    if (g_indent) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + g_indent * 28 * g_scale);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, h = ImGui::GetFontSize() * 1.50f;
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    if (g_take_first) {
        g_take_first = false;
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        ImGui::SetScrollHereY(0);
    }
    bool off = g_next_disabled;
    g_next_disabled = false;
    bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
    int step = clicked && !off ? 2 : 0;
    g_held = false;
    if (foc && !off) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft) ||
            ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
            step = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight) ||
            ImGui::IsKeyPressed(ImGuiKey_RightArrow))
            step = 1;
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                           ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            if (ImGui::GetKeyData(k)->DownDuration > 1.0f) g_held = true;
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            ImGui::SetKeyOwner(k, ImGui::GetItemID());
    }
    if (foc) g_desc_focus = desc ? desc : "";
    if (hov) g_desc_hover = desc ? desc : "";
    if (g_desc_first.empty() && desc) g_desc_first = desc;

    const ThemePalette &th = theme_current();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = 4.0f * g_scale, pad = 20.0f * g_scale, fs = ImGui::GetFontSize();
    bool lit = hov || foc;
    if (lit) {
        float pulse = 0.5f + 0.5f * sinf((float)ImGui::GetTime() * 3.2f);
        ImU32 c0 = th.gold_u32, c1 = th.gold_bright_u32;
        int br = (int)((c0 & 0xFF) + (((int)(c1 & 0xFF) - (int)(c0 & 0xFF)) * pulse));
        int bg = (int)(((c0 >> 8) & 0xFF) + (((int)((c1 >> 8) & 0xFF) - (int)((c0 >> 8) & 0xFF)) * pulse));
        int bb = (int)(((c0 >> 16) & 0xFF) + (((int)((c1 >> 16) & 0xFF) - (int)((c0 >> 16) & 0xFF)) * pulse));
        ImU32 bcol = off ? th.gold_soft_u32 : IM_COL32(br, bg, bb, 255);
        dl->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h),
                                    off ? th.row_off_l : th.accent_u32,
                                    off ? th.row_off_r : th.accent_fade_u32,
                                    off ? th.row_off_r : th.accent_fade_u32,
                                    off ? th.row_off_l : th.accent_u32);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), bcol, r, 0, fmaxf(1.5f, 1.8f * g_scale));
        dl->AddLine(ImVec2(p.x + 2 * g_scale, p.y + 1.5f * g_scale),
                    ImVec2(p.x + w - 2 * g_scale, p.y + 1.5f * g_scale),
                    (th.gold_bright_u32 & 0x00FFFFFFu) | (off ? 0x19000000u : 0x55000000u), 1.0f);
        theme_diamond(dl, ImVec2(p.x + 9.0f * g_scale, p.y + h * 0.5f), 4.0f * g_scale,
                      off ? th.gold_soft_u32 : (th.is_light ? th.gold_u32 : th.gold_bright_u32));
    } else {
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), th.row_bg, r);
        dl->AddRect(p, ImVec2(p.x + w, p.y + h), off ? (th.row_border & 0x00FFFFFFu) | 0x22000000u : th.row_border, r, 0, 1.0f);
    }
    std::string t = upper ? utf8_upper(vis.c_str()) : vis;
    float ty = p.y + (h - fs) * 0.5f;
    // In Somniel Light, active rows use a deep sapphire gradient on the left fading to pale mist on the right:
    // white label on the left, deep navy/crimson value on the right for crisp contrast across the whole row.
    ImU32 label_col = off ? th.disabled_u32 : lit ? th.row_lit_text_u32 : th.text_u32;
    ImU32 arrow_col = off ? th.arrow_off_u32 : lit ? (th.is_light ? th.text_u32 : th.gold_bright_u32) : th.arrow_idle_u32;
    ImU32 value_col = off ? th.disabled_u32 : changed ? th.val_changed_u32 : th.val_u32;
    float right = p.x + w - pad;
    float val_left = right;
    float vw = value.empty() ? 0.0f : ImGui::CalcTextSize(value.c_str()).x;
    if (dropdown) {
        float aw = fs * 0.44f, gap = fs * 0.50f, cy = ty + fs * 0.50f;
        float dx = right - aw;
        dl->AddTriangleFilled(ImVec2(dx, cy - aw * 0.35f), ImVec2(dx + aw, cy - aw * 0.35f),
                              ImVec2(dx + aw * 0.5f, cy + aw * 0.45f), arrow_col);
        right = dx - gap;
        val_left = value.empty() ? dx : (right - vw);
    } else if (arrows && !value.empty()) {
        float aw = fs * 0.40f, gap = fs * 0.48f, cy = ty + fs * 0.52f;
        float rx = right - aw, lx = rx - gap - vw - gap - aw;
        dl->AddTriangleFilled(ImVec2(lx, cy), ImVec2(lx + aw, cy - aw * 0.75f), ImVec2(lx + aw, cy + aw * 0.75f), arrow_col);
        dl->AddTriangleFilled(ImVec2(rx + aw, cy), ImVec2(rx, cy - aw * 0.75f), ImVec2(rx, cy + aw * 0.75f), arrow_col);
        if (clicked && !off) {
            float mx = ImGui::GetIO().MousePos.x, hit = gap;
            if (mx >= lx - hit && mx <= lx + aw + hit) step = -1;
            else if (mx >= rx - hit && mx <= rx + aw + hit) step = 1;
        }
        right = rx - gap;
        val_left = lx;
    } else if (!value.empty()) {
        val_left = right - vw;
    }
    if (!value.empty()) {
        float vx = right - vw;
        dl->AddText(ImVec2(vx, ty), value_col, value.c_str());
    }
    float label_x = p.x + pad;
    float max_label_w = val_left - label_x - 14.0f * g_scale;
    if (max_label_w > 0.0f && ImGui::CalcTextSize(t.c_str()).x > max_label_w) {
        const std::string ell = "...";
        float ell_w = ImGui::CalcTextSize(ell.c_str()).x;
        while (!t.empty() && ImGui::CalcTextSize(t.c_str()).x + ell_w > max_label_w) {
            size_t len = t.size();
            while (len > 0 && ((unsigned char)t[len - 1] & 0xC0) == 0x80) len--;
            if (len > 0) len--;
            t.resize(len);
        }
        while (!t.empty() && t.back() == ' ') t.pop_back();
        if (ell_w <= max_label_w) t += ell;
    } else if (max_label_w <= 0.0f) {
        t.clear();
    }
    if (!t.empty()) {
        float clip_r = fmaxf(label_x, val_left - 8.0f * g_scale);
        dl->PushClipRect(ImVec2(label_x, p.y), ImVec2(clip_r, p.y + h), true);
        dl->AddText(ImVec2(label_x, ty), label_col, t.c_str());
        dl->PopClipRect();
    }
    ImGui::PopID();
    return step;
}

bool opt_toggle(const char *label, bool *v, bool def, const char *desc) {
    bool es = settings_menu_is_es();
    if (!row(label, *v ? (es ? "Activado" : "On") : (es ? "Desactivado" : "Off"), *v != def, desc)) return false;
    *v = !*v;
    return true;
}

bool opt_choice(const char *label, int *v, const char *const *names, int n, int def, const char *desc, bool wrap) {
    int cur = *v >= 0 && *v < n ? *v : 0;
    int step = row(label, names[cur], cur != def, desc, true, true);
    if (!step) return false;
    int nv = cur + (step == 2 ? 1 : step);
    nv = wrap ? (nv + n) % n : nv < 0 ? 0 : nv >= n ? n - 1 : nv;
    if (nv == cur) return false;
    *v = nv;
    return true;
}

bool opt_dropdown(const char *label, int *v, const char *const *names, int n, int def, const char *desc) {
    if (n <= 0) return false;
    int cur = *v >= 0 && *v < n ? *v : 0;
    int step = row(label, names[cur], cur != def, desc, true, false, n > 1);
    ImVec2 rmin = ImGui::GetItemRectMin(), rmax = ImGui::GetItemRectMax();
    bool changed = false;

    const char *h3 = strstr(label, "###");
    ImGui::PushID(h3 ? h3 : label);
    if (n > 1 && (step == -1 || step == 1)) {
        int nv = (cur + step + n) % n;
        if (nv != cur) { *v = nv; changed = true; }
    } else if (n > 1 && step == 2) {
        ImGui::OpenPopup("##dropdown");
    }

    if (ImGui::IsPopupOpen("##dropdown")) {
        float item_h = ImGui::GetFontSize() * 1.65f;
        float max_h = 320.0f * g_scale;
        float pop_w = rmax.x - rmin.x;
        float pop_h = n * item_h + 16.0f * g_scale;
        if (pop_h > max_h) pop_h = max_h;
        float space_below = ImGui::GetIO().DisplaySize.y - rmax.y - 16.0f * g_scale;
        float py = space_below >= pop_h ? (rmax.y + 4.0f * g_scale) : (rmin.y - pop_h - 4.0f * g_scale);
        ImGui::SetNextWindowPos(ImVec2(rmin.x, py), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(pop_w, pop_h), ImGuiCond_Always);
    }
    ImGui::PushStyleColor(ImGuiCol_PopupBg, THEME_POPUP);
    ImGui::PushStyleColor(ImGuiCol_Border, THEME_GOLD);
    ImGui::PushStyleColor(ImGuiCol_Header, THEME_ACTIVE);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, THEME_HOVER);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, THEME_ACTIVE);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f * g_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f);
    if (ImGui::BeginPopup("##dropdown")) {
        bool appearing = ImGui::IsWindowAppearing();
        for (int i = 0; i < n; i++) {
            ImGui::PushID(i);
            bool sel = (i == cur);
            if (sel) ImGui::PushStyleColor(ImGuiCol_Text, theme_current().is_light ? THEME_TEXT : THEME_GOLD_BRIGHT);
            if (ImGui::Selectable(names[i], sel)) {
                if (i != *v) { *v = i; changed = true; }
                ImGui::CloseCurrentPopup();
            }
            if (sel) {
                ImGui::PopStyleColor();
                if (appearing) {
                    ImGui::SetItemDefaultFocus();
                    ImGui::SetScrollHereY(0.5f);
                }
            }
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(5);
    ImGui::PopID();
    return changed;
}

bool opt_slider(const char *label, float *v, float lo, float hi, float step, float def, const char *fmt, const char *desc) {
    char buf[32];
    snprintf(buf, sizeof buf, fmt, *v);
    int s = row(label, buf, fabsf(*v - def) > step * 0.01f, desc, true, true);
    if (!s) return false;
    float eps = step * 0.01f, n = roundf(*v / step) * step + (s == 2 ? step : s * step);
    if (s == 2 && n > hi + eps) n = lo;
    *v = n < lo ? lo : n > hi ? hi : n;
    return true;
}

bool opt_int(const char *label, int *v, int lo, int hi, int step, int def, const char *fmt, const char *desc,
             const char *lo_name) {
    char buf[48];
    if (lo_name && *v == lo) snprintf(buf, sizeof buf, "%s", lo_name);
    else snprintf(buf, sizeof buf, fmt, *v);
    int s = row(label, buf, *v != def, desc, true, true);
    if (!s) return false;
    int d = s == 2 ? step : s * step * (g_held && hi - lo > 40 * step ? 10 : 1);
    int n = *v + d;
    if (s == 2 && n > hi) n = lo;
    n = n < lo ? lo : n > hi ? hi : n;
    if (n == *v) return false;
    *v = n;
    return true;
}

bool opt_button(const char *label, const char *desc) { return row(label, "", false, desc) == 2; }

bool opt_radio(const char *label, bool selected, const char *desc) {
    const ThemePalette &th = theme_current();
    bool off = g_next_disabled;
    bool chosen = row(label, "", false, desc) == 2;
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    float r = ImGui::GetFontSize() * 0.32f, cx = b.x - 16 * g_scale - r, cy = (a.y + b.y) * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 col = off ? th.disabled_u32 : selected ? th.gold_u32 : th.radio_idle_u32;
    dl->AddCircle(ImVec2(cx, cy), r, col, 0, 2.0f);
    if (selected) dl->AddCircleFilled(ImVec2(cx, cy), r * 0.55f, col);
    return chosen && !selected;
}

bool opt_action(const char *label, const char *value, const char *desc, bool upper) {
    return row(label, value ? value : "", false, desc, upper) == 2;
}

static ImGuiID g_text_editing;
bool opt_text_editing(const char *label) { return g_text_editing && g_text_editing == ImGui::GetID(label); }

bool opt_text(const char *label, char *buf, size_t cap, const char *hint, const char *desc) {
    ImGuiID &editing = g_text_editing;
    static int focus;
    ImGuiID id = ImGui::GetID(label);
    if (editing != id) {
        if (row(label, buf[0] ? buf : (hint ? hint : ""), false, desc) == 2) editing = id, focus = 2;
        return false;
    }
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(-1);
    if (focus > 0) ImGui::SetKeyboardFocusHere(), focus--;
    bool done = ui_input_text("##text", buf, cap, ImGuiInputTextFlags_EnterReturnsTrue, hint, label);
    if (ImGui::IsItemFocused()) g_desc_focus = desc ? desc : "";
    if (done || ui_input_text_cancelled() || (focus == 0 && !ImGui::IsItemActive() && !osk_is_open())) editing = 0;
    ImGui::PopID();
    return done;
}

void opt_end(void) {
    ImGui::PopStyleVar();
    if (const char *t = getenv("LARECOMP_OPT_SCROLL")) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(t));
    ImGui::EndChild();
    if (!g_desc_hover.empty()) g_desc_shown = g_desc_hover;
    else if (!g_desc_focus.empty()) g_desc_shown = g_desc_focus;
    else if (!g_desc_page_default.empty()) g_desc_shown = g_desc_page_default;
    else if (g_desc_shown.empty()) g_desc_shown = g_desc_first;
    ImGui::SameLine(0, 0);
    ImVec2 p = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
    float gap = 22 * g_scale;
    ImVec2 c0(p.x + gap, p.y), c1(p.x + avail.x, p.y + avail.y);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ThemePalette &th = theme_current();
    dl->AddRectFilledMultiColor(c0, c1, th.desc_tl, th.desc_tr, th.desc_br, th.desc_bl);
    dl->AddRect(c0, c1, th.gold_soft_u32, 4.0f * g_scale, 0, fmaxf(1.0f, 1.25f * g_scale));
    float cl = 12.0f * g_scale;
    dl->AddLine(c0, ImVec2(c0.x + cl, c0.y), th.stripe_l_u32, fmaxf(1.5f, 2.0f * g_scale));
    dl->AddLine(c0, ImVec2(c0.x, c0.y + cl), th.stripe_l_u32, fmaxf(1.5f, 2.0f * g_scale));
    dl->AddLine(c1, ImVec2(c1.x - cl, c1.y), th.stripe_r_u32, fmaxf(1.5f, 2.0f * g_scale));
    dl->AddLine(c1, ImVec2(c1.x, c1.y - cl), th.stripe_r_u32, fmaxf(1.5f, 2.0f * g_scale));
    ImGui::SetCursorScreenPos(c0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * g_scale, 14 * g_scale));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##desc", ImVec2(0, avail.y), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNav);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImGui::SetWindowFontScale(1.12f);
    ImGui::PushTextWrapPos(0);
    ImGui::TextColored(THEME_TEXT, "%s", g_desc_shown.c_str());
    ImGui::PopTextWrapPos();
    ImGui::SetWindowFontScale(1.0f);
    ImGui::EndChild();
    ImGui::PopID();
}
