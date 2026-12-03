// Output resolution (runtime/nvn/output_scale.c), shared by the Metal and Vulkan backends.
#pragma once
#include <stdbool.h>

typedef struct {
    double sx, sy;             // render-target scale (relative to the game's 1920x1080 sizes)
    double ui_sx, ui_sy;       // window / 2D UI render-target scale (same as sx/sy in Match mode)
    double shape;              // window aspect / 16:9 when the camera is widened, else 1
    double vx, vy, vw, vh;     // where the image is drawn in the window (pixels)
} OutScale;

// dw x dh: the window's drawable size in pixels; now: seconds; gpu_ms: GPU time of the last frame (< 0: unknown)
void output_scale(double dw, double dh, bool reshape_allowed, double now, double gpu_ms, OutScale *o);
bool output_dynamic_ui_floor_enabled(void);
double output_scale_dynamic_factor(void);
bool output_integer_viewport(unsigned rw, unsigned rh, float crop[4], double *vx, double *vy, double *vw, double *vh);
