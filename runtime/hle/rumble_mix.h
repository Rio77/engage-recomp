// Rumble mixing for runtime/hle/rumble.c: the game's own vibration (nn::hid::SendVibrationValue: an amplitude for
// the low and the high band, refreshed every few ms while a vibration file plays) and the runtime's combat-hit pulses
// become the two motor speeds SDL takes (low = large motor, high = small one), each the stronger of the two sources,
// scaled by the strength setting (percent) and saturated. A game value not refreshed for RUMBLE_STALE_S seconds
// counts as stopped (the game stops sending when its vibration ends or the game stalls).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define RUMBLE_STALE_S 0.1

typedef struct {
    float game_lo, game_hi;  // last value the game sent
    double game_t;           // when (seconds)
    float pulse_lo, pulse_hi;
    double pulse_until;      // a hit pulse plays until then
} RumbleState;

static inline uint16_t rumble_motor(float a, int pct) {
    double v = (double)a * pct / 100.0;
    if (!(v > 0)) return 0;  // (also NaN)
    return v >= 1 ? 65535 : (uint16_t)(v * 65535.0 + 0.5);
}

static inline void rumble_mix(const RumbleState *s, double now, int pct, bool on, uint16_t *lo, uint16_t *hi) {
    float l = 0, h = 0;
    if (on && now - s->game_t < RUMBLE_STALE_S) l = s->game_lo, h = s->game_hi;
    if (on && now < s->pulse_until) {
        if (s->pulse_lo > l) l = s->pulse_lo;
        if (s->pulse_hi > h) h = s->pulse_hi;
    }
    *lo = rumble_motor(l, pct);
    *hi = rumble_motor(h, pct);
}
