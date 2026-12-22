// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <string>
#include <vector>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

#include "imgui.h"
#include "option_rows.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "theme.h"
#include "ui_i18n.h"
#include "update_check.h"
#include "../hle/cheatvm.h"
#include "../cloud_save.h"
#include "../hle/cobalt.h"
#include "../hle/modpatch.h"
#include "../hle/skyline.h"
#include "../platform.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
extern "C" uint64_t vk_imgui_pipeline(void);  // (0: ImGui's own; imgui_glue.cpp)
#endif

extern "C" {
#include "../hle.h"
#include "../paths.h"
#include "../services/nfp.h"
#include "../settings.h"
#include "../engage_timing.h"
#include "menu.h"
void input_reset(void);
void save_editor_draw(float scale);  // save_editor.mm
extern "C" int game_in_play(void);  // hle/warp.c
void save_editor_on_open(void);
void rando_tab_draw(float scale);
bool warp_tab_draw(float scale);  // warp_tab.mm: true when a warp started
extern "C" void cheats_draw(float scale);  // cheats.mm
extern "C" void difficulty_draw(float scale);  // difficulty.mm
void controls_bindings_draw(float scale);  // controls_ui.mm
#include "../input_bind.h"
#include "../paths.h"
#include "../gamebuild.h"
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_text_input{false};  // direct keyboard text field active (excludes built-in controller OSK)
static std::atomic<bool> g_want_fullscreen_apply{false};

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

bool menu_is_open(void) { return g_open.load(); }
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
        nfp_rescan_amiibos();
        save_editor_on_open();
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; g_want_text_input = false; }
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

// Nintendo layout: the right face button (A) confirms, the bottom one (B) goes back.
static ImGuiKey key_from_pad(Uint8 b) {
    switch (b) {
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceDown;   // activate
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceRight; // cancel / back
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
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

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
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
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
                               (e->key.scancode == SDL_SCANCODE_ESCAPE && !g_open.load()))) {
            if (!typing) set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !g_settings.fullscreen;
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
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        {   // (diagnostic) LARECOMP_LOG_PAD=1: each controller button press / release as SDL reports it
            static int lp = -1;
            if (lp < 0) lp = getenv("LARECOMP_LOG_PAD") != NULL;
            if (lp) LOG("[pad] %s %s\n", SDL_GetGamepadStringForButton((SDL_GamepadButton)e->gbutton.button), down ? "down" : "up");
        }
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        // Back + Start: not while L or R is held - the game's soft reset is L + R + Start + Back, and the menu taking the
        // combo made it hard to do - and not at all when it's turned off (Controls > Back + Start opens the menu)
        bool combo = back_down && start_down && g_settings.pad_menu_combo;
        if (combo) {
            SDL_Gamepad *gp = SDL_GetGamepadFromID(e->gbutton.which);
            if (gp && (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) ||
                       SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)))
                combo = false;
        }
        // A Guide press while Back and Start are held is the controller's own chord, not the Guide button: several pads
        // (8BitDo ones among them) send Guide for Back + Start, which opened the menu even with the combo off.
        bool guide = e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE && !(back_down && start_down);
        if (down && !typing && (combo || guide)) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = key_from_pad(e->gbutton.button);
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
    cloud_save_tick();
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
    static int osk_fix = -1;
    if (osk_fix < 0) osk_fix = !getenv("ENGAGE_MENU_OSK_FIX") || atoi(getenv("ENGAGE_MENU_OSK_FIX")) != 0;
    // Only enable SDL text input when typing into a direct text field (or keyboard name entry), not simply because
    // the F1 menu opened; otherwise SteamOS Gaming Mode pops up the system virtual keyboard on every F1 press.
    // A/B toggle: ENGAGE_MENU_OSK_FIX=0 restores previous capturing() behavior.
    bool want_text = osk_fix
        ? (g_want_text_input.load() || (g_kbd.load() == 1 && !g_last_pad.load()))
        : capturing();
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
    static bool first = true;
    if (first || g_want_fullscreen_apply.exchange(false)) {
        first = false;
        SDL_SetWindowFullscreen(w, g_settings.fullscreen);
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
    ImGui::GetStyle() = ImGuiStyle();
    ImGuiStyle &s = ImGui::GetStyle();
    const ThemePalette &th = theme_current();
    if (th.is_light) ImGui::StyleColorsLight();
    else ImGui::StyleColorsDark();
    s.WindowRounding = 5; s.FrameRounding = 4; s.GrabRounding = 3; s.TabRounding = 3; s.ChildRounding = 4;
    s.PopupRounding = 4; s.ScrollbarRounding = 3;
    s.WindowPadding = ImVec2(24, 18); s.FramePadding = ImVec2(12, 7); s.ItemSpacing = ImVec2(12, 8);
    s.WindowBorderSize = 0; s.FrameBorderSize = 1; s.ScrollbarSize = 14;
    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg] = THEME_WINDOW;
    c[ImGuiCol_ChildBg] = THEME_CHILD;
    c[ImGuiCol_PopupBg] = THEME_POPUP;
    c[ImGuiCol_Border] = ImVec4(th.gold.x, th.gold.y, th.gold.z, th.is_light ? 0.55f : 0.34f);
    c[ImGuiCol_Text] = THEME_TEXT;
    c[ImGuiCol_TextDisabled] = THEME_QUIET;
    c[ImGuiCol_FrameBg] = THEME_FRAME;
    c[ImGuiCol_FrameBgHovered] = THEME_HOVER;
    c[ImGuiCol_FrameBgActive] = THEME_ACTIVE;
    c[ImGuiCol_Button] = THEME_FRAME;
    c[ImGuiCol_ButtonHovered] = THEME_HOVER;
    c[ImGuiCol_ButtonActive] = THEME_ACTIVE;
    c[ImGuiCol_Header] = THEME_HOVER;
    c[ImGuiCol_HeaderHovered] = THEME_ACTIVE;
    c[ImGuiCol_HeaderActive] = THEME_ACTIVE;
    c[ImGuiCol_Tab] = THEME_TAB;
    c[ImGuiCol_TabHovered] = THEME_HOVER;
    c[ImGuiCol_TabSelected] = THEME_TAB_SELECTED;
    c[ImGuiCol_TabSelectedOverline] = THEME_GOLD;
    c[ImGuiCol_TabDimmed] = THEME_TAB;
    c[ImGuiCol_TabDimmedSelected] = THEME_TAB_SELECTED;
    c[ImGuiCol_CheckMark] = THEME_GOLD;
    c[ImGuiCol_SliderGrab] = THEME_GOLD_DIM;
    c[ImGuiCol_SliderGrabActive] = THEME_GOLD;
    c[ImGuiCol_NavCursor] = THEME_GOLD;
    c[ImGuiCol_Separator] = THEME_SEPARATOR;
    c[ImGuiCol_TableRowBgAlt] = th.is_light ? ImVec4(0.10f, 0.18f, 0.38f, 0.05f) : ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
    if (th.is_light) {
        c[ImGuiCol_TabSelected] = THEME_TAB_SELECTED;
        c[ImGuiCol_Tab] = THEME_TAB;
    }
}


#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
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
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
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
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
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

// Section header in the big font with an ornamental rule.
static void header(const char *t) {
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(THEME_GOLD, "%s", t);
    ImGui::PopFont();
    ImVec2 p = ImGui::GetCursorScreenPos();
    theme_ornament_rule(ImVec2(p.x, p.y + 4.0f), ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() / 34.0f);
    ImGui::Dummy(ImVec2(0, 12.0f * (ImGui::GetFontSize() / 34.0f)));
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

static bool toggle(const char *label, bool *v) {
    const char *names[] = {"Off", "On"};
    int i = *v;
    bool ch = choice(label, &i, names, 2);
    *v = i;
    return ch;
}

extern "C" void renderer_get_scale(float *sx, float *sy);
extern "C" void renderer_get_ui_scale(float *sx, float *sy);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" double output_scale_dynamic_factor(void);
extern "C" bool output_dynamic_ui_floor_enabled(void);

static void open_folder_in_host(const std::string &path) {
    mkdir(path.c_str(), 0755);
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
    if (wlen > 0) {
        std::vector<wchar_t> wp((size_t)wlen);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wp.data(), wlen);
        ShellExecuteW(NULL, L"open", wp.data(), NULL, NULL, SW_SHOWNORMAL);
    }
#elif defined(__APPLE__)
    const char *av[] = {"/usr/bin/open", path.c_str(), NULL};
    plat_spawn(av, NULL, false);
#else
    const char *av[] = {"/usr/bin/xdg-open", path.c_str(), NULL};
    plat_spawn(av, NULL, false);
#endif
}

static std::string host_mods_dir(void) {
    const char *env = getenv("LARECOMP_MODS");
    return env && *env ? std::string(env) : std::string(rt_data_root()) + "/mods";
}

static std::string host_saves_dir(void) {
    return std::string(rt_data_root()) + "/save";
}

static PlatProc g_cobalt_proc = 0;
static std::string g_cobalt_status_msg;
static bool g_cobalt_status_err = false;

static void cobalt_install_poll(void) {
    std::string sp = std::string(rt_data_root()) + "/cache/.cobalt-install-status";
    if (FILE *f = fopen(sp.c_str(), "rb")) {
        char buf[512];
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = 0;
        if (n > 0) {
            g_cobalt_status_msg = buf;
            g_cobalt_status_err = strncmp(buf, "ERROR:", 6) == 0;
        }
    }
    if (g_cobalt_proc) {
        int rc = plat_proc_wait(g_cobalt_proc, false);
        if (rc != -1) {
            g_cobalt_proc = 0;
            if (rc != 0 && g_cobalt_status_msg.empty()) {
                g_cobalt_status_msg = T("ERROR: Cobalt install failed.", "ERROR: Falló la instalación de Cobalt.");
                g_cobalt_status_err = true;
            }
        }
    }
}

