// The pre-decoders run at idle priority: when the CPU is busy one of them may not run for seconds. A draw that finds its
// texture half decoded must not depend on it: it gives up soon and decodes the texture itself.
// SPDX-License-Identifier: MIT
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include "../runtime/nvn/vulkan/textures.c"

uint64_t renderer_present_count(void) { return 0; }
uint64_t vk_frame_counter(void) { return 0; }
static void stuck(int s) { (void)s; static const char m[] = "FAIL: waits for a decoder that never runs\n"; (void)!write(2, m, sizeof m - 1); _exit(1); }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
static NvnTexture tex;
static PredecEnt *inflight(void) {
    pthread_mutex_lock(&predec_mu);
    PredecEnt *e = &predec_tab[predec_find_slot_locked(&tex)];
    *e = (PredecEnt){.state = PREDEC_INFLIGHT, .t = &tex, .addr = 0x1000, .total = 64, .job_id = 7, .layers = 1, .levels = 1, .bw = 4, .bh = 4};
    pthread_mutex_unlock(&predec_mu);
    return e;
}
static void *finish_soon(void *arg) {
    PredecEnt *e = arg;
    usleep(1000);
    pthread_mutex_lock(&predec_mu);
    e->state = PREDEC_READY; e->rgba = malloc(64); e->rgba_total = 64; e->full_hash = 5; predec_bytes_cached += 64;
    pthread_cond_broadcast(&predec_done_cond);
    pthread_mutex_unlock(&predec_mu);
    return NULL;
}
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
int main(void) {
    signal(SIGALRM, stuck);
    alarm(3);
    predec_enabled = true;
    uint64_t h = 0;
    PredecEnt *e = inflight();  // a decoder that finishes at once: its result is used
    pthread_t th;
    CHECK(pthread_create(&th, NULL, finish_soon, e) == 0);
    uint8_t *px = predecode_take(&tex, 0x1000, 64, 1, 1, 4, 4, false, &h);
    pthread_join(th, NULL);
    CHECK(px && h == 5);
    free(px);
    e = inflight();             // one that never runs
    double t0 = ms();
    CHECK(!predecode_take(&tex, 0x1000, 64, 1, 1, 4, 4, false, &h));
    CHECK(ms() - t0 < 500);
    CHECK(e->cancelled);        // its result is discarded when it comes
    puts("astc wait: ok");
    return 0;
}
