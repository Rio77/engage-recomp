// The menus' colours and ornaments (in-game overlay and start screen): Four switchable palettes inspired by
// Alear and Fire Emblem Engage (Divine Dragon, Emblem Sapphire, Crimson Flame, Somniel Light).
#pragma once
#include <math.h>
#include "imgui.h"
#ifdef __cplusplus
extern "C" {
#include "../settings.h"
}
#else
#include "../settings.h"
#endif

struct ThemePalette {
    bool   is_light;

    ImVec4 gold;
    ImU32  gold_u32;
    ImU32  gold_soft_u32;
    ImU32  gold_faint_u32;
    ImU32  trim_u32;
    ImVec4 gold_bright;
    ImU32  gold_bright_u32;
    ImVec4 gold_dim;

    ImU32  accent_u32;
    ImU32  accent_soft_u32;
    ImU32  accent_fade_u32;
    ImU32  stripe_l_u32;
    ImU32  stripe_r_u32;

    ImVec4 text;
    ImU32  text_u32;
    ImU32  text_dim_u32;
    ImVec4 quiet;
    ImU32  quiet_u32;
    ImU32  disabled_u32;
    ImU32  val_u32;
    ImU32  val_changed_u32;
    ImU32  arrow_idle_u32;
    ImU32  arrow_off_u32;
    ImU32  radio_idle_u32;
    ImU32  row_lit_text_u32;

    ImVec4 status_ok;
    ImVec4 status_warn;
    ImVec4 bind_wait_bg;
    ImVec4 bind_dup_bg;

    ImVec4 window;
    ImVec4 child;
    ImVec4 popup;
    ImVec4 frame;
    ImVec4 hover;
    ImVec4 active;
    ImVec4 tab;
    ImVec4 tab_selected;
    ImVec4 separator;

    ImU32  backdrop_u32;
    ImU32  wash_top;
    ImU32  wash_bot;
    ImU32  border_outer;
    ImU32  row_bg;
    ImU32  row_border;
    ImU32  row_off_l;
    ImU32  row_off_r;
    ImU32  desc_tl, desc_tr, desc_br, desc_bl;
};

