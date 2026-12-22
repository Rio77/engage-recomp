// Output resolution, shared by the Metal and Vulkan backends (each calls output_scale() once per presented frame).
// Render targets the game sizes for the Switch's 1920x1080 screen are allocated at (sx, sy) times their size; the
// image is then drawn into (vx, vy, vw, vh) of the window. Video tab "Internal resolution" (g_settings.res_mode):
//   Match display  render at the window's own pixel size (default)
//   1x .. 4x       N times the Switch's docked image: 1080 lines x N (wide windows keep their shape: 32:9 at 2x =
//                  7680 x 2160); capped to the GPU's 16384-pixel texture limit
//   .75x / .50x / .25x  of Match display (scaled up to the window - with MetalFX on macOS when chosen)
//   Dynamic        Match display, lowered in steps while the GPU can't hold the selected rate
//                  (each change reallocates the render targets: a short hitch, so it changes rarely, with hysteresis)
// Test overrides: LARECOMP_SCALE=<f> (render height = 1080 x f), LARECOMP_WIDE_TEST=<f> (forced shape).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../engage_timing.h"
#include "../settings.h"
#include "output_scale.h"

#define MAX_TEX 16384.0

// Dynamic resolution: a factor on the Match display scale, 0.5 .. 1 in 0.05 steps.
static double g_dyn = 1.0;
static double g_dyn_gpu_sum, g_dyn_dt_sum, g_last_t;
static int g_dyn_n, g_dyn_gpu_n, g_dyn_good;
static double g_dyn_cool_until, g_dyn_probe_wait = 5.0, g_dyn_probe_at;
static double g_dyn_last_raise = -100;

static void dyn_update(double now, double gpu_ms) {
    double dt = g_last_t > 0 ? (now - g_last_t) * 1000.0 : 16.7;
    g_last_t = now;
    if (dt > 250) return;  // (loading, menus, a stall: not the GPU's steady state)
    g_dyn_dt_sum += dt;
    g_dyn_n++;
    if (gpu_ms >= 0) { g_dyn_gpu_sum += gpu_ms; g_dyn_gpu_n++; }
    if (g_dyn_n < 30) return;  // decide every ~half second
    double avg_dt = g_dyn_dt_sum / g_dyn_n, avg_gpu = g_dyn_gpu_n ? g_dyn_gpu_sum / g_dyn_gpu_n : -1;
    g_dyn_dt_sum = g_dyn_gpu_sum = 0;
    g_dyn_n = g_dyn_gpu_n = 0;
    if (now < g_dyn_cool_until) return;
    static int fps_aware = -1;
    if (fps_aware < 0) fps_aware = !getenv("ENGAGE_DYNRES_FPS_AWARE") || atoi(getenv("ENGAGE_DYNRES_FPS_AWARE")) != 0;
    int fps = g_settings.engage_fps;
    double budget = fps_aware && engage_timing_valid_fps(fps) ? 60.0 / fps : 1.0;
    double prev = g_dyn;
    bool slow = avg_dt > 17.4 * budget || (avg_gpu >= 0 && avg_gpu > 14.5 * budget);
    if (slow) {
        g_dyn = fmax(0.5, g_dyn - (avg_dt > 22.0 * budget ? 0.1 : 0.05));
        g_dyn_good = 0;
        if (now - g_dyn_last_raise < 3.0) g_dyn_probe_wait = fmin(g_dyn_probe_wait * 2, 60.0);  // raised too eagerly
    } else if (g_dyn < 1.0) {
        g_dyn_good++;
        // with GPU timing: raise when there is clear headroom; without (Vulkan): probe upwards now and then
        double gpu_room = 10.5 * budget;
        bool room = avg_gpu >= 0 ? avg_gpu < gpu_room && g_dyn_good >= 4 : now >= g_dyn_probe_at && g_dyn_good >= 2 * (int)g_dyn_probe_wait;
        if (room) { g_dyn = fmin(1.0, g_dyn + 0.05); g_dyn_good = 0; g_dyn_last_raise = now; g_dyn_probe_at = now + g_dyn_probe_wait; }
    }
    g_dyn = round(g_dyn * 20) / 20;
    if (g_dyn != prev) {
        g_dyn_cool_until = now + 1.5;
        LOG("[dynres] %.2f -> %.2f (frame %.1f ms, gpu %.1f ms)\n", prev, g_dyn, avg_dt, avg_gpu);
    }
}

double output_scale_dynamic_factor(void) { return g_dyn; }

// Mandatory A/B toggle: ENGAGE_DYNAMIC_UI_1080P=0 (or ENGAGE_DYNAMIC_UI_720P=0 / ENGAGE_UI_RES=0) disables
// the 1080p minimum UI floor in Dynamic mode.
bool output_dynamic_ui_floor_enabled(void) {
    const char *e1080 = getenv("ENGAGE_DYNAMIC_UI_1080P");
    if (e1080 && *e1080) return atoi(e1080) != 0;
    const char *e720 = getenv("ENGAGE_DYNAMIC_UI_720P");
    if (e720 && *e720) return atoi(e720) != 0;
    const char *u = getenv("ENGAGE_UI_RES");
    if (u && *u && (!strcmp(u, "0") || !strcmp(u, "match") || !strcmp(u, "off"))) return false;
    return true;
}