static void cobalt_install_start(void) {
    if (g_cobalt_proc) return;
    if (const char *on = getenv("ENGAGE_COBALT_ONLINE"); on && strcmp(on, "0") == 0) {
        g_cobalt_status_msg = T("Cobalt online download disabled (ENGAGE_COBALT_ONLINE=0).",
                                "Descarga en línea de Cobalt desactivada (ENGAGE_COBALT_ONLINE=0).");
        g_cobalt_status_err = false;
        return;
    }
    std::string root = rt_data_root();
    std::string cache = root + "/cache";
    mkdir(cache.c_str(), 0755);
    std::string log_path = cache + "/cobalt-install.log";
    std::string sp = cache + "/.cobalt-install-status";
    remove(sp.c_str());
    g_cobalt_status_msg = T("Checking latest Cobalt release...", "Comprobando última versión de Cobalt...");
    g_cobalt_status_err = false;
#ifdef _WIN32
    std::string exe = root + "/Play Engage.exe";
    struct stat st;
    if (stat(exe.c_str(), &st) == 0) {
        const char *av[] = {exe.c_str(), "--install-cobalt", "--root", root.c_str(), NULL};
        g_cobalt_proc = plat_spawn(av, log_path.c_str(), false);
    } else {
        char script[1024];
        if (rt_resource("install.py", "tools/windows/install.py", script, sizeof script)) {
            const char *av[] = {"python", script, "--install-cobalt", "--root", root.c_str(), NULL};
            g_cobalt_proc = plat_spawn(av, log_path.c_str(), false);
        }
    }
#else
    const char *appimage = getenv("APPIMAGE");
    const char *appdir = getenv("APPDIR");
    if (appimage && *appimage) {
        const char *av[] = {appimage, "--install-cobalt", "--root", root.c_str(), NULL};
        g_cobalt_proc = plat_spawn(av, log_path.c_str(), false);
    } else if (appdir && *appdir) {
        std::string apprun = std::string(appdir) + "/AppRun";
        struct stat st;
        if (stat(apprun.c_str(), &st) == 0) {
            const char *av[] = {apprun.c_str(), "--install-cobalt", "--root", root.c_str(), NULL};
            g_cobalt_proc = plat_spawn(av, log_path.c_str(), false);
        } else {
            std::string py = std::string(appdir) + "/usr/bin/python3";
            std::string script = std::string(appdir) + "/usr/share/engage/app.py";
            if (stat(py.c_str(), &st) != 0) py = "python3";
            const char *av[] = {py.c_str(), script.c_str(), "--install-cobalt", "--root", root.c_str(), NULL};
            g_cobalt_proc = plat_spawn(av, log_path.c_str(), false);
        }
    } else {
        char script[1024];
        if (rt_resource("app.py", "tools/linux/app.py", script, sizeof script)) {
            const char *av[] = {"python3", script, "--install-cobalt", "--root", root.c_str(), NULL};
            g_cobalt_proc = plat_spawn(av, log_path.c_str(), false);
        }
    }
#endif
    if (!g_cobalt_proc) {
        g_cobalt_status_msg = T("ERROR: Could not launch installer helper.", "ERROR: No se pudo iniciar el asistente de instalación.");
        g_cobalt_status_err = true;
    }
}

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    bool es = ui_is_spanish();
    opt_begin("##video", scale);
    opt_section(T("Display", "Pantalla"));
    bool fs = g_settings.fullscreen;
    if (opt_toggle(T("Fullscreen", "Pantalla completa"), &fs, false,
                   T("Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.",
                     "Ocupa toda la pantalla. También: F11, Alt+Enter o Cmd+Ctrl+F."))) {
        g_settings.fullscreen = fs;
        g_want_fullscreen_apply.store(true);
    }
    opt_toggle(T("Show FPS", "Mostrar FPS"), &g_settings.show_fps, false,
               T("Shows the frame rate in the top right corner.",
                 "Muestra los fotogramas por segundo en la esquina superior derecha."));
    const char *rates[] = {"30 FPS", "40 FPS", "45 FPS", "60 FPS", "75 FPS", "90 FPS", "120 FPS"};
    const int hz[] = {30, 40, 45, 60, 75, 90, 120};
    int rate = 3;
    int active = engage_timing_fps();
    for (int i = 0; i < IM_ARRAYSIZE(hz); i++) {
        if (hz[i] == active) rate = i;
    }
    if (opt_choice(T("Frame rate", "Tasa de FPS"), &rate, rates, IM_ARRAYSIZE(rates), 3,
        T("Changes game timing and presentation while playing. 40 / 45 FPS give steadier pacing and better battery life on Steam Deck (40 Hz LCD / 90 Hz OLED). Saved for the next launch.",
          "Cambia el ritmo y presentación del juego en vivo. 40 / 45 FPS ofrecen mejor estabilidad y batería en Steam Deck (LCD 40 Hz / OLED 90 Hz). Se guarda para el próximo inicio."))) {
        g_settings.engage_fps = hz[rate];
        engage_timing_set_fps(g_settings.engage_fps);
        settings_save();
    }

    opt_section(T("Rendering", "Renderizado"));
    // Dynamic resolution and Integer Scaling are mutually exclusive (combining them caused resize artifacts).
    if (g_settings.res_mode == RES_DYNAMIC && g_settings.upscaler == UPSCALE_INTEGER) {
        g_settings.upscaler = UPSCALE_SHARP;
        settings_save();
    }
    bool fsr_preset_active = (g_settings.upscaler == UPSCALE_FSR1 && g_settings.fsr1_mode > FSR1_OFF);
    const char *res_all[] = {"25%", "50%", "75%", T("Match display", "Pantalla"), T("Dynamic", "Dinámica"), "900p", "1x", "2x", "3x", "4x"};
    static const int res_mode_all[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC, RES_900, 1, 2, 3, 4};
    const char *res_no_dyn[] = {"25%", "50%", "75%", T("Match display", "Pantalla"), "900p", "1x", "2x", "3x", "4x"};
    static const int res_mode_no_dyn[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_900, 1, 2, 3, 4};
    enum { RES_MATCH_AT = 3 };
    float sx = 1, sy = 1, ui_sx = 1, ui_sy = 1;
    renderer_get_scale(&sx, &sy);
    renderer_get_ui_scale(&ui_sx, &ui_sy);
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const double fit = fmin((double)ds.x / 1920.0, (double)ds.y / 1080.0);
    const double vp_w = 1920.0 * fit, vp_h = 1080.0 * fit;
    const double pres_w = 1920.0 * ui_sx, pres_h = 1080.0 * ui_sy;
    const bool upscaling = g_settings.res_mode != RES_MATCH && ((vp_w > pres_w + 1.0) || (vp_h > pres_h + 1.0));
    const bool integer_blocks_dyn = g_settings.upscaler == UPSCALE_INTEGER && upscaling;
    const char *const *res = integer_blocks_dyn ? res_no_dyn : res_all;
    const int *res_mode = integer_blocks_dyn ? res_mode_no_dyn : res_mode_all;
    const int nres = integer_blocks_dyn ? (int)(sizeof res_mode_no_dyn / sizeof res_mode_no_dyn[0])
                                        : (int)(sizeof res_mode_all / sizeof res_mode_all[0]);
    bool ui_split = !fsr_preset_active && g_settings.res_mode == RES_DYNAMIC && (fabsf(sx - ui_sx) > 0.001f || fabsf(sy - ui_sy) > 0.001f);
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < nres; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        char d[720];
        int n;
        if (ui_split)
            n = snprintf(d, sizeof d, T(
                "How sharp the 3D scene is. Match display: your screen's own resolution. Dynamic: as sharp as your GPU keeps at full speed (UI stays at least 1080p). 1x-4x: the Switch's 1080p times that. 75%% / 50%% / 25%%: a share of the display, for slower machines.\n\nRendering 3D at %.0f x %.0f, UI at %.0f x %.0f.",
                "Nitidez de la escena 3D. Pantalla: resolución nativa. Dinámica: máxima que la GPU mantiene fluida (UI mín. 1080p). 1x-4x: múltiplo de 1080p. 75%% / 50%% / 25%%: fracción de la pantalla.\n\n3D a %.0f x %.0f, UI a %.0f x %.0f."),
                         1920.0 * sx, 1080.0 * sy, pres_w, pres_h);
        else
            n = snprintf(d, sizeof d, T(
                "How sharp the image is. Match display: your screen's own resolution. Dynamic: as sharp as your GPU keeps at full speed (UI stays at least 1080p). 1x-4x: the Switch's 1080p times that. 75%% / 50%% / 25%%: a share of the display, for slower machines.\n\nRendering at %.0f x %.0f.",
                "Nitidez de la imagen. Pantalla: resolución nativa. Dinámica: máxima que la GPU mantiene fluida (UI mín. 1080p). 1x-4x: múltiplo de 1080p. 75%% / 50%% / 25%%: fracción de la pantalla.\n\nRenderizando a %.0f x %.0f."),
                         1920.0 * sx, 1080.0 * sy);
#ifdef _WIN32
        if (!fsr_preset_active && g_settings.res_mode >= 1 && g_settings.res_mode <= 8 &&
            sy + 0.001f < g_settings.res_mode && !getenv("LARECOMP_SCALE") && n > 0 && n < (int)sizeof d)
            n += snprintf(d + n, sizeof d - n, "%s", T(
                " Internal resolution limited to reduce GPU memory use.",
                " Resoluci�n interna limitada para reducir el uso de memoria gr�fica."));
