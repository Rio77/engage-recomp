// Display-locked presentation (runtime/nvn/vulkan/present_hold.h): when a frame ready early is held, and when it is
// presented at once.
#include <stdio.h>
#include "../runtime/nvn/vulkan/present_hold.h"

static int fails;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void) {
    const uint64_t R = 16666667, A = 1500000;  // a 60 Hz refresh, held frames go 1.5 ms after a refresh
    uint64_t until;
    // frame 11 after frame 10 shown at t=1 s, 2 refreshes per frame: its turn is 1 s + 2R, held to 1 s + R + 1.5 ms
    CHECK(present_hold(1000000000, 10, 11, 2, R, A, 1000000000 + 5000000, &until) == PRESENT_HOLD);
    CHECK(until == 1000000000 + R + A);
    // two frames on (frame 11's display not back yet): 4 refreshes after frame 10
    CHECK(present_hold(1000000000, 10, 12, 2, R, A, 1000000000 + 40000000, &until) == PRESENT_HOLD);
    CHECK(until == 1000000000 + 3 * R + A);
    // ready after that point: late, at once
    CHECK(present_hold(1000000000, 10, 11, 2, R, A, 1000000000 + R + A + 1, &until) == PRESENT_LATE);
    // 3 refreshes per frame (90 Hz panel at 30 fps)
    const uint64_t R90 = 11111111;
    CHECK(present_hold(2000000000, 5, 6, 3, R90, A, 2000000000, &until) == PRESENT_HOLD);
    CHECK(until == 2000000000 + 2 * R90 + A);
    // no reference, a reference too far back, or a frame already shown: no hold
    CHECK(present_hold(0, 0, 1, 2, R, A, 5, &until) == PRESENT_NO_REFERENCE);
    CHECK(present_hold(1000000000, 10, 30, 2, R, A, 1000000000, &until) == PRESENT_NO_REFERENCE);
    CHECK(present_hold(1000000000, 10, 10, 2, R, A, 1000000000, &until) == PRESENT_NO_REFERENCE);
    // a hold longer than a whole frame means the reference is wrong (clock jump): no hold
    CHECK(present_hold(1000000000, 10, 11, 2, R, A, 1000000000 - 30000000, &until) == PRESENT_NO_REFERENCE);
    // recheck: the previous frame came back a refresh later than assumed -> the turn moves; the same time -> stands
    CHECK(present_turn_moved(1000000000 + 2 * R, 1000000000 + 3 * R, R));
    CHECK(!present_turn_moved(1000000000 + 2 * R, 1000000000 + 2 * R + 200000, R));
    if (fails) return 1;
    printf("present_hold ok\n");
    return 0;
}
