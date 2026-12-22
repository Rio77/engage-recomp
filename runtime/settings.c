#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "engage_timing.h"
#include "input_bind.h"
#include "paths.h"
#include "hle/cheatvm.h"

#define SETTINGS_FILE settings_file()

// LARECOMP_SETTINGS=<path>: another settings file (test runs never touch the player's fe3hrecomp.ini). LAS's
// larecomp.ini is moved over the first time.
static const char *settings_file(void) {
    const char *e = getenv("LARECOMP_SETTINGS");
    if (e && *e) return e;
    static bool moved;
    if (!moved) {
        moved = true;
        FILE *f = fopen("fe3hrecomp.ini", "r");
        if (f) fclose(f);
        else if (rename("larecomp.ini", "fe3hrecomp.ini") == 0) LOG("[settings] larecomp.ini is now fe3hrecomp.ini\n");
    }
    return "fe3hrecomp.ini";
}

Settings g_settings = {
    .aspect = ASPECT_UNLOCKED,
    .fullscreen = false,
    .volume = 1.0f,
    .reverb = true,
    .shader_wait = SHADER_WAIT_BALANCED,
    .mouse_cam = MOUSE_CAM_HOLD,
    .mouse_sens = 1.0f,
    .movie_audio = true,
    .show_fps = false,
    .engage_fps = 60,
    .vibration_strength = VIBRATION_NORMAL,
    .pad_menu_combo = true,
    .inv_keys = true,
    .tracker = true,
    .chaos_letters = CHAOS_LETTERS_MAP,
    .diff_damage = 1.0f,
    .upscaler = UPSCALE_SHARP,  // (MetalFX on macOS, AMD FSR 1 on Linux/Windows)
    .fsr1_mode = FSR1_OFF,
    .sharpness = SHARP_DEFAULT,
    .color_profile = COLOR_ORIGINAL,
    .color_gamma = 1.0f,
    .color_contrast = 1.0f,
    .color_saturation = 1.0f,
    .anisotropy = 0,
    .menu_language = MENU_LANG_AUTO,
    .menu_theme = THEME_DIVINE,
};

// The game's own text languages: its RomFS carries these per region (regionUS/USen|USes|USfr, regionEU/EUen|EUes|...,
// regionJP/JPja, regionKR/KRkr, regionTW/TWch, regionCN/CNch), and the game picks one from the system language it
// reads back (runtime/services/am.c), exactly as it does on the console. Codes as the Switch reports them.
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "es", "fr", "de", "it", "nl", "ru", "ko",
                                                   "zh-CN", "zh-TW"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English", "Spanish", "French", "German",
                                                   "Italian", "Dutch", "Russian", "Korean", "Chinese (Simplified)",
                                                   "Chinese (Traditional)"};