#endif
        if (!fsr_preset_active && g_settings.res_mode == RES_DYNAMIC && n > 0 && n < (int)sizeof d)
            n += snprintf(d + n, sizeof d - n, T(" Dynamic: %.0f%% of the display right now%s.", " Dinámica: %.0f%% de la pantalla ahora%s."),
                          output_scale_dynamic_factor() * 100,
                          output_dynamic_ui_floor_enabled() ? T(" (UI minimum 1080p)", " (UI mín. 1080p)") : "");
        if (fsr_preset_active && n > 0 && n < (int)sizeof d) {
            snprintf(d + n, sizeof d - n, "\n\n%s",
                     T("Controlled by FSR 1 Mode while a scaling preset is active.",
                       "Controlada por Modo FSR 1 mientras haya un ajuste de reescalado activo."));
            opt_disable_next();
        } else if (integer_blocks_dyn && n > 0 && n < (int)sizeof d) {
            snprintf(d + n, sizeof d - n, "%s",
                     T("\n\nDynamic is unavailable while Upscaler is set to Integer Scaling.",
                       "\n\nDinámica no está disponible con Escalado entero."));
        }
        if (opt_choice(T("Internal resolution", "Resolución interna"), &ri, res, nres, RES_MATCH_AT, d, false)) {
            g_settings.res_mode = res_mode[ri];
            if (g_settings.res_mode == RES_DYNAMIC && g_settings.upscaler == UPSCALE_INTEGER)
                g_settings.upscaler = UPSCALE_SHARP;
            settings_save();
        }
    }
    {
#ifdef __APPLE__
        static const char *const ups_en[] = {"MetalFX", "Integer Scaling"};
        static const char *const ups_es[] = {"MetalFX", "Escalado entero"};
        static const int upv[] = {UPSCALE_METALFX, UPSCALE_INTEGER};
        const char *ud = T("MetalFX: Apple's spatial upscaler. Integer Scaling: sharp whole-number zoom with black borders.",
                           "MetalFX: reescalador espacial de Apple. Escalado entero: zoom exacto con bordes negros.");
        int ui = g_settings.upscaler == UPSCALE_INTEGER ? 1 : 0;
        if (opt_choice(T("Upscaler", "Escalador"), &ui, es ? ups_es : ups_en, 2, 0, ud)) {
            g_settings.upscaler = upv[ui];
            settings_save();
        }
#else
        static const char *const ups_en[] = {"AMD FSR 1", "Integer Scaling"};
        static const char *const ups_es[] = {"AMD FSR 1", "Escalado entero"};
        static const int upv[] = {UPSCALE_FSR1, UPSCALE_INTEGER};
        int ui = g_settings.upscaler == UPSCALE_INTEGER ? 1 : 0;
        const char *ud = T("How lower internal resolutions are scaled up to your screen.\n\n"
                           "AMD FSR 1: choose Off (Native) for no FSR 1 scaling (bilinear if you lower Internal resolution manually), "
                           "or pick Ultra Quality / Quality / Balanced / Performance below.\n"
                           "Integer Scaling: whole-number zoom with black borders for crisp pixels.",
                           "Cómo se escala la imagen interna hacia tu pantalla.\n\n"
                           "AMD FSR 1: elige Desactivado (Nativo) para no reescalar con FSR 1 (usa bilineal si bajas la resolución interna manualmente), "
                           "o selecciona Ultra Calidad / Calidad / Equilibrado / Rendimiento abajo.\n"
                           "Escalado entero: zoom exacto sin distorsión con bordes negros.");
        if (opt_choice(T("Upscaler", "Escalador"), &ui, es ? ups_es : ups_en, 2, 0, ud)) {
            g_settings.upscaler = upv[ui];
            if (g_settings.res_mode == RES_DYNAMIC && g_settings.upscaler == UPSCALE_INTEGER)
                g_settings.upscaler = UPSCALE_SHARP;
            settings_save();
        }
        if (g_settings.upscaler == UPSCALE_FSR1) {
            static const char *const fm_en[] = {
                "Off (Native)", "Ultra Quality (75%)", "Quality (66.7%)", "Balanced (58%)", "Performance (50%)"
            };
            static const char *const fm_es[] = {
                "Desactivado (Nativo)", "Ultra Calidad (75%)", "Calidad (66,7%)", "Equilibrado (58%)", "Rendimiento (50%)"
            };
            char fmd[640];
            snprintf(fmd, sizeof fmd, "%s\n\n%s %.0f x %.0f -> %.0f x %.0f.",
                     T("AMD FSR 1 spatial scaling presets (fast, zero temporal noise or ghosting).\n\n"
                       "Off (Native): disables FSR 1 scaling and uses Internal resolution (bilinear if scaled).\n"
                       "Ultra Quality (75%): very sharp, light GPU savings.\n"
                       "Quality (66.7%): AMD standard 1.5x balance.\n"
                       "Balanced (58%): higher performance.\n"
                       "Performance (50%): AMD standard 2.0x boost.",
                       "Ajustes de reescalado espacial AMD FSR 1 (rápido, sin ruido temporal ni estelas).\n\n"
                       "Desactivado (Nativo): apaga el reescalado FSR 1 y usa Resolución interna (bilineal si bajas la escala).\n"
                       "Ultra Calidad (75%): muy nítido, ahorro ligero de GPU.\n"
                       "Calidad (66,7%): estándar AMD 1,5x equilibrado.\n"
                       "Equilibrado (58%): mayor rendimiento.\n"
                       "Rendimiento (50%): estándar AMD 2,0x máximo rendimiento."),
                     T("Active:", "Activo:"), 1920.0 * sx, 1080.0 * sy, ds.x, ds.y);
            int fm = g_settings.fsr1_mode >= 0 && g_settings.fsr1_mode < FSR1_N ? g_settings.fsr1_mode : 0;
            if (opt_choice(T("FSR 1 Mode", "Modo FSR 1"), &fm, es ? fm_es : fm_en, FSR1_N, FSR1_OFF, fmd, false)) {
                g_settings.fsr1_mode = fm;
                settings_save();
            }
        }
        {
            static const char *const sh_en[] = {"Off", "Low", "Default", "High"};
            static const char *const sh_es[] = {"Desactivado", "Bajo", "Predeterminado", "Alto"};
            if (opt_choice(T("Sharpening (RCAS)", "Nitidez (RCAS)"), &g_settings.sharpness, es ? sh_es : sh_en, 4, SHARP_DEFAULT,
                           T("Contrast-adaptive sharpening applied cleanly to the final image.\n\n"
                             "Default: AMD's recommended strength when scaling, off at native resolution.\n"
                             "Low / High: also applies at native resolution.",
                             "Enfoque adaptativo por contraste aplicado de forma limpia a la imagen final.\n\n"
                             "Predeterminado: fuerza recomendada por AMD al reescalar, desactivado en nativo.\n"
                             "Bajo / Alto: también se aplica en resolución nativa.")))
                settings_save();
        }
#endif
    }
    const char *aa[] = {T("Off", "Desactivado"), "SMAA"};
    if (opt_choice(T("Anti-aliasing", "Antialiasing"), &g_settings.antialias, aa, 2, AA_OFF,
                   T("Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges and blends only along them, so textures stay sharp. Most useful at a lower internal resolution.",
                     "Suaviza bordes dentados antes de escalar. SMAA preserva la nitidez de las texturas.")))
        settings_save();
    {
        static const char *const af_en[] = {"Off", "2x", "4x", "8x", "16x"};
        static const char *const af_es[] = {"Desactivado", "2x", "4x", "8x", "16x"};
        static const int afv[] = {0, 2, 4, 8, 16};
        int ai = 0;
        for (int i = 0; i < 5; i++) if (afv[i] == g_settings.anisotropy) ai = i;
        if (opt_choice(T("Anisotropic filtering", "Filtrado anisotrópico"), &ai, es ? af_es : af_en, 5, 0,
                       T("Keeps mipmapped textures sharp at shallow viewing angles (ground, floors, distant surfaces). Off: the game's default. Applied live.",
                         "Mantiene nítidas las texturas vistas en ángulo (suelos, caminos y superficies lejanas). Desactivado: valor del juego. Se aplica al instante."))) {
            g_settings.anisotropy = afv[ai];
            settings_save();
        }
    }
    const char *waits[] = {T("Off", "No"), T("Balanced", "Equilibrado"), T("Full", "Completo")};
    if (opt_choice(T("Wait for shaders", "Esperar shaders"), &g_settings.shader_wait, waits, 3, SHADER_WAIT_BALANCED,
                   T("What happens when something appears whose shaders aren't ready yet.\n\nBalanced: waits a few ms, then draws without them. Full: waits up to 50 ms so nothing pops in. Off: never waits; things can pop in briefly.",
                     "Qué ocurre cuando aparecen objetos cuyos shaders aún no están listos.\n\nEquilibrado: espera unos ms. Completo: espera hasta 50 ms. No: nunca espera (puede haber pop-in).")))
        settings_save();

#ifndef __APPLE__
    opt_section(T("Color & Image", "Color e imagen"));
    {
        static const char *const cp_en[] = {"Original", "Vivid (Deck LCD)", "Warm Somniel", "High Contrast", "Custom"};
        static const char *const cp_es[] = {"Original", "Vívido (Deck LCD)", "Cálido Somniel", "Alto contraste", "Personalizado"};
        int cp = g_settings.color_profile >= 0 && g_settings.color_profile < COLOR_N ? g_settings.color_profile : 0;
        if (opt_choice(T("Color profile", "Perfil de color"), &cp, es ? cp_es : cp_en, COLOR_N, COLOR_ORIGINAL,
                       T("Zero-cost real-time color grading applied directly in the final present pass (0 ms overhead).\n\n"
                         "Vivid (Deck LCD): richer colors on Steam Deck LCD.\n"
                         "Warm Somniel: gentle golden warmth.\n"
                         "High Contrast: deeper shadows and crisper highlights.\n"
                         "Custom: adjust Gamma, Contrast and Saturation below.",
                         "Calibración de color en tiempo real integrada en el paso final de presentación (0 ms de impacto).\n\n"
                         "Vívido (Deck LCD): colores más ricos en Steam Deck LCD.\n"
                         "Cálido Somniel: matiz dorado suave.\n"
                         "Alto contraste: sombras más profundas y mayor fuerza.\n"
                         "Personalizado: ajusta Gamma, Contraste y Saturación abajo."))) {
            if (cp != COLOR_CUSTOM) settings_apply_color_preset(cp);
            else g_settings.color_profile = COLOR_CUSTOM;
            settings_save();
        }
        float gm = g_settings.color_gamma;
        if (opt_slider(T("Gamma / Brightness", "Gamma / Brillo"), &gm, 0.80f, 1.20f, 0.02f, 1.00f, "%.2f",
                       T("Adjusts midtone brightness. Lower values deepen shadows; higher values brighten the image. Changing switches to Custom.",
                         "Ajusta la luminosidad de los medios tonos. Valores bajos profundizan sombras; altos aclaran. Al cambiar pasa a Personalizado."))) {
            g_settings.color_gamma = gm;
            g_settings.color_profile = COLOR_CUSTOM;
            settings_save();
        }
        float ct = g_settings.color_contrast;
        if (opt_slider(T("Contrast", "Contraste"), &ct, 0.80f, 1.30f, 0.02f, 1.00f, "%.2f",
                       T("Adjusts separation between dark and bright tones. Changing switches to Custom.",
                         "Ajusta la separación entre tonos oscuros y claros. Al cambiar pasa a Personalizado."))) {
            g_settings.color_contrast = ct;
            g_settings.color_profile = COLOR_CUSTOM;
            settings_save();
        }
        float sat = g_settings.color_saturation;
        if (opt_slider(T("Saturation", "Saturación"), &sat, 0.70f, 1.50f, 0.05f, 1.00f, "%.2f",
                       T("Adjusts color intensity while preserving luminance. Changing switches to Custom.",
                         "Ajusta la viveza del color preservando la luminancia. Al cambiar pasa a Personalizado."))) {
            g_settings.color_saturation = sat;
            g_settings.color_profile = COLOR_CUSTOM;
            settings_save();
        }
    }
#endif

    opt_end();
}

