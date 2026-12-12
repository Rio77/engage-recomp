#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "engage_timing.h"
#include "settings.h"
Settings g_settings = {.engage_fps = 60};
static uint64_t guest_interval;
void guest_call(Cpu *c, uint64_t address) { guest_interval = c->x[0]; (void)address; }

void rt_fatal_trace(void) { exit(99); }

int main(int argc, char **argv) {
    assert(argc == 2);
    int hz = atoi(argv[1]);
    Cpu c = {0};
    c.x[19] = 7;
    engage_timing_site(&c, 0x32f92d4);
    assert(c.x[19] == (hz == 30 ? 2 : 1));
    assert(engage_timing_vi_hz() == (hz > 60 ? hz : 60));
    const uint64_t sites[] = {0x2a5e870, 0x2a5e8d0, 0x2a5e930, 0x2a5e990};
    for (int i = 0; i < 4; ++i) {
        float initial = 4.0f, result;
        c.x[0] = 0x1234;
        memcpy(&c.v[0], &initial, sizeof initial);
        engage_timing_site(&c, sites[i]);
        memcpy(&result, &c.v[0], sizeof result);
        float scale = 30.0f / hz;
        if (i == 1 || i == 2) scale *= scale;
        assert(fabsf(result - initial * scale) < 0.000001f);
        assert(c.x[0] == 0x1234);
        float power = i == 1 || i == 2 ? hz * hz : hz;
        assert(fabsf(result * power - initial * (i == 1 || i == 2 ? 900 : 30)) < 0.001f);
    }
    for (int i = 0; i < 32; ++i) engage_timing_apply_dt(&c, 1.25 / hz);
    float scaled = 1.0f;
    memcpy(&c.v[0], &scaled, sizeof scaled);
    engage_timing_site(&c, sites[0]);
    memcpy(&scaled, &c.v[0], sizeof scaled);
    const char *dynamic = getenv("ENGAGE_DYNAMIC_TIMING");
    float expected = hz == 30 ? 1.0f : (dynamic && !strcmp(dynamic, "0") ? 30.0f : 37.5f) / hz;
    assert(fabsf(scaled - expected) < 0.00001f);
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (int i = 0; i < 10; ++i) engage_present_pace();
    clock_gettime(CLOCK_MONOTONIC, &end);
    double elapsed = end.tv_sec - start.tv_sec + (end.tv_nsec - start.tv_nsec) / 1e9;
    if (hz == 30) assert(elapsed >= 0.29);
    int next = hz == 30 ? 60 : 30;
    engage_timing_set_fps(next);
    engage_timing_apply_dt(&c, 1.0 / next);
    assert(guest_interval == (next == 30 ? 2 : 1));
    assert(engage_timing_fps() == next && engage_timing_vi_hz() == 60);
    return 0;
}
