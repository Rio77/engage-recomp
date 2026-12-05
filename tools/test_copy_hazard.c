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
    // override via ENGAGE_COPY_HAZARD_FRAMES when unset/default (30 frames, promoted 120 frames)
    CHECK(sizeof(CopyHazardPage) == 16);
    CHECK(copy_hazard_window() == COPY_HAZARD_FRAMES);
    CHECK(copy_hazard_promote_window() == COPY_HAZARD_PROMOTE_FRAMES);
    // GPU async write tracking & non-mutating seq queries
    copy_hazard_read(B + 0x4000, 0x200, 77);
    CHECK(copy_hazard_read_seq(B + 0x4000, 0x200) == 77);
    CHECK(!copy_hazard_dynamic(B + 0x4000, 0x200, 200));
    copy_hazard_write(B + 0x4000, 0x1000, 88);
    CHECK(copy_hazard_write_seq(B + 0x4000, 0x100) == 88);
    CHECK(copy_hazard_write_seq(B + 0x5000, 0x100) == 0);
    // immediate promotion to dynamic quarantine (e.g. after CPU readback sync on GPU copy)
    CHECK(!copy_hazard_dynamic(B + 0x4000, 0x100, 200));
    copy_hazard_promote(B + 0x4000, 0x100, 200);
    CHECK(copy_hazard_dynamic(B + 0x4000, 0x100, 200));
    CHECK(!copy_hazard_dynamic(B + 0x5000, 0x100, 200));
    CHECK(copy_hazard_dynamic(B + 0x4000, 0x100, 200 + COPY_HAZARD_FRAMES + 1));
    CHECK(copy_hazard_dynamic(B + 0x4000, 0x100, 200 + COPY_HAZARD_PROMOTE_FRAMES));
    CHECK(!copy_hazard_dynamic(B + 0x4000, 0x100, 200 + COPY_HAZARD_PROMOTE_FRAMES + 1));
    copy_hazard_reset();
    CHECK(copy_hazard_write_seq(B + 0x4000, 0x100) == 0);
    puts("copy hazard: ok");
    return 0;
}