// Cosmetics: tunic / heart colours, live (runtime/nvn/texpatch.c); never part of a seed
static void tab_cosmetics(void) {
    opt_begin("##cosmetics", ImGui::GetFontSize() / 34);
    opt_section("Colors");
    opt_choice("Tunic color", &g_settings.tunic, g_tunic_colours, N_TUNIC_COLOURS, 0,
               "Link's tunic color. Default: the game's own (or the randomizer seed's).");
    opt_choice("Heart color", &g_settings.hearts, g_heart_colours, N_HEART_COLOURS, 0,
               "The color of the hearts on the HUD.");
    if (opt_action("Random colors", "", "Picks a random tunic and heart color (any other color, Default included).")) {
        g_settings.tunic = (g_settings.tunic + 1 + rand() % (N_TUNIC_COLOURS - 1)) % N_TUNIC_COLOURS;
        g_settings.hearts = (g_settings.hearts + 1 + rand() % (N_HEART_COLOURS - 1)) % N_HEART_COLOURS;
    }
    opt_end();
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section(T("Sound", "Sonido"));
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider(T("Volume", "Volumen"), &pct, 0, 200, 5, 100, "%g%%",
                   T("The game's volume. 100% is the game's own level; above it, louder.",
                     "Volumen del juego. 100% es el nivel original; por encima amplifica.")))
        g_settings.volume = pct / 100.0f;
    opt_toggle(T("Room reverb", "Reverberación"), &g_settings.reverb, true,
               T("The game's room acoustics: the echo in halls, the cathedral and other large spaces.",
                 "Acústica ambiental: eco en salas y espacios amplios."));
    opt_toggle(T("Movie audio", "Audio de vídeos"), &g_settings.movie_audio, true,
               T("Sound in the game's animated cutscenes. Applies the next time a movie starts.",
                 "Sonido en las cinemáticas. Aplica en el próximo vídeo."));
    opt_end();
}

// Quit: exit to desktop or close and rebuild with cheats.txt and the mods (rebuild_rows).
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_REBUILD = 3)
static void rebuild_rows(const char *id, bool in_game);
static void tab_quit(float scale, bool in_game) {
    static bool ask;  // quit to desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = false;
    char d1[240];
    snprintf(d1, sizeof d1, "%s " RT_APP_NAME ".%s",
             T("Closes", "Cierra"),
             in_game ? T("\n\nProgress since your last save is lost.", "\n\nEl progreso sin guardar se perderá.") : "");
    opt_begin("##quit", scale);
    opt_section(T("Quit", "Salir"));
    if (!ask) {
        if (opt_action(T("Quit to Desktop", "Salir al escritorio"), "", d1)) ask = true;
    } else {
        if (opt_action(T("Yes, quit to Desktop", "Sí, salir"), "", d1)) {
            settings_save();
            SDL_Event q = {};
            q.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&q);
            ask = false;
        }
        if (opt_action(T("Cancel", "Cancelar"), "", T("Stays where you are.", "Permanecer en el juego."))) ask = false;
    }
    rebuild_rows("quit", in_game);
    opt_end();
}

// Game: what the game itself is told (its language), extras, Amiibo.
static void tab_game(void) {
    bool es = ui_is_spanish();
    opt_begin("##game", ImGui::GetFontSize() / 34);
    opt_section(T("Interface", "Interfaz"));
    {
        static const char *const ml_names[] = {"Auto", "English", "Español"};
        if (opt_choice(T("Menu language###menu_lang", "Idioma del menú###menu_lang"), &g_settings.menu_language, ml_names, 3, MENU_LANG_AUTO,
                       T("Language of this F1 overlay menu. Auto follows your game / system language. Applied immediately.",
                         "Idioma de este menú F1. Auto sigue el idioma del juego o del sistema. Se aplica al instante."))) {
            settings_save();
            es = ui_is_spanish();
        }
    }
    {
        static const char *const th_en[] = {"Divine Dragon", "Emblem Sapphire", "Crimson Flame", "Somniel Light"};
        static const char *const th_es[] = {"Dragón Divino", "Zafiro Emblema", "Llama Carmesí", "Luz de Somniel"};
        if (opt_choice(T("Interface theme###menu_theme", "Tema de interfaz###menu_theme"), &g_settings.menu_theme, es ? th_es : th_en, THEME_N, THEME_DIVINE,
                       T("Switch between four color palettes inspired by Alear and Fire Emblem Engage. Applied immediately.",
                         "Cambia entre cuatro paletas inspiradas en Alear y Fire Emblem Engage. Se aplica al instante.")))
            settings_save();
    }
    opt_section(T("System", "Sistema"));
    char autol[64];
    snprintf(autol, sizeof autol, "Auto (%s)", settings_language_name());
    const char *names[N_LANGUAGES];
    names[0] = autol;
    for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
    if (opt_choice(T("Language", "Idioma"), &g_settings.language, names, N_LANGUAGES, 0,
                   T("The console language the game is told, which picks its text language (the voice language is in the game's own settings). Restart the game after changing.",
                     "Idioma de texto del juego y de este menú. Reinicia el juego tras cambiar el idioma del juego.")))
        settings_save();
    opt_section("Extras");
    {
        bool vib = g_settings.vibration != VIBRATION_OFF;
        if (opt_toggle(T("Vibration", "Vibración"), &vib, false,
                       T("The controller vibrates with every hit in battle (a softer pulse when it is guarded). The fishing minigame's own vibration plays too.",
                         "El mando vibra con cada golpe en combate y en la pesca."))) {
            g_settings.vibration = vib ? VIBRATION_ON : VIBRATION_OFF;
            settings_save();
        }
        const char *strengths[] = {T("Normal", "Normal"), T("Strong", "Fuerte")};
        int strong = g_settings.vibration_strength > VIBRATION_NORMAL;
        if (!vib) opt_disable_next();
        if (opt_choice(T("Vibration strength", "Intensidad vibración"), &strong, strengths, 2, 0,
                       T("How strong the vibration is.", "Intensidad de la vibración."))) {
            g_settings.vibration_strength = strong ? VIBRATION_STRONG : VIBRATION_NORMAL;
            settings_save();
        }
        if (opt_toggle(T("Somniel outfits everywhere", "Atuendos de Somniel"), &g_settings.somniel_outfits, false,
                       T("The outfit a unit wears in Somniel (Accessories) is also worn in battle, conversations, supports and real-time scenes, not only in Somniel. Engaged units keep their Engage attire. Takes effect from the next battle or scene.",
                         "El atuendo de Somniel también se usa en combate, diálogos y escenas. Efectivo en la próxima escena o batalla.")))
            settings_save();
        if (opt_toggle(T("Smooth Portraits", "Retratos fluidos"), &g_settings.smooth_portraits, false,
                       T("Animates the character portraits of the unit info window at 60 FPS instead of 30, as on the Switch. Uses a little more power.",
                         "Anima los retratos de la ficha de unidad a 60 FPS en lugar de 30.")))
            settings_save();
    }
    opt_section("Amiibo");
    {
        static NfpAmiiboInfo amiibos[NFP_MAX_ENTRIES];
        static uint64_t amiibo_gen = 0;
        NfpUiState ast;
        nfp_ui_snapshot(amiibos, NFP_MAX_ENTRIES, &amiibo_gen, &ast);

        const char *anames[NFP_MAX_ENTRIES + 1];
        anames[0] = T("None", "Ninguno");
        for (int i = 0; i < ast.count; i++) anames[1 + i] = amiibos[i].name;

        char adesc[768];
        if (ast.count == 0) {
            snprintf(adesc, sizeof adesc,
                     T("No valid Amiibo .bin files found.\n\nPlace compatible .bin dumps inside:\n%s/Amiibo/\nthen reopen this menu to pick one.",
                       "No se encontraron archivos Amiibo .bin.\n\nColócalos en:\n%s/Amiibo/\ny vuelve a abrir este menú."),
                     rt_data_root());
        } else if (ast.selected_ui == 0) {
            snprintf(adesc, sizeof adesc,
                     T("Choose a compatible Amiibo .bin from %s/Amiibo/ (%d detected).\n\nSelection resets to None after a completed gazebo scan.",
                       "Elige un Amiibo .bin de %s/Amiibo/ (%d detectados).\n\nSe restablece a Ninguno tras escanear en el cenador."),
                     rt_data_root(), ast.count);
        } else {
            uint16_t char_id = (uint16_t)((ast.active_tag.char_id[0] << 8) | ast.active_tag.char_id[1]);
            const char *state_note = (ast.dev_state == 1 || ast.dev_state == 2 || ast.dev_state == 4)
                ? T("Gazebo active: ready for immediate read.", "Cenador activo: listo para leer.")
                : T("Armed: stays selected until read at the Somniel Amiibo gazebo.", "Listo: se leerá al visitar el cenador Amiibo en Somniel.");
            snprintf(adesc, sizeof adesc,
                     "%s: %s\nCharacter ID: 0x%04X   Numbering ID: 0x%04X\n\n%s",
                     T("File", "Archivo"), ast.active_tag.rel_path, char_id, ast.active_tag.numbering_id, state_note);
        }

        int sel = ast.selected_ui;
        if (opt_dropdown("Amiibo", &sel, anames, 1 + ast.count, 0, adesc)) nfp_ui_select(sel);
    }
    opt_section(T("Folders", "Carpetas"));
    if (opt_action(T("Open saves folder", "Abrir carpeta de partidas"), "",
                   T("Opens the local save folder in your file manager.", "Abre la carpeta local de partidas en el explorador.")))
        open_folder_in_host(host_saves_dir());

    opt_end();
}