// LANG_AUTO: the host's own language (LANG=es_ES.UTF-8 -> es), en-US when it is none of the game's. Linux only:
// macOS / Windows apps get no locale variables from the system, so Auto is English there (pick one in settings).
static const char *host_language(void) {
#ifndef __linux__
    return "en-US";
#endif
    const char *e = getenv("LC_ALL");
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
    if (!e || !*e || !strcmp(e, "C") || !strcmp(e, "POSIX")) return "en-US";
    char l[8] = {0};
    size_t n = 0;
    for (const char *p = e; *p && *p != '.' && *p != '@' && *p != '_' && n < sizeof l - 1; p++) l[n++] = *p;
    static const struct { const char *loc, *code; } map[] = {{"ja", "ja"}, {"ko", "ko"}, {"ru", "ru"}, {"nl", "nl"},
                                                             {"de", "de"}, {"it", "it"}, {"fr", "fr"}, {"es", "es"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(l, map[i].loc)) return map[i].code;
    if (!strcmp(l, "zh")) return e[n] == '_' && e[n + 1] == 'T' ? "zh-TW" : "zh-CN";  // (TW / HK: traditional)
    return "en-US";
}

const char *settings_language(void) {
    int i = g_settings.language;
    return i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : host_language();
}

const char *settings_language_name(void) {
    const char *c = settings_language();
    for (int i = 0; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return g_language_names[i];
    return "English";
}

bool settings_menu_is_es(void) {
    if (g_settings.menu_language == MENU_LANG_ES) return true;
    if (g_settings.menu_language == MENU_LANG_EN) return false;
    return !strncmp(settings_language(), "es", 2);
}

static float clampf_s(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void settings_apply_color_preset(int profile) {
    g_settings.color_profile = (profile >= 0 && profile < COLOR_N) ? profile : COLOR_ORIGINAL;
    switch (g_settings.color_profile) {
    case COLOR_VIVID:    g_settings.color_gamma = 0.96f; g_settings.color_contrast = 1.08f; g_settings.color_saturation = 1.18f; break;
    case COLOR_WARM:     g_settings.color_gamma = 0.98f; g_settings.color_contrast = 1.06f; g_settings.color_saturation = 1.12f; break;
    case COLOR_CONTRAST: g_settings.color_gamma = 0.92f; g_settings.color_contrast = 1.16f; g_settings.color_saturation = 1.08f; break;
    case COLOR_ORIGINAL: g_settings.color_gamma = 1.00f; g_settings.color_contrast = 1.00f; g_settings.color_saturation = 1.00f; break;
    default: break;
    }
}

void settings_color_params(float out[4]) {
    static int calib_on = -1;
    if (calib_on < 0) {
        const char *e = getenv("ENGAGE_COLOR_CALIB");
        calib_on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    if (!calib_on) {
        out[0] = 1.00f; out[1] = 1.00f; out[2] = 1.00f; out[3] = 0.00f;
        return;
    }
    switch (g_settings.color_profile) {
    case COLOR_VIVID:    out[0] = 0.96f; out[1] = 1.08f; out[2] = 1.18f; out[3] = 0.00f; break;
    case COLOR_WARM:     out[0] = 0.98f; out[1] = 1.06f; out[2] = 1.12f; out[3] = 0.65f; break;
    case COLOR_CONTRAST: out[0] = 0.92f; out[1] = 1.16f; out[2] = 1.08f; out[3] = 0.00f; break;
    case COLOR_CUSTOM:
        out[0] = g_settings.color_gamma;
        out[1] = g_settings.color_contrast;
        out[2] = g_settings.color_saturation;
        out[3] = 0.00f;
        break;
    default: out[0] = 1.00f; out[1] = 1.00f; out[2] = 1.00f; out[3] = 0.00f; break;
    }
}

static void fe3h_settings(void) {
    // Fire Emblem: Three Houses: Link's Awakening's options stay off whatever an older settings file says (their hooks
    // patch that game's code and memory), and the game keeps its own 16:9 framing (no widescreen camera patch here).
    g_settings.aspect = ASPECT_ORIGINAL, g_settings.aspect_asked = true;
    g_settings.dpad_move = g_settings.move_360 = g_settings.blur_removal = g_settings.hide_hero_icon = false;
    g_settings.mirror_mode = g_settings.cheat_hearts = g_settings.cheat_ammo = g_settings.cheat_rupees = false;
    g_settings.cheat_hookshot = g_settings.no_buff_drops = g_settings.diff_ohko = g_settings.diff_hero = false;
    g_settings.diff_damage = 1.0f;
    g_settings.inv_keys = g_settings.tracker = false;
    g_settings.rando_seed[0] = 0;
}

void settings_load(void) {
    static bool loaded;
    if (loaded) return;
    loaded = true;
    // Migrate the old external selector only when the new INI key is absent.
    FILE *legacy = fopen("engage-fps", "r");
    int old_fps;
    if (legacy) {
        if (fscanf(legacy, "%d", &old_fps) == 1 && engage_timing_valid_fps(old_fps)) g_settings.engage_fps = old_fps;
        fclose(legacy);
    }
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f) { fe3h_settings(); return; }
    char line[256];
    bool tip_key = false, aspect_key = false, fsr1_mode_key = false;
    while (fgets(line, sizeof line, f)) {
        char key[64];
        char val[128];
        if ((unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
            memmove(line, line + 3, strlen(line + 3) + 1);
        size_t ln = strlen(line);
        while (ln && (line[ln - 1] == '\n' || line[ln - 1] == '\r' || line[ln - 1] == ' ' || line[ln - 1] == '\t'))
            line[--ln] = 0;
        if (sscanf(line, " %63[^= ] = %127[^\n]", key, val) < 1) continue;
        if (!strcmp(key, "rando_seed")) {
            if (sscanf(line, " %63[^= ] = %127[^\n]", key, val) != 2) val[0] = 0;
            strlcpy(g_settings.rando_seed, val, sizeof g_settings.rando_seed);
            continue;
        }
        if (!strcmp(key, "aspect")) g_settings.aspect = !strcmp(val, "original") ? ASPECT_ORIGINAL : ASPECT_UNLOCKED;
        else if (!strcmp(key, "fullscreen")) g_settings.fullscreen = atoi(val) != 0;
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "show_fps")) g_settings.show_fps = atoi(val) != 0;
        else if (!strcmp(key, "engage_fps")) {
            int fps = atoi(val);
            g_settings.engage_fps = engage_timing_valid_fps(fps) ? fps : 60;
        }
        else if (!strcmp(key, "resolution")) {
            int n = atoi(val);
            g_settings.res_mode = !strcmp(val, "900p") ? RES_900 : !strcmp(val, "dynamic") ? RES_DYNAMIC : (!strcmp(val, "75%") || !strcmp(val, "67%")) ? RES_Q75 :
                                  !strcmp(val, "50%") ? RES_Q50 : !strcmp(val, "25%") ? RES_Q25 :
                                  (n >= 1 && n <= 4) ? n : n > 4 ? 4 : RES_MATCH;  // (5x-8x were removed)
        }
        else if (!strcmp(key, "upscaler")) {
            if (!strcmp(val, "integer") || !strcmp(val, "nearest")) g_settings.upscaler = UPSCALE_INTEGER;
            else if (!strcmp(val, "bilinear")) {
                g_settings.upscaler = UPSCALE_SHARP;
                if (!fsr1_mode_key) g_settings.fsr1_mode = FSR1_OFF;
            } else g_settings.upscaler = UPSCALE_SHARP;
        }
        else if (!strcmp(key, "fsr1_mode")) {
            fsr1_mode_key = true;
            g_settings.fsr1_mode = !strcmp(val, "ultra_quality") || !strcmp(val, "ultra") ? FSR1_ULTRA_QUALITY
                                 : !strcmp(val, "quality") ? FSR1_QUALITY
                                 : !strcmp(val, "balanced") ? FSR1_BALANCED
                                 : !strcmp(val, "performance") ? FSR1_PERFORMANCE
                                 : FSR1_OFF;
        }
        else if (!strcmp(key, "sharpness"))
            g_settings.sharpness = !strcmp(val, "off") ? SHARP_OFF : !strcmp(val, "low") ? SHARP_LOW
                                 : !strcmp(val, "high") ? SHARP_HIGH : SHARP_DEFAULT;
        else if (!strcmp(key, "color_profile"))
            g_settings.color_profile = !strcmp(val, "vivid") ? COLOR_VIVID
                                     : !strcmp(val, "warm") ? COLOR_WARM
                                     : !strcmp(val, "contrast") ? COLOR_CONTRAST
                                     : !strcmp(val, "custom") ? COLOR_CUSTOM
                                     : COLOR_ORIGINAL;
        else if (!strcmp(key, "color_gamma")) g_settings.color_gamma = clampf_s((float)atof(val), 0.80f, 1.20f);
        else if (!strcmp(key, "color_contrast")) g_settings.color_contrast = clampf_s((float)atof(val), 0.80f, 1.30f);
        else if (!strcmp(key, "color_saturation")) g_settings.color_saturation = clampf_s((float)atof(val), 0.70f, 1.50f);
        else if (!strcmp(key, "anisotropic_filtering")) {
            int n = atoi(val);
            g_settings.anisotropy = (n == 2 || n == 4 || n == 8 || n == 16) ? n : 0;
        }
        else if (!strcmp(key, "menu_language"))
            g_settings.menu_language = !strcmp(val, "es") ? MENU_LANG_ES : !strcmp(val, "en") ? MENU_LANG_EN : MENU_LANG_AUTO;
        else if (!strcmp(key, "menu_theme"))
            g_settings.menu_theme = !strcmp(val, "emblem_sapphire") || !strcmp(val, "sapphire") ? THEME_SAPPHIRE
                                  : !strcmp(val, "crimson_flame") || !strcmp(val, "crimson") ? THEME_CRIMSON
                                  : !strcmp(val, "somniel_light") || !strcmp(val, "light") ? THEME_SOMNIEL_LIGHT
                                  : THEME_DIVINE;
        else if (!strcmp(key, "antialias")) g_settings.antialias = !strcmp(val, "off") ? AA_OFF : AA_SMAA;  // ("fxaa": SMAA now)
        else if (!strcmp(key, "shader_wait")) g_settings.shader_wait = !strcmp(val, "off") ? SHADER_WAIT_OFF :
                                                                    !strcmp(val, "full") ? SHADER_WAIT_FULL : SHADER_WAIT_BALANCED;
        else if (!strcmp(key, "inv_keys")) g_settings.inv_keys = atoi(val) != 0;
        else if (!strcmp(key, "dpad_move")) g_settings.dpad_move = atoi(val) != 0;
        else if (!strcmp(key, "mouse_camera")) g_settings.mouse_cam = !strcmp(val, "off") ? MOUSE_CAM_OFF :
                                                                    !strcmp(val, "always") ? MOUSE_CAM_ALWAYS : MOUSE_CAM_HOLD;
        else if (!strcmp(key, "mouse_sensitivity")) {
            float v = (float)atof(val);
            g_settings.mouse_sens = v >= 0.25f && v <= 4.0f ? v : 1.0f;
        }
        else if (!strcmp(key, "mouse_invert")) g_settings.mouse_invert = atoi(val) != 0;
        else if (!strcmp(key, "pad_menu_combo")) g_settings.pad_menu_combo = atoi(val) != 0;
        else if (!strcmp(key, "vibration"))  // ("combat" / "all": the first test builds' names for on)
            g_settings.vibration = !strcmp(val, "on") || !strcmp(val, "combat") || !strcmp(val, "all") ? VIBRATION_ON
                                                                                                         : VIBRATION_OFF;
        else if (!strcmp(key, "vibration_strength"))
            g_settings.vibration_strength = atoi(val) > VIBRATION_NORMAL ? VIBRATION_STRONG : VIBRATION_NORMAL;
        else if (!strcmp(key, "somniel_outfits")) g_settings.somniel_outfits = atoi(val) != 0;
        else if (!strcmp(key, "smooth_portraits")) g_settings.smooth_portraits = atoi(val) != 0;
        else if (!strcmp(key, "move_360")) g_settings.move_360 = atoi(val) != 0;
        else if (!strcmp(key, "blur_removal")) g_settings.blur_removal = atoi(val) != 0;
        else if (!strcmp(key, "hide_hero_icon")) g_settings.hide_hero_icon = atoi(val) != 0;
        else if (!strcmp(key, "mirror_mode")) g_settings.mirror_mode = atoi(val) != 0;
        else if (!strcmp(key, "prompts")) g_settings.prompts = !strcmp(val, "nintendo") ? PROMPTS_NINTENDO : !strcmp(val, "xbox") ?
                                                              PROMPTS_XBOX : !strcmp(val, "playstation") ? PROMPTS_PLAYSTATION : PROMPTS_AUTO;
        else if (!strcmp(key, "language")) {  // ("auto" or one of the game's codes; anything else: auto)
            g_settings.language = LANG_AUTO;
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(val, g_language_codes[i])) g_settings.language = i;
        }
        else if (!strcmp(key, "tracker")) g_settings.tracker = atoi(val) != 0;
        else if (!strcmp(key, "menu_tip_seen")) g_settings.menu_tip_seen = atoi(val) != 0, tip_key = true;
        else if (!strcmp(key, "aspect_asked")) g_settings.aspect_asked = atoi(val) != 0, aspect_key = true;
        else if (!strcmp(key, "chaos_letters"))
            g_settings.chaos_letters = !strcmp(val, "off") ? CHAOS_LETTERS_OFF : !strcmp(val, "explored") ? CHAOS_LETTERS_EXPLORED : CHAOS_LETTERS_MAP;
        else if (!strcmp(key, "cheat_hearts")) g_settings.cheat_hearts = atoi(val) != 0;
        else if (!strcmp(key, "cheat_ammo")) g_settings.cheat_ammo = atoi(val) != 0;
        else if (!strcmp(key, "cheat_rupees")) g_settings.cheat_rupees = atoi(val) != 0;
        else if (!strcmp(key, "cheat_hookshot")) g_settings.cheat_hookshot = atoi(val) != 0;
        else if (!strcmp(key, "no_buff_drops")) g_settings.no_buff_drops = atoi(val) != 0;
        else if (!strcmp(key, "diff_damage")) g_settings.diff_damage = (float)atof(val);
        else if (!strcmp(key, "diff_ohko")) g_settings.diff_ohko = atoi(val) != 0;
        else if (!strcmp(key, "diff_hero")) g_settings.diff_hero = atoi(val) != 0;
        else if (!strcmp(key, "tunic")) { for (int i = 0; i < N_TUNIC_COLOURS; i++) if (!strcmp(val, g_tunic_colours[i])) g_settings.tunic = i; }
        else if (!strcmp(key, "hearts")) { for (int i = 0; i < N_HEART_COLOURS; i++) if (!strcmp(val, g_heart_colours[i])) g_settings.hearts = i; }
        else if (cheatvm_settings_load(key, val)) {}  // cheat.<name>: runtime/hle/cheatvm.c
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c
    }
    fclose(f);
    if (!tip_key) g_settings.menu_tip_seen = true;  // (a settings file from before the note: not a first launch)
    if (!aspect_key) g_settings.aspect_asked = true;  // (likewise: the aspect ratio was chosen already)
    fe3h_settings();
    if (g_settings.res_mode == RES_DYNAMIC && g_settings.upscaler == UPSCALE_INTEGER)
        g_settings.upscaler = UPSCALE_SHARP;
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    LOG("[settings] loaded %s\n", SETTINGS_FILE);
}

void settings_save(void) {
    FILE *f = fopen(SETTINGS_FILE, "w");
    if (!f) { LOG("[settings] cannot write %s\n", SETTINGS_FILE); return; }
    fprintf(f, "# " RT_APP_NAME " settings (edited from the in-game menu: F1, Esc, or Minus+Plus on a controller)\n");
    fprintf(f, "aspect = %s\n", g_settings.aspect == ASPECT_ORIGINAL ? "original" : "unlocked");
    fprintf(f, "fullscreen = %d\n", g_settings.fullscreen);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "show_fps = %d\n", g_settings.show_fps);
    fprintf(f, "engage_fps = %d\n", engage_timing_valid_fps(g_settings.engage_fps) ? g_settings.engage_fps : 60);
    fprintf(f, "upscaler = %s\n", g_settings.upscaler == UPSCALE_INTEGER ? "integer" :
               g_settings.upscaler == UPSCALE_METALFX ? "metalfx" : "fsr1");
    static const char *const fsr_modes[] = {"off", "ultra_quality", "quality", "balanced", "performance"};
    fprintf(f, "fsr1_mode = %s\n", fsr_modes[g_settings.fsr1_mode >= 0 && g_settings.fsr1_mode < FSR1_N ? g_settings.fsr1_mode : 0]);
    static const char *const sharps[] = {"off", "low", "default", "high"};
    fprintf(f, "sharpness = %s\n", sharps[g_settings.sharpness & 3]);
    static const char *const cprofs[] = {"original", "vivid", "warm", "contrast", "custom"};
    fprintf(f, "color_profile = %s\n", cprofs[g_settings.color_profile >= 0 && g_settings.color_profile < COLOR_N ? g_settings.color_profile : 0]);
    fprintf(f, "color_gamma = %.2f\ncolor_contrast = %.2f\ncolor_saturation = %.2f\n",
            g_settings.color_gamma, g_settings.color_contrast, g_settings.color_saturation);
    if (g_settings.anisotropy == 2 || g_settings.anisotropy == 4 || g_settings.anisotropy == 8 || g_settings.anisotropy == 16)
        fprintf(f, "anisotropic_filtering = %dx\n", g_settings.anisotropy);
    else
        fprintf(f, "anisotropic_filtering = off\n");
    static const char *const mlangs[] = {"auto", "en", "es"};
    fprintf(f, "menu_language = %s\n", mlangs[g_settings.menu_language >= 0 && g_settings.menu_language <= 2 ? g_settings.menu_language : 0]);
    static const char *const mthemes[] = {"divine_dragon", "emblem_sapphire", "crimson_flame", "somniel_light"};
    fprintf(f, "menu_theme = %s\n", mthemes[g_settings.menu_theme >= 0 && g_settings.menu_theme < THEME_N ? g_settings.menu_theme : 0]);
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_SMAA ? "smaa" : "off");
    static const char *const waits[] = {"off", "balanced", "full"};
    fprintf(f, "shader_wait = %s\n", waits[g_settings.shader_wait % 3]);
    if (g_settings.res_mode == RES_900) fprintf(f, "resolution = 900p\n");
    else if (g_settings.res_mode == RES_DYNAMIC) fprintf(f, "resolution = dynamic\n");
    else if (g_settings.res_mode == RES_Q75) fprintf(f, "resolution = 75%%\n");
    else if (g_settings.res_mode == RES_Q25) fprintf(f, "resolution = 25%%\n");
    else if (g_settings.res_mode == RES_Q50) fprintf(f, "resolution = 50%%\n");
    else if (g_settings.res_mode >= 1 && g_settings.res_mode <= 8) fprintf(f, "resolution = %dx\n", g_settings.res_mode);
    else fprintf(f, "resolution = match\n");
    fprintf(f, "resolution_v2 = 1\n"); // preserve the user selection when updating
    fprintf(f, "inv_keys = %d\n", g_settings.inv_keys);
    fprintf(f, "dpad_move = %d\n", g_settings.dpad_move);
    static const char *const mcams[] = {"off", "hold", "always"};
    fprintf(f, "mouse_camera = %s\nmouse_sensitivity = %.2f\nmouse_invert = %d\n", mcams[g_settings.mouse_cam % 3],
            g_settings.mouse_sens, g_settings.mouse_invert);
    fprintf(f, "pad_menu_combo = %d\n", g_settings.pad_menu_combo);
    fprintf(f, "vibration = %s\nvibration_strength = %d\nsomniel_outfits = %d\n", g_settings.vibration ? "on" : "off",
            g_settings.vibration_strength, g_settings.somniel_outfits);
    fprintf(f, "smooth_portraits = %d\n", g_settings.smooth_portraits);
    fprintf(f, "move_360 = %d\nblur_removal = %d\nhide_hero_icon = %d\n", g_settings.move_360, g_settings.blur_removal,
            g_settings.hide_hero_icon);
    static const char *const prompts[] = {"auto", "nintendo", "xbox", "playstation"};
    fprintf(f, "prompts = %s\n", prompts[g_settings.prompts & 3]);
    fprintf(f, "mirror_mode = %d\n", g_settings.mirror_mode);
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    fprintf(f, "tracker = %d\n", g_settings.tracker);
    fprintf(f, "aspect_asked = %d\n", g_settings.aspect_asked);
    fprintf(f, "menu_tip_seen = %d\n", g_settings.menu_tip_seen);
    static const char *const letters[] = {"off", "explored", "map"};
    fprintf(f, "chaos_letters = %s\n", letters[g_settings.chaos_letters]);
    fprintf(f, "cheat_hearts = %d\ncheat_ammo = %d\ncheat_rupees = %d\n", g_settings.cheat_hearts, g_settings.cheat_ammo,
            g_settings.cheat_rupees);
    fprintf(f, "cheat_hookshot = %d\n", g_settings.cheat_hookshot);
    fprintf(f, "no_buff_drops = %d\n", g_settings.no_buff_drops);
    fprintf(f, "diff_damage = %.2f\ndiff_ohko = %d\ndiff_hero = %d\n", g_settings.diff_damage, g_settings.diff_ohko,
            g_settings.diff_hero);
    fprintf(f, "tunic = %s\nhearts = %s\n", g_tunic_colours[g_settings.tunic], g_heart_colours[g_settings.hearts]);
    bind_settings_save(f);
    cheatvm_settings_save(f);
    fprintf(f, "rando_seed = %s\n", g_settings.rando_seed);
    fclose(f);
}