static inline const ThemePalette &theme_current(void) {
    static const ThemePalette palettes[THEME_N] = {
        // 0: Divine Dragon (default) — deep celestial sapphire-navy, subtle crimson accents, champagne gold
        {
            false,
            ImVec4(0.90f, 0.77f, 0.46f, 1.0f), IM_COL32(230, 196, 118, 255), IM_COL32(230, 196, 118, 120),
            IM_COL32(230, 196, 118, 52), IM_COL32(214, 178, 102, 132), ImVec4(0.99f, 0.88f, 0.60f, 1.0f),
            IM_COL32(252, 224, 152, 255), ImVec4(0.58f, 0.47f, 0.27f, 1.0f),
            IM_COL32(138, 36, 56, 195), IM_COL32(34, 72, 146, 165), IM_COL32(30, 56, 116, 26),
            IM_COL32(52, 118, 226, 210), IM_COL32(204, 48, 72, 210),
            ImVec4(0.96f, 0.96f, 0.98f, 1.0f), IM_COL32(244, 245, 250, 255), IM_COL32(202, 210, 228, 255),
            ImVec4(0.64f, 0.70f, 0.82f, 1.0f), IM_COL32(163, 178, 209, 255),
            IM_COL32(120, 128, 146, 255), IM_COL32(208, 216, 232, 255), IM_COL32(252, 224, 152, 255),
            IM_COL32(230, 196, 118, 140), IM_COL32(114, 120, 136, 255), IM_COL32(202, 210, 228, 255),
            IM_COL32(255, 240, 196, 255),
            ImVec4(0.52f, 0.92f, 0.66f, 1.0f), ImVec4(1.00f, 0.74f, 0.28f, 1.0f),
            ImVec4(0.55f, 0.42f, 0.12f, 1.0f), ImVec4(0.58f, 0.16f, 0.18f, 1.0f),
            ImVec4(0.055f, 0.082f, 0.145f, 0.95f), ImVec4(0.078f, 0.112f, 0.192f, 0.88f), ImVec4(0.052f, 0.076f, 0.135f, 0.98f),
            ImVec4(0.115f, 0.158f, 0.258f, 1.0f), ImVec4(0.19f, 0.26f, 0.44f, 1.0f), ImVec4(0.36f, 0.17f, 0.25f, 1.0f),
            ImVec4(0.090f, 0.128f, 0.215f, 0.96f), ImVec4(0.20f, 0.30f, 0.50f, 1.0f), ImVec4(0.52f, 0.44f, 0.28f, 0.72f),
            IM_COL32(6, 10, 20, 152),
            IM_COL32(28, 46, 88, 48), IM_COL32(18, 10, 22, 66), IM_COL32(198, 166, 98, 156),
            IM_COL32(16, 24, 44, 138), IM_COL32(196, 166, 104, 58),
            IM_COL32(46, 52, 66, 125), IM_COL32(28, 32, 44, 72),
            IM_COL32(20, 32, 60, 192), IM_COL32(30, 22, 42, 184), IM_COL32(14, 18, 32, 202), IM_COL32(16, 24, 44, 200),
        },
        // 1: Emblem Sapphire — luminous royal blue, cyan-sapphire selections, silver-gold borders
        {
            false,
            ImVec4(0.58f, 0.86f, 0.99f, 1.0f), IM_COL32(148, 219, 252, 255), IM_COL32(138, 208, 248, 122),
            IM_COL32(130, 200, 245, 56), IM_COL32(174, 214, 246, 136), ImVec4(0.96f, 0.91f, 0.72f, 1.0f),
            IM_COL32(245, 232, 184, 255), ImVec4(0.36f, 0.58f, 0.78f, 1.0f),
            IM_COL32(28, 104, 192, 208), IM_COL32(24, 88, 164, 145), IM_COL32(18, 56, 118, 26),
            IM_COL32(66, 178, 255, 215), IM_COL32(226, 238, 255, 195),
            ImVec4(0.94f, 0.97f, 1.00f, 1.0f), IM_COL32(240, 247, 255, 255), IM_COL32(190, 212, 236, 255),
            ImVec4(0.58f, 0.71f, 0.88f, 1.0f), IM_COL32(148, 181, 224, 255),
            IM_COL32(114, 134, 160, 255), IM_COL32(198, 220, 242, 255), IM_COL32(245, 232, 184, 255),
            IM_COL32(138, 208, 248, 145), IM_COL32(108, 126, 150, 255), IM_COL32(190, 212, 236, 255),
            IM_COL32(255, 255, 255, 255),
            ImVec4(0.46f, 0.94f, 0.76f, 1.0f), ImVec4(1.00f, 0.78f, 0.34f, 1.0f),
            ImVec4(0.18f, 0.44f, 0.66f, 1.0f), ImVec4(0.62f, 0.18f, 0.22f, 1.0f),
            ImVec4(0.042f, 0.088f, 0.185f, 0.95f), ImVec4(0.062f, 0.120f, 0.242f, 0.88f), ImVec4(0.038f, 0.080f, 0.168f, 0.98f),
            ImVec4(0.095f, 0.172f, 0.320f, 1.0f), ImVec4(0.14f, 0.31f, 0.56f, 1.0f), ImVec4(0.18f, 0.42f, 0.74f, 1.0f),
            ImVec4(0.072f, 0.136f, 0.268f, 0.96f), ImVec4(0.15f, 0.34f, 0.62f, 1.0f), ImVec4(0.36f, 0.54f, 0.78f, 0.74f),
            IM_COL32(4, 12, 28, 150),
            IM_COL32(24, 68, 138, 52), IM_COL32(6, 16, 40, 68), IM_COL32(132, 198, 244, 160),
            IM_COL32(12, 26, 54, 138), IM_COL32(142, 198, 242, 62),
            IM_COL32(36, 54, 82, 125), IM_COL32(22, 34, 56, 72),
            IM_COL32(16, 38, 76, 192), IM_COL32(12, 28, 58, 182), IM_COL32(8, 18, 42, 202), IM_COL32(12, 26, 56, 200),
        },
        // 2: Crimson Flame — imperial obsidian-burgundy, glowing ruby-crimson, warm antique gold
        {
            false,
            ImVec4(0.95f, 0.76f, 0.44f, 1.0f), IM_COL32(242, 194, 112, 255), IM_COL32(242, 194, 112, 122),
            IM_COL32(242, 194, 112, 54), IM_COL32(218, 72, 82, 146), ImVec4(1.00f, 0.89f, 0.62f, 1.0f),
            IM_COL32(255, 226, 158, 255), ImVec4(0.64f, 0.44f, 0.22f, 1.0f),
            IM_COL32(174, 28, 46, 212), IM_COL32(146, 24, 40, 145), IM_COL32(94, 18, 28, 26),
            IM_COL32(236, 52, 74, 215), IM_COL32(242, 194, 112, 200),
            ImVec4(0.98f, 0.94f, 0.91f, 1.0f), IM_COL32(250, 240, 232, 255), IM_COL32(218, 196, 188, 255),
            ImVec4(0.75f, 0.62f, 0.59f, 1.0f), IM_COL32(191, 158, 150, 255),
            IM_COL32(140, 118, 116, 255), IM_COL32(226, 204, 196, 255), IM_COL32(255, 226, 158, 255),
            IM_COL32(242, 194, 112, 145), IM_COL32(130, 108, 106, 255), IM_COL32(218, 196, 188, 255),
            IM_COL32(255, 244, 206, 255),
            ImVec4(0.56f, 0.93f, 0.66f, 1.0f), ImVec4(1.00f, 0.78f, 0.34f, 1.0f),
            ImVec4(0.62f, 0.42f, 0.14f, 1.0f), ImVec4(0.68f, 0.14f, 0.20f, 1.0f),
            ImVec4(0.095f, 0.048f, 0.058f, 0.95f), ImVec4(0.135f, 0.068f, 0.080f, 0.88f), ImVec4(0.086f, 0.044f, 0.052f, 0.98f),
            ImVec4(0.185f, 0.098f, 0.112f, 1.0f), ImVec4(0.42f, 0.12f, 0.16f, 1.0f), ImVec4(0.58f, 0.14f, 0.20f, 1.0f),
            ImVec4(0.150f, 0.076f, 0.088f, 0.96f), ImVec4(0.48f, 0.12f, 0.17f, 1.0f), ImVec4(0.60f, 0.26f, 0.26f, 0.78f),
            IM_COL32(16, 6, 8, 154),
            IM_COL32(82, 22, 32, 48), IM_COL32(16, 6, 10, 68), IM_COL32(212, 74, 80, 162),
            IM_COL32(34, 15, 19, 142), IM_COL32(224, 156, 102, 60),
            IM_COL32(62, 42, 46, 125), IM_COL32(38, 24, 28, 72),
            IM_COL32(48, 19, 25, 192), IM_COL32(32, 14, 18, 182), IM_COL32(20, 9, 12, 202), IM_COL32(30, 13, 18, 200),
        },
        // 3: Somniel Light — pearl/alabaster light attire, crisp deep navy ink, burnished gold, sapphire & crimson accents
        {
            true,
            ImVec4(0.62f, 0.43f, 0.08f, 1.0f), IM_COL32(158, 110, 20, 255), IM_COL32(168, 122, 34, 138),
            IM_COL32(168, 122, 34, 60), IM_COL32(174, 130, 44, 150), ImVec4(0.50f, 0.34f, 0.05f, 1.0f),
            IM_COL32(128, 86, 12, 255), ImVec4(0.70f, 0.54f, 0.20f, 1.0f),
            IM_COL32(198, 218, 248, 242), IM_COL32(172, 38, 60, 42), IM_COL32(236, 242, 252, 195),
            IM_COL32(38, 102, 212, 225), IM_COL32(196, 44, 68, 220),
            ImVec4(0.08f, 0.12f, 0.23f, 1.0f), IM_COL32(20, 31, 59, 255), IM_COL32(58, 72, 104, 255),
            ImVec4(0.32f, 0.39f, 0.52f, 1.0f), IM_COL32(82, 99, 133, 255),
            IM_COL32(114, 124, 144, 255), IM_COL32(48, 64, 98, 255), IM_COL32(176, 36, 58, 255),
            IM_COL32(158, 110, 20, 185), IM_COL32(146, 152, 168, 255), IM_COL32(58, 72, 104, 255),
            IM_COL32(14, 36, 86, 255),
            ImVec4(0.07f, 0.48f, 0.24f, 1.0f), ImVec4(0.72f, 0.34f, 0.04f, 1.0f),
            ImVec4(0.95f, 0.84f, 0.54f, 1.0f), ImVec4(0.96f, 0.72f, 0.74f, 1.0f),
            ImVec4(0.955f, 0.960f, 0.982f, 0.96f), ImVec4(0.905f, 0.918f, 0.955f, 0.92f), ImVec4(0.972f, 0.976f, 0.992f, 0.99f),
            ImVec4(0.865f, 0.885f, 0.935f, 1.0f), ImVec4(0.78f, 0.85f, 0.96f, 1.0f), ImVec4(0.68f, 0.79f, 0.96f, 1.0f),
            ImVec4(0.885f, 0.902f, 0.948f, 0.98f), ImVec4(0.74f, 0.83f, 0.97f, 1.0f), ImVec4(0.68f, 0.54f, 0.26f, 0.72f),
            IM_COL32(22, 30, 52, 128),
            IM_COL32(255, 255, 255, 110), IM_COL32(214, 224, 244, 92), IM_COL32(168, 122, 34, 185),
            IM_COL32(255, 255, 255, 198), IM_COL32(162, 130, 62, 92),
            IM_COL32(216, 222, 234, 165), IM_COL32(226, 230, 240, 125),
            IM_COL32(255, 255, 255, 222), IM_COL32(236, 241, 252, 214), IM_COL32(222, 230, 246, 224), IM_COL32(242, 245, 252, 222),
        },
    };
    int idx = g_settings.menu_theme;
    return palettes[(idx >= 0 && idx < THEME_N) ? idx : 0];
}