// Close and Rebuild, asked first (Quit; and at the end of Cheats / Mods while something there needs it): the game
// closes and the launcher rebuilds the game code with cheats.txt and the mods folder (incremental)
// a button that asks first ("Yes, ..." / Cancel; B / Esc backs out too): true when confirmed
static bool confirm_rows(const char *id, const char *label, const char *yes, const char *desc) {
    static std::string asking;  // the page and button that asked
    if (asking == id && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        asking.clear();
    if (asking != id) {
        if (opt_action(label, "", desc)) asking = id;
        return false;
    }
    bool ok = opt_action(yes, "", desc);
    if (ok || opt_action(T("Cancel", "Cancelar"), "", T("Stays where you are.", "Permanecer en el juego."))) asking.clear();
    return ok;
}

static std::atomic<int> g_pending_reboot{0};  // deferred until after vk_frame_end() and vk_backend_unlock()

extern "C" int menu_take_pending_reboot(void) {
    return g_pending_reboot.exchange(0, std::memory_order_acq_rel);
}

// Restart (Mods, after switching one): the game boots again in place (rt_request_reboot: the window and the menu
// stay), and the mods are read again (runtime/hle/modpatch.c)
static void restart_rows(const char *id, bool in_game) {
    char d[280];
    snprintf(d, sizeof d, "%s%s",
             T("Restarts the game right here (a few seconds) so the mods you switched take effect.",
               "Reinicia el juego en unos segundos para aplicar los cambios de mods."),
             in_game ? T("\n\nProgress since your last save is lost.", "\n\nEl progreso sin guardar se perderá.") : "");
    if (confirm_rows(id, T("Restart", "Reiniciar"), T("Yes, restart", "Sí, reiniciar"), d)) {
        settings_save();
        if (in_game) g_pending_reboot.store(RT_REBOOT_GAME, std::memory_order_release);
        else rt_request_reboot(RT_REBOOT_GAME);
        set_open(false);
    }
}

static void rebuild_rows(const char *id, bool in_game) {
    char d[360];
    snprintf(d, sizeof d, "%s%s",
             T("Closes " RT_APP_NAME " and rebuilds the game code with cheats.txt and the mods folder (only the code they change). Start the game again when it's done.",
               "Cierra " RT_APP_NAME " y recompila el código del juego con cheats.txt y la carpeta mods (solo lo modificado). Inicia el juego de nuevo al terminar."),
             in_game ? T("\n\nProgress since your last save is lost.", "\n\nEl progreso sin guardar se perderá.") : "");
    if (confirm_rows(id, T("Close and Rebuild", "Cerrar y recompilar"), T("Yes, close and rebuild", "Sí, cerrar y recompilar"), d)) {
        settings_save();
        if (in_game) g_pending_reboot.store(RT_REBOOT_REBUILD, std::memory_order_release);
        else rt_request_reboot(RT_REBOOT_REBUILD);
        set_open(false);
    }
}

static bool is_cobalt_entry(const ModPatchInfo &mi) {
    return mi.is_cobalt || mi.is_zip || mi.cobalt > 0;
}

static bool any_mod_needs_restart(void) {
    int nm = modpatch_count();
    bool cobalt_active = cobalt_is_loaded();
    int cobalt_missing = skyline_missing_hooks() + skyline_missing_inline_hooks() + skyline_missing_words();
    bool cobalt_on = false, cobalt_compiled = false;
    for (int i = 0; i < nm; i++) {
        ModPatchInfo mi;
        if (modpatch_info(i, &mi) && mi.is_cobalt) {
            cobalt_on = mi.on;
            cobalt_compiled = mi.missing_plugins == 0;
            bool cobalt_needs_rb = mi.on && (!cobalt_compiled || (cobalt_active && cobalt_missing > 0));
            if (mi.pending && !cobalt_needs_rb) return true;
        }
    }
    for (int i = 0; i < nm; i++) {
        ModPatchInfo mi;
        if (!modpatch_info(i, &mi) || mi.is_cobalt || !mi.pending) continue;
        bool cobalt_entry = is_cobalt_entry(mi);
        if (cobalt_entry && !cobalt_on) continue;
        bool mod_needs_rb = mi.on && (mi.missing_words > 0 || mi.missing_plugins > 0 ||
                                      (mi.status == MODPATCH_NEEDS_REBUILD && !(mi.cobalt && cobalt_compiled)));
        if (!mod_needs_rb) return true;
    }
    return false;
}

static void draw_mod_row(int i, const ModPatchInfo &mi, bool cobalt_active, bool cobalt_compiled, int cobalt_missing,
                         bool dimmed, bool &restart, bool &need_rebuild) {
    bool cobalt_pending = mi.is_cobalt && cobalt_active && cobalt_missing > 0;
    // A Cobalt mod only needs a rebuild if its own code/plugin isn't built in, OR if Cobalt itself isn't built in yet
    // (if Cobalt is already compiled and was just toggled on, only a Restart is needed).
    bool mod_needs_rb = !dimmed && mi.on &&
                        (mi.missing_words > 0 || mi.missing_plugins > 0 ||
                         (mi.status == MODPATCH_NEEDS_REBUILD && !(mi.cobalt && cobalt_compiled)) || cobalt_pending);
    restart |= !dimmed && mi.pending && !mod_needs_rb;
    need_rebuild |= mod_needs_rb;

    std::string d;
    if (dimmed) {
        d = mi.on ? "Inactive: Cobalt mod loader is off. Turn on Cobalt mod loader above and Restart to use this mod."
                  : "Off (and Cobalt mod loader is off).";
    } else if (mi.pending) {
        d = mi.on ? (mod_needs_rb ? "RESTART NEEDED: switched on, but it needs a rebuild first: use Close and Rebuild below."
                                  : "RESTART NEEDED: switched on, it applies once the game restarts (Restart at the top).")
                  : "RESTART NEEDED: switched off, it stays applied until the game restarts (Restart at the top).";
    } else if (cobalt_pending) {
        d = "Cobalt is running, but some hooks or patches from Cobalt or its plugins aren't built in yet. "
            "Use Close and Rebuild below.";
    } else if (mod_needs_rb) {
        if (mi.missing_plugins)
            d = "Not applied: its Cobalt .nro plugin(s) aren't built into the mods library yet. "
                "Use Close and Rebuild below.";
        else if (mi.cobalt && !cobalt_compiled)
            d = "Not applied: Cobalt isn't built yet. Use Close and Rebuild below.";
        else
            d = "Not applied: it changes the game's code, and that isn't built in yet. Use Close and Rebuild below "
                "(only the code it touches is rebuilt).";
    } else if (mi.cobalt && !cobalt_active && cobalt_compiled && mi.on) {
        d = "Ready: will apply after Restart once Cobalt loads.";
    } else if (mi.status == MODPATCH_APPLIED) {
        d = "Applied.";
    } else if (mi.status == MODPATCH_OFF) {
        d = "Off.";
    } else {
        d = mi.cobalt ? "Inactive: Cobalt mod loader is off or not installed."
                      : "Not applied: none of its patches are for this version of the game (2.0.0).";
    }
    char facts[512];
    int k = 0;
    facts[0] = 0;
    if (mi.romfs_files) k += snprintf(facts + k, sizeof facts - k, "\n\n%d game file(s) replaced or added.", mi.romfs_files);
    if (mi.files)
        k += snprintf(facts + k, sizeof facts - k, "%s%d patch file(s): %d byte(s) of game code, %d of game data.",
                      k ? "\n" : "\n\n", mi.files, mi.code_bytes, mi.data_bytes);
    if (mi.ignored) k += snprintf(facts + k, sizeof facts - k, " Patches for other versions are skipped.");
    if (mi.is_zip)
        k += snprintf(facts + k, sizeof facts - k, "%sCobalt .zip mod archive.", k ? "\n" : "\n\n");
    else {
        if (mi.cobalt_patches)
            k += snprintf(facts + k, sizeof facts - k, "%s%d Cobalt XML / text / asset patch(es).",
                          k ? "\n" : "\n\n", mi.cobalt_patches);
        if (mi.cobalt_plugins)
            k += snprintf(facts + k, sizeof facts - k, "%s%d Cobalt plugin(s) (.nro)%s.",
                          k ? "\n" : "\n\n", mi.cobalt_plugins,
                          mi.missing_plugins ? " (not built yet)" : "");
    }
    d += facts;
    bool on = mi.on;
    if (dimmed) {
        opt_disable_next();
        opt_toggle(mi.name, &on, true, d.c_str());
    } else if (mod_needs_rb) {
        d += T("\n\nPress A to switch it off instead.", "\n\nPulsa A para desactivarlo.");
        if (opt_action(mi.name, T("Needs rebuild", "Recompilar"), d.c_str()) && !modpatch_set_on(i, false))
            ImGui::OpenPopup("##modrename");
    } else if (opt_toggle(mi.name, &on, true, d.c_str()) && !modpatch_set_on(i, on))
        ImGui::OpenPopup("##modrename");
    if (!dimmed && mi.pending) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 28 * ImGui::GetFontSize() / 34);
        ImGui::TextColored(THEME_GOLD, "%s", mod_needs_rb ? T("Needs Close and Rebuild", "Requiere Cerrar y recompilar")
                                                          : T("Needs a restart", "Requiere reiniciar"));
    }
}

// Cheats & Mods: cheats.txt (Atmosphere format) + standard mods (RomFS / IPS / pchtxt). Cobalt mods live in the Cobalt tab.
static void tab_cheats_mods(bool in_game) {
    opt_begin("##cheats_mods", ImGui::GetFontSize() / 34);
    char help[1200];
    std::string dir = host_mods_dir();
    snprintf(help, sizeof help,
             T("Cheats (%s/cheats.txt) and standard mods (%s/<mod>/).\n\nCheats: Atmosphere format for Engage 2.0.0. Memory cheats work live; code cheats need Close and Rebuild.\n\nStandard mods: Atmosphere RomFS (romfs/) and code patches (.ips / .pchtxt). Switch a mod here, then Restart. For Cobalt XML/MSBT, .zip mods, and .nro plugins, use the Cobalt tab.",
               "Trucos (%s/cheats.txt) y mods estándar (%s/<mod>/).\n\nTrucos: formato Atmosphere para Engage 2.0.0. Los de memoria aplican en vivo; los de código requieren Cerrar y recompilar.\n\nMods estándar: RomFS (romfs/) y parches (.ips / .pchtxt). Para mods Cobalt (.zip, patches/, .nro) usa la pestaña Cobalt."),
             rt_data_root(), dir.c_str());
    opt_page_desc(help);

    if (any_mod_needs_restart()) {
        opt_section(T("Restart", "Reiniciar"));
        restart_rows("mods-restart", in_game);
    }

    int nc = cheatvm_count(), need_cheats = 0;
    opt_section(T("Cheats", "Trucos"));
    if (nc == 0) opt_action(T("No cheats", "Sin trucos"), "", help);
    for (int i = 0; i < nc; i++) {
        CheatInfo ci;
        if (!cheatvm_info(i, &ci) || ci.master) continue;
        bool on = ci.on;
        std::string d = ci.desc && *ci.desc ? ci.desc : T("From cheats.txt (no description).", "Desde cheats.txt (sin descripción).");
        if (ci.excludes && *ci.excludes) d += std::string(T("\n\nOnly one at a time: turns off ", "\n\nSolo uno a la vez: desactiva ")) + ci.excludes + ".";
        if (ci.unsupported) d += T("\n\nThis cheat uses an unsupported opcode.", "\n\nEste truco usa un opcode no soportado.");
        else if (ci.needs_gen) d += T("\n\nPatches game code: use Close and Rebuild below.", "\n\nParchea código: usa Cerrar y recompilar abajo."), need_cheats++;
        if (ci.unsupported || ci.needs_gen) opt_disable_next();
        if (opt_toggle(ci.name, &on, false, d.c_str())) {
            cheatvm_set(i, on);
            settings_save();
        }
    }

    int nm = modpatch_count(), shown_mods = 0;
    bool restart = false, need_mod_rb = false;
    opt_section("Mods");
    for (int i = 0; i < nm; i++) {
        ModPatchInfo mi;
        if (!modpatch_info(i, &mi) || is_cobalt_entry(mi)) continue;
        shown_mods++;
        draw_mod_row(i, mi, false, false, 0, false, restart, need_mod_rb);
    }
    if (shown_mods == 0) opt_action(T("No standard mods", "Sin mods estándar"), "", help);
    if (ImGui::BeginPopup("##modrename")) {
        ImGui::TextUnformatted(T("Couldn't rename the mod's folder (is another folder already named so?).",
                                 "No se pudo renombrar la carpeta del mod."));
        ImGui::EndPopup();
    }
    (void)restart;
    if (need_cheats || need_mod_rb) {
        opt_section(T("Rebuild", "Recompilar"));
        rebuild_rows("cheats-mods-rebuild", in_game);
    }
    opt_section(T("Folders", "Carpetas"));
    if (opt_action(T("Open mods folder", "Abrir carpeta de mods"), "",
                   T("Opens the mods folder in your file manager.", "Abre la carpeta de mods en el explorador.")))
        open_folder_in_host(dir);
    opt_end();
}

