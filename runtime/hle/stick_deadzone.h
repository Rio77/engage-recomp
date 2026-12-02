// Radial stick dead zone, as the Switch's own controller service applies before a game sees the stick: a host
// controller's stick never rests at exactly 0, and screens whose camera reads the stick raw (the accessory room's)
// drift with it. Inside pct % of full tilt the stick reads 0; past it, the rest of the travel is stretched back to
// the full range (no jump at the edge of the zone, full tilt still reaches 32767), in the same direction.
// pct 0 = off. runtime/hle/input.c: ENGAGE_STICK_DEADZONE (percent, default 10).
#pragma once
#include <math.h>
#include <stdint.h>

static inline void stick_deadzone(int32_t *x, int32_t *y, int pct) {
    if (pct <= 0) return;
    double fx = *x / 32767.0, fy = *y / 32767.0, m = sqrt(fx * fx + fy * fy), dz = pct / 100.0;
    if (m <= dz) { *x = *y = 0; return; }
    double s = m >= 1 ? 1 : (m - dz) / (1 - dz);  // the new magnitude
    double k = s / m * 32767.0;
    double ox = fx * k, oy = fy * k;
    *x = (int32_t)lround(ox > 32767 ? 32767 : ox < -32767 ? -32767 : ox);
    *y = (int32_t)lround(oy > 32767 ? 32767 : oy < -32767 ? -32767 : oy);
}