#define THEME_GOLD (theme_current().gold)
#define THEME_GOLD_U32 (theme_current().gold_u32)
#define THEME_GOLD_SOFT_U32 (theme_current().gold_soft_u32)
#define THEME_GOLD_FAINT_U32 (theme_current().gold_faint_u32)
#define THEME_TRIM_U32 (theme_current().trim_u32)
#define THEME_GOLD_BRIGHT (theme_current().gold_bright)
#define THEME_GOLD_BRIGHT_U32 (theme_current().gold_bright_u32)
#define THEME_GOLD_DIM (theme_current().gold_dim)
#define THEME_CRIMSON_U32 (theme_current().accent_u32)
#define THEME_CRIMSON_SOFT_U32 (theme_current().accent_soft_u32)
#define THEME_CRIMSON_FADE_U32 (theme_current().accent_fade_u32)
#define THEME_TEXT (theme_current().text)
#define THEME_TEXT_U32 (theme_current().text_u32)
#define THEME_TEXT_DIM_U32 (theme_current().text_dim_u32)
#define THEME_QUIET (theme_current().quiet)
#define THEME_QUIET_U32 (theme_current().quiet_u32)
#define THEME_WINDOW (theme_current().window)
#define THEME_CHILD (theme_current().child)
#define THEME_POPUP (theme_current().popup)
#define THEME_FRAME (theme_current().frame)
#define THEME_HOVER (theme_current().hover)
#define THEME_ACTIVE (theme_current().active)
#define THEME_TAB (theme_current().tab)
#define THEME_TAB_SELECTED (theme_current().tab_selected)
#define THEME_SEPARATOR (theme_current().separator)

