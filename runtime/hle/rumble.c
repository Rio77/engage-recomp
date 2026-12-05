// Controller vibration (Game tab > Vibration; larecomp.ini vibration / vibration_strength).
//
// Hits (not in the original game): Combat.ActionAttack's hit callback (<EnterAttack>b__23_2, a delegate: an
// indirect call, so hle_override) adds a pulse for each hit landed (stronger) or guarded; each hit of a combo is its
// own impulse (rumble_mix.h rumble_hit). Strength: Normal 150 %, Strong 200 % of those amplitudes (user's tuning,
// 2026-12-02).
//
// The game's own vibration: App.VibrationManager plays .bnvib files (Data/StreamingAssets/Vibration) through
// VibHandle.Update, which hands each sample to nn::hid::SendVibrationValue - an import of the game, implemented here.
// In this version only the fishing minigame starts one (FishingGameSequence.TickWaitCatch -> OneShot): the
// sound-event table (vibration.xml: CombatIn_Normal, Decide, MenuOpen ...) and PlayByGameSoundEvent are present but
// nothing calls them (no caller in the code, and none logged in play, 2026-12-01). PlayByGameSoundEvent stays
// hooked (an indirect call) so that, should anything call it, it is logged and plays only with vibration on.
//
// Everything stops while the in-game menu has the controls, on a reboot, and when the setting is off.
// Hit pulses gain +0.2 s when ENGAGE_RUMBLE_LONG != 0 (intensity stays unchanged: Normal 150 % and Strong 200 %
// already saturate low-motor output at 65535 on landed hits and Strong's high motor saturates before +15 %).
// A/B: ENGAGE_RUMBLE=0 leaves vibration out whatever the setting (the game's values are dropped as before).
// ENGAGE_RUMBLE_LONG=0 restores the original hit pulse lengths (250 ms / 180 ms).
// ENGAGE_RUMBLE_LOG=1 logs every sound event, hit and the first game values (to tune and to check what the game sends).
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../settings.h"
#include "rumble_mix.h"

#define VM_PLAY_BY_SOUND_EVENT 0x70021c0990ull  // App.VibrationManager::PlayByGameSoundEvent(eventName, time, isLoop)
#define ATTACK_HIT_CALLBACK 0x7002bc3710ull     // Combat.ActionAttack::<EnterAttack>b__23_2(chr)
#define HIT_IS_DUMMY 0x700247cf10ull            // Combat.SignalArgsReaderWriter_Hit::HitIsDummy(ev)

extern SDL_Gamepad *input_gamepad(void);   // runtime/hle/input.c
extern bool menu_input_captured(void);    // runtime/ui/menu.mm

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static RumbleState st;
static int log_on = -1;

static bool rumble_allowed(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_RUMBLE"); on = !e || atoi(e) != 0; }
    return on && g_settings.vibration != VIBRATION_OFF;
}
static bool rumble_log(void) {
    if (log_on < 0) { const char *e = getenv("ENGAGE_RUMBLE_LOG"); log_on = e && atoi(e) != 0; }
    return log_on;
}
static float rumble_hit_extra_s(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_RUMBLE_LONG"); on = !e || atoi(e) != 0; }
    return on ? 0.20f : 0.0f;
}

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

RT_ON_RESET(rumble_reset) {
    pthread_mutex_lock(&lock);
    memset(&st, 0, sizeof st);
    pthread_mutex_unlock(&lock);
}

// nn::hid::SendVibrationValue(const VibrationDeviceHandle &, const VibrationValue &)
// VibrationValue: {float amplitudeLow, frequencyLow, amplitudeHigh, frequencyHigh}. The game sends one per motor
// (left / right handle) per sample: both feed the same two host motors, the stronger wins until the next sample.
HLE_FUNC("_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", hid_send_vibration) {
    const float *v = (const float *)(uintptr_t)c->x[1];
    float lo = v[0], hi = v[2];
    double t = now_s();
    static int nlog;
    if (rumble_log() && (lo > 0 || hi > 0) && nlog < 40) {
        nlog++;
        LOG("[rumble] game value lo %.3f (%.0f Hz) hi %.3f (%.0f Hz)\n", lo, v[1], hi, v[3]);
    }
    pthread_mutex_lock(&lock);
    if (t - st.game_t > 0.004) st.game_lo = st.game_hi = 0;  // (a new sample: left and right of the last one combine)
    if (lo > st.game_lo) st.game_lo = lo;
    if (hi > st.game_hi) st.game_hi = hi;
    st.game_t = t;
    pthread_mutex_unlock(&lock);
    c->x[0] = 0;
}

