// Rumble mixing for runtime/hle/rumble.c: the game's own vibration (nn::hid::SendVibrationValue: an amplitude for
// the low and the high band, refreshed every few ms while a vibration file plays) and the runtime's combat-hit pulses
// become the two motor speeds SDL takes (low = large motor, high = small one), each the stronger of the two sources,
// scaled by the strength setting (percent) and saturated. A game value not refreshed for RUMBLE_STALE_S seconds
// counts as stopped (the game stops sending when its vibration ends or the game stalls).
//
// A hit pulse is an impulse: full strength for the first half of its length, then a linear fade to nothing. A hit that
// lands while the last pulse is still playing (combos: hits ~0.25 s apart, shorter than a pulse) restarts it after
// RUMBLE_GAP_S of silence - extending the old pulse instead made a fast combo one long buzz, the later hits unfelt.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define RUMBLE_STALE_S 0.1
#define RUMBLE_GAP_S 0.04

typedef struct {
    float game_lo, game_hi;  // last value the game sent
    double game_t;           // when (seconds)
    float pulse_lo, pulse_hi;
    double pulse_start, pulse_len;  // the hit pulse plays from pulse_start for pulse_len seconds
} RumbleState;

static inline void rumble_hit(RumbleState *s, double now, float lo, float hi, float len) {
    bool playing = s->pulse_len > 0 && now < s->pulse_start + s->pulse_len;  // (or still in its silence)
    s->pulse_lo = lo, s->pulse_hi = hi, s->pulse_len = len;
    s->pulse_start = playing ? now + RUMBLE_GAP_S : now;
}

static inline double rumble_envelope(const RumbleState *s, double now) {
    double t = now - s->pulse_start, half = s->pulse_len / 2;
    if (!(s->pulse_len > 0) || t < 0 || t >= s->pulse_len) return 0;
    return t < half ? 1 : (s->pulse_len - t) / half;
}

static inline uint16_t rumble_motor(float a, int pct) {
    double v = (double)a * pct / 100.0;
    if (!(v > 0)) return 0;  // (also NaN)
    return v >= 1 ? 65535 : (uint16_t)(v * 65535.0 + 0.5);
}

static inline void rumble_mix(const RumbleState *s, double now, int pct, bool on, uint16_t *lo, uint16_t *hi) {
    float l = 0, h = 0;
    if (on && now - s->game_t < RUMBLE_STALE_S) l = s->game_lo, h = s->game_hi;
    double e = on ? rumble_envelope(s, now) : 0;
    if (e > 0) {
        if (s->pulse_lo * e > l) l = (float)(s->pulse_lo * e);
        if (s->pulse_hi * e > h) h = (float)(s->pulse_hi * e);
    }
    *lo = rumble_motor(l, pct);
    *hi = rumble_motor(h, pct);
}
