// Radial stick dead zone (runtime/hle/stick_deadzone.h): a resting stick reads 0, the edge still reaches full tilt,
// and the direction is kept.
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/hle/stick_deadzone.h"

static int fails;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

int main(void) {
    int32_t x, y;
    // rest noise inside a 10 % zone -> 0
    x = 1500, y = -2000; stick_deadzone(&x, &y, 10); CHECK(x == 0 && y == 0);
    // just past the zone -> small, not a jump
    x = 3600, y = 0; stick_deadzone(&x, &y, 10); CHECK(x > 0 && x < 1000 && y == 0);
    // full tilt stays full tilt
    x = 32767, y = 0; stick_deadzone(&x, &y, 10); CHECK(x >= 32700 && y == 0);
    x = 0, y = -32767; stick_deadzone(&x, &y, 10); CHECK(y <= -32700 && x == 0);
    // diagonal keeps its direction
    x = 20000, y = 20000; stick_deadzone(&x, &y, 10); CHECK(x == y && x > 15000 && x <= 32767);
    // 0 % = off: values untouched
    x = 1500, y = -2000; stick_deadzone(&x, &y, 0); CHECK(x == 1500 && y == -2000);
    if (fails) return 1;
    printf("stick_deadzone ok\n");
    return 0;
}
