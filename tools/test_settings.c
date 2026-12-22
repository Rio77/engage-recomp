#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <sys/wait.h>
#include <sys/stat.h>
#endif
#include <unistd.h>

#include "../runtime/nvn/output_scale.h"
#include "../runtime/platform.h"
#include "../runtime/settings.h"

static const int saved_fps = 45;

#define CHECK(c)                                                                            \
    do {                                                                                    \
        if (!(c)) {                                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                    \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

FILE *g_log = NULL;
void rt_log(const char *fmt, ...) { (void)fmt; }
const char *const g_tunic_colours[N_TUNIC_COLOURS] = {[0 ... N_TUNIC_COLOURS - 1] = "Default"};
const char *const g_heart_colours[N_HEART_COLOURS] = {[0 ... N_HEART_COLOURS - 1] = "Default"};
bool bind_settings_load(const char *k, const char *v) { (void)k; (void)v; return false; }
bool cheatvm_settings_load(const char *k, const char *v) { (void)k; (void)v; return false; }
void bind_settings_save(FILE *f) { (void)f; }
void cheatvm_settings_save(FILE *f) { (void)f; }

static void test_child(const char *mode) {
    if (!strcmp(mode, "--sanitize")) {
        FILE *f = fopen("fe3hrecomp.ini", "w");
        CHECK(f != NULL);
        fprintf(f, "\xEF\xBB\xBFresolution = dynamic\r\nupscaler = integer\r\n");
        CHECK(fclose(f) == 0);
        settings_load();
        CHECK(g_settings.res_mode == RES_DYNAMIC);
        CHECK(g_settings.upscaler == UPSCALE_SHARP);
        return;
    }
    if (!strcmp(mode, "--migrate-bilinear")) {
        FILE *f = fopen("fe3hrecomp.ini", "w");
        CHECK(f != NULL);
        fprintf(f, "upscaler = bilinear\r\nengage_fps = 40\r\n");
        CHECK(fclose(f) == 0);
        settings_load();
        CHECK(g_settings.upscaler == UPSCALE_FSR1);
        CHECK(g_settings.fsr1_mode == FSR1_OFF);
        CHECK(g_settings.engage_fps == 40);
        return;
    }
    CHECK(!strcmp(mode, "--write"));
    CHECK(unlink("fe3hrecomp.ini") == 0);
    settings_load();
    g_settings.pad_menu_combo = false;
    g_settings.res_mode = RES_Q50;
    g_settings.upscaler = UPSCALE_INTEGER;
    g_settings.fsr1_mode = FSR1_QUALITY;
    g_settings.sharpness = SHARP_HIGH;
    g_settings.color_profile = COLOR_CUSTOM;
    g_settings.color_gamma = 0.94f;
    g_settings.color_contrast = 1.12f;
    g_settings.color_saturation = 1.25f;
    g_settings.anisotropy = 8;
    g_settings.menu_language = MENU_LANG_ES;
    g_settings.menu_theme = THEME_SOMNIEL_LIGHT;
    g_settings.engage_fps = saved_fps;
    g_settings.smooth_portraits = true;
    settings_save();
}

static void run_child(const char *exe, const char *mode) {
#ifdef _WIN32
    CHECK(_spawnl(_P_WAIT, exe, exe, mode, (char *)NULL) == 0);
#else
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        execl(exe, exe, mode, (char *)NULL);
        _exit(1);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
#endif
}

int main(int argc, char **argv) {
    if (argc == 2) {
        test_child(argv[1]);
        return 0;
    }
    char tmp[64], prev_cwd[1024], exe[1024];
    CHECK(getcwd(prev_cwd, sizeof prev_cwd) != NULL);
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
    CHECK(n > 0 && n < sizeof exe);
#else
    char *absolute = realpath(argv[0], NULL);
    CHECK(absolute && strlen(absolute) < sizeof exe);
    strcpy(exe, absolute);
    free(absolute);
#endif
    snprintf(tmp, sizeof tmp, "engage_settings_test_%d", (int)getpid());
    CHECK(mkdir(tmp, 0700) == 0);
    CHECK(chdir(tmp) == 0);
    run_child(exe, "--sanitize");
    run_child(exe, "--migrate-bilinear");
    run_child(exe, "--write");

    // Parent process (fresh settings_load static guard): load and verify persistence
    g_settings.pad_menu_combo = true;
    g_settings.res_mode = RES_MATCH;
    g_settings.upscaler = UPSCALE_BILINEAR;
    g_settings.fsr1_mode = FSR1_OFF;
    g_settings.sharpness = SHARP_DEFAULT;
    g_settings.color_profile = COLOR_ORIGINAL;
    g_settings.anisotropy = 0;
    g_settings.menu_language = MENU_LANG_AUTO;
    g_settings.menu_theme = THEME_DIVINE;
    g_settings.engage_fps = 60;
    g_settings.smooth_portraits = false;
    settings_load();
    CHECK(g_settings.smooth_portraits == true);
    CHECK(g_settings.pad_menu_combo == false);
    CHECK(g_settings.res_mode == RES_Q50);
    CHECK(g_settings.upscaler == UPSCALE_INTEGER);
    CHECK(g_settings.fsr1_mode == FSR1_QUALITY);
    CHECK(g_settings.sharpness == SHARP_HIGH);
    CHECK(g_settings.color_profile == COLOR_CUSTOM);
    CHECK(fabsf(g_settings.color_gamma - 0.94f) < 1e-3f);
    CHECK(fabsf(g_settings.color_contrast - 1.12f) < 1e-3f);
    CHECK(fabsf(g_settings.color_saturation - 1.25f) < 1e-3f);
    CHECK(g_settings.anisotropy == 8);
    CHECK(g_settings.menu_language == MENU_LANG_ES);
    CHECK(g_settings.menu_theme == THEME_SOMNIEL_LIGHT);
    CHECK(settings_menu_is_es());
    CHECK(g_settings.engage_fps == saved_fps);

    // Color params helper
    float cp[4] = {0};
    settings_color_params(cp);
    CHECK(fabsf(cp[0] - 0.94f) < 1e-3f && fabsf(cp[1] - 1.12f) < 1e-3f && fabsf(cp[2] - 1.25f) < 1e-3f && cp[3] == 0.0f);
    settings_apply_color_preset(COLOR_WARM);
    settings_color_params(cp);
    CHECK(cp[3] > 0.5f);
    settings_apply_color_preset(COLOR_ORIGINAL);
    settings_color_params(cp);
    CHECK(cp[0] == 1.0f && cp[1] == 1.0f && cp[2] == 1.0f && cp[3] == 0.0f);

    // FSR 1 preset scaling in output_scale()
    g_settings.upscaler = UPSCALE_FSR1;
    g_settings.fsr1_mode = FSR1_PERFORMANCE;
    g_settings.res_mode = RES_DYNAMIC;

    // output_scale(): fixed modes stay coupled (ui == 3D), leaving FSR 1 / Integer Scaling untouched
    unsetenv("ENGAGE_DYNAMIC_UI_1080P");
    unsetenv("ENGAGE_DYNAMIC_UI_720P");
    unsetenv("ENGAGE_UI_RES");
    unsetenv("LARECOMP_SCALE");
    OutScale os = {0};
    output_scale(1920, 1080, false, 1.0, -1, &os);
    CHECK(fabs(os.sx - 0.5) < 1e-6 && fabs(os.sy - 0.5) < 1e-6);
    CHECK(fabs(os.ui_sx - os.sx) < 1e-6 && fabs(os.ui_sy - os.sy) < 1e-6);
    g_settings.fsr1_mode = FSR1_OFF;
    g_settings.engage_fps = 60;
    g_settings.res_mode = RES_Q50;  // 50% of 1280x720 = 640x360 (scale 1/3)
    output_scale(1280, 720, false, 1.0, -1, &os);
    CHECK(fabs(os.sx - 1.0 / 3.0) < 1e-6 && fabs(os.sy - 1.0 / 3.0) < 1e-6);
    CHECK(fabs(os.ui_sx - os.sx) < 1e-6 && fabs(os.ui_sy - os.sy) < 1e-6);

    g_settings.res_mode = RES_Q25;  // 25% of 1280x720 = 320x180 (scale 1/6)
    output_scale(1280, 720, false, 1.0, -1, &os);
    CHECK(fabs(os.sx - 1.0 / 6.0) < 1e-6 && fabs(os.sy - 1.0 / 6.0) < 1e-6);
    CHECK(fabs(os.ui_sx - os.sx) < 1e-6 && fabs(os.ui_sy - os.sy) < 1e-6);

    g_settings.res_mode = 2;  // 2x = 4K
    output_scale(1280, 720, false, 1.0, -1, &os);
    CHECK(fabs(os.sx - 2.0) < 1e-6 && fabs(os.sy - 2.0) < 1e-6);
    CHECK(fabs(os.ui_sx - 2.0) < 1e-6 && fabs(os.ui_sy - 2.0) < 1e-6);

    // Dynamic mode on 720p display: 3D steps down below 720p while UI stays floored at 1080p (1.0)
    g_settings.res_mode = RES_DYNAMIC;
    double t = 1.0;
    for (int i = 0; i < 35; i++) {
        output_scale(1280, 720, false, t, 25.0, &os);
        t += 0.025;  // 25 ms/frame -> triggers step down (0.90)
    }
    CHECK(output_scale_dynamic_factor() < 0.99);
    CHECK(os.sy < 720.0 / 1080.0 - 1e-4);
    CHECK(fabs(os.ui_sx - 1.0) < 1e-6 && fabs(os.ui_sy - 1.0) < 1e-6);

    // On 1080p display while dynamic 3D is below 1080p (e.g. 0.90 * 1080 = 972p), UI stays floored at 1080p
    output_scale(1920, 1080, false, t, 10.0, &os);
    CHECK(os.sy < 1.0 - 1e-4);
    CHECK(fabs(os.ui_sx - 1.0) < 1e-6 && fabs(os.ui_sy - 1.0) < 1e-6);

    // On 4K display while dynamic 3D is above 1080p (e.g. 0.90 * 2160 = 1944p), UI follows 3D upward
    output_scale(3840, 2160, false, t, 10.0, &os);
    CHECK(os.sy > 1.0 + 1e-4);
    CHECK(fabs(os.ui_sx - os.sx) < 1e-6 && fabs(os.ui_sy - os.sy) < 1e-6);

    // Mandatory A/B toggles disable the 1080p floor
    setenv("ENGAGE_DYNAMIC_UI_1080P", "0", 1);
    CHECK(!output_dynamic_ui_floor_enabled());
    output_scale(1280, 720, false, t, 10.0, &os);
    CHECK(fabs(os.ui_sx - os.sx) < 1e-6 && fabs(os.ui_sy - os.sy) < 1e-6);
    unsetenv("ENGAGE_DYNAMIC_UI_1080P");

    setenv("ENGAGE_DYNAMIC_UI_720P", "0", 1);
    CHECK(!output_dynamic_ui_floor_enabled());
    output_scale(1280, 720, false, t, 10.0, &os);
    CHECK(fabs(os.ui_sx - os.sx) < 1e-6 && fabs(os.ui_sy - os.sy) < 1e-6);
    unsetenv("ENGAGE_DYNAMIC_UI_720P");

    setenv("ENGAGE_UI_RES", "0", 1);
    CHECK(!output_dynamic_ui_floor_enabled());
    output_scale(1280, 720, false, t, 10.0, &os);
    CHECK(fabs(os.ui_sx - os.sx) < 1e-6 && fabs(os.ui_sy - os.sy) < 1e-6);
    unsetenv("ENGAGE_UI_RES");
    CHECK(output_dynamic_ui_floor_enabled());

    // Integer scaling viewport check: 640x360 into 1280x720 -> exact 2x centered
    float crop[4] = {0, 0, 1, 1};
    double vx = 0, vy = 0, vw = 1280, vh = 720;
    g_settings.res_mode = RES_Q50;
    g_settings.upscaler = UPSCALE_INTEGER;
    CHECK(output_integer_viewport(640, 360, crop, &vx, &vy, &vw, &vh));
    CHECK(vx == 0 && vy == 0 && vw == 1280 && vh == 720);

    // Non-multiple: 800x450 into 1280x720 -> 1x centered with bars (240, 135, 800, 450)
    vx = 0; vy = 0; vw = 1280; vh = 720;
    float crop2[4] = {0, 0, 1, 1};
    CHECK(output_integer_viewport(800, 450, crop2, &vx, &vy, &vw, &vh));
    CHECK(vx == 240 && vy == 135 && vw == 800 && vh == 450);

    // Dynamic resolution disables integer snapping
    g_settings.res_mode = RES_DYNAMIC;
    CHECK(!output_integer_viewport(640, 360, crop, &vx, &vy, &vw, &vh));

    CHECK(unlink("fe3hrecomp.ini") == 0);
    CHECK(chdir(prev_cwd) == 0);
    CHECK(rmdir(tmp) == 0);
    printf("PASS test_settings\n");
    return 0;
}