static void call_original(Cpu *c, uint64_t addr) {  // the recompiled function itself (guest_call would come back here)
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    dispatch_lookup(addr)(c);
    c->x[30] = lr;
}

static void vm_play_by_sound_event(Cpu *c) {
    char name[64] = "";
    uint64_t s = c->x[1];  // System.String: int length at +0x10, UTF-16 from +0x14
    if (s) {
        int32_t n = *(const int32_t *)(uintptr_t)(s + 0x10);
        const uint16_t *w = (const uint16_t *)(uintptr_t)(s + 0x14);
        int i = 0;
        for (; i < n && i < 63; i++) name[i] = w[i] < 128 ? (char)w[i] : '?';
        name[i] = 0;
    }
    bool pass = rumble_allowed();
    if (rumble_log()) LOG("[rumble] sound event %s -> %s\n", name, pass ? "plays" : "skipped");
    if (pass) call_original(c, VM_PLAY_BY_SOUND_EVENT);
}

// The callback (chr = x1): when the attack animation was skipped ahead to its last hit ([this+0x59], set by
// <EnterAttack>b__23_0), a "dummy" hit signal (SignalArgsReaderWriter_Hit.HitIsDummy([chr+0xc8])) is dropped by the
// game - no pulse for it either. Every other call handles the current phase: all damage in combat (melee, magic,
// bows, combos, Engage attacks such as Marth's multi-hit rush, whose dummy hits advance the phase) goes through
// here to ActionAttack.Hit, the only caller of ActionDamage for a landed hit.
static void attack_hit_callback(Cpu *c) {
    uint64_t self = c->x[0], chr = c->x[1];
    uint32_t phase = 0;
    uint64_t ph = self ? *(const uint64_t *)(uintptr_t)(self + 0x20) : 0;  // (the callback's own test: [[this+0x20]+0x24])
    if (ph) phase = *(const uint32_t *)(uintptr_t)(ph + 0x24);
    bool dropped = false;
    if (self && chr && *(const uint8_t *)(uintptr_t)(self + 0x59)) {
        uint64_t x0 = c->x[0], x1 = c->x[1], lr = c->x[30];
        c->x[0] = *(const uint64_t *)(uintptr_t)(chr + 0xc8), c->x[1] = 0;
        guest_call(c, HIT_IS_DUMMY);
        dropped = c->x[0] & 1;
        c->x[0] = x0, c->x[1] = x1, c->x[30] = lr;
    }
    call_original(c, ATTACK_HIT_CALLBACK);
    if (!rumble_allowed()) return;
    float lo = 0, hi = 0, len = 0;
    if (!dropped && (phase & 0x8)) lo = 0.75f, hi = 0.45f, len = 0.25f;            // a hit lands
    else if (!dropped && (phase & 0x104)) lo = 0.35f, hi = 0.25f, len = 0.18f;   // guarded
    if (len > 0) len += rumble_hit_extra_s();
    double t = now_s();
    if (rumble_log())
        LOG("[rumble] t=%.3f hit phase %#x%s -> pulse %.2f/%.2f %.0f ms\n", t, phase, dropped ? " (dropped dummy)" : "",
            lo, hi, len * 1000);
    if (len <= 0) return;
    pthread_mutex_lock(&lock);
    rumble_hit(&st, t, lo, hi, len);
    pthread_mutex_unlock(&lock);
}

__attribute__((constructor)) static void rumble_register(void) {
    hle_override(VM_PLAY_BY_SOUND_EVENT, vm_play_by_sound_event, "VibrationManager.PlayByGameSoundEvent");
    hle_override(ATTACK_HIT_CALLBACK, attack_hit_callback, "ActionAttack.<EnterAttack>b__23_2");
}

// Once per presented frame (runtime/hle/input.c input_frame): the motors follow the mix; SDL is only called when the
// speeds change or to renew the duration (a lost frame never leaves a motor running: 200 ms at most).
void rumble_frame(void) {
    SDL_Gamepad *pad = input_gamepad();
    if (!pad) return;
    static uint16_t last_lo, last_hi;
    static double last_t;
    double t = now_s();
    uint16_t lo, hi;
    pthread_mutex_lock(&lock);
    rumble_mix(&st, t, g_settings.vibration_strength, rumble_allowed() && !menu_input_captured(), &lo, &hi);
    pthread_mutex_unlock(&lock);
    if (lo == last_lo && hi == last_hi && (!(lo | hi) || t - last_t < 0.1)) return;
    SDL_RumbleGamepad(pad, lo, hi, lo | hi ? 200 : 0);
    last_lo = lo, last_hi = hi, last_t = t;
}
