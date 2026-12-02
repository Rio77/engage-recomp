// Rumble mixing (runtime/hle/rumble_mix.h): the game's own vibration values and the runtime's hit pulses become the
// two motor speeds SDL takes, scaled by the strength setting; nothing when off or once the values go stale. Each hit
// is a distinct impulse: full strength, then a fade; a hit landing while the last pulse still plays restarts it after
// a short silence, so a fast combo reads as separate impacts instead of one long buzz.
#include <stdio.h>
#include "../runtime/hle/rumble_mix.h"

static int fails;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void) {
    RumbleState s = {0};
    uint16_t lo, hi;
    // nothing playing -> motors off
    rumble_mix(&s, 1.0, 100, true, &lo, &hi); CHECK(lo == 0 && hi == 0);
    // a fresh game value -> both motors, full strength at amplitude 1
    s.game_lo = 1.0f, s.game_hi = 0.5f, s.game_t = 1.0;
    rumble_mix(&s, 1.01, 100, true, &lo, &hi); CHECK(lo == 65535 && hi > 32000 && hi < 33500);
    // strength 50 % halves it
    rumble_mix(&s, 1.01, 50, true, &lo, &hi); CHECK(lo > 32000 && lo < 33500);
    // stale game value (no update for 150 ms) -> off
    rumble_mix(&s, 1.16, 100, true, &lo, &hi); CHECK(lo == 0 && hi == 0);

    // a hit: full strength through the first half, fading in the second, then off
    rumble_hit(&s, 2.0, 0.6f, 0.3f, 0.2f);
    rumble_mix(&s, 2.0, 100, true, &lo, &hi); CHECK(lo > 39000 && lo < 40000 && hi > 19000 && hi < 20000);
    rumble_mix(&s, 2.09, 100, true, &lo, &hi); CHECK(lo > 39000 && lo < 40000);
    rumble_mix(&s, 2.15, 100, true, &lo, &hi); CHECK(lo > 15000 && lo < 25000);  // halfway through the fade
    rumble_mix(&s, 2.21, 100, true, &lo, &hi); CHECK(lo == 0 && hi == 0);

    // a second hit while the first still plays: a short silence, then a new full-strength pulse
    rumble_hit(&s, 3.0, 0.6f, 0.3f, 0.2f);
    rumble_hit(&s, 3.12, 0.6f, 0.3f, 0.2f);
    rumble_mix(&s, 3.13, 100, true, &lo, &hi); CHECK(lo == 0 && hi == 0);
    rumble_mix(&s, 3.12 + RUMBLE_GAP_S + 0.005, 100, true, &lo, &hi); CHECK(lo > 39000 && lo < 40000);
    // ... which then lasts its whole length from the end of the silence
    rumble_mix(&s, 3.12 + RUMBLE_GAP_S + 0.19, 100, true, &lo, &hi); CHECK(lo > 0);
    rumble_mix(&s, 3.12 + RUMBLE_GAP_S + 0.21, 100, true, &lo, &hi); CHECK(lo == 0);
    // a hit after the last pulse ended starts at once, no silence
    rumble_hit(&s, 4.0, 0.6f, 0.3f, 0.2f);
    rumble_mix(&s, 4.0, 100, true, &lo, &hi); CHECK(lo > 39000 && lo < 40000);

    // game value and pulse together: the stronger of each
    s = (RumbleState){0};
    s.game_lo = 0.2f, s.game_hi = 0.9f, s.game_t = 5.0;
    rumble_hit(&s, 5.0, 0.6f, 0.3f, 0.2f);
    rumble_mix(&s, 5.0, 100, true, &lo, &hi); CHECK(lo > 39000 && lo < 40000 && hi > 58000 && hi < 59500);
    // over 100 % strength saturates instead of wrapping
    rumble_mix(&s, 5.0, 200, true, &lo, &hi); CHECK(hi == 65535);
    // disabled -> off whatever is playing
    rumble_mix(&s, 5.0, 100, false, &lo, &hi); CHECK(lo == 0 && hi == 0);
    if (fails) return 1;
    printf("rumble_mix ok\n");
    return 0;
}
