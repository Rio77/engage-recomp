#pragma once
#include "cpu.h"
void engage_timing_site(Cpu *, uint64_t);
void engage_present_pace(void);
int engage_timing_fps(void);
int engage_timing_vi_hz(void);
void engage_timing_set_fps(int);
void engage_timing_apply(Cpu *);
void engage_timing_apply_dt(Cpu *, double dt_seconds);

static inline int engage_timing_valid_fps(int hz) {
#ifdef _WIN32
    if (hz == 75 || hz == 120) return 1;
#endif
    return hz == 30 || hz == 60;
}