static inline void theme_diamond(ImDrawList *dl, ImVec2 c, float r, ImU32 col) {
    dl->AddQuadFilled(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col);
}

static inline void theme_ornament_rule(ImVec2 p0, float width, float scale) {
    const ThemePalette &th = theme_current();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (width <= 12.0f * scale) return;
    float cx = p0.x + width * 0.5f, y = p0.y;
    float gap = 9.0f * scale;
    float t = 1.3f * scale > 1.0f ? 1.3f * scale : 1.0f;
    ImU32 edge = (th.gold_u32 & 0x00FFFFFFu) | 0x16000000u;
    ImU32 mid  = (th.gold_u32 & 0x00FFFFFFu) | 0xBF000000u;
    dl->AddRectFilledMultiColor(ImVec2(p0.x, y - t * 0.5f), ImVec2(cx - gap, y + t * 0.5f), edge, mid, mid, edge);
    dl->AddRectFilledMultiColor(ImVec2(cx + gap, y - t * 0.5f), ImVec2(p0.x + width, y + t * 0.5f), mid, edge, edge, mid);
    theme_diamond(dl, ImVec2(cx, y), 4.2f * scale, th.gold_u32);
    theme_diamond(dl, ImVec2(cx - 11.5f * scale, y), 1.9f * scale, th.stripe_l_u32);
    theme_diamond(dl, ImVec2(cx + 11.5f * scale, y), 1.9f * scale, th.stripe_r_u32);
}

