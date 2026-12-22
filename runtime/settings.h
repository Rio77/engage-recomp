// User settings (larecomp.ini next to the executable's working directory), edited from the in-game menu.
#pragma once
#include <stdbool.h>

enum { ASPECT_UNLOCKED = 0, ASPECT_ORIGINAL = 1 };
enum { RES_MATCH = 0, /* 1..8 = 1x..8x */ RES_DYNAMIC = 9, RES_Q75 = 10, RES_Q25 = 11, RES_Q50 = 12, RES_900 = 13 };
// (11 was 67% of the display: larecomp.ini "67%" now loads as RES_Q75)
enum { UPSCALE_BILINEAR = 0, UPSCALE_METALFX = 1 /* macOS */, UPSCALE_FSR1 = 2 /* Windows/Linux: AMD FSR 1 */,
       UPSCALE_INTEGER = 7 };
enum { FSR1_OFF = 0, FSR1_ULTRA_QUALITY = 1 /* 75% */, FSR1_QUALITY = 2 /* 66.7% */,
       FSR1_BALANCED = 3 /* 58% */, FSR1_PERFORMANCE = 4 /* 50% */, FSR1_N = 5 };
static inline double fsr1_mode_scale(int m) {
    static const double s[FSR1_N] = {1.0, 0.75, 2.0 / 3.0, 0.58, 0.50};
    return s[m >= 0 && m < FSR1_N ? m : FSR1_OFF];
}
enum { SHARP_OFF = 0, SHARP_LOW = 1, SHARP_DEFAULT = 2, SHARP_HIGH = 3 };
enum { COLOR_ORIGINAL = 0, COLOR_VIVID = 1, COLOR_WARM = 2, COLOR_CONTRAST = 3, COLOR_CUSTOM = 4, COLOR_N = 5 };
enum { MENU_LANG_AUTO = 0, MENU_LANG_EN = 1, MENU_LANG_ES = 2 };
enum { THEME_DIVINE = 0, THEME_SAPPHIRE = 1, THEME_CRIMSON = 2, THEME_SOMNIEL_LIGHT = 3, THEME_N = 4 };
#ifdef __APPLE__
#define UPSCALE_SHARP UPSCALE_METALFX  // each OS's non-bilinear upscaler (the default)
#else
#define UPSCALE_SHARP UPSCALE_FSR1
#endif
enum { AA_OFF = 0, AA_SMAA = 1 };
// Draws whose shaders are still being built: skipped (OFF: pop-in), or waited for up to 4 ms a frame (BALANCED) or
// up to 50 ms a frame (FULL): runtime/nvn/vulkan/exec.c wait_built
enum { SHADER_WAIT_OFF = 0, SHADER_WAIT_BALANCED = 1, SHADER_WAIT_FULL = 2 };
enum { MOUSE_CAM_OFF = 0, MOUSE_CAM_HOLD = 1, MOUSE_CAM_ALWAYS = 2 };  // mouse_cam (runtime/hle/input.c)
enum { PROMPTS_AUTO = 0, PROMPTS_NINTENDO = 1, PROMPTS_XBOX = 2, PROMPTS_PLAYSTATION = 3 };
enum { VIBRATION_OFF = 0, VIBRATION_ON = 1 };  // vibration (runtime/hle/rumble.c)
enum { VIBRATION_NORMAL = 150, VIBRATION_STRONG = 200 };  // vibration_strength (percent)
enum { CHAOS_LETTERS_OFF = 0, CHAOS_LETTERS_EXPLORED = 1, CHAOS_LETTERS_MAP = 2 /* explored, all with the Map */ };
// System language served to the game (runtime/services/am.c GetDesiredLanguage, services/hid_set.c GetLanguageCode):
// the game picks its text language from it, as it would from the Switch's own system setting. LANG_AUTO follows the
// host locale ($LC_ALL / $LC_MESSAGES / $LANG); the rest are the codes of the languages the game has text for.
enum { LANG_AUTO = 0, N_LANGUAGES = 12 };
extern const char *const g_language_codes[N_LANGUAGES];  // what the game is told: "ja", "en-US", "es", ...
extern const char *const g_language_names[N_LANGUAGES];  // for the menu ("Auto", "Japanese", ..., "Spanish")