// Cobalt: dedicated tab for the Cobalt loader, XML/MSBT patches, .zip mods, Cobalt Data/ bundles, and .nro plugins.
static void tab_cobalt(bool in_game) {
    opt_begin("##cobalt", ImGui::GetFontSize() / 34);
    cobalt_install_poll();
    char help[1200];
    std::string dir = host_mods_dir();
    snprintf(help, sizeof help,
             T("Manage Cobalt loader, XML/MSBT patches, .zip mods, Data/ bundles, and .nro plugins in %s/.\n\nSwitch a Cobalt mod on or off here, then Restart. Installing Cobalt or new .nro plugins requires Close and Rebuild once.",
               "Gestiona el cargador Cobalt, parches XML/MSBT, mods .zip, paquetes Data/ y plugins .nro en %s/.\n\nActiva o desactiva mods aquí y luego Reinicia. Instalar Cobalt o nuevos .nro requiere Cerrar y recompilar."),
             dir.c_str());
    opt_page_desc(help);

    int nm = modpatch_count();
    bool cobalt_active = cobalt_is_loaded();
    int miss_hooks = skyline_missing_hooks();
    int miss_inline = skyline_missing_inline_hooks();
    int miss_sky_words = skyline_missing_words();
    int cobalt_missing = miss_hooks + miss_inline + miss_sky_words;

    int cobalt_idx = -1;
    ModPatchInfo cmi = {};
    for (int i = 0; i < nm; i++) {
        ModPatchInfo mi;
        if (modpatch_info(i, &mi) && mi.is_cobalt) { cobalt_idx = i; cmi = mi; break; }
    }
    bool cobalt_compiled = cobalt_idx >= 0 && cmi.missing_plugins == 0;
    bool restart = false, need_cobalt_rb = false;

    if (any_mod_needs_restart()) {
        opt_section(T("Restart", "Reiniciar"));
        restart_rows("cobalt-restart", in_game);
    }

    opt_section("Cobalt");
    if (cobalt_idx < 0) {
        opt_action(T("Cobalt mod loader", "Cargador Cobalt"), T("Not installed", "No instalado"),
                   T("Cobalt is not installed in mods/. Use the Install button below or extract a Cobalt release zip into mods/Cobalt/.",
                     "Cobalt no está instalado en mods/. Usa el botón Instalar de abajo o extrae un zip de Cobalt en mods/Cobalt/."));
    } else {
        bool cobalt_needs_rb = cmi.on && (!cobalt_compiled || (cobalt_active && cobalt_missing > 0));
        char cdesc[440];
        if (cobalt_needs_rb) {
            need_cobalt_rb = true;
            if (!cobalt_compiled) {
                snprintf(cdesc, sizeof cdesc, "%s",
                         T("Cobalt isn't built into the mods library yet. Use Close and Rebuild below.\n\nPress A to switch it off instead.",
                           "Cobalt aún no está compilado en la biblioteca de mods. Usa Cerrar y recompilar.\n\nPulsa A para desactivarlo."));
            } else {
                snprintf(cdesc, sizeof cdesc,
                         T("Cobalt is loaded (%d hook(s), %d inline hook(s)), but %d hook(s), %d inline hook(s), and %d word(s) are not built yet. Use Close and Rebuild below.",
                           "Cobalt está cargado (%d hook(s), %d inline), pero faltan %d hook(s), %d inline y %d palabra(s). Usa Cerrar y recompilar."),
                         skyline_hook_count(), skyline_inline_hook_count(), miss_hooks, miss_inline, miss_sky_words);
            }
            if (opt_action(T("Cobalt mod loader", "Cargador Cobalt"), T("Needs rebuild", "Recompilar"), cdesc) && !modpatch_set_on(cobalt_idx, false))
                ImGui::OpenPopup("##modrename");
        } else {
            if (cmi.pending) {
                snprintf(cdesc, sizeof cdesc, "%s",
                         cmi.on ? T("RESTART NEEDED: Cobalt switched on. Use Restart at the top.", "REINICIO NECESARIO: Cobalt activado. Usa Reiniciar arriba.")
                                : T("RESTART NEEDED: Cobalt switched off. Use Restart at the top.", "REINICIO NECESARIO: Cobalt desactivado. Usa Reiniciar arriba."));
                restart = true;
            } else if (cobalt_active) {
                snprintf(cdesc, sizeof cdesc,
                         T("Active (%d hook(s), %d inline hook(s)). Switch off and Restart to disable all Cobalt mods.",
                           "Activo (%d hook(s), %d inline). Desactívalo y Reinicia para apagar todos los mods Cobalt."),
                         skyline_hook_count(), skyline_inline_hook_count());
            } else {
                snprintf(cdesc, sizeof cdesc, "%s",
                         T("Off. All Cobalt mods below are inactive. Switch on and Restart to enable.",
                           "Desactivado. Todos los mods Cobalt están inactivos."));
            }
            bool on = cmi.on;
            for (int j = 0; j < nm; j++) {
                ModPatchInfo companion;
                if (modpatch_info(j, &companion) && modpatch_is_cobalt_companion(&companion))
                    on = on && companion.on;
            }
            if (opt_toggle(T("Cobalt mod loader", "Cargador Cobalt"), &on, true, cdesc)) {
                if (!modpatch_set_on(cobalt_idx, on)) ImGui::OpenPopup("##modrename");
                else modpatch_info(cobalt_idx, &cmi);
            }
            if (cmi.pending) {
                restart = true;
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 28 * ImGui::GetFontSize() / 34);
                ImGui::TextColored(THEME_GOLD, "%s", T("Needs a restart", "Requiere reiniciar"));
            }
        }
    }

    if (g_cobalt_proc != 0) opt_disable_next();
    const char *cbtn_lbl = (cobalt_idx < 0)
        ? T("Install Cobalt", "Instalar Cobalt")
        : T("Check / Update Cobalt", "Comprobar / Actualizar Cobalt");
    if (opt_action(cbtn_lbl, g_cobalt_proc ? T("Working...", "Trabajando...") : "",
                   T("Downloads the latest official Cobalt release from GitHub into mods/Cobalt/. Close and Rebuild afterward if updated.",
                     "Descarga la última versión oficial de Cobalt desde GitHub en mods/Cobalt/. Recompila después si se actualiza.")))
        cobalt_install_start();
    if (!g_cobalt_status_msg.empty()) {
        const ThemePalette &th = theme_current();
        ImVec4 col = g_cobalt_status_err ? th.status_warn : th.status_ok;
        ImGui::PushStyleColor(ImGuiCol_Text, col);
        ImGui::TextWrapped("%s", g_cobalt_status_msg.c_str());
        ImGui::PopStyleColor();
    }

    bool cobalt_dimmed = (cobalt_idx < 0) || !cmi.on;
    int shown_cobalt = 0;
    opt_section(T("Cobalt Mods", "Mods de Cobalt"));
    for (int i = 0; i < nm; i++) {
        ModPatchInfo mi;
        if (!modpatch_info(i, &mi) || !is_cobalt_entry(mi) || mi.is_cobalt ||
            (cobalt_idx >= 0 && modpatch_is_cobalt_companion(&mi))) continue;
        shown_cobalt++;
        draw_mod_row(i, mi, cobalt_active, cobalt_compiled, cobalt_missing, cobalt_dimmed, restart, need_cobalt_rb);
    }
    if (shown_cobalt == 0) opt_action(T("No Cobalt mods", "Sin mods Cobalt"), "", help);
    if (ImGui::BeginPopup("##modrename")) {
        ImGui::TextUnformatted(T("Couldn't rename the mod's folder or archive (is another item already named so?).",
                                 "No se pudo renombrar la carpeta o archivo del mod."));
        ImGui::EndPopup();
    }
    (void)restart;
    if (need_cobalt_rb) {
        opt_section(T("Rebuild", "Recompilar"));
        rebuild_rows("cobalt-rebuild", in_game);
    }
    opt_section(T("Folders", "Carpetas"));
    if (opt_action(T("Open mods folder", "Abrir carpeta de mods"), "",
                   T("Opens the mods folder in your file manager.", "Abre la carpeta de mods en el explorador.")))
        open_folder_in_host(dir);
    opt_end();
}

// At start, for a few seconds: the code mods and cheats that need a rebuild to take effect, by name.
extern "C" int g_nmodules;  // (runtime/loader.c: 0 until the game's modules - and the mods - are loaded)
static double g_notice_t0 = -1;  // (reset by a reboot: menu_reset)
static int g_notice_mods = -1;
static int g_notice_sky_missing = -1;
static std::string g_notice_text;

