// nvnCommandBufferCopyBufferToBuffer is a GPU operation on the Switch; here it is a CPU copy made while recording. It must
// not change data that recorded or running work still reads in place.
// SPDX-License-Identifier: MIT
#include <stdio.h>
#include "../runtime/nvn/vulkan/copy_hazard.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
#define B 0x71c6f2f000ull
int main(void) {
    // fresh memory: nothing reads it, no wait
    CHECK(copy_hazard_copy(B, 0x9000, 100) == 0);
    CHECK(!copy_hazard_dynamic(B, 0x9000, 100));
    // read in place by submission 7: a copy over it must wait for 7, one next to it must not
    copy_hazard_read(B + 0x1000, 0x500, 7);
    CHECK(copy_hazard_copy(B + 0x20000, 0x100, 100) == 0);
    CHECK(copy_hazard_copy(B, 0x9000, 101) == 7);
    // copied again soon: its draws read private copies from now on
    CHECK(copy_hazard_dynamic(B + 0x1400, 0x10, 101));
    CHECK(copy_hazard_dynamic(B - 0x100, 0x200, 101));
    CHECK(!copy_hazard_dynamic(B + 0x9000, 0x1000, 101));
    // the latest reader of the range counts
    copy_hazard_read(B + 0x20000, 0x100, 9);
    copy_hazard_read(B + 0x21000, 0x100, 8);
    CHECK(copy_hazard_copy(B + 0x20000, 0x2000, 102) == 9);
    // no copies for a while: in place again, and tracked again
    CHECK(!copy_hazard_dynamic(B, 0x9000, 101 + COPY_HAZARD_FRAMES + 1));
    copy_hazard_read(B, 0x100, 5000);
    CHECK(copy_hazard_copy(B, 0x100, 101 + COPY_HAZARD_FRAMES + 2) == 5000);
    CHECK(!copy_hazard_dynamic(B, 0x100, 101 + COPY_HAZARD_FRAMES + 2));
    CHECK(copy_hazard_copy(B, 0x100, 101 + COPY_HAZARD_FRAMES + 3) == 5000 && copy_hazard_dynamic(B, 0x100, 101 + COPY_HAZARD_FRAMES + 3));
    // outside the tracked span: ignored; reset forgets everything
    copy_hazard_read(0x1000, 0x100, 3);
    CHECK(copy_hazard_copy(0x1000, 0x100, 1) == 0 && !copy_hazard_dynamic(0x1000, 0x100, 1));
    copy_hazard_reset();
    CHECK(copy_hazard_copy(B, 0x9000, 9000) == 0 && !copy_hazard_dynamic(B, 0x9000, 9000));
    puts("copy hazard: ok");
    return 0;
}
