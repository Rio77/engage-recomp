// Rumble mixing (runtime/hle/rumble_mix.h): the game's own vibration values and the runtime's hit pulses become the
// two motor speeds SDL takes, scaled by the strength setting; nothing when off or once the values go stale.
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
    // a hit pulse while it lasts, then off
    s.pulse_lo = 0.6f, s.pulse_hi = 0.3f, s.pulse_until = 2.1;
    rumble_mix(&s, 2.0, 100, true, &lo, &hi); CHECK(lo > 39000 && lo < 40000 && hi > 19000 && hi < 20000);
    rumble_mix(&s, 2.2, 100, true, &lo, &hi); CHECK(lo == 0 && hi == 0);
    // game value and pulse together: the stronger of each
    s.game_lo = 0.2f, s.game_hi = 0.9f, s.game_t = 3.0, s.pulse_until = 3.1;
    rumble_mix(&s, 3.0, 100, true, &lo, &hi); CHECK(lo > 39000 && lo < 40000 && hi > 58000 && hi < 59500);
    // over 100 % strength saturates instead of wrapping
    rumble_mix(&s, 3.0, 200, true, &lo, &hi); CHECK(hi == 65535);
    // disabled -> off whatever is playing
    rumble_mix(&s, 3.0, 100, false, &lo, &hi); CHECK(lo == 0 && hi == 0);
    if (fails) return 1;
    printf("rumble_mix ok\n");
    return 0;
}