static void rebuild_notice(ImGuiIO &io, float scale) {
    (void)io;
    if (g_nmodules <= 0) return;
    int sky_miss = skyline_missing_hooks() + skyline_missing_inline_hooks() + skyline_missing_words();
    if (g_notice_t0 < 0) g_notice_t0 = ImGui::GetTime();
    if (g_notice_mods < 0 || sky_miss != g_notice_sky_missing) {
        if (sky_miss > 0 && g_notice_sky_missing == 0) g_notice_t0 = ImGui::GetTime();
        g_notice_sky_missing = sky_miss;
        std::string mods, cheats;
        for (int i = 0, n = modpatch_count(); i < n; i++) {
            ModPatchInfo mi;
            if (modpatch_info(i, &mi) && (mi.status == MODPATCH_NEEDS_REBUILD || (mi.is_cobalt && sky_miss > 0)))
                mods += std::string("\n  ") + mi.name;
        }
        for (int i = 0, n = cheatvm_count(); i < n; i++) {
            CheatInfo ci;
            if (cheatvm_info(i, &ci) && !ci.master && !ci.unsupported && ci.needs_gen) cheats += std::string("\n  ") + ci.name;
        }
        g_notice_text.clear();
        if (!mods.empty()) g_notice_text += "Mods that need a rebuild:" + mods;
        if (!cheats.empty()) g_notice_text += (g_notice_text.empty() ? "" : "\n") + std::string("Cheats that need a rebuild:") + cheats;
        g_notice_mods = 1;
    }
    if (ImGui::GetTime() - g_notice_t0 > 20) return;
    if (g_notice_text.empty()) return;
    ImGui::SetNextWindowPos(ImVec2(12 * scale, 12 * scale));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##rebuild_notice", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                               ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::SetWindowFontScale(0.7f);
    ImGui::TextColored(THEME_GOLD, "%s", g_notice_text.c_str());
    ImGui::End();
}

