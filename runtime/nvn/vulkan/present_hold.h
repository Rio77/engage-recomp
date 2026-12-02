// The hold of display-locked presentation (present_timing.c), kept apart to be tested (tools/test_present_hold.c).
//
// Frame `next` is due `cycles` refreshes per frame after frame `last_id`, shown at `last_t` (CLOCK_MONOTONIC ns):
// turn = last_t + (next - last_id) * cycles * refresh. It is presented `after` ns past the refresh before its turn,
// so the compositor shows it on its turn and not one refresh early; ready later than that, it goes at once.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { PRESENT_HOLD, PRESENT_LATE, PRESENT_NO_REFERENCE };

static inline int present_hold(uint64_t last_t, uint64_t last_id, uint64_t next, uint64_t cycles, uint64_t refresh,
                               uint64_t after, uint64_t now, uint64_t *until) {
    if (!last_id || !refresh || !cycles || next <= last_id || next - last_id > 8) return PRESENT_NO_REFERENCE;
    uint64_t turn = last_t + (next - last_id) * cycles * refresh;
    *until = turn - refresh + after;
    if (*until <= now) return PRESENT_LATE;
    if (*until - now > cycles * refresh) return PRESENT_NO_REFERENCE;  // more than a whole frame: a wrong reference
    return PRESENT_HOLD;
}

// After a hold, a newer display time came back: does the turn move (the previous frame missed its refresh)?
static inline bool present_turn_moved(uint64_t turn, uint64_t new_turn, uint64_t refresh) {
    return new_turn > turn + refresh / 2;
}