typedef struct {
    int aspect;          // ASPECT_*: unlocked = fill the window (wider/taller views), original = 16:9 with bars
    bool fullscreen;
    int res_mode;        // RES_MATCH, 1..4 (N x the Switch's 1080p), RES_DYNAMIC, RES_Q75/50/25 (share of the display)
    int upscaler;        // UPSCALE_*: how a lower internal resolution reaches the window (MetalFX: macOS, FSR 1: Windows/Linux)
    int fsr1_mode;       // FSR1_*: Off (Native), Ultra Quality (75%), Quality (66.7%), Balanced (58%), Performance (50%)
    int sharpness;       // SHARP_*: RCAS sharpening strength
    int color_profile;   // COLOR_*: Original, Vivid, Warm Somniel, High Contrast, Custom
    float color_gamma;   // 0.80 .. 1.20 (1.00 = neutral)
    float color_contrast;// 0.80 .. 1.30 (1.00 = neutral)
    float color_saturation; // 0.70 .. 1.50 (1.00 = neutral)
    int anisotropy;      // 0 = Off (game's own), or 2 / 4 / 8 / 16x anisotropic filtering override on mipmapped color textures
    int menu_language;   // MENU_LANG_*: Auto, English, Spanish
    int menu_theme;      // THEME_*: Divine Dragon, Emblem Sapphire, Crimson Flame, Somniel Light
    int antialias;       // AA_*: anti-aliasing of the game image before it is scaled to the window
    int shader_wait;     // SHADER_WAIT_*: draws wait for shaders still building (no pop-in) or are skipped
    float volume;        // master volume, 1 = 100%
    bool reverb;         // room reverb effect
    bool movie_audio;
    bool show_fps;
    int engage_fps;      // Frame rate selected live from the in-game Display menu
    bool dpad_move;      // the d-pad (and arrow keys) move Link like the stick
    int mouse_cam;       // MOUSE_CAM_*: the mouse turns the camera (the right stick): off, while the right button is
                         // held, or always (cursor hidden; left / right click = A / B)
    float mouse_sens;    // mouse camera speed, 1 = default
    bool mouse_invert;   // mouse camera: up and down swapped
    bool pad_menu_combo; // the controller's Back + Start opens the menu (Controls tab); Home / Guide always does
    bool move_360;       // analog movement in any direction (the game snaps the stick to 8): runtime/hle/qol.c
    bool blur_removal;   // no tilt-shift blur at the top / bottom of the screen
    bool hide_hero_icon; // no Hero Mode icon on the HUD
    bool mirror_mode;    // the world mirrored left to right (Gameplay tab): renderers + runtime/hle/input.c
    int language;        // LANG_AUTO or an index into g_language_codes: the game's text language
    int prompts;         // PROMPTS_*: button glyphs (auto = follow the controller SDL reports): runtime/nvn/texpatch.c
    bool inv_keys;       // randomizer: show every dungeon's keys on the pause menu's Items page
    bool tracker;        // randomizer: check tracker on the pause menu's Map page
    int chaos_letters;   // CHAOS_LETTERS_*: room-shuffle doorway letters on the dungeon map
    bool aspect_asked;   // the start screen's one-time "authentic 16:9 or unlocked?" question was answered
    bool menu_tip_seen;  // the start screen's one-time "how to open the menu" note was shown (first PLAY ever)
    // cheats (runtime/ui/cheats.mm), applied every frame while a save is loaded
    bool cheat_hearts;   // health kept full
    bool cheat_ammo;     // bombs / arrows / magic powder kept full (for the bags Link owns)
    bool cheat_rupees;   // rupees kept at 999
    bool cheat_hookshot; // hookshot latches onto any surface (Gameplay tab; runtime/hle/hookshot.c; seeds made with it: always)
    bool no_buff_drops;  // no Guardian Acorns / Pieces of Power (Gameplay tab; runtime/hle/qol.c; seeds made with it: always)
    // difficulty (runtime/ui/difficulty.mm)
    float diff_damage;   // damage taken multiplier (1 = normal)
    bool diff_ohko;      // any hit kills
    bool diff_hero;      // Hero Mode flag forced on in the loaded save (2x damage, no recovery hearts)
    // cosmetics (runtime/ui/cosmetics.mm; applied live by runtime/nvn/texpatch.c), never part of a seed
    int tunic;           // index into g_tunic_colours (0 = Default: the game's / the seed's own)
    int hearts;          // index into g_heart_colours (0 = Default red)
    // Engage extras (Game tab): runtime/hle/rumble.c, the generator's outfit patch (tools/patches.py)
    int vibration;           // VIBRATION_*: combat hits (and the fishing minigame's own vibration)
    int vibration_strength;  // VIBRATION_NORMAL or VIBRATION_STRONG (percent of the base amplitudes)
    bool somniel_outfits;    // the outfit worn in Somniel also in combat, conversations and real-time scenes
    bool smooth_portraits;   // unit info portraits at 60 FPS too (off: 30, as on the Switch; hle/model_halfrate.c)
    char rando_seed[128];  // active randomizer seed (rando/<name>/), empty = vanilla
} Settings;

enum { N_TUNIC_COLOURS = 13, N_HEART_COLOURS = 9 };
extern const char *const g_tunic_colours[N_TUNIC_COLOURS];
extern const char *const g_heart_colours[N_HEART_COLOURS];

extern Settings g_settings;

void settings_load(void);
void settings_save(void);
// The language code to serve the game ("es", "en-US", ...): the setting, or the host locale for LANG_AUTO
const char *settings_language(void);
// That code's name for the menu ("Spanish")
const char *settings_language_name(void);
// Menu UI language helper: true when Spanish should be shown in F1 menu.
bool settings_menu_is_es(void);
// Active color calibration parameters for present.frag: {gamma, contrast, saturation, warmth}.
void settings_color_params(float out[4]);
void settings_apply_color_preset(int profile);