static void tab_about(void) {
    float fs = ImGui::GetFontSize(), sc = fs / 34;
    ImGui::BeginChild("##mousebox", ImVec2(0, fs * 15.0f + 58 * sc), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    opt_begin("##mouse", sc);
    opt_section(T("Mouse", "Ratón"));
    const char *mcam[] = {T("Off", "No"), T("Hold right button", "Mantener botón der."), T("Always", "Siempre")};
    opt_choice(T("Mouse camera", "Cámara con ratón"), &g_settings.mouse_cam, mcam, 3, MOUSE_CAM_HOLD,
               T("Turn the camera with the mouse. Hold right button: while held. Always: cursor hidden and mouse always turns the camera.",
                 "Gira la cámara con el ratón. Mantener botón der.: mientras se mantiene. Siempre: oculta el cursor y gira siempre."));
    opt_slider(T("Mouse sensitivity", "Sensibilidad ratón"), &g_settings.mouse_sens, 0.25f, 4.0f, 0.25f, 1.0f, "%gx",
               T("How fast the mouse turns the camera.", "Velocidad de giro de la cámara con el ratón."));
    opt_toggle(T("Invert mouse up / down", "Invertir ratón vertical"), &g_settings.mouse_invert, false,
               T("Moving the mouse up tilts the camera the other way.", "Invierte el eje vertical del ratón."));
    opt_section(T("Controller", "Mando"));
    const char *presets[] = {"Nintendo", "Xbox", T("Custom", "Personalizado")};
    int cur_preset = bind_face_preset();
    int sel_preset = cur_preset;
    if (opt_choice(T("Face button layout", "Distribución botones"), &sel_preset, presets, 3, BIND_FACE_NINTENDO,
                   T("Quickly switch A/B/X/Y between Nintendo (east=A, south=B) and Xbox (south=A, east=B) positions. Editing individual bindings switches to Custom.",
                     "Cambia rápido A/B/X/Y entre Nintendo (derecho=A, inferior=B) y Xbox (inferior=A, derecho=B)."))) {
        if (sel_preset == BIND_FACE_NINTENDO || sel_preset == BIND_FACE_XBOX) {
            bind_apply_face_preset(sel_preset);
            settings_save();
        }
    }
    const char *prompts[] = {T("Auto", "Auto"), "Nintendo", "Xbox", "PlayStation"};
    if (opt_choice(T("Button prompts", "Iconos de botones"), &g_settings.prompts, prompts, 4, PROMPTS_AUTO,
                   T("Which button icons are shown inside the game.", "Qué iconos de botones muestra el juego.")))
        settings_save();
    opt_toggle(T("Back + Start opens this menu", "Back + Start abre menú"), &g_settings.pad_menu_combo, true,
               T("Holding Back and Start (Minus and Plus) opens and closes this menu (disabled while L or R is held for soft reset).",
                 "Mantener Back y Start abre y cierra este menú (no actúa si pulsas L o R)."));
    opt_end();
    ImGui::EndChild();
    header(T("Controls", "Controles"));
    controls_bindings_draw(ImGui::GetFontSize() / 34);
    ImGui::Spacing();
    header(T("Menu & Version", "Menú y versión"));
    ImGui::TextUnformatted(T("Open / close this menu:  F1, Esc, Home / Guide, or Back + Start",
                             "Abrir / cerrar menú:  F1, Esc, Home / Guide, o Back + Start"));
    ImGui::TextUnformatted(T("Switch tabs:  L / R  (Q / E)        Back:  B  (Esc)        Fullscreen:  F11 / Alt+Enter",
                             "Cambiar pestaña:  L / R  (Q / E)        Volver:  B  (Esc)        Pantalla completa:  F11 / Alt+Enter"));
    ImGui::Spacing();
    ImGui::TextColored(THEME_GOLD, RT_APP_NAME " " ENGAGE_VERSION);
    char utag[64], uurl[256];
    if (rt_update_available(utag, sizeof utag, uurl, sizeof uurl)) {
        ImGui::SameLine();
        char ubtn[128];
        snprintf(ubtn, sizeof ubtn, T("Update available: %s ->", "Actualización disponible: %s ->"), utag);
        if (ImGui::SmallButton(ubtn)) SDL_OpenURL(uurl);
    }
}

extern "C" bool inventory_overlay_wanted(void);
extern "C" bool tracker_overlay_wanted(void);
extern "C" void tracker_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool chaos_overlay_wanted(void);
extern "C" void chaos_overlay_draw(ImVec2 display, ImFont *font);
extern "C" void inventory_overlay_draw(ImVec2 display, ImFont *font);

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_notice_t0 = -1, g_notice_mods = -1, g_notice_sky_missing = -1;
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(THEME_GOLD, "Enter your name");
    ImGui::PopFont();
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
// false: nothing of the game is loaded yet - the tabs that need it are greyed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    rt_update_check_start();
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[12];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {T("Game Files", "Archivos"), -1, true};
    const char *names[] = {T("Video", "Vídeo"), "Audio", "Save Editor", "Randomizer", "Warp",
                           T("Cheats & Mods", "Trucos/Mods"), T("Game", "Juego"), "Cosmetics",
                           T("Controls", "Controles"), T("Quit", "Salir"), "Cobalt", T("Cloud Save", "Nube")};
    // Controls, Video, Audio, Game, Cheats & Mods, Cobalt, Quit (ids stay: test hooks). Link's Awakening's pages - Save
    // Editor, Randomizer, Warp, Cosmetics - aren't shown: they read and patch that game's memory.
    static const int order[] = {8, 0, 1, 6, 5, 10, 11, 9};
    for (int i : order)  // (Quit: in game only - the start screen has its own QUIT, and an eleventh tab cut names short)
        if (i != 9 || !prelaunch) tabs[ntabs++] = {names[i], i, in_game || (i != 2 && i != 4)};
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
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
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[80];
            snprintf(lbl, sizeof lbl, prelaunch ? " %s ###tab_%d" : "  %s  ###tab_%d", t.name, t.id);
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a gold bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colours go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {
                ImGui::PushStyleColor(ImGuiCol_Tab, THEME_HOVER);
                ImGui::PushStyleColor(ImGuiCol_TabHovered, THEME_HOVER);
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = 8;  // (no Prelaunch in game: Controls, the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            ImGui::PopStyleColor(lit ? 3 : 1);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            if (lit) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 3.0f * scale > 2.0f ? 3.0f * scale : 2.0f;
                ImDrawList *dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(ImVec2(a.x + 2, b.y - h), ImVec2(b.x - 2, b.y), THEME_GOLD_BRIGHT_U32);
                theme_diamond(dl, ImVec2((a.x + b.x) * 0.5f, b.y - h * 0.5f), 3.6f * scale, THEME_GOLD_BRIGHT_U32);
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                g_tab = t.id;
                ImGui::Spacing();
                ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None,  // (the rest of the window: no hint line)
                                  ImGuiWindowFlags_NavFlattened);
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls, Warp): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8 || t.id == 4)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls, Warp): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8 || t.id == 4)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_display(); break;
                case 1: tab_audio(); break;
                case 2:
                    if (game_in_play()) save_editor_draw(scale);
                    else ImGui::TextDisabled("Load a save file and get into the game to edit it.");
                    break;
                case 3: rando_tab_draw(scale); break;
                case 4: if (warp_tab_draw(scale)) set_open(false); break;
                case 5: tab_cheats_mods(in_game); break;
                case 10: tab_cobalt(in_game); break;
                case 11: {
                    opt_begin("##cloud-save", ImGui::GetFontSize() / 34);
                    char status[512], activity[256];
                    cloud_save_status(status, sizeof status);
                    opt_page_desc(status);
                    bool available = cloud_save_available();
                    bool connected = cloud_save_connected();
                    bool conflict = cloud_save_has_conflict();
                    int busy_kind = cloud_save_busy_kind();
                    bool busy = busy_kind != 0;
                    if (available)
                        ImGui::TextUnformatted(connected ? T("OneDrive: Connected", "OneDrive: Conectado")
                                                         : T("OneDrive: Not connected", "OneDrive: No conectado"));
                    if (busy) {
                        cloud_save_activity(activity, sizeof activity);
                        static const char *const dots[] = {"", ".", "..", "..."};
                        const char *suffix = dots[(SDL_GetTicks() / 350) % 4];
                        ImGui::PushStyleColor(ImGuiCol_Text, THEME_GOLD);
                        ImGui::TextWrapped("%s%s", activity, suffix);
                        ImGui::PopStyleColor();
                    } else {
                        const ThemePalette &th = theme_current();
                        ImVec4 color = (conflict || cloud_save_last_error())
                            ? th.status_warn
                            : (connected && cloud_save_enabled())
                                ? th.status_ok
                                : THEME_TEXT;
                        ImGui::PushStyleColor(ImGuiCol_Text, color);
                        ImGui::TextWrapped("%s", status);
                        ImGui::PopStyleColor();
                    }
                    bool on = cloud_save_enabled();
                    if (!available || busy) opt_disable_next();
                    if (opt_toggle(T("Cloud Save", "Guardado en la nube"), &on, false,
                                   T("Synchronize committed Engage saves through your personal OneDrive.",
                                     "Sincroniza tus partidas guardadas mediante tu OneDrive personal.")))
                        cloud_save_enable(on);
                    if (cloud_save_enabled()) {
                        if (!connected) {
                            if (busy) opt_disable_next();
                            if (opt_action(T("Connect OneDrive", "Conectar OneDrive"), busy_kind == 1 ? T("Waiting...", "Esperando...") : "",
                                           T("Open Microsoft sign-in in your browser (use Desktop Mode on Steam Deck).",
                                             "Abre el inicio de sesión de Microsoft en tu navegador.")) &&
                                !busy)
                                cloud_save_connect();
                        }
                        if (!connected || busy) opt_disable_next();
                        if (opt_action(T("Sync now", "Sincronizar ahora"), busy_kind == 2 ? T("Syncing...", "Sincronizando...") : "",
                                       T("Upload pending saves or check for a newer cloud save.",
                                         "Sube partidas pendientes o busca una versión más reciente en la nube.")) &&
                            connected && !busy)
                            cloud_save_sync_now();
                        if (conflict) {
                            if (busy) opt_disable_next();
                            if (opt_action(T("Keep this device's save", "Usar partida local"), busy_kind == 4 ? T("Uploading...", "Subiendo...") : "",
                                           T("Make this device's local saves the active cloud version.",
                                             "Convierte las partidas locales en la versión activa en la nube.")) &&
                                !busy)
                                ImGui::OpenPopup("Keep this device's save?");
                            if (ImGui::BeginPopupModal("Keep this device's save?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                                ImGui::TextUnformatted(T("Upload this device's saves as the new cloud version?",
                                                         "¿Subir las partidas de este dispositivo como nueva versión en la nube?"));
                                if (ImGui::Button(T("Keep local save", "Mantener local"))) {
                                    cloud_save_resolve_local();
                                    ImGui::CloseCurrentPopup();
                                }
                                ImGui::SameLine();
                                if (ImGui::Button(T("Cancel", "Cancelar"))) ImGui::CloseCurrentPopup();
                                ImGui::EndPopup();
                            }
                            if (busy) opt_disable_next();
                            if (opt_action(T("Use cloud save", "Usar partida de la nube"), "",
                                           T("Download OneDrive's save on restart after backing up local saves.",
                                             "Descarga la partida de OneDrive al reiniciar tras respaldar la local.")) &&
                                !busy)
                                ImGui::OpenPopup("Use cloud save?");
                            if (ImGui::BeginPopupModal("Use cloud save?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                                ImGui::TextUnformatted(T("The game will restart and apply the cloud save. Your current local save will be backed up first.",
                                                         "El juego se reiniciará para aplicar la partida de la nube. Se respaldará tu partida local."));
                                if (ImGui::Button(T("Use cloud and restart", "Usar nube y reiniciar"))) {
                                    if (cloud_save_request_resolve_cloud()) {
                                        g_pending_reboot.store(RT_REBOOT_GAME, std::memory_order_release);
                                        set_open(false);
                                    }
                                    ImGui::CloseCurrentPopup();
                                }
                                ImGui::SameLine();
                                if (ImGui::Button(T("Cancel", "Cancelar"))) ImGui::CloseCurrentPopup();
                                ImGui::EndPopup();
                            }
                        }

                        if (getenv("ENGAGE_CLOUD_MODS") == NULL || strcmp(getenv("ENGAGE_CLOUD_MODS"), "0") != 0) {
                            opt_section(T("Mods & Cheats", "Mods y Trucos"));
                            bool mods_ready = cloud_save_mods_available();
                            if (!mods_ready || busy) opt_disable_next();
                            if (opt_action(T("Sync mods & cheats", "Sincronizar mods y trucos"), busy_kind == 5 ? T("Syncing...", "Sincronizando...") : "",
                                           T("Compare OneDrive and local mods/ + cheats.txt: upload missing items to OneDrive and download missing items locally.",
                                             "Compara OneDrive y mods/ + cheats.txt locales: sube lo que falte y descarga lo que no esté localmente.")) &&
                                mods_ready && !busy)
                                cloud_save_sync_mods_now();
                            char mods_status[512];
                            cloud_save_mods_status(mods_status, sizeof mods_status);
                            if (mods_status[0]) {
                                const ThemePalette &th = theme_current();
                                ImVec4 mcolor = cloud_save_mods_last_error() ? th.status_warn : th.status_ok;
                                ImGui::PushStyleColor(ImGuiCol_Text, mcolor);
                                ImGui::TextWrapped("%s", mods_status);
                                ImGui::PopStyleColor();
                            }
                        }
                    }
                    if (connected) {
                        if (busy) opt_disable_next();
                        if (opt_action(T("Disconnect OneDrive", "Desconectar OneDrive"), busy_kind == 3 ? T("Disconnecting...", "Desconectando...") : "",
                                       T("Unlink this device from OneDrive. Local and cloud saves are kept.",
                                         "Desvincula este dispositivo de OneDrive. Las partidas se conservan.")) &&
                            !busy)
                            ImGui::OpenPopup("Disconnect OneDrive?");
                        if (ImGui::BeginPopupModal("Disconnect OneDrive?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                            ImGui::TextUnformatted(T("Remove the OneDrive link from this device? Your local and cloud saves are kept.",
                                                     "¿Desvincular OneDrive de este dispositivo? Tus partidas se conservan."));
                            if (ImGui::Button(T("Disconnect", "Desconectar"))) {
                                cloud_save_disconnect();
                                ImGui::CloseCurrentPopup();
                            }
                            ImGui::SameLine();
                            if (ImGui::Button(T("Cancel", "Cancelar"))) ImGui::CloseCurrentPopup();
                            ImGui::EndPopup();
                        }
                    }
                    if (!available || busy) opt_disable_next();
                    if (opt_action(T("Restore latest backup", "Restaurar último respaldo"), "",
                                   T("Restore the latest local Cloud Save backup on restart.",
                                     "Restaura el último respaldo local al reiniciar.")) &&
                        !busy)
                        ImGui::OpenPopup("Restore Cloud Save backup?");
                    if (ImGui::BeginPopupModal("Restore Cloud Save backup?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                        ImGui::TextUnformatted(T("The game will restart. Save any current progress first.",
                                                 "El juego se reiniciará. Guarda cualquier progreso actual."));
                        if (ImGui::Button(T("Restore and restart", "Restaurar y reiniciar"))) {
                            if (cloud_save_request_restore()) {
                                g_pending_reboot.store(RT_REBOOT_GAME, std::memory_order_release);
                                set_open(false);
                            }
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::SameLine();
                        if (ImGui::Button(T("Cancel", "Cancelar"))) ImGui::CloseCurrentPopup();
                        ImGui::EndPopup();
                    }
                    opt_section(T("Folders", "Carpetas"));
                    if (opt_action(T("Open saves folder", "Abrir carpeta de partidas"), "",
                                   T("Opens the local save folder in your file manager.",
                                     "Abre la carpeta local de partidas en el explorador.")))
                        open_folder_in_host(host_saves_dir());
                    opt_end();
                    break;
                }
                case 6: tab_game(); break;
                case 7: tab_cosmetics(); break;
                case 8: tab_about(); break;
                case 9: tab_quit(scale, in_game); break;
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
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    if (ImGui::GetStyle().WindowBorderHoverPadding < 1.0f) ImGui::GetStyle().WindowBorderHoverPadding = 1.0f;
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load();
    bool inv = !open && inventory_overlay_wanted();
    bool trk = !open && tracker_overlay_wanted();
    bool chaos = !open && chaos_overlay_wanted();
    bool kbd = g_kbd.load() == 1;
    if (!open && !kbd && !g_settings.show_fps && !inv && !trk && !chaos) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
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

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding/theme follow output size and active Alear theme
    static float style_scale = -1;
    static int style_theme = -1;
    if (style_theme != g_settings.menu_theme || fabsf(style_scale - scale) > 0.01f) {
        style_init();
        ImGui::GetStyle().ScaleAllSizes(scale);
        if (ImGui::GetStyle().WindowBorderHoverPadding < 1.0f) ImGui::GetStyle().WindowBorderHoverPadding = 1.0f;
        style_scale = scale;
        style_theme = g_settings.menu_theme;
    }
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

    if (g_settings.show_fps) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(0.5f);
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::Text("%.0f fps", io.Framerate);
        ImGui::End();
    }

    rebuild_notice(io, scale);
    if (trk) tracker_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (chaos) chaos_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (inv) {
        inventory_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    }

    static float open_anim = 0.0f;
    if (open) open_anim = fminf(1.0f, open_anim + io.DeltaTime / 0.14f);
    else open_anim = 0.0f;

    if (open) {
        const ThemePalette &th = theme_current();
        float ea = open_anim * open_anim * (3.0f - 2.0f * open_anim);
        ImU32 bg_dim = (th.backdrop_u32 & 0x00FFFFFFu) | ((ImU32)((float)((th.backdrop_u32 >> 24) & 0xFF) * ea) << 24);
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, bg_dim);
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;  // (all the height: a slim margin)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ea);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        theme_trim(scale);
        ImFont *keep_big = g_font_big;
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        ImGui::PushFont(g_font_big);
        ImGui::TextColored(THEME_GOLD, "%s", T("Settings", "Ajustes"));
        ImGui::PopFont();
        {
            float bx = 38 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = hot ? (th.is_light ? th.text_u32 : th.gold_bright_u32) : th.text_dim_u32;
            float m = bx * 0.3f, t = (hot ? 2.6f : 1.9f) * scale * 1.4f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) {
                dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), th.accent_soft_u32, 4 * scale);
                dl->AddRect(p, ImVec2(p.x + bx, p.y + bx), th.gold_u32, 4 * scale, 0, 1.5f * scale);
            }
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }
        {
            ImVec2 rp = ImGui::GetCursorScreenPos();
            theme_ornament_rule(ImVec2(rp.x, rp.y - 2 * scale), ImGui::GetContentRegionAvail().x, scale);
            ImGui::Dummy(ImVec2(0, 6 * scale));
        }

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
        tabs_body(scale, true, NULL);
        if (!any_popup && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        ImGui::PopStyleVar();
        osk_draw(g_font_big, scale);
    }

    if (kbd) keyboard_draw(io, scale);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
    g_want_text_input = open && ui_text_busy() && !osk_is_open();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd,  // inside the window image's rendering
                                    (VkPipeline)(uintptr_t)vk_imgui_pipeline());
#endif
}