// Double metallic frame with subtle dual-tone Engage accent bar and ornamental corner diamonds.
static inline void theme_trim(float scale) {
    const ThemePalette &th = theme_current();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 a = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    ImVec2 b(a.x + s.x, a.y + s.y);
    float rnd = ImGui::GetStyle().WindowRounding;

    dl->AddRectFilledMultiColor(a, b, th.wash_top, th.wash_top, th.wash_bot, th.wash_bot);
    // Subtle top dual-tone accent stripe inspired by Alear's sapphire/crimson emblem motif.
    float sh = fmaxf(2.0f, 3.0f * scale);
    dl->AddRectFilledMultiColor(ImVec2(a.x + rnd, a.y), ImVec2((a.x + b.x) * 0.5f, a.y + sh),
                                th.stripe_l_u32, th.gold_u32, th.gold_u32, th.stripe_l_u32);
    dl->AddRectFilledMultiColor(ImVec2((a.x + b.x) * 0.5f, a.y), ImVec2(b.x - rnd, a.y + sh),
                                th.gold_u32, th.stripe_r_u32, th.stripe_r_u32, th.gold_u32);

    dl->AddRect(a, b, th.border_outer, rnd, 0, fmaxf(1.0f, 1.3f * scale));

    float in = 7.0f * scale;
    float ir = rnd > 2.0f * scale ? rnd - 2.0f * scale : 0.0f;
    dl->AddRect(ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), th.trim_u32, ir, 0, fmaxf(1.0f, 1.2f * scale));

    float len = 24.0f * scale;
    float bt = fmaxf(1.5f, 2.2f * scale);
    float d = 3.4f * scale;
    ImVec2 corners[4][3] = {
        {ImVec2(a.x + in, a.y + in), ImVec2(a.x + in + len, a.y + in), ImVec2(a.x + in, a.y + in + len)},
        {ImVec2(b.x - in, a.y + in), ImVec2(b.x - in - len, a.y + in), ImVec2(b.x - in, a.y + in + len)},
        {ImVec2(a.x + in, b.y - in), ImVec2(a.x + in + len, b.y - in), ImVec2(a.x + in, b.y - in - len)},
        {ImVec2(b.x - in, b.y - in), ImVec2(b.x - in - len, b.y - in), ImVec2(b.x - in, b.y - in - len)},
    };
    for (int i = 0; i < 4; i++) {
        dl->AddLine(corners[i][0], corners[i][1], th.gold_u32, bt);
        dl->AddLine(corners[i][0], corners[i][2], th.gold_u32, bt);
        theme_diamond(dl, corners[i][0], d, (i % 2 == 0) ? th.stripe_l_u32 : th.stripe_r_u32);
    }
}