bool output_integer_viewport(unsigned rw, unsigned rh, float crop[4], double *vx, double *vy, double *vw, double *vh) {
    if (g_settings.upscaler != UPSCALE_INTEGER || g_settings.res_mode == RES_DYNAMIC) return false;
    // Select texels whose centers lie inside the intended crop, then align the UVs to their edges.
    int x0 = (int)ceil((double)crop[0] * rw - 0.5);
    int y0 = (int)ceil((double)crop[1] * rh - 0.5);
    int cw = (int)ceil(((double)crop[0] + crop[2]) * rw - 0.5) - x0;
    int ch = (int)ceil(((double)crop[1] + crop[3]) * rh - 0.5) - y0;
    if (cw <= 0 || ch <= 0) return false;
    // Round the viewport edges to device pixels before distributing the unused space.
    int left = (int)lround(*vx), top = (int)lround(*vy);
    int width = (int)lround(*vx + *vw) - left, height = (int)lround(*vy + *vh) - top;
    int kx = width / cw, ky = height / ch;
    int k = kx < ky ? kx : ky;
    if (k < 1) return false;
    *vx = left + (width - cw * k) / 2;
    *vy = top + (height - ch * k) / 2;
    *vw = cw * k;
    *vh = ch * k;
    crop[0] = (float)x0 / rw;
    crop[1] = (float)y0 / rh;
    crop[2] = (float)cw / rw;
    crop[3] = (float)ch / rh;
    return true;
}

void output_scale(double dw, double dh, bool reshape_allowed, double now, double gpu_ms, OutScale *o) {
    double fit = fmin(dw / 1920.0, dh / 1080.0);
    static double forced = -1, wide_test = -1;
    if (forced < 0) forced = getenv("LARECOMP_SCALE") ? atof(getenv("LARECOMP_SCALE")) : 0;
    if (wide_test < 0) wide_test = getenv("LARECOMP_WIDE_TEST") ? atof(getenv("LARECOMP_WIDE_TEST")) : 0;
    double shape = wide_test > 0 ? wide_test : (dw / dh) / (16.0 / 9.0);
    bool reshape = reshape_allowed && fabs(shape - 1.0) > 0.005;
    if (!reshape) shape = 1.0;
    // render height in units of the Switch's 1080 lines
    double h;
    int mode = g_settings.res_mode;
    bool fsr_preset = g_settings.upscaler == UPSCALE_FSR1 && g_settings.fsr1_mode > FSR1_OFF && g_settings.fsr1_mode < FSR1_N;
    if (forced > 0) h = forced;
    else if (fsr_preset) h = (reshape ? dh / 1080.0 : fit) * fsr1_mode_scale(g_settings.fsr1_mode);
    else if (mode == RES_900) h = 900.0 / 1080.0;
    else if (mode >= 1 && mode <= 8) h = mode;
    else {
        h = reshape ? dh / 1080.0 : fit;  // Match display
        if (mode == RES_DYNAMIC) { dyn_update(now, gpu_ms); h *= g_dyn; }
        else if (mode == RES_Q75) h *= 0.75;
        else if (mode == RES_Q25) h *= 0.25;
        else if (mode == RES_Q50) h *= 0.5;
    }
    h = fmax(h, 0.1);  // (.25x of a small window)
    double sx = h * shape, sy = h;
    double cap = fmin(MAX_TEX / (1920.0 * sx), MAX_TEX / (1080.0 * sy));
    if (cap < 1.0) { sx *= cap; sy *= cap; }
    o->sx = sx; o->sy = sy; o->shape = shape;
    double ui_sx = sx, ui_sy = sy;
    if (forced <= 0 && !fsr_preset && mode == RES_DYNAMIC && output_dynamic_ui_floor_enabled()) {
        double uh = 1.0;  // 1080p minimum UI target in Dynamic mode
        if (h > uh) uh = h;
        double usx = uh * shape, usy = uh;
        double ucap = fmin(MAX_TEX / (1920.0 * usx), MAX_TEX / (1080.0 * usy));
        if (ucap < 1.0) { usx *= ucap; usy *= ucap; }
        ui_sx = usx; ui_sy = usy;
    }
    o->ui_sx = ui_sx; o->ui_sy = ui_sy;
    // where the image goes in the window: fills it when reshaped, else a fitted 16:9 box
    if (reshape) { o->vw = dw; o->vh = dh; }
    else { o->vw = 1920.0 * fit; o->vh = 1080.0 * fit; }
    if (wide_test > 0) {
        double f2 = fmin(dw / (1920.0 * wide_test), dh / 1080.0);
        o->vw = 1920.0 * wide_test * f2; o->vh = 1080.0 * f2;
    }
    o->vx = (dw - o->vw) / 2; o->vy = (dh - o->vh) / 2;
}
