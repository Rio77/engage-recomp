#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#endif
#include <time.h>
// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <nmmintrin.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "../../guest_mem.h"
#include "../../kernel.h"
#include "copy_hazard.h"
#include "shaders.h"
#include "vk.h"
#include "../output_scale.h"
#include "../renderer.h"
#include "../../settings.h"
#include "../../engage_timing.h"

// Why draws / dispatches are skipped (the stats line breaks stat_skipped down; the first few of each are logged).
enum { SK_CS_PROG, SK_CS_DEBUG, SK_NO_PROG, SK_PROG, SK_PROG_MIRROR, SK_FS_LIST, SK_POT, SK_TOPO, SK_PIPE, SK_CURSOR, SK_BAD_IB, SK_N };
static const char *const skip_names[SK_N] = {"compute shader", "LARECOMP_SKIP_CS", "no program", "program", "program (mirror)",
                                             "LARECOMP_SKIP_FSHASH", "pot glow", "topology", "pipeline", "item cursor",
                                             "invalid index buffer"};
static uint64_t stat_skip_why[SK_N];
static int skip_logged[SK_N];
#define SKIP(why, ...) do { stat_skipped++; stat_skip_why[why]++; \
        if (skip_logged[why] < 5) { skip_logged[why]++; LOG("[skip] %s: ", skip_names[why]); LOG(__VA_ARGS__); } return; } while (0)
static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_upload_bytes;
static uint64_t prof_submit_cpu;
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits, cum_passes, cum_upload_bytes, cum_submit_cpu;  // (profiling) never reset: hitch + frametime log
static int ft_log_on = -1;
static FILE *ft_log_fp;
static pthread_mutex_t ft_log_lock = PTHREAD_MUTEX_INITIALIZER;
static inline bool ft_enabled(void) {
    int on = __atomic_load_n(&ft_log_on, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *p = getenv("LARECOMP_FRAMETIME_LOG");
        on = (p && p[0]) ? 1 : 0;
        __atomic_store_n(&ft_log_on, on, __ATOMIC_RELAXED);
    }
    return on != 0;
}
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
static _Atomic uint64_t xlat_hits, xlat_misses, xlat_ns;  // (translations: cache/xlat, below)
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#define SUBS 8
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    uint64_t seq;
    VkDescriptorPool pools[16];
    int npools, cur_pool;
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last submitted
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    uint64_t elapsed = SDL_GetTicksNS() - t0;
    __atomic_fetch_add(&stat_wait_ns, elapsed, __ATOMIC_RELAXED);
    __atomic_fetch_add(&cum_wait, elapsed, __ATOMIC_RELAXED);
    wait_account(elapsed);
    if (r == VK_TIMEOUT) LOG("[vk] GPU did not finish submission %llu within 10 s (device lost?)\n", (unsigned long long)seq);
    else if (r == VK_SUCCESS) cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing: the game's own 30 fps mode when we can't hold 60
// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks its mode from these counters (GPU time per frame), as on the Switch;
// but our frames can be slow for reasons its GPU time doesn't show (command translation, a slower CPU). So each
// presented frame's busy time is measured (present to present, minus the time the presenting thread was blocked in
// kernel waits and sleeps: idle - the game waits for vsync through its own threads); when
// frames don't fit 60 (12 of the last 60 over 16.2 ms), the counters report a frame of at least PACE_SLOW_NS: the game
// takes its 30 fps mode, at full speed. Back to the real times after 2 s with headroom (busy under 13 ms on average,
// at most 2 of the last 60 frames over). The game itself also tries 60 again now and then.
// LARECOMP_PACE=0: off.
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
extern __thread uint64_t g_guest_sleep_ns;
extern __thread uint64_t g_guest_vsync_wait_ns, g_guest_object_wait_ns;
extern __thread uint64_t g_guest_cond_wait_ns, g_guest_mutex_wait_ns, g_guest_arbiter_wait_ns;
static bool pace_slow;
static uint64_t stat_pace_over;

void vk_pace_frame(uint64_t frame) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_PACE"); on = e && atoi(e) != 0; }
    static __thread uint64_t last, last_wait, last_sleep, last_vsync, last_object;
    static uint8_t over[60];
    static int idx, nover, calm;
    static double avg;  // busy ms, moving average (~20 frames)
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
    uint64_t sleep = g_guest_sleep_ns - last_sleep;
    uint64_t vsync = g_guest_vsync_wait_ns - last_vsync;
    uint64_t object = g_guest_object_wait_ns - last_object;
    bool first = !last;
    last = now, last_wait = w;
    last_sleep = g_guest_sleep_ns;
    last_vsync = g_guest_vsync_wait_ns;
    last_object = g_guest_object_wait_ns;
    if (first || p > 100000000ull) return;  // (loading, a hitch: not a pace)
    double busy = (p > wt ? p - wt : 0) / 1e6;
    avg = avg ? avg + (busy - avg) * 0.05 : busy;
    static int log = -1;  // LARECOMP_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("LARECOMP_LOG_PACE") != NULL;
#ifdef _WIN32
    static __thread FILE *cpu_trace;
    static __thread bool cpu_trace_initialized;
    if (!cpu_trace_initialized) {
        cpu_trace_initialized = true;
        const char *path = getenv("ENGAGE_TEST_CPU_LOG");
        if (path && *path) {
            cpu_trace = fopen(path, "a");
            if (cpu_trace) {
                setvbuf(cpu_trace, NULL, _IOFBF, 32768);
                fprintf(cpu_trace, "frame,tid,mono_ns,cpu_ns,blocked_ns,sleep_ns,vi_ns,object_ns,cond_total_ns,mutex_total_ns,arbiter_total_ns\n");
            }
        }
    }
    if (cpu_trace) {
        extern uint64_t plat_thread_cpu_ns(void);
        extern uint32_t plat_thread_native_id(void);
        fprintf(cpu_trace, "%llu,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            (unsigned long long)frame, plat_thread_native_id(),
            (unsigned long long)now, (unsigned long long)plat_thread_cpu_ns(),
            (unsigned long long)wt, (unsigned long long)sleep,
            (unsigned long long)vsync, (unsigned long long)object,
            (unsigned long long)g_guest_cond_wait_ns, (unsigned long long)g_guest_mutex_wait_ns,
            (unsigned long long)g_guest_arbiter_wait_ns);
        if (frame % 120 == 0) fflush(cpu_trace);
    }
#endif
    if (log) LOG("[pace] frame %llu period %.2f blocked %.2f busy %.2f sleep %.2f vi %.2f object %.2f ms\n",
                 (unsigned long long)frame, p / 1e6, wt / 1e6, busy, sleep / 1e6, vsync / 1e6, object / 1e6);
    int o = busy > 16.2;
    stat_pace_over += o;
    nover += o - over[idx];
    over[idx] = (uint8_t)o;
    idx = (idx + 1) % 60;
    if (!on) return;  // (measured and counted all the same: LARECOMP_LOG_PACE, the stats)
    if (!pace_slow && nover >= 12) {
        pace_slow = true, calm = 0;
        LOG("[pace] frames don't fit 60 fps (%d of the last 60 over 16.2 ms busy): the game's 30 fps mode\n", nover);
    } else if (pace_slow) {
        // headroom: busy well under a 60 fps frame on average, hardly a frame over (single spikes are normal play)
        calm = avg < 13.0 && nover <= 2 ? calm + 1 : 0;
        if (calm >= 120) {
            pace_slow = false, nover = 0;
            memset(over, 0, sizeof over);
            LOG("[pace] 2 s with headroom: back to the game's own choice\n");
        }
    }
}

// a pair's end counter (the 16 bytes after its start) is at least PACE_SLOW_NS after it while pace_slow
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (!pace_slow || !start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], gpu);
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static uint64_t g_last_gpu_buf_copy_seq;

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done
    uint64_t last = __atomic_load_n(&g_last_gpu_buf_copy_seq, __ATOMIC_ACQUIRE);
    if (last && done >= last)
        __atomic_compare_exchange_n(&g_last_gpu_buf_copy_seq, &last, 0, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    pthread_mutex_lock(&cq_lock);
    for (int i = 0; i < SUBS; i++) if (cq[i].n && cq[i].seq <= done) cq_resolve(i);
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        vk_wait_seq(s->seq);
        cq_resolve_done(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
                prof_gpu += (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod);
            s->ts = false;
        }
        for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
        s->cur_pool = 0;
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = false;
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    *begun = true;
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
static void dyn_defaults(VkCommandBuffer cb);
static bool g_need_full_barrier = true;
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        dyn_defaults(s->main);  // Phase 6: satisfy Vulkan dynamic-state VUIDs (e.g. STENCIL_OP when stencil disabled)
        g_need_full_barrier = true;
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) vkCmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof && prof_qp) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
    }
    return s->main;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
    }
    return s->upload;
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    // Only clear g_need_full_barrier when barrier is recorded into the main command buffer;
    // barriers on s->upload must not clear pending full barriers needed by s->main.
    Sub *s = sub();
    if (s->main_begun && cb == s->main) g_need_full_barrier = false;
}

// Phase 7: targeted barrier between consecutive graphics render passes (avoids stalling compute/transfer/host
// when no non-graphics work ran since the previous pass). Rollback: ENGAGE_FULL_PASS_BARRIER=1.
static bool g_pass_wrote_shader;
static bool g_pass_wrote_color = true;
static bool g_pass_wrote_depth = true;
static bool g_pass_read_depth;  // the pass sampled its depth attachment (depth EQUAL variant)
static bool g_pass_wrote_clear = true;
static void vk_pass_barrier(VkCommandBuffer cb) {
    static int force_full = -1;
    if (force_full < 0) force_full = getenv("ENGAGE_FULL_PASS_BARRIER") != NULL;
    if (force_full || g_need_full_barrier) {
        vk_full_barrier(cb);
        g_pass_wrote_shader = false;
        g_pass_wrote_color = true;
        g_pass_wrote_depth = true;
        g_pass_read_depth = false;
        g_pass_wrote_clear = true;
        return;
    }
    VkPipelineStageFlags2 src_stages = 0;
    VkAccessFlags2 src_access = 0;
    if (g_pass_wrote_color) {
        src_stages |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        src_access |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (g_pass_wrote_depth) {
        src_stages |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        src_access |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (g_pass_read_depth) src_stages |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    if (g_pass_wrote_clear) src_stages |= VK_PIPELINE_STAGE_2_CLEAR_BIT;
    if (g_pass_wrote_shader) {
        src_stages |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
        src_access |= VK_ACCESS_2_SHADER_WRITE_BIT;
    }
    g_pass_wrote_shader = false;
    g_pass_wrote_color = false;
    g_pass_wrote_depth = false;
    g_pass_read_depth = false;
    g_pass_wrote_clear = false;
    if (!src_stages) return;
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src_stages,
        .srcAccessMask = src_access,
        .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                         VK_ACCESS_2_SHADER_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                         VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
    };
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n;
#define GP_MAX 4096
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
static int gp_per_draw = -1;  // LARECOMP_GPUPROF_DRAWS=1: a mark before every draw, and the time per fragment shader
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= GP_MAX - 1) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void vk_gpuprof_mark_end(VkCommandBuffer cb) {
    if (g_gpuprof_frame) gp_mark(cb, "(present end)");
}
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    static uint64_t t[GP_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof(uint64_t) * (size_t)gp_n, t, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        // (per-draw mode: the draws' rows are summed per fragment shader below; each pass row then holds only what comes
        // before its first draw)
        static struct { uint64_t fs; double ms; int n; } agg[256];
        int nagg = 0;
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            unsigned long long fs;
            if (gp_per_draw > 0 && sscanf(gp_label[i], "draw fs %llx", &fs) == 1) {
                int k = 0;
                while (k < nagg && agg[k].fs != fs) k++;
                if (k == nagg && nagg < 256) { agg[nagg].fs = fs; agg[nagg].ms = 0; agg[nagg].n = 0; nagg++; }
                if (k < nagg) { agg[k].ms += ms; agg[k].n++; }
                continue;
            }
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
        for (int a = 0; a < nagg; a++)  // (largest first)
            for (int b = a + 1; b < nagg; b++)
                if (agg[b].ms > agg[a].ms) { __typeof__(agg[0]) x = agg[a]; agg[a] = agg[b]; agg[b] = x; }
        for (int a = 0; a < nagg && a < 20; a++)
            LOG("[gpuprof] fs %016llx: %6.3f ms %5.1f%% over %d draws\n", (unsigned long long)agg[a].fs, agg[a].ms,
                100 * agg[a].ms / (total > 0 ? total : 1), agg[a].n);
    }
    gp_n = 0;
}

static void flush_pending_clears(void);

static void alias_collect_dead(bool force);

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    flush_pending_clears();
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    VK_CHECK(vkEndCommandBuffer(s->main));
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
#ifdef __linux__
        struct timespec cpu_time;
        uint64_t cpu0 = 0;
        bool measure_cpu = prof || ft_enabled();
        if (measure_cpu) { clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_time); cpu0 = (uint64_t)cpu_time.tv_sec * 1000000000ull + cpu_time.tv_nsec; }
#endif
        VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, VK_NULL_HANDLE);
#ifdef __linux__
        if (measure_cpu) {
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_time);
            uint64_t dcpu = (uint64_t)cpu_time.tv_sec * 1000000000ull + cpu_time.tv_nsec - cpu0;
            if (prof) prof_submit_cpu += dcpu;
            __atomic_fetch_add(&cum_submit_cpu, dcpu, __ATOMIC_RELAXED);
        }
#endif
        if (sr == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
        VK_CHECK(sr);
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    pthread_mutex_unlock(&seq_lock);
    cur_sub = (cur_sub + 1) % SUBS;
    stat_flushes++;
    __atomic_fetch_add(&cum_submits, 1, __ATOMIC_RELAXED);
    ring_retire();
    vk_collect_dead();
    alias_collect_dead(false);
}

// One guest thread at a time in the backend. Every NVN queue submits on the guest thread that owns it, and Three Houses
// uses more than one, but the backend keeps a single set of execution state (subs[] and their open command buffers,
// the bound state `st`, the render pass): two threads in it at once recorded into a command buffer the other had just
// ended (vkCmdCopyBufferToImage outside the recording state; vkEndCommandBuffer -13). Recursive: execution submits,
// presenting draws. Only GPU waits happen inside, never a wait on another guest thread.
static pthread_mutex_t backend_mu;
static pthread_once_t backend_mu_once = PTHREAD_ONCE_INIT;
static void backend_mu_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&backend_mu, &a);
    pthread_mutexattr_destroy(&a);
}
static _Thread_local int backend_lock_depth;
static atomic_bool backend_stopping;
void vk_backend_lock(void) {
    pthread_once(&backend_mu_once, backend_mu_init);
    pthread_mutex_lock(&backend_mu);
    backend_lock_depth++;
}
void vk_backend_unlock(void) {
    backend_lock_depth--;
    pthread_mutex_unlock(&backend_mu);
}
bool vk_backend_stop(uint64_t timeout_ms) {
    pthread_once(&backend_mu_once, backend_mu_init);
    atomic_store_explicit(&backend_stopping, true, memory_order_release);
    uint64_t deadline = SDL_GetTicksNS() + timeout_ms * 1000000ull;
    for (;;) {
        if (pthread_mutex_trylock(&backend_mu) == 0) {
            backend_lock_depth++;
            return true;
        }
        if (SDL_GetTicksNS() >= deadline) return false;
        SDL_Delay(1);
    }
}

// The work queue's worker needs the backend lock: a thread that owns it can never wait for the queue to empty.
// ENGAGE_DRAIN_GUARD=0: it waits anyway (old behaviour, deadlocks when the queue is busy).
static bool drain_guard_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_DRAIN_GUARD"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on != 0;
}

void renderer_submit_now(void) {
    vk_backend_lock();
    vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vk_backend_unlock();
}

// ---- Phase 2: Dedicated asynchronous Vulkan execution & submission worker ----
// Offloads exec_list recording, descriptor updates, texture uploads, and vkQueueSubmit2
// off the guest CPU thread while strictly preserving NVN FIFO submission/fence ordering.
typedef enum { VK_WORK_EXEC = 1, VK_WORK_SUBMIT = 2, VK_WORK_FENCE = 3, VK_WORK_PRESENT = 4 } VkWorkKind;
typedef struct {
    VkWorkKind kind;
    uint64_t handle;
    const void *commands;
    uint64_t token;
    uint64_t epoch;
    NvnTexture *pres_tex;
    uint64_t pres_guest_ns;
    int pres_crop[4];
    uint32_t pres_w, pres_h;
    bool pres_menu_test;
} VkWorkItem;

#define VK_WORK_CAP 2048u
static VkWorkItem vk_work_q[VK_WORK_CAP];
static uint32_t vk_work_head, vk_work_tail, vk_work_count;
static bool vk_work_busy;
static uint64_t vk_present_enqueued, vk_present_done;
static pthread_mutex_t vk_work_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vk_work_not_empty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t vk_work_not_full = PTHREAD_COND_INITIALIZER;
static pthread_cond_t vk_work_idle_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t vk_work_present_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t vk_work_fence_cv;
static pthread_once_t vk_work_once = PTHREAD_ONCE_INIT;
static _Thread_local bool vk_in_worker;

static void backend_execute_acquired(const void *commands, uint64_t handle);
uint64_t renderer_fence_seq(void);
extern void nvn_sync_set_seq_token(uint64_t guest, uint64_t token, uint64_t epoch, uint64_t seq);

bool vk_async_submit_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_VK_ASYNC_SUBMIT");
        on = (e && strcmp(e, "0") == 0) ? 0 : 1;
    }
    return on != 0;
}

static bool present_async_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_PRESENT_ASYNC");
        on = (e && atoi(e) == 0) ? 0 : 1;
    }
    return on != 0;
}

static bool skip_unwind_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_VK_SKIP_UNWIND"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on != 0;
}

static inline bool vk_unwinding(void) {
    extern volatile int g_rt_unwind __attribute__((weak));
    return &g_rt_unwind && g_rt_unwind != 0;
}

static void *vk_work_loop(void *arg) {
    (void)arg;
    vk_in_worker = true;
    for (;;) {
        pthread_mutex_lock(&vk_work_mu);
        while (vk_work_count == 0) {
            vk_work_busy = false;
            pthread_cond_broadcast(&vk_work_idle_cv);
            pthread_cond_wait(&vk_work_not_empty, &vk_work_mu);
        }
        vk_work_busy = true;
        VkWorkItem item = vk_work_q[vk_work_head];
        vk_work_head = (vk_work_head + 1u) % VK_WORK_CAP;
        vk_work_count--;
        pthread_cond_signal(&vk_work_not_full);
        pthread_mutex_unlock(&vk_work_mu);

        bool unwinding = skip_unwind_on() && vk_unwinding();
        if (item.kind == VK_WORK_EXEC) {
            if (!unwinding) backend_execute_acquired(item.commands, item.handle);
        } else if (item.kind == VK_WORK_SUBMIT) {
            if (!unwinding) renderer_submit_now();
        } else if (item.kind == VK_WORK_FENCE) {
            uint64_t fseq = 0;
            if (!unwinding) {
                vk_backend_lock();
                fseq = renderer_fence_seq();
                vk_backend_unlock();
            }
            nvn_sync_set_seq_token(item.handle, item.token, item.epoch, fseq);
            pthread_mutex_lock(&vk_work_mu);
            pthread_cond_broadcast(&vk_work_fence_cv);
            pthread_mutex_unlock(&vk_work_mu);
        } else if (item.kind == VK_WORK_PRESENT) {
            if (!unwinding) {
                vk_backend_lock();
                vk_present_worker_exec(item.pres_tex, item.pres_crop, item.pres_w, item.pres_h,
                                       item.token, item.pres_guest_ns, item.pres_menu_test);
                vk_backend_unlock();
            }
            pthread_mutex_lock(&vk_work_mu);
            vk_present_done++;
            pthread_cond_broadcast(&vk_work_present_cv);
            pthread_mutex_unlock(&vk_work_mu);
            extern int menu_take_pending_reboot(void) __attribute__((weak));
            int rk = menu_take_pending_reboot ? menu_take_pending_reboot() : 0;
            if (rk) rt_request_reboot(rk);
        }
    }
    return NULL;
}

static void vk_work_init(void) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
#ifdef __linux__
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&vk_work_fence_cv, &attr);
    pthread_condattr_destroy(&attr);
    pthread_t th;
    if (pthread_create(&th, NULL, vk_work_loop, NULL) == 0) pthread_detach(th);
}

static void vk_work_push(const VkWorkItem *item) {
    pthread_once(&vk_work_once, vk_work_init);
    pthread_mutex_lock(&vk_work_mu);
    while (vk_work_count == VK_WORK_CAP) pthread_cond_wait(&vk_work_not_full, &vk_work_mu);
    vk_work_q[vk_work_tail] = *item;
    vk_work_tail = (vk_work_tail + 1u) % VK_WORK_CAP;
    vk_work_count++;
    pthread_cond_signal(&vk_work_not_empty);
    pthread_mutex_unlock(&vk_work_mu);
}

void vk_async_drain(void) {
    if (vk_in_worker || (backend_lock_depth > 0 && drain_guard_on())) return;
    pthread_once(&vk_work_once, vk_work_init);
    pthread_mutex_lock(&vk_work_mu);
    while (vk_work_count > 0 || vk_work_busy) pthread_cond_wait(&vk_work_idle_cv, &vk_work_mu);
    pthread_mutex_unlock(&vk_work_mu);
}

bool vk_async_enqueue_fence(uint64_t guest, uint64_t token, uint64_t epoch) {
    if (!vk_async_submit_on() || vk_in_worker) return false;
    VkWorkItem item = {.kind = VK_WORK_FENCE, .handle = guest, .token = token, .epoch = epoch};
    vk_work_push(&item);
    return true;
}

bool vk_async_enqueue_present(NvnTexture *t, const int crop[4], uint32_t tex_w, uint32_t tex_h,
                              uint64_t frame_idx, uint64_t guest_ns, bool open_menu_test) {
    if (!vk_async_submit_on() || !present_async_on() || vk_in_worker) return false;
    pthread_once(&vk_work_once, vk_work_init);
    pthread_mutex_lock(&vk_work_mu);
    while ((vk_present_enqueued - vk_present_done) >= 1 || vk_work_count == VK_WORK_CAP) {
        if ((vk_present_enqueued - vk_present_done) >= 1)
            pthread_cond_wait(&vk_work_present_cv, &vk_work_mu);
        else
            pthread_cond_wait(&vk_work_not_full, &vk_work_mu);
    }
    VkWorkItem item = {
        .kind = VK_WORK_PRESENT,
        .token = frame_idx,
        .pres_tex = t,
        .pres_w = tex_w,
        .pres_h = tex_h,
        .pres_guest_ns = guest_ns,
        .pres_menu_test = open_menu_test,
    };
    if (crop) memcpy(item.pres_crop, crop, sizeof item.pres_crop);
    else item.pres_crop[0] = item.pres_crop[1] = item.pres_crop[2] = item.pres_crop[3] = -1;
    vk_work_q[vk_work_tail] = item;
    vk_work_tail = (vk_work_tail + 1u) % VK_WORK_CAP;
    vk_work_count++;
    vk_present_enqueued++;
    pthread_cond_signal(&vk_work_not_empty);
    pthread_mutex_unlock(&vk_work_mu);
    return true;
}

int vk_async_wait_signaled(_Atomic int *flag, uint64_t timeout_ns, uint64_t *rem_ns) {
    pthread_once(&vk_work_once, vk_work_init);
    struct timespec ts0, now, end;
#ifdef __linux__
    clock_gettime(CLOCK_MONOTONIC, &ts0);
#else
    clock_gettime(CLOCK_REALTIME, &ts0);
#endif
    uint64_t cap = timeout_ns > 2000000000ull ? 2000000000ull : timeout_ns;
    end.tv_sec = ts0.tv_sec + (time_t)((ts0.tv_nsec + cap) / 1000000000ull);
    end.tv_nsec = (long)((ts0.tv_nsec + cap) % 1000000000ull);
    pthread_mutex_lock(&vk_work_mu);
    int sig = atomic_load_explicit(flag, memory_order_acquire);
    while (!sig && !vk_unwinding()) {
        struct timespec slice = end;
        if (cap > 50000000ull) {
            struct timespec cur;
#ifdef __linux__
            clock_gettime(CLOCK_MONOTONIC, &cur);
#else
            clock_gettime(CLOCK_REALTIME, &cur);
#endif
            slice.tv_sec = cur.tv_sec + (time_t)((cur.tv_nsec + 50000000ull) / 1000000000ull);
            slice.tv_nsec = (long)((cur.tv_nsec + 50000000ull) % 1000000000ull);
            if (slice.tv_sec > end.tv_sec || (slice.tv_sec == end.tv_sec && slice.tv_nsec > end.tv_nsec))
                slice = end;
        }
        int rc = pthread_cond_timedwait(&vk_work_fence_cv, &vk_work_mu, &slice);
        sig = atomic_load_explicit(flag, memory_order_acquire);
        if (sig || vk_unwinding()) break;
        if (rc == ETIMEDOUT) {
            struct timespec cur;
#ifdef __linux__
            clock_gettime(CLOCK_MONOTONIC, &cur);
#else
            clock_gettime(CLOCK_REALTIME, &cur);
#endif
            if (cur.tv_sec > end.tv_sec || (cur.tv_sec == end.tv_sec && cur.tv_nsec >= end.tv_nsec)) break;
        }
    }
    pthread_mutex_unlock(&vk_work_mu);
    if (rem_ns) {
#ifdef __linux__
        clock_gettime(CLOCK_MONOTONIC, &now);
#else
        clock_gettime(CLOCK_REALTIME, &now);
#endif
        uint64_t elapsed = (uint64_t)(now.tv_sec - ts0.tv_sec) * 1000000000ull +
                           (uint64_t)(now.tv_nsec - ts0.tv_nsec);
        if (timeout_ns != UINT64_MAX) *rem_ns = sig ? (timeout_ns > elapsed ? timeout_ns - elapsed : 0) : 0;
    }
    return sig;
}

void renderer_submit(void) {
    if (vk_async_submit_on() && !vk_in_worker) {
        VkWorkItem item = {VK_WORK_SUBMIT, 0, NULL, 0, 0};
        vk_work_push(&item);
        return;
    }
    renderer_submit_now();
}

bool vk_batch_submits_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("FE3H_BATCH_SUBMITS");
        on = (e && strcmp(e, "0") == 0) ? 0 : 1;  // Phase 5B: batch by default (FE3H_BATCH_SUBMITS=0 rollback)
    }
    return on != 0;
}

void renderer_flush(void) {
    vk_async_drain();
    renderer_submit_now();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    vk_async_drain();
    if (vk_batch_submits_on()) renderer_submit_now();
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
    alias_collect_dead(true);
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (subs[cur_sub].main_begun || subs[cur_sub].upload_begun ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    if (seq > s && vk_batch_submits_on()) {
        vk_async_drain();
        renderer_submit_now();  // materialize pending work before waiting on its fence
        pthread_mutex_lock(&seq_lock); s = submit_seq; pthread_mutex_unlock(&seq_lock);
    }
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
}

// NVN SyncWait is also used as a nonblocking poll. Respect its timeout rather
// than converting every poll into a full GPU stall. Resolve CPU-visible timing
// counters only after the actual fence has completed.
int renderer_wait_seq_timeout(uint64_t seq, uint64_t timeout_ns) {
    if (!seq || vk_unwinding()) return 0; // texture acquisition signals immediately; reboot unwinds promptly
    uint64_t done = vk_completed_seq();
    if (done >= seq) { cq_resolve_done(done); return 0; }
    pthread_mutex_lock(&seq_lock);
    uint64_t submitted = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    if (seq > submitted && vk_batch_submits_on()) {
        vk_async_drain();
        renderer_submit_now();
        pthread_mutex_lock(&seq_lock);
        submitted = submit_seq;
        pthread_mutex_unlock(&seq_lock);
    }
    uint64_t wait_seq = seq > submitted ? submitted : seq;
    if (!wait_seq) return 0;
    done = vk_completed_seq();
    if (done >= wait_seq) { cq_resolve_done(done); return 0; }
    if (!timeout_ns) return 2; // nonblocking poll: no driver wait or global profiling lock
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1, .pSemaphores = &g_vk.timeline, .pValues = &wait_seq};
    uint64_t t0 = SDL_GetTicksNS();
    VkResult result = vkWaitSemaphores(g_vk.dev, &wi, timeout_ns);
    uint64_t elapsed = SDL_GetTicksNS() - t0;
    __atomic_fetch_add(&stat_wait_ns, elapsed, __ATOMIC_RELAXED);
    __atomic_fetch_add(&cum_wait, elapsed, __ATOMIC_RELAXED);
    wait_why = seq > submitted ? "SyncWait timed (fence not submitted yet)" : "SyncWait timed";
    wait_account(elapsed);
    if (result == VK_TIMEOUT) return 2;
    VK_CHECK(result);
    cq_resolve_done(vk_completed_seq());
    return 1;
}

VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    Sub *s = sub();
    for (;;) {
        if (s->cur_pool == s->npools) {
            if (s->npools == 16) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4096}};
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = (uint32_t)(sizeof sizes / sizeof *sizes), .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) return set;
        s->cur_pool++;
    }
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed.
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq, birth_seq; uint32_t gen; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    c->gen = 1;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VkResult result = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && vk_memory_guard()) {
        vk_wait_seq(submit_seq);
        vk_collect_dead();
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        result = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    }
    VK_CHECK(result);
    c->ptr = info.pMappedData;
    c->size = size;
    if (!nchunks) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

static bool ubo_persist_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_UBO_PERSIST");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static bool ubo_watch_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_UBO_WRITE_WATCH");
        on = (e && atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static bool big_vk_caches_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_BIG_VK_CACHES");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static bool fast_pipe_key_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_FAST_PIPE_KEY");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static bool fast_ubo_hash_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_FAST_UBO_HASH");
        int want = (!e || atoi(e) != 0) ? 1 : 0;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
        on = want && __builtin_cpu_supports("sse4.2");
#else
        (void)want;
        on = 0;
#endif
    }
    return on != 0;
}

static bool gcopy_prefix_hit_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_GCOPY_PREFIX_HIT");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static bool vbuf_precise_hazard_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_VBUF_PRECISE_HAZARD");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static bool vk_chunk_alive_and_pin(uint32_t idx, uint32_t gen) {
    if (idx >= (uint32_t)nchunks || !gen || chunks[idx].gen != gen) return false;
    if (nchunks >= 4 && (int)idx != active &&
        (submit_seq > chunks[idx].birth_seq + 16 || chunks[idx].seq + 2 < submit_seq))
        return false;
    chunks[idx].seq = vk_pending_seq();
    return true;
}

static VkSpan vk_transient_ex(uint64_t size, uint64_t align, uint32_t *out_idx, uint32_t *out_gen) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            __atomic_fetch_add(&cum_upload_bytes, size, __ATOMIC_RELAXED);
            if (out_idx) *out_idx = (uint32_t)active;
            if (out_gen) *out_gen = c->gen;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
        c->birth_seq = submit_seq;
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    else {
        chunks[pick].gen++;
        if (!chunks[pick].gen) chunks[pick].gen = 1;
    }
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    chunks[pick].birth_seq = submit_seq;
    stat_upload_bytes += size;
    __atomic_fetch_add(&cum_upload_bytes, size, __ATOMIC_RELAXED);
    if (out_idx) *out_idx = (uint32_t)pick;
    if (out_gen) *out_gen = chunks[pick].gen;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

VkSpan vk_transient(uint64_t size, uint64_t align) {
    return vk_transient_ex(size, align, NULL, NULL);
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

static VkSpan vk_transient_copy_ex(const void *data, uint64_t size, uint64_t align,
                                   uint32_t *out_idx, uint32_t *out_gen) {
    VkSpan s = vk_transient_ex(size ? size : 16, align, out_idx, out_gen);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    return vk_transient_copy_ex(data, size, align, NULL, NULL);
}

// Per-draw constants that usually repeat within a submission (scale table, tint, driver constants):
// 128-entry CPU-RAM cache prevents A/B ping-pong misses and keeps descriptor buffers identical across draws.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static uint64_t hash_words(uint64_t h, const void *p, size_t n);
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("sse4.2")))
static uint64_t hash_words_sse42(uint64_t h, const void *p, size_t n) {
    uint64_t c1 = h ^ (uint64_t)n;
    uint64_t c2 = (h * 0x9E3779B97F4A7C15ull) ^ 0xC2B2AE3D27D4EB4Full;
    const uint8_t *b = (const uint8_t *)p;
    for (; n >= 16; n -= 16, b += 16) {
        uint64_t w0, w1;
        memcpy(&w0, b, 8);
        memcpy(&w1, b + 8, 8);
        c1 = _mm_crc32_u64(c1, w0);
        c2 = _mm_crc32_u64(c2, w1);
    }
    if (n >= 8) {
        uint64_t w0;
        memcpy(&w0, b, 8);
        c1 = _mm_crc32_u64(c1, w0);
        b += 8; n -= 8;
    }
    if (n >= 4) {
        uint32_t w4;
        memcpy(&w4, b, 4);
        c2 = _mm_crc32_u32((uint32_t)c2, w4) | (c2 & 0xFFFFFFFF00000000ull);
        b += 4; n -= 4;
    }
    for (; n; n--, b++) c1 = _mm_crc32_u8((uint32_t)c1, *b) | (c1 & 0xFFFFFFFF00000000ull);
    uint64_t r = (c1 * 0x9E3779B97F4A7C15ull) ^ (c2 * 0xC2B2AE3D27D4EB4Full);
    r ^= r >> 33;
    r *= 0xff51afd7ed558ccdull;
    return r ^ (r >> 33);
}

__attribute__((target("sse4.2")))
static void hash_words2_sse42(const void *p, size_t n, uint64_t *out_h1, uint64_t *out_h2) {
    uint64_t c1 = 0xcbf29ce484222325ull ^ (uint64_t)n;
    uint64_t c2 = 0x9E3779B97F4A7C15ull ^ ((uint64_t)n * 0xC2B2AE3D27D4EB4Full);
    uint64_t c3 = 0x517cc1b727220a95ull;
    uint64_t c4 = 0x94d049bb133111ebull;
    const uint8_t *b = (const uint8_t *)p;
    for (; n >= 32; n -= 32, b += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, b, 8);
        memcpy(&w1, b + 8, 8);
        memcpy(&w2, b + 16, 8);
        memcpy(&w3, b + 24, 8);
        c1 = _mm_crc32_u64(c1, w0);
        c2 = _mm_crc32_u64(c2, w1);
        c3 = _mm_crc32_u64(c3, w2);
        c4 = _mm_crc32_u64(c4, w3);
    }
    for (; n >= 8; n -= 8, b += 8) {
        uint64_t w;
        memcpy(&w, b, 8);
        c1 = _mm_crc32_u64(c1, w);
        c2 = _mm_crc32_u64(c2, w ^ 0x9E3779B97F4A7C15ull);
    }
    for (; n; n--, b++) {
        c3 = _mm_crc32_u8((uint32_t)c3, *b);
        c4 = _mm_crc32_u8((uint32_t)c4, (uint8_t)(*b ^ 0x5Au));
    }
    uint64_t h1 = ((c1 << 32) | (c3 & 0xFFFFFFFFull)) ^ (c2 * 0x9E3779B97F4A7C15ull);
    uint64_t h2 = ((c2 << 32) | (c4 & 0xFFFFFFFFull)) ^ (c1 * 0xC2B2AE3D27D4EB4Full);
    h1 ^= h1 >> 31; h1 *= 0x9E3779B97F4A7C15ull; h1 ^= h1 >> 32;
    h2 ^= h2 >> 31; h2 *= 0xC2B2AE3D27D4EB4Full; h2 ^= h2 >> 32;
    *out_h1 = h1;
    *out_h2 = h2;
}
#endif

static inline uint64_t hash_words_mem(uint64_t h, const void *p, size_t n) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (fast_ubo_hash_on()) return hash_words_sse42(h, p, n);
#endif
    return hash_words(h, p, n);
}

static void hash_words2(const void *p, size_t n, uint64_t *out_h1, uint64_t *out_h2) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (fast_ubo_hash_on()) { hash_words2_sse42(p, n, out_h1, out_h2); return; }
#endif
    uint64_t h1 = 0xcbf29ce484222325ull;
    uint64_t h2 = 0x9E3779B97F4A7C15ull ^ (uint64_t)n;
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) {
        uint64_t w;
        memcpy(&w, b, 8);
        h1 = (h1 ^ w) * 0x9E3779B97F4A7C15ull;
        h1 ^= h1 >> 29;
        h2 = (h2 ^ w) * 0xC2B2AE3D27D4EB4Full;
        h2 ^= h2 >> 31;
    }
    for (; n; n--, b++) {
        h1 = (h1 ^ *b) * 0x100000001B3ull;
        h2 = (h2 ^ *b) * 0x9E3779B97F4A7C15ull;
    }
    *out_h1 = h1 ^ (h1 >> 32);
    *out_h2 = h2 ^ (h2 >> 32);
}
#define DEDUPE_SETS 128
#define DEDUPE_WAYS 4
static uint64_t gcopy_gen;      // bumped on hard reset (exec_reset)
static VkSpan copy_dedupe_ex(int slot, const void *data, uint64_t size, uint64_t align,
                               uint32_t *out_cidx, uint32_t *out_cgen) {
    static struct { uint64_t seq, gen, size, h; uint32_t cidx, cgen; int slot; uint8_t data[0x800]; VkSpan span; } tab[DEDUPE_SETS][DEDUPE_WAYS];
    static uint8_t rr[DEDUPE_SETS];
    uint64_t seq = vk_pending_seq();
    bool persist = ubo_persist_on();
    if (size > sizeof tab[0][0].data) return vk_transient_copy_ex(data, size, align, out_cidx, out_cgen);
    uint64_t h = hash_words(0xcbf29ce484222325ull ^ ((uint64_t)slot * 0x9E3779B97F4A7C15ull) ^ size, data, size);
    uint32_t set = (uint32_t)(h ^ (h >> 17) ^ (h >> 33)) & (DEDUPE_SETS - 1);
    int way = -1;
    for (int w = 0; w < DEDUPE_WAYS; w++) {
        bool alive = tab[set][w].gen == gcopy_gen &&
                     (persist ? vk_chunk_alive_and_pin(tab[set][w].cidx, tab[set][w].cgen) : (tab[set][w].seq == seq));
        if (alive && tab[set][w].slot == slot && tab[set][w].size == size && tab[set][w].h == h &&
            !memcmp(tab[set][w].data, data, size)) {
            tab[set][w].seq = seq;
            if (out_cidx) *out_cidx = tab[set][w].cidx;
            if (out_cgen) *out_cgen = tab[set][w].cgen;
            return tab[set][w].span;
        }
        if (way < 0 && !alive) way = w;
    }
    if (way < 0) way = rr[set]++ & (DEDUPE_WAYS - 1);
    uint32_t cidx = 0, cgen = 0;
    VkSpan s = vk_transient_copy_ex(data, size, align, &cidx, &cgen);
    tab[set][way].seq = seq;
    tab[set][way].gen = gcopy_gen;
    tab[set][way].cidx = cidx;
    tab[set][way].cgen = cgen;
    tab[set][way].slot = slot;
    tab[set][way].size = size;
    tab[set][way].h = h;
    memcpy(tab[set][way].data, data, size);
    tab[set][way].span = s;
    if (out_cidx) *out_cidx = cidx;
    if (out_cgen) *out_cgen = cgen;
    return s;
}
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    return copy_dedupe_ex(slot, data, size, align, NULL, NULL);
}

// Guest memory copied once per submission: draws binding unchanged ranges across command lists/submits share the copy.
#define GCOPY_SETS 2048
#define GCOPY_WAYS 4
typedef struct {
    uint64_t addr, size, seq, gen, h1, h2;
    uint32_t list_gen, cidx, cgen, wgen;
    bool valid_full;
    VkSpan span;
} GCopyEnt;
static GCopyEnt gcopy[GCOPY_SETS][GCOPY_WAYS];
static uint8_t gcopy_rr[GCOPY_SETS];
static uint32_t gcopy_list_gen = 1;  // bumped at list boundaries / UBO updates to trigger RAM recheck
static void guest_copy_flush(void) { gcopy_list_gen++; }
static void guest_copy_hard_reset(void) { gcopy_gen++; gcopy_list_gen = 1; }
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);
void vk_sync_gpu_buf_writes(uint64_t addr, uint64_t size) {
    uint64_t last = __atomic_load_n(&g_last_gpu_buf_copy_seq, __ATOMIC_ACQUIRE);
    if (!last || !addr || !size) return;
    uint64_t seq = copy_hazard_write_seq(addr, size);
    if (!seq) return;
    uint64_t done = vk_completed_seq();
    if (done >= last) {
        __atomic_compare_exchange_n(&g_last_gpu_buf_copy_seq, &last, 0, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return;
    }
    if (done >= seq) return;
    if (seq >= vk_pending_seq()) renderer_submit_now();
    copy_hazard_promote(addr, size, vk_frame_counter());
    wait_why = "read back GPU buffer copy";
    vk_wait_seq(seq);
}

static VkSpan guest_copy(uint64_t addr, uint64_t size) {
    if (!size) size = 16;
    if (!addr) {
        VkSpan z = vk_transient(size, 256);
        memset(z.ptr, 0, size);
        return z;
    }
    vk_sync_gpu_buf_writes(addr, size);
    bool persist = ubo_persist_on();
    bool watch = persist && ubo_watch_on();
    bool prefix_hit = gcopy_prefix_hit_on();
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40);
    uint64_t h = prefix_hit ? (addr * 0x9E3779B97F4A7C15ull)
                            : ((addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full));
    uint32_t gmask = big_vk_caches_on() ? (GCOPY_SETS - 1) : 1023u;
    uint32_t set = (uint32_t)(h ^ (h >> 32)) & gmask;
    GCopyEnt *target = NULL;
    GCopyEnt *upgrade = NULL;
    int empty_way = -1;
    for (int w = 0; w < GCOPY_WAYS; w++) {
        GCopyEnt *e = &gcopy[set][w];
        bool same_boot = (e->gen == gcopy_gen);
        if (same_boot && e->addr == addr) {
            if (e->seq == seq && e->list_gen == gcopy_list_gen) {
                if (e->size == size || (prefix_hit && e->size > size && e->valid_full)) return e->span;
                if (prefix_hit && e->size < size && !upgrade) upgrade = e;
            }
            if (e->size == size && (e->seq == seq || (persist && e->valid_full && vk_chunk_alive_and_pin(e->cidx, e->cgen)))) {
                target = e;
                break;
            }
        }
        if (empty_way < 0 && (!same_boot || e->seq != seq)) empty_way = w;
    }
    bool valid_full = guest_mem_validate_range(addr, size, 1, GMEM_PERM_R) == GMEM_OK;
    uint64_t cur_h1 = 0, cur_h2 = 0;
    uint32_t cur_wgen = 0;
    bool have_hash = false;
    if (target && valid_full && target->valid_full) {
        int pg_ch = watch ? vk_pages_changed(addr, size, target->wgen, &cur_wgen) : -1;
        if (pg_ch == 0) {
            target->seq = seq;
            target->list_gen = gcopy_list_gen;
            target->wgen = cur_wgen;
            return target->span;
        }
        hash_words2((const void *)(uintptr_t)addr, size, &cur_h1, &cur_h2);
        have_hash = true;
        if (cur_h1 == target->h1 && cur_h2 == target->h2) {
            target->seq = seq;
            target->list_gen = gcopy_list_gen;
            target->wgen = cur_wgen;
            return target->span;
        }
    }
    if (!target) {
        if (upgrade) target = upgrade;
        else {
            int way = empty_way >= 0 ? empty_way : (gcopy_rr[set]++ & (GCOPY_WAYS - 1));
            target = &gcopy[set][way];
        }
    }
    VkSpan s;
    uint64_t h1 = 0, h2 = 0;
    uint32_t cidx = 0, cgen = 0;
    if (valid_full) {
        if (have_hash) { h1 = cur_h1; h2 = cur_h2; }
        else {
            hash_words2((const void *)(uintptr_t)addr, size, &h1, &h2);
            if (watch) vk_pages_changed(addr, size, 0, &cur_wgen);
        }
        s = vk_transient_copy_ex((const void *)(uintptr_t)addr, size, 256, &cidx, &cgen);
    } else {
        s = vk_transient_ex(size, 256, &cidx, &cgen);
        memset(s.ptr, 0, size);
        uint64_t off = 0;
        while (off < size) {
            uint64_t page_rem = 4096ull - ((addr + off) & 4095ull);
            uint64_t chunk = (size - off) < page_rem ? (size - off) : page_rem;
            if (guest_mem_validate_range(addr + off, chunk, 1, GMEM_PERM_R) != GMEM_OK) break;
            memcpy((uint8_t *)s.ptr + off, (const void *)(uintptr_t)(addr + off), chunk);
            off += chunk;
        }
    }
    target->addr = addr; target->size = size; target->seq = seq; target->gen = gcopy_gen;
    target->cidx = cidx; target->cgen = cgen; target->wgen = cur_wgen;
    target->h1 = h1; target->h2 = h2;
    target->list_gen = gcopy_list_gen;
    target->valid_full = valid_full;
    target->span = s;
    return s;
}

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// LARECOMP_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static Job *ljobs_head, *ljobs_tail;  // low priority (prewarm, below): taken when nothing else is waiting
static _Atomic int jobs_queued, jobs_running, nworkers;  // (high-priority jobs; the stats line and wait_built)
static Job *heavy_head, *heavy_tail;  // builds of very large shaders: their own thread (heavy_worker), so a driver
static pthread_cond_t heavy_cond = PTHREAD_COND_INITIALIZER;  // compile taking minutes can't hold up the others
#define NHEAVY 3                      // (one driver compile that never ends doesn't hold up the other large ones)
static _Atomic uint64_t heavy_since[NHEAVY];  // when each heavy thread's current build started (0: idle)
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

// Builds finishing (a program's or pipeline's state leaving 0) wake the draws waiting for them (wait_built)
static pthread_mutex_t built_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t built_cond = PTHREAD_COND_INITIALIZER;
static void set_state(_Atomic int *state, int v) {
    pthread_mutex_lock(&built_lock);
    atomic_store(state, v);
    pthread_cond_broadcast(&built_cond);
    pthread_mutex_unlock(&built_lock);
}

static void *worker(void *a) {
    (void)a;
    plat_thread_idle();
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head && !ljobs_head) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j;
        if (jobs_head) {
            j = jobs_head;
            jobs_head = j->next;
            if (!jobs_head) jobs_tail = NULL;
            atomic_fetch_sub(&jobs_queued, 1);
        } else {
            j = ljobs_head;
            ljobs_head = j->next;
            if (!ljobs_head) ljobs_tail = NULL;
        }
        pthread_mutex_unlock(&jobs_lock);
        atomic_fetch_add(&jobs_running, 1);
        j->fn(j->arg);
        atomic_fetch_sub(&jobs_running, 1);
        free(j);
    }
    return NULL;
}

static void *heavy_worker(void *a) {
    plat_thread_idle();
    int slot = (int)(intptr_t)a;
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!heavy_head) pthread_cond_wait(&heavy_cond, &jobs_lock);
        Job *j = heavy_head;
        heavy_head = j->next;
        if (!heavy_head) heavy_tail = NULL;
        pthread_mutex_unlock(&jobs_lock);
        atomic_store(&heavy_since[slot], SDL_GetTicksNS());
        j->fn(j->arg);
        atomic_store(&heavy_since[slot], 0);
        free(j);
    }
    return NULL;
}

static bool sync_shaders(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_SYNC_SHADERS") != NULL;
    return v;
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    plat_thread_idle();
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}
static bool sync_shaders(void);
static void run_translate(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) { started = true; pthread_t t; pthread_create(&t, NULL, translator, NULL); }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&tjobs_lock);
    if (tjobs_tail) tjobs_tail->next = j; else tjobs_head = j;
    tjobs_tail = j;
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

static void start_workers(void) {
    // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
    int ncpu = SDL_GetNumLogicalCPUCores();
    int n = ncpu > 4 ? ncpu - 2 : 4;
    if (n < 4) n = 4;
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
    atomic_store(&nworkers, n);
    for (int i = 0; i < NHEAVY; i++) { pthread_t t; pthread_create(&t, NULL, heavy_worker, (void *)(intptr_t)i); }
}
static pthread_once_t workers_once = PTHREAD_ONCE_INIT;

static void run_job_at(void (*fn)(void *), void *arg, bool low) {
    if (sync_shaders()) { fn(arg); return; }
    pthread_once(&workers_once, start_workers);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    Job **head = low ? &ljobs_head : &jobs_head, **tail = low ? &ljobs_tail : &jobs_tail;
    if (*tail) (*tail)->next = j; else *head = j;
    *tail = j;
    if (!low) atomic_fetch_add(&jobs_queued, 1);
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}
static void run_job(void (*fn)(void *), void *arg) { run_job_at(fn, arg, false); }
static void run_heavy_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    pthread_once(&workers_once, start_workers);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (heavy_tail) heavy_tail->next = j; else heavy_head = j;
    heavy_tail = j;
    pthread_cond_signal(&heavy_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// Builds slower than a quarter second are logged (what, how long, where the time went)
static void slow_build_log(const char *what, uint64_t code, uint32_t insts, uint64_t t0, uint64_t t_spirv) {
    uint64_t t1 = SDL_GetTicksNS();
    if (t1 - t0 < 250000000ull) return;
    static _Atomic int nlog;
    if (atomic_fetch_add(&nlog, 1) < 40)
        LOG("[shader] slow build: %s %llx (%u instructions) %.2f s (GLSL to SPIR-V %.2f s, driver %.2f s)\n", what,
            (unsigned long long)code, insts, (t1 - t0) / 1e9, (t_spirv - t0) / 1e9, (t1 - t_spirv) / 1e9);
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    uint32_t clear_color_mask;
    float clear_color_val[8][4];
    bool clear_depth, clear_stencil;
    float clear_depth_val;
    uint32_t clear_stencil_val;
    NvnProgram *program;           // what draws / dispatches use: stage_prog combined (bind_program)
    NvnProgram *stage_prog[6];     // bound per stage: vertex, fragment, geometry, tess control, tess eval, compute
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    uint64_t separate_tex[6][128], separate_sampler[6][32];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
    uint32_t dirty;
    uint32_t sbuf_gen[6];
    uint32_t tex_bind_gen;
    uint32_t ws_ubo_gen;
    uint32_t pass_gen;
    void *last_base_pr;
    void *last_eq_base, *last_eq_pr;
    uint8_t last_eq_checked;
    uint32_t last_origin_depth;
    ShaderKey last_vkey, last_fkey;
    void *last_pipe_pr;
    uint8_t last_pipe_cls;
    uint32_t last_pass_gen;
    uint32_t last_dvi_mask;
    void *last_pp;
    struct { uint64_t seq; uint32_t sbuf_gen; uint64_t size; VkDescriptorBufferInfo info; } drv_memo[6];
    void *fb_prog;
    uint32_t fb_gen;
    uint64_t ws_last_addr, ws_last_size;
    uint32_t ws_last_gen;
} st;
enum {
    ST_PROG = 1u << 0,
    ST_PIPE = 1u << 1,
    ST_VI   = 1u << 2,
};

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// ================================================================== waiting for shaders being built
// A draw (or dispatch) whose program or pipeline is still building used to be skipped: things popped in a frame or
// more later, every time something was first seen. With the translations, SPIR-V and pipelines kept on disk most
// builds take a millisecond or two, so the draw waits for them instead, up to a budget a frame (the menu's "Wait for
// shaders": Full 50 ms, Balanced 4 ms, Off none) - past it the frame goes on and the rest are skipped as before.
// A build still not done after a whole frame's budget of waiting is a long one (a driver compile never seen before):
// it isn't waited for again - its draws are skipped until it's ready, instead of each frame losing its budget to it.
static _Atomic uint64_t wait_budget_ns, stat_build_wait_ns;
static uint64_t wait_frame_ns;
static void wait_budget_reset(void) {
    static const uint64_t budget_ms[3] = {0, 4, 50};  // (Off, Balanced, Full)
    wait_frame_ns = budget_ms[g_settings.shader_wait % 3] * 1000000ull;
    atomic_store(&wait_budget_ns, wait_frame_ns);
}
static bool complete_frames_on(void) {
    const char *e = getenv("ENGAGE_COMPLETE_FRAMES");
    return e && *e && strcmp(e, "0") != 0;
}

static _Atomic int warm_left;  // background prewarm jobs (must not starve foreground wait_built)

// true when ready (state 1), after waiting for it to finish building within the frame's budget. waited_ns: the
// object's own total so far.
static bool wait_built(_Atomic int *state, uint64_t *waited_ns) {
    int s = atomic_load(state);
    if (s == 1) return true;
    if (complete_frames_on()) {
        uint64_t started = SDL_GetTicksNS();
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 30;
        pthread_mutex_lock(&built_lock);
        while ((s = atomic_load(state)) == 0) {
            if (pthread_cond_timedwait(&built_cond, &built_lock, &deadline)) {
                s = atomic_load(state);
                break;
            }
        }
        pthread_mutex_unlock(&built_lock);
        atomic_fetch_add(&stat_build_wait_ns, SDL_GetTicksNS() - started);
        if (s != 1)
            FATAL("[complete-frame] resource %s; see preceding shader diagnostics\n",
                  s == 0 ? "timed out" : "failed to compile");
        return true;
    }
    if (s != 0) return s == 1;
    uint64_t left = atomic_load(&wait_budget_ns);
    if (!left || *waited_ns >= wait_frame_ns) return false;
    int fg_queued = atomic_load(&jobs_queued) - atomic_load(&warm_left);
    if (fg_queued > atomic_load(&nworkers)) return false;  // (a foreground backlog: won't be done in time)
    if (left > wait_frame_ns - *waited_ns) left = wait_frame_ns - *waited_ns;
    uint64_t t0 = SDL_GetTicksNS(), el = 0;
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    uint64_t end = (uint64_t)dl.tv_sec * 1000000000ull + (uint64_t)dl.tv_nsec + left;
    dl.tv_sec = (time_t)(end / 1000000000ull);
    dl.tv_nsec = (long)(end % 1000000000ull);
    pthread_mutex_lock(&built_lock);
    while ((s = atomic_load(state)) == 0)
        if (pthread_cond_timedwait(&built_cond, &built_lock, &dl)) { s = atomic_load(state); break; }
    pthread_mutex_unlock(&built_lock);
    el = SDL_GetTicksNS() - t0;
    *waited_ns += el;
    uint64_t all = atomic_load(&wait_budget_ns);
    atomic_store(&wait_budget_ns, el < all ? all - el : 0);
    atomic_fetch_add(&stat_build_wait_ns, el);
    return s == 1;
}

void vk_frametime_note_present(uint64_t frame, uint64_t dt_ns, uint64_t present_ns,
                               uint64_t acquire_ns, uint64_t queue_present_ns,
                               uint64_t guest_ns, uint64_t worker_delay_ns) {
    if (__builtin_expect(!ft_enabled(), 1)) return;
    pthread_mutex_lock(&ft_log_lock);
    static int opened;
    static uint64_t prev_draws, prev_passes, prev_flushes, prev_sub_cpu, prev_up, prev_wait;
    static uint64_t prev_guest_ns;
    if (!opened) {
        opened = 1;
        const char *path = getenv("LARECOMP_FRAMETIME_LOG");
        if (path && path[0]) {
            ft_log_fp = fopen(path, "w");
            if (ft_log_fp) {
                setvbuf(ft_log_fp, NULL, _IOLBF, 0);
                fprintf(ft_log_fp, "frame,dt_ms,draws,passes,flushes,submit_cpu_ms,upload_kb,wait_ms,t_mono_ms,"
                                   "present_ms,acquire_ms,queue_present_ms,guest_dt_ms,worker_delay_ms,target_fps\n");
            } else {
                LOG("[vk] failed to open LARECOMP_FRAMETIME_LOG='%s': %s\n", path, strerror(errno));
            }
        }
    }
    if (ft_log_fp) {
        uint64_t d = __atomic_load_n(&cum_draws, __ATOMIC_RELAXED);
        uint64_t p = __atomic_load_n(&cum_passes, __ATOMIC_RELAXED);
        uint64_t f = __atomic_load_n(&cum_submits, __ATOMIC_RELAXED);
        uint64_t sc = __atomic_load_n(&cum_submit_cpu, __ATOMIC_RELAXED);
        uint64_t u = __atomic_load_n(&cum_upload_bytes, __ATOMIC_RELAXED);
        uint64_t w = __atomic_load_n(&cum_wait, __ATOMIC_RELAXED);
        extern uint64_t plat_now_ns(void);
        fprintf(ft_log_fp, "%llu,%.3f,%llu,%llu,%llu,%.3f,%.2f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%d\n",
                (unsigned long long)frame,
                dt_ns / 1e6,
                (unsigned long long)(d - prev_draws),
                (unsigned long long)(p - prev_passes),
                (unsigned long long)(f - prev_flushes),
                (sc - prev_sub_cpu) / 1e6,
                (u - prev_up) / 1024.0,
                (w - prev_wait) / 1e6, plat_now_ns() / 1e6,
                present_ns / 1e6, acquire_ns / 1e6, queue_present_ns / 1e6,
                prev_guest_ns && guest_ns > prev_guest_ns ? (guest_ns - prev_guest_ns) / 1e6 : 0.0,
                worker_delay_ns / 1e6, engage_timing_fps());
        prev_guest_ns = guest_ns;
        prev_draws = d; prev_passes = p; prev_flushes = f;
        prev_sub_cpu = sc; prev_up = u; prev_wait = w;
    }
    pthread_mutex_unlock(&ft_log_lock);
}

void vk_frametime_flush(void) {
    if (!ft_log_fp) return;
    pthread_mutex_lock(&ft_log_lock);
    if (ft_log_fp) fflush(ft_log_fp);
    pthread_mutex_unlock(&ft_log_lock);
}

// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    wait_budget_reset();  // (each frame: its own budget for waiting on shaders)
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    uint64_t cur_wait = __atomic_load_n(&cum_wait, __ATOMIC_RELAXED);
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cur_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles));
    }
    last_t = now; l_exec = cum_exec; l_wait = cur_wait; l_draws = cum_draws; l_subs = cum_submits;
}

static uint64_t prof_copy_hazard_hits, prof_copy_hazard_bytes;

const char *renderer_stats(void) {
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    uint64_t period_wait_ns = __atomic_exchange_n(&stat_wait_ns, 0, __ATOMIC_RELAXED);
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d, fbcopy %llu, upload %.1fMB",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)period_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0);
    {  // translations this period: from the disk cache / translated (and the translator's time)
        uint64_t hit = atomic_exchange(&xlat_hits, 0), miss = atomic_exchange(&xlat_misses, 0), ns = atomic_exchange(&xlat_ns, 0);
        if (hit || miss) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", xlat %llu cached / %llu new %.0fms", (unsigned long long)hit,
                     (unsigned long long)miss, ns / 1e6);
        }
        for (int i = 0; i < NHEAVY; i++) {
            uint64_t hs = atomic_load(&heavy_since[i]);
            static uint64_t hs_logged[NHEAVY];
            if (hs && hs != hs_logged[i] && SDL_GetTicksNS() - hs > 10000000000ull) {
                hs_logged[i] = hs;
                LOG("[shader] a large compute shader has been building for over 10 s\n");
            }
        }
        int q = atomic_load(&jobs_queued);
        if (q) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", %d builds queued", q);
        }
        uint64_t w = atomic_exchange(&stat_build_wait_ns, 0);
        if (w) {
            size_t n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, ", waited %.0fms for shaders", w / 1e6);
        }
    }
    stat_feedback_copies = stat_upload_bytes = 0;
    if (stat_skipped) {
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | skipped:");
        for (int i = 0; i < SK_N; i++)
            if (stat_skip_why[i]) {
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, " %s %llu", skip_names[i], (unsigned long long)stat_skip_why[i]);
            }
    }
    memset(stat_skip_why, 0, sizeof stat_skip_why);
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms, submit CPU %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6, prof_submit_cpu / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_slow ? "30" : "60", (unsigned long long)stat_pace_over);
        {
            extern uint64_t prof_vma_img_ns, prof_vma_img_cnt;
            extern void vk_vma_prof_take(uint64_t *allocs, uint64_t *bytes, uint64_t *frees);
            uint64_t va = 0, vb = 0, vf = 0;
            vk_vma_prof_take(&va, &vb, &vf);
            if (prof_vma_img_cnt || va || vf) {
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, " | vma img %llu (%.0fms) blk+%llu(%.0fMB) -%llu",
                         (unsigned long long)prof_vma_img_cnt, prof_vma_img_ns / 1e6,
                         (unsigned long long)va, vb / 1048576.0, (unsigned long long)vf);
            }
            prof_vma_img_ns = prof_vma_img_cnt = 0;
        }
        stat_counters_gpu = stat_pace_over = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu | hazard %llu (%.1f MB)",
                     (unsigned long long)prof_tex_watch_skips, (unsigned long long)prof_copy_hazard_hits,
                     prof_copy_hazard_bytes / 1048576.0);
            prof_tex_watch_skips = 0;
            prof_copy_hazard_hits = prof_copy_hazard_bytes = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_submit_cpu = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = 0;
    return stats_text;
}

// nvnCommandBufferBindProgram(cmd, program, stages) binds a program to the given stages only (NVNshaderStageBits:
// vertex 1, fragment 2, geometry 4, tess control 8, tess eval 16, compute 32 - the stages[] index order). Link's
// Awakening binds one program for everything; Three Houses binds vertex and fragment programs separately, so the last
// one bound (a fragment-only program) was used for every stage and its draws were skipped. When the bound stages come
// from more than one program, draws use a combined program, made once per set of shader code addresses.
#define MERGED_TAB 4096
static struct { uint64_t code[12]; NvnProgram *prog; } merged_tab[MERGED_TAB];
static NvnProgram *combined_program(void) {
    NvnProgram *one = NULL;
    bool same = true;
    for (int i = 0; i < 6; i++) {
        NvnProgram *p = st.stage_prog[i];
        if (!p) continue;
        if (!one) one = p;
        else if (p != one) same = false;
    }
    if (same) return one;  // (the usual case: the program as bound, its backend caches intact)
    uint64_t code[12], h = 1469598103934665603ull;
    for (int i = 0; i < 6; i++) {
        code[2*i] = st.stage_prog[i] ? st.stage_prog[i]->stages[i].code_addr : 0;
        code[2*i+1] = st.stage_prog[i] ? st.stage_prog[i]->stages[i].revision : 0;
        h = ((h ^ code[2*i]) * 1099511628211ull ^ code[2*i+1]) * 1099511628211ull;
    }
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (MERGED_TAB - 1);
    for (int n = 0; n < MERGED_TAB; n++, slot = (slot + 1) & (MERGED_TAB - 1)) {
        if (merged_tab[slot].prog && !memcmp(merged_tab[slot].code, code, sizeof code)) return merged_tab[slot].prog;
        if (!merged_tab[slot].prog) {
            NvnProgram *m = calloc(1, sizeof *m);
            if (!m) return one;
            for (int i = 0; i < 6; i++) {
                if (!st.stage_prog[i]) continue;
                m->stages[i] = st.stage_prog[i]->stages[i];
                m->stages[i].backend = NULL;
                m->stage_mask |= 1u << i;
            }
            memcpy(merged_tab[slot].code, code, sizeof code);
            merged_tab[slot].prog = m;
            return m;
        }
    }
    static bool warned;
    if (!warned) { warned = true; LOG("[vk] combined program table full\n"); }
    return one;
}
static void bind_program(NvnProgram *p, uint32_t stages) {
    if (!stages) stages = p ? p->stage_mask : 0;  // (no stage bits given: the program's own stages)
    for (int i = 0; i < 6; i++)
        if (stages & (1u << i)) st.stage_prog[i] = p && (p->stage_mask & (1u << i)) ? p : NULL;
    st.program = combined_program();
    st.dirty |= ST_PROG;
}

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    st.dirty = ST_PROG | ST_PIPE | ST_VI;
    for (int i = 0; i < 6; i++) st.sbuf_gen[i] = 1;
    st.tex_bind_gen = 1;
    st.ws_ubo_gen = 1;
    st.pass_gen = 1;
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

void vk_exec_init(void) {
    LOG("[submission-mode] %s\n", vk_batch_submits_on() ? "batch until flush, wait or present" : "submit per command list");
    prof = getenv("LARECOMP_VK_PROF") != NULL;
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
}

void renderer_get_scale(float *sx, float *sy);
void renderer_target_scale(const NvnTexture *t, float *sx, float *sy);
bool renderer_texture_uses_ui_scale(const NvnTexture *t);
void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static uint32_t tex_wh[2][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static VkImageView pass_depth_eq_view;  // the depth attachment as sampled by the depth EQUAL variants (0: none)
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static int debug_pass_no;

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_VI = 1 << 17, SS_DESC = 1 << 18 };
typedef struct {
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
} DynViState;
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[4];  // db: slope, constant, clamp, 24-bit-as-float
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
    DynViState vi;
    VkPipelineLayout desc_layout;
    VkDescriptorSet desc_set[2];
} ss;
static DynViState st_last_dvi;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    vkCmdEndRendering(vk_cmd());
    in_pass = false;
    if (g_debug_frame && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        renderer_save_texture_tex(st.rt.color[0]->backend, path);
        path[strlen(path) - 4] = 0;
        for (int i = 1; i < st.rt.ncolor && i < 8; i++) {  // the other color targets: build/pass_NNN_c<i>.png
            if (!st.rt.color[i] || !st.rt.color[i]->backend) continue;
            char p2[280];
            snprintf(p2, sizeof p2, "%s_c%d.png", path, i);
            renderer_save_texture_tex(st.rt.color[i]->backend, p2);
        }
        if (st.rt.depth && st.rt.depth->backend) {  // its depth / stencil too: build/pass_NNN_d.png, _s.png
            void renderer_save_depth_tex(TexBackend *b, const char *prefix);
            renderer_save_depth_tex(st.rt.depth->backend, path);
        }
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

static void sync_rt_ui_depth(const RtState *rt);

static void begin_pass_mode(VkImageView depth_eq_view) {
    if (in_pass && !st.rt_dirty && depth_eq_view == pass_depth_eq_view) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
    st.rt_dirty = false;
    sync_rt_ui_depth(&st.rt);
    VkCommandBuffer cb = vk_cmd();
    vk_pass_barrier(cb);  // targeted graphics barrier between passes; full barrier after compute/transfer/start
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        VkImageView v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        bool first_w = renderer_texture_first_write(t);
        if (st.clear_color_mask & (1u << i)) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            memcpy(ca[i].clearValue.color.float32, st.clear_color_val[i], 16);
        } else if (first_w || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    pass_depth_eq_view = depth_eq_view;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           // (a sampled attachment must have no writes, the store included)
                                           .storeOp = depth_eq_view ? VK_ATTACHMENT_STORE_OP_NONE : VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
                da = a;
                if (st.clear_depth) {
                    da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    da.clearValue.depthStencil.depth = st.clear_depth_val;
                    b->depth_reversed = st.clear_depth_val < 0.5f;
                }
                has_d = true;
                pass_depth = b->format;
            }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
                sa = a;
                if (st.clear_stencil) {
                    sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                    sa.clearValue.depthStencil.stencil = st.clear_stencil_val;
                }
                has_s = true;
                pass_stencil = b->format;
            }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    st.clear_color_mask = 0;
    st.clear_depth = st.clear_stencil = false;
    if (!w) { pass_sx = pass_sy = 1; minw = minh = 16; }
    pass_w = minw; pass_h = minh;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    vkCmdBeginRendering(cb, &ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    st.pass_gen++;
    g_pass_wrote_color = pass_ncolor > 0;
    g_pass_wrote_depth = (has_d || has_s) && !depth_eq_view;
    g_pass_read_depth = depth_eq_view != VK_NULL_HANDLE;
    g_pass_wrote_clear = (st.clear_color_mask != 0) || st.clear_depth || st.clear_stencil;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
    __atomic_fetch_add(&cum_passes, 1, __ATOMIC_RELAXED);
}

static void begin_pass(void) { begin_pass_mode(VK_NULL_HANDLE); }

static void flush_pending_clears(void) {
    if (st.clear_color_mask || st.clear_depth || st.clear_stencil) begin_pass();
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    vkCmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    vkCmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])
static const VkDynamicState DYN_VI[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
#define NDYN_VI (sizeof DYN_VI / sizeof DYN_VI[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    if (depth && pass_depth && st.rt.depth && st.rt.depth->backend)
        ((TexBackend *)st.rt.depth->backend)->depth_reversed = dval < 0.5f;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) {
            vkCmdClearAttachments(cb, n, a, 1, &cr);
            g_pass_wrote_clear = true;
            if (index >= 0) g_pass_wrote_color = true;
            if (dsa) g_pass_wrote_depth = true;
        }
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
typedef struct Prog {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    uint16_t set_off[2], set_len[2];
    bool set_part;
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    VkPipelineLayout half_layout[2];
    bool vs_uses_vid, has_depth_eq;
    uint64_t xh[2];     // the translations' cache hashes (cache/xlat): the program by content, 0 when not cached
    bool warm;          // prebuilt at launch (prewarm below)
    uint8_t fi_1d_checked;
    bool fi_has_1d;
    uint64_t waited_ns; // draws' time waiting for it to build (wait_built)
    _Atomic int state;  // 0 building, 1 ready, 2 failed
} Prog;

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    if (p->nbinds > 0) {
        VkBindingInfo tmp[MAX_BIND];
        int n0 = 0, n1 = 0, noth = 0;
        for (int i = 0; i < p->nbinds; i++) {
            if (p->binds[i].set == 0) tmp[n0++] = p->binds[i];
        }
        int off1 = n0;
        for (int i = 0; i < p->nbinds; i++) {
            if (p->binds[i].set == 1) tmp[off1 + n1++] = p->binds[i];
        }
        int offo = off1 + n1;
        for (int i = 0; i < p->nbinds; i++) {
            if (p->binds[i].set > 1) tmp[offo + noth++] = p->binds[i];
        }
        memcpy(p->binds, tmp, (size_t)p->nbinds * sizeof p->binds[0]);
        p->set_off[0] = 0;
        p->set_len[0] = (uint16_t)n0;
        p->set_off[1] = (uint16_t)off1;
        p->set_len[1] = (uint16_t)n1;
        p->set_part = true;
    } else {
        p->set_off[0] = p->set_len[0] = p->set_off[1] = p->set_len[1] = 0;
        p->set_part = true;
    }
    for (int i = 0; i < p->nbinds; i++)
        if (p->binds[i].set == 1 && p->binds[i].binding == DEPTH_EQ_BINDING &&
            p->binds[i].type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
            p->has_depth_eq = true;
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    bool indep = (nsets > 1 && g_vk.gpl);
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .flags = indep ? VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT : 0,
                                     .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    if (indep) {
        VkDescriptorSetLayout h0[2] = {p->set_layout[0], VK_NULL_HANDLE};
        VkDescriptorSetLayout h1[2] = {VK_NULL_HANDLE, p->set_layout[1]};
        VkPipelineLayoutCreateInfo hi0 = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                          .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT,
                                          .setLayoutCount = 2, .pSetLayouts = h0};
        VkPipelineLayoutCreateInfo hi1 = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                          .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT,
                                          .setLayoutCount = 2, .pSetLayouts = h1};
        if (vkCreatePipelineLayout(g_vk.dev, &hi0, NULL, &p->half_layout[0]) != VK_SUCCESS)
            p->half_layout[0] = VK_NULL_HANDLE;
        if (vkCreatePipelineLayout(g_vk.dev, &hi1, NULL, &p->half_layout[1]) != VK_SUCCESS)
            p->half_layout[1] = VK_NULL_HANDLE;
    }
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

// ================================================================== translations kept on disk
// A program's translation (ShaderInfo and its GLSL) depends only on the bytes the translator reads and the key, so it
// is kept in cache/xlat/<hash>.bin and reused by later sessions: the shaders met before skip the translator (one
// thread, its queue the main cause of the draws skipped on entering an area) and are ready a frame or two after first
// use instead of many. The SPIR-V (cache/spirv) and the driver's pipelines (cache/vk_pipelines.bin) were already
// kept. TRANSLATOR_ID (Makefile: a hash of translate.c and shader.h) keys a new translator to new entries.
// LARECOMP_VK_NO_XLAT_CACHE=1 turns it off.
#ifndef TRANSLATOR_ID
#define TRANSLATOR_ID "dev"
#endif
#define XLAT_MAGIC 0x54414C58u  // "XLAT"

static uint64_t xlat_hash(const uint8_t *blob, size_t n, int stage, const ShaderKey *key) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *p = TRANSLATOR_ID; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    // (and the translator's settings: denormals, the guest heap's place)
    uint64_t stats = maxwell_stats_all ? 1 : 0;  // (LARECOMP_SHADER_STATS: all, and which shaders)
    for (int i = 0; i < maxwell_stats_nonly; i++) stats = (stats ^ maxwell_stats_only[i]) * 0x100000001B3ull;
    uint64_t g[11] = {(uint64_t)stage | (uint64_t)maxwell_glsl_warp64 << 8, maxwell_glsl_denorm_preserve, maxwell_gmem_base, maxwell_gmem_size,
        getenv("FE3H_NATIVE_HALF") && (stage == STAGE_FRAGMENT || stage == STAGE_COMPUTE),
        getenv("FE3H_SPARSE_LOCAL") && stage != STAGE_VERTEX,
        maxwell_scf && stage == STAGE_COMPUTE, stats, getenv("FE3H_BRANCHLESS_HALF") != NULL,
        fe3h_lighting_scf && stage == STAGE_FRAGMENT, fe3h_ydir_fix};
    for (size_t i = 0; i < sizeof g; i++) { h ^= ((const uint8_t *)g)[i]; h *= 0x100000001B3ull; }
    const char *descriptors = getenv("ENGAGE_MAXWELL_DESCRIPTOR_FIX");
    if (descriptors && !strcmp(descriptors, "0")) { h ^= 1; h *= 0x100000001B3ull; }
    for (size_t i = 0; i < sizeof *key; i++) { h ^= ((const uint8_t *)key)[i]; h *= 0x100000001B3ull; }
    for (size_t i = 0; i < n; i++) { h ^= blob[i]; h *= 0x100000001B3ull; }
    return h;
}

static ShaderInfo *xlat_load(uint64_t h) {
    char path[64];
    snprintf(path, sizeof path, "cache/xlat/%016llx.bin", (unsigned long long)h);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint32_t magic = 0, len = 0, size = 0;
    ShaderInfo *si = calloc(1, sizeof *si);
    bool ok = fread(&magic, 4, 1, f) == 1 && magic == XLAT_MAGIC && fread(&size, 4, 1, f) == 1 && size == sizeof *si &&
              fread(si, sizeof *si, 1, f) == 1 && fread(&len, 4, 1, f) == 1 && len < (16u << 20);
    if (ok) {
        si->msl = malloc(len + 1);
        ok = fread(si->msl, 1, len, f) == len;
        if (ok) si->msl[len] = 0;
    } else si->msl = NULL;
    fclose(f);
    if (!ok) { free(si->msl); free(si); return NULL; }
    return si;
}

static pthread_mutex_t xlat_dir_lock = PTHREAD_MUTEX_INITIALIZER;
static void xlat_store(uint64_t h, const ShaderInfo *si) {
    if (!si->msl) return;  // (failures aren't kept: a fixed translator retries them)
    static bool made;
    if (!made) {
        pthread_mutex_lock(&xlat_dir_lock);
        if (!made) { mkdir("cache", 0755); mkdir("cache/xlat", 0755); made = true; }
        pthread_mutex_unlock(&xlat_dir_lock);
    }
    char path[64], tmp[72];
    snprintf(path, sizeof path, "cache/xlat/%016llx.bin", (unsigned long long)h);
    snprintf(tmp, sizeof tmp, "%s.%llx", path, (unsigned long long)(uintptr_t)si);  // (two threads, one entry)
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    ShaderInfo copy = *si;
    copy.msl = NULL;
    uint32_t magic = XLAT_MAGIC, size = sizeof copy, len = (uint32_t)strlen(si->msl);
    bool ok = fwrite(&magic, 4, 1, f) == 1 && fwrite(&size, 4, 1, f) == 1 && fwrite(&copy, sizeof copy, 1, f) == 1 &&
              fwrite(&len, 4, 1, f) == 1 && fwrite(si->msl, 1, len, f) == len;
    if (fclose(f) || !ok) { remove(tmp); return; }
    remove(path);
    if (rename(tmp, path)) remove(tmp);
}

// maxwell_translate through the disk cache (translate_lock taken here, around the translation only)
static ShaderInfo *translate_cached(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key, uint64_t *hash) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_XLAT_CACHE") != NULL;
    size_t n = off || maxwell_dbg_code ? 0 : maxwell_input_size(blob, max_size, stage);  // (debugging: not cached)
    uint64_t h = n ? xlat_hash(blob, n, stage, key) : 0;
    if (hash) *hash = h;
    ShaderInfo *si = h ? xlat_load(h) : NULL;
    if (si) { atomic_fetch_add(&xlat_hits, 1); return si; }
    uint64_t t0 = SDL_GetTicksNS();
    pthread_mutex_lock(&translate_lock);
    si = maxwell_translate(blob, max_size, stage, key);
    pthread_mutex_unlock(&translate_lock);
    if (si->scf_note[0])
        LOG("[scf] %s %016llx: %s\n", stage == STAGE_COMPUTE ? "cs" : stage == STAGE_VERTEX ? "vs" : "fs",
            (unsigned long long)si->scf_hash, si->scf_note);
    if (si->stats[0])
        LOG("[stats] %s %016llx: %s\n", stage == STAGE_COMPUTE ? "cs" : stage == STAGE_VERTEX ? "vs" : "fs",
            (unsigned long long)si->scf_hash, si->stats);
    atomic_fetch_add(&xlat_ns, SDL_GetTicksNS() - t0);
    atomic_fetch_add(&xlat_misses, 1);
    if (h) xlat_store(h, si);
    return si;
}

ShaderInfo *vk_translate_cached(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key, uint64_t *hash) {
    return translate_cached(blob, max_size, stage, key, hash);
}

void vk_xlat_stats(uint64_t *hits, uint64_t *misses) {
    if (hits) *hits = atomic_load(&xlat_hits);
    if (misses) *misses = atomic_load(&xlat_misses);
}

// (test) LARECOMP_GLSL_OVERRIDE=<file>: a fragment shader whose translation declares exactly the same bindings as <file>
// (its "layout(" lines) is built from <file> instead: for timing parts of one shader with edited copies of its saved
// GLSL (LARECOMP_SAVE_MSL; keep such files under build/, which git ignores).
static char *layout_lines(const char *src) {
    size_t n = 0, cap = strlen(src) + 1;
    char *o = malloc(cap);
    if (!o) return NULL;
    for (const char *l = src; l && *l;) {
        const char *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l) + 1 : strlen(l);
        if (!strncmp(l, "layout(", 7)) { memcpy(o + n, l, len); n += len; }
        l = e ? e + 1 : NULL;
    }
    o[n] = 0;
    return o;
}

static const char *glsl_override(const char *src) {
    static char *ov, *ov_layout;
    static int state = -1;
    if (state < 0) {
        state = 0;
        const char *path = getenv("LARECOMP_GLSL_OVERRIDE");
        FILE *f = path ? fopen(path, "rb") : NULL;
        if (path && !f) LOG("[override] %s: can't open\n", path);
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            ov = malloc((size_t)n + 1);
            if (ov && fread(ov, 1, (size_t)n, f) == (size_t)n) {
                ov[n] = 0;
                ov_layout = layout_lines(ov);
                state = ov_layout ? 1 : 0;
                LOG("[override] %s loaded (%ld bytes)\n", path, n);
            }
            fclose(f);
        }
    }
    if (state != 1) return src;
    char *l = layout_lines(src);
    bool same = l && !strcmp(l, ov_layout);
    free(l);
    if (!same) return src;
    static atomic_int nlog;
    if (atomic_fetch_add(&nlog, 1) < 4) LOG("[override] a fragment shader built from the override file\n");
    return ov;
}

static void gpl_prelink_program(Prog *p);

static bool compile_prelink_gpl_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_COMPILE_PRELINK_GPL");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static void compile_program(void *arg) {
    Prog *p = arg;
    size_t nv = 0, nf = 0;
    uint64_t t0 = SDL_GetTicksNS();
    uint32_t *sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
    uint32_t *sf = sv ? vk_glsl_to_spirv(glsl_override(p->fi->msl), STAGE_FRAGMENT, "fs", &nf) : NULL;
    if (!sv || !sf) { free(sv); free(sf); set_state(&p->state, 2); return; }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    free(sv);
    free(sf);
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    if (p->vs && p->fs && g_vk.gpl && compile_prelink_gpl_on()) gpl_prelink_program(p);
    slow_build_log("program vs/fs", p->code[1] ? p->code[1] : p->xh[1], p->fi->num_insts, t0, SDL_GetTicksNS());
    atomic_fetch_add(&stat_compiles, 1);
    set_state(&p->state, p->vs && p->fs ? 1 : 2);
}

static void translate_program(void *arg) {
    Prog *p = arg;
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    p->vi = translate_cached((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX, &p->vkey, &p->xh[0]);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = translate_cached((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT, &p->fkey, &p->xh[1]);
    }
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        set_state(&p->state, 2);
        return;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        set_state(&p->state, 2);
        return;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    if (p->fi->scf_hash) {  // (named by the hash the logs show; each translation variant of it - its key - kept apart)
        char sfx[32];
        snprintf(sfx, sizeof sfx, "fs_hash_v%04llx", (unsigned long long)(p->xh[1] & 0xFFFF));
        save_glsl(p->fi->msl, p->fi->scf_hash, sfx);
    }
    run_job(compile_program, p);
}

#define PROG_TAB 8192  // (each program may also have a depth EQUAL variant)
static struct { uint64_t key; Prog *prog; } prog_tab[PROG_TAB];

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_);
// Texture slots 0-31 of a stage's shader that are 1D in the shader and bound to buffer textures (NVN target 10).
static uint32_t buffer_texture_mask(int stage, const ShaderInfo *si) {
    uint32_t m = 0;
    for (int i = 0; i < si->ntex && i < 32; i++) {
        if (si->tex[i].type != TEXTYPE_1D || si->tex[i].is_image) continue;
        NvnTexture *t = shader_texture_object(stage, (ShaderTexture *)&si->tex[i]);
        if (t && t->target == 10) m |= 1u << i;
    }
    return m;
}

static Prog *warm_find(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey);
static void warm_start(void);
static uint64_t program_key(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey) {
    static int fast = -1;
    if (__builtin_expect(fast < 0, 0)) {
        const char *e = getenv("ENGAGE_FAST_PROG_HASH");
        fast = (!e || atoi(e) != 0) ? 1 : 0;
    }
    if (fast) {
        uint64_t hdr[4] = {
            np->stages[0].code_addr, np->stages[1].code_addr,
            np->stages[0].revision, np->stages[1].revision,
        };
        uint64_t h = hash_words(0xcbf29ce484222325ull, hdr, sizeof hdr);
        h = hash_words(h, vkey, sizeof *vkey);
        uint64_t rt = 0;
        memcpy(&rt, fkey->rt_kind, sizeof fkey->rt_kind);
        h = (h ^ rt) * 0x9E3779B97F4A7C15ull;
        uint32_t m = key_buf_mask(fkey);
        if (m) h = (h ^ m) * 0x9E3779B97F4A7C15ull;
        if (fkey->glsl & SHADER_KEY_GLSL_DEPTH_EQ) h = (h ^ SHADER_KEY_GLSL_DEPTH_EQ) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
        return h ? h : 1;
    }
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].revision; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    const uint8_t *vb = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= vb[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    if (key_buf_mask(fkey)) {  // (buffer textures: only keys that have them hash differently)
        uint32_t m = key_buf_mask(fkey);
        for (int i = 0; i < 4; i++) { h ^= (m >> (i * 8)) & 0xFF; h *= 0x100000001B3ull; }
    }
    if (fkey->glsl & SHADER_KEY_GLSL_DEPTH_EQ) h = (h ^ SHADER_KEY_GLSL_DEPTH_EQ) * 0x100000001B3ull;
    return h ? h : 1;
}
static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    warm_start();
    uint64_t h = program_key(np, vkey, fkey);
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1);
    while (prog_tab[slot].key && prog_tab[slot].key != h) slot = (slot + 1) & (PROG_TAB - 1);
    if (prog_tab[slot].key) {
        Prog *q = prog_tab[slot].prog;
        if (!q->warm || atomic_load(&q->state) != 2) return q;
        // (a prebuilt one that failed - its cached translation gone: the game's own build instead)
    }
    Prog *w = prog_tab[slot].key ? NULL : warm_find(np, vkey, fkey);  // (built at launch from an earlier session's)
    if (w && atomic_load(&w->state) == 2) w = NULL;
    if (w) {
        prog_tab[slot].key = h;
        prog_tab[slot].prog = w;
        return w;
    }
    Prog *p = calloc(1, sizeof *p);
    prog_tab[slot].key = h;
    prog_tab[slot].prog = p;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    run_translate(translate_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static _Atomic uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    uint8_t k = atomic_load_explicit(&known[i], memory_order_relaxed);
    if (!k) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        k = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
        atomic_store_explicit(&known[i], k, memory_order_relaxed);
    }
    if (k == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

// A DEPTH24 target standing in as float depth (0x33 always, 0x35 where the GPU has no D24S8, like AMD RADV / Metal).
static bool emulated_d24(uint32_t guest_format, VkFormat host_format) {
    return (guest_format == 0x33 && host_format == VK_FORMAT_D32_SFLOAT) ||
           (guest_format == 0x35 && host_format == VK_FORMAT_D32_SFLOAT_S8_UINT);
}

// Depth EQUAL on an emulated D24 target. The game's depth pre-pass and colour pass use vertex shaders its compiler
// contracted differently (bending grass: fma(a, p, a) in one, a * fma(x, y, 1) in the other), a few ULPs apart. 24-bit
// depth hid that; float depth needs a tolerance on both sides. The hardware test is GEQUAL / LEQUAL with a small bias
// (below), which keeps early depth rejection of everything hidden; the fragment shader variant returned for here also
// samples the depth attachment and drops what is clearly in front of it (the pre-pass' alpha-tested holes, which the
// one-sided test alone paints as opaque edges). Returns that attachment's sampled view, or 0: draw without the variant.
// ENGAGE_VK_EQUAL_BILATERAL=0: off (one-sided tolerance only).
static VkImageView depth_equal_view(const ShaderInfo *fs) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *b = getenv("ENGAGE_VK_EQUAL_BILATERAL"), *t = getenv("LARECOMP_VK_EQUAL_TOL");
        enabled = !(b && !atoi(b)) && !(t && !atoi(t));
    }
    NvnTexture *depth = st.rt.depth;
    // depth tested for EQUAL and nothing written to depth or stencil: the attachment can be sampled in the same pass
    if (!enabled || !depth || !st.ds[0] || st.ds[1] || st.ds[3] || compare_fn(st.ds[2]) != VK_COMPARE_OP_EQUAL) return VK_NULL_HANDLE;
    if (st.clear_depth || st.clear_stencil) return VK_NULL_HANDLE;
    if ((st.poly[3] & 4) && (st.poly_offset[0] != 0.0f || st.poly_offset[1] != 0.0f)) return VK_NULL_HANDLE;
    if (fs->writes_depth || fs->uses_gmem_store) return VK_NULL_HANDLE;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && st.rt.color[i]->samples > 1) return VK_NULL_HANDLE;
    TexBackend *b = vk_tex(depth, true);
    if (!emulated_d24(depth->format, b->format) || b->samples != 1 || b->base_type == VK_IMAGE_VIEW_TYPE_3D ||
        !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return VK_NULL_HANDLE;
    uint32_t level = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
    uint32_t layer = st.rt.has_dview && (st.rt.dview.setmask & 2) ? st.rt.dview.min_layer : 0;
    if (level >= b->levels || layer >= b->layers) return VK_NULL_HANDLE;
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, b->format, level, 1, layer, 1, (VkComponentMapping){0},
                         VK_IMAGE_ASPECT_DEPTH_BIT);
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread (PipeKey is in pipe_key.h).
typedef struct { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; uint64_t waited_ns; } Pipe;  // state: 0 building, 1 ready, 2 failed
#define PIPE_TAB 32768
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

static void warm_record(const Pipe *pp);
static VkResult create_graphics_pipeline(const PipeKey *k, VkPipeline *out_pipe) {
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->prog->fs, .pName = "main"}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = g_vk.dyn_vi ? NDYN_VI : NDYN,
                                           .pDynamicStates = g_vk.dyn_vi ? DYN_VI : DYN};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = g_vk.dyn_vi ? NULL : &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = k->prog->layout};
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out_pipe);
}

// ================================================================== GPL stage libraries + fast linking
enum { LIB_VI, LIB_PR, LIB_FS, LIB_FO };
#define LIB_BUCKETS 2048
typedef struct GplLib {
    struct GplLib *next;
    uint64_t hash;
    VkPipeline pipe;
    uint32_t size;
    bool building;
    uint8_t key[];
} GplLib;

typedef struct {
    uint32_t kind, attr_mask;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t topo_class;
} GplViKey;

typedef struct {
    uint32_t kind;
    uint64_t vxh;
    uintptr_t fallback_vs;
    uint8_t poly_fill;
} GplPrKey;

typedef struct {
    uint32_t kind;
    uint64_t fxh;
    uintptr_t fallback_fs;
    uint32_t samples;
    uint8_t a2c;
} GplFsKey;

typedef struct {
    uint32_t kind;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples, write_mask[8];
    uint8_t blend[8][8];
    uint8_t blend_on, a2c;
} GplFoKey;

static GplLib *gpl_libs[LIB_BUCKETS];
static pthread_mutex_t gpl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gpl_cv = PTHREAD_COND_INITIALIZER;

static VkResult create_lib_vi(const PipeKey *k, VkPipeline *out_pipe) {
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pNext = &gl};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
        .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = nd ? &dvi : NULL,
        .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
        .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo_class_base(k->topo_class)};
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = g_vk.dyn_vi ? NDYN_VI : NDYN, .pDynamicStates = g_vk.dyn_vi ? DYN_VI : DYN};
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &ri, .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
        .pVertexInputState = g_vk.dyn_vi ? NULL : &vi, .pInputAssemblyState = &ia, .pDynamicState = &dy};
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out_pipe);
}

static VkResult create_lib_pr(VkShaderModule vs_mod, VkPipelineLayout lay0, uint8_t poly_fill, VkPipeline *out_pipe) {
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pNext = &gl};
    VkPipelineShaderStageCreateInfo st = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs_mod, .pName = "main"};
    VkPipelineViewportStateCreateInfo vs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &ri, .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
        .stageCount = 1, .pStages = &st,
        .pViewportState = &vs, .pRasterizationState = &rs, .pDynamicState = &dy, .layout = lay0};
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out_pipe);
}

static VkResult create_lib_fs(VkShaderModule fs_mod, VkPipelineLayout lay1, uint32_t samples, uint8_t a2c, VkPipeline *out_pipe) {
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pNext = &gl};
    VkPipelineShaderStageCreateInfo st = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs_mod, .pName = "main"};
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = (VkSampleCountFlagBits)(samples ? samples : 1), .alphaToCoverageEnable = a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &ri, .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
        .stageCount = 1, .pStages = &st,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pDynamicState = &dy, .layout = lay1};
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out_pipe);
}

static VkResult create_lib_fo(const PipeKey *k, VkPipeline *out_pipe) {
    VkGraphicsPipelineLibraryCreateInfoEXT gl = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
    VkPipelineRenderingCreateInfo ri = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .pNext = &gl,
        .colorAttachmentCount = k->ncolor, .pColorAttachmentFormats = k->color,
        .depthAttachmentFormat = k->depth, .stencilAttachmentFormat = k->stencil};
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1), .alphaToCoverageEnable = k->a2c};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = k->ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &ri, .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
        .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &dy};
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out_pipe);
}

static VkPipeline gpl_lib_get(int kind, const PipeKey *pk, const void *key, uint32_t size) {
    uint64_t h = hash_words(0xcbf29ce484222325ull, key, size);
    uint32_t bucket = (uint32_t)(h % LIB_BUCKETS);
    pthread_mutex_lock(&gpl_lock);
    GplLib *found = NULL;
    for (;;) {
        found = NULL;
        for (GplLib *b = gpl_libs[bucket]; b; b = b->next) {
            if (b->hash == h && b->size == size && !memcmp(b->key, key, size)) { found = b; break; }
        }
        if (found && found->building) {
            pthread_cond_wait(&gpl_cv, &gpl_lock);
            continue;
        }
        break;
    }
    if (found) {
        VkPipeline p = found->pipe;
        pthread_mutex_unlock(&gpl_lock);
        return p;
    }
    GplLib *b = calloc(1, sizeof *b + size);
    if (b) {
        b->hash = h;
        b->size = size;
        b->building = true;
        memcpy(b->key, key, size);
        b->next = gpl_libs[bucket];
        gpl_libs[bucket] = b;
    }
    pthread_mutex_unlock(&gpl_lock);

    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = VK_ERROR_UNKNOWN;
    if (kind == LIB_VI) r = create_lib_vi(pk, &pipe);
    else if (kind == LIB_PR) r = create_lib_pr(pk->prog->vs, pk->prog->half_layout[0], pk->poly_fill, &pipe);
    else if (kind == LIB_FS) r = create_lib_fs(pk->prog->fs, pk->prog->half_layout[1], pk->samples, pk->a2c, &pipe);
    else if (kind == LIB_FO) r = create_lib_fo(pk, &pipe);
    if (r != VK_SUCCESS) pipe = VK_NULL_HANDLE;

    if (b) {
        pthread_mutex_lock(&gpl_lock);
        b->pipe = pipe;
        b->building = false;
        pthread_cond_broadcast(&gpl_cv);
        pthread_mutex_unlock(&gpl_lock);
    }
    return pipe;
}

static VkResult gpl_build_pipeline(const PipeKey *k, VkPipeline *out_pipe) {
    if (!k->prog || !k->prog->half_layout[0] || !k->prog->half_layout[1]) return VK_ERROR_UNKNOWN;

    GplViKey vik = {0};
    vik.kind = LIB_VI;
    vik.attr_mask = k->attr_mask;
    memcpy(vik.attr_fmt, k->attr_fmt, sizeof vik.attr_fmt);
    memcpy(vik.attr_off, k->attr_off, sizeof vik.attr_off);
    memcpy(vik.attr_bind, k->attr_bind, sizeof vik.attr_bind);
    memcpy(vik.stride, k->stride, sizeof vik.stride);
    memcpy(vik.divisor, k->divisor, sizeof vik.divisor);
    vik.used_streams = k->used_streams;
    vik.topo_class = k->topo_class;

    GplPrKey prk = {0};
    prk.kind = LIB_PR;
    prk.vxh = k->prog->xh[0];
    prk.fallback_vs = prk.vxh ? 0 : (uintptr_t)k->prog->vs;
    prk.poly_fill = k->poly_fill;

    GplFsKey fsk = {0};
    fsk.kind = LIB_FS;
    fsk.fxh = k->prog->xh[1];
    fsk.fallback_fs = fsk.fxh ? 0 : (uintptr_t)k->prog->fs;
    fsk.samples = k->samples ? k->samples : 1;
    fsk.a2c = k->a2c;

    GplFoKey fok = {0};
    fok.kind = LIB_FO;
    memcpy(fok.color, k->color, sizeof fok.color);
    fok.depth = k->depth;
    fok.stencil = k->stencil;
    fok.ncolor = k->ncolor;
    fok.samples = k->samples ? k->samples : 1;
    memcpy(fok.write_mask, k->write_mask, sizeof fok.write_mask);
    memcpy(fok.blend, k->blend, sizeof fok.blend);
    fok.blend_on = k->blend_on;
    fok.a2c = k->a2c;

    VkPipeline lib[4];
    lib[0] = gpl_lib_get(LIB_VI, k, &vik, sizeof vik);
    lib[1] = lib[0] ? gpl_lib_get(LIB_PR, k, &prk, sizeof prk) : VK_NULL_HANDLE;
    lib[2] = lib[1] ? gpl_lib_get(LIB_FS, k, &fsk, sizeof fsk) : VK_NULL_HANDLE;
    lib[3] = lib[2] ? gpl_lib_get(LIB_FO, k, &fok, sizeof fok) : VK_NULL_HANDLE;
    if (!lib[0] || !lib[1] || !lib[2] || !lib[3]) return VK_ERROR_UNKNOWN;

    VkPipelineLibraryCreateInfoKHR li = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
        .libraryCount = 4, .pLibraries = lib};
    VkGraphicsPipelineCreateInfo pi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &li, .layout = k->prog->layout};
    return vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, out_pipe);
}

static bool gpl_lib_cached(const void *key, uint32_t size) {
    uint64_t h = hash_words(0xcbf29ce484222325ull, key, size);
    uint32_t bucket = (uint32_t)(h % LIB_BUCKETS);
    pthread_mutex_lock(&gpl_lock);
    bool ready = false;
    for (GplLib *b = gpl_libs[bucket]; b; b = b->next) {
        if (b->hash == h && b->size == size && !memcmp(b->key, key, size)) {
            ready = !b->building && b->pipe != VK_NULL_HANDLE;
            break;
        }
    }
    pthread_mutex_unlock(&gpl_lock);
    return ready;
}

static bool gpl_stage_libs_hot(const PipeKey *k) {
    if (!g_vk.gpl || !k || !k->prog || !k->prog->half_layout[0] || !k->prog->half_layout[1]) return false;
    GplPrKey prk = {.kind = LIB_PR, .vxh = k->prog->xh[0], .fallback_vs = k->prog->xh[0] ? 0 : (uintptr_t)k->prog->vs,
                    .poly_fill = k->poly_fill};
    GplFsKey fsk = {.kind = LIB_FS, .fxh = k->prog->xh[1], .fallback_fs = k->prog->xh[1] ? 0 : (uintptr_t)k->prog->fs,
                    .samples = k->samples ? k->samples : 1, .a2c = k->a2c};
    return gpl_lib_cached(&prk, sizeof prk) && gpl_lib_cached(&fsk, sizeof fsk);
}

static bool warm_mode_gpl(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("ENGAGE_WARM_MODE");
        if (e && !strcmp(e, "mono")) mode = 0;
        else if (e && !strcmp(e, "gpl")) mode = 1;
        else mode = g_vk.gpl ? 1 : 0;
    }
    return mode != 0 && g_vk.gpl;
}

static void build_pipeline_ex(Pipe *pp, bool prefer_gpl) {
    PipeKey *k = &pp->k;
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = (prefer_gpl && g_vk.gpl) ? gpl_build_pipeline(k, &pp->pipe) : VK_ERROR_UNKNOWN;
    if (r != VK_SUCCESS) r = create_graphics_pipeline(k, &pp->pipe);
    slow_build_log("pipeline of vs/fs", k->prog->code[1] ? k->prog->code[1] : k->prog->xh[1], k->prog->fi ? k->prog->fi->num_insts : 0, t0, t0);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    if (r == VK_SUCCESS) warm_record(pp);
    atomic_fetch_add(&stat_compiles, 1);
    set_state(&pp->state, r == VK_SUCCESS ? 1 : 2);
}

static void build_pipeline(void *arg) {
    build_pipeline_ex(arg, true);
}

// ================================================================== prewarm: last sessions' pipelines, built at launch
// Every pipeline built is recorded (cache/warm.bin) by content: its two translations' cache hashes (cache/xlat) and
// its PipeKey. At the first draw of a session (the game's first loading), each recorded program and its pipelines
// are built again on the workers, at low priority, from the caches on disk. A program the game then binds is
// recognised by its translations' hashes (worked out on the spot: no translation) and the prebuilt one is used, with
// its pipelines: an area entered before draws everything at once, with no pop-in and no wait. New ones are recorded
// as they come. LARECOMP_VK_NO_PREWARM=1 turns it off (LARECOMP_VK_NO_XLAT_CACHE=1 too).
#define WARM_MAGIC 0x4D524157u  // "WARM"
#define WARM_VERSION 1
#define WARM_PROGS 16384        // (table sizes; at most half of each used)
#define WARM_PIPES 16384
typedef struct { uint64_t xh[2]; uint32_t vs_out_mask, pad; PipeKey k; } WarmRec;  // (k.prog NULL on disk)
typedef struct { uint64_t vxh, fxh; Prog *p; uint32_t vs_out_mask; Pipe **pipes; int npipes, cap; _Atomic int taken; } WarmProg;
static WarmProg warm_progs[WARM_PROGS];
static int nwarm_progs;
static Pipe **warm_pipes;   // every prebuilt pipeline (put back in pipe_tab after a reset)
static int nwarm_pipes;
static uint64_t warm_seen[WARM_PIPES * 2];  // records written or loaded, by hash (no duplicates in the file)
static int nwarm_seen;
static pthread_mutex_t warm_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *warm_file;
static _Atomic int warm_left;
static uint64_t warm_t0;
static pthread_mutex_t preparation_lock = PTHREAD_MUTEX_INITIALIZER;
static int preparation_total;
static void preparation_status(void) {
    pthread_mutex_lock(&preparation_lock);
    FILE *file = fopen("cache/preparation.txt.tmp", "w");
    if (file) {
        int left = atomic_load(&warm_left);
        fprintf(file, "%d %d\n", preparation_total, left);
        bool ok = fclose(file) == 0;
        if (ok) rename("cache/preparation.txt.tmp", "cache/preparation.txt");
    }
    pthread_mutex_unlock(&preparation_lock);
}

static bool warm_off(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_PREWARM") || getenv("LARECOMP_VK_NO_XLAT_CACHE") || sync_shaders();
    return off;
}

static uint64_t pair_hash(uint64_t a, uint64_t b) { uint64_t h = a * 0x9E3779B97F4A7C15ull ^ b; return h ^ (h >> 31); }

static WarmProg *warm_prog_slot(uint64_t vxh, uint64_t fxh, bool add) {
    uint32_t i = (uint32_t)pair_hash(vxh, fxh) & (WARM_PROGS - 1);
    while (warm_progs[i].vxh && (warm_progs[i].vxh != vxh || warm_progs[i].fxh != fxh)) i = (i + 1) & (WARM_PROGS - 1);
    if (warm_progs[i].vxh) return &warm_progs[i];
    if (!add || nwarm_progs >= WARM_PROGS / 2) return NULL;
    nwarm_progs++;
    warm_progs[i].vxh = vxh;
    warm_progs[i].fxh = fxh;
    return &warm_progs[i];
}

// a vertex shader's output mask (the fragment shader's key depends on it), from the recorded programs that use it
static bool warm_vs_mask(uint64_t vxh, uint32_t *mask) {
    for (int i = 0; i < WARM_PROGS; i++)  // (only while the game meets a program for the first time this session)
        if (warm_progs[i].vxh == vxh) { *mask = warm_progs[i].vs_out_mask; return true; }
    return false;
}

static bool warm_seen_add(uint64_t h) {  // (warm_lock held) false: already there
    if (!h) h = 1;
    uint32_t i = (uint32_t)(h ^ (h >> 29)) & (WARM_PIPES * 2 - 1);
    while (warm_seen[i] && warm_seen[i] != h) i = (i + 1) & (WARM_PIPES * 2 - 1);
    if (warm_seen[i] || nwarm_seen >= WARM_PIPES) return false;
    warm_seen[i] = h;
    nwarm_seen++;
    return true;
}

static void warm_record(const Pipe *pp) {
    const Prog *pr = pp->k.prog;
    if (warm_off() || !pr || !pr->xh[0] || !pr->xh[1] || !pr->vi) return;
    WarmRec r;
    memset(&r, 0, sizeof r);
    r.xh[0] = pr->xh[0];
    r.xh[1] = pr->xh[1];
    r.vs_out_mask = pr->vi->out_mask;
    r.k = pp->k;
    r.k.prog = NULL;
    uint64_t h = hash_words(0xcbf29ce484222325ull, &r, sizeof r);
    pthread_mutex_lock(&warm_lock);
    if (warm_seen_add(h)) {
        if (!warm_file) {
            mkdir("cache", 0755);
            warm_file = fopen("cache/warm.bin", "ab");
            if (warm_file && (fseek(warm_file, 0, SEEK_END), ftell(warm_file)) == 0) {
                uint32_t hdr[4] = {WARM_MAGIC, WARM_VERSION, (uint32_t)sizeof r, 0};
                fwrite(hdr, sizeof hdr, 1, warm_file);
            }
        }
        if (warm_file) { fwrite(&r, sizeof r, 1, warm_file); fflush(warm_file); }
    }
    pthread_mutex_unlock(&warm_lock);
}

static inline uint64_t pipe_key_hash(const PipeKey *k) {
    if (fast_pipe_key_on() && g_vk.dyn_vi) {
        uint64_t h = hash_words_mem(0xcbf29ce484222325ull, k, offsetof(PipeKey, attr_fmt));
        h = hash_words_mem(h, &k->blend[0][0], sizeof(*k) - offsetof(PipeKey, blend));
        return h ? h : 1;
    }
    uint64_t h = hash_words(0xcbf29ce484222325ull, k, sizeof *k);
    return h ? h : 1;
}

static void warm_insert(Pipe *pp) {  // into pipe_tab, as get_pipeline would
    uint64_t ph = pipe_key_hash(&pp->k);
    uint32_t s = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
    while (pipe_tab[s].key && pipe_tab[s].key != ph) s = (s + 1) & (PIPE_TAB - 1);
    if (pipe_tab[s].key) return;
    pipe_tab[s].key = ph;
    pipe_tab[s].pipe = pp;
}

static void warm_done(int n) {
    int previous = atomic_fetch_sub(&warm_left, n);
    if (complete_frames_on()) {
        preparation_status();
        pthread_mutex_lock(&built_lock);
        pthread_cond_broadcast(&built_cond);
        pthread_mutex_unlock(&built_lock);
    }
    if (previous == n)
        LOG("[shader] prewarm done: %d programs, %d pipelines in %.1f s (mode=%s)\n", nwarm_progs, nwarm_pipes,
            (SDL_GetTicksNS() - warm_t0) / 1e9, warm_mode_gpl() ? "gpl" : "mono");
}

static void gpl_prelink_program(Prog *p) {
    if (!g_vk.gpl || !p || !p->vs || !p->fs || !p->half_layout[0] || !p->half_layout[1]) return;
    PipeKey pk = {.prog = p, .samples = 1, .a2c = 0, .poly_fill = 1};
    GplPrKey prk = {.kind = LIB_PR, .vxh = p->xh[0], .fallback_vs = p->xh[0] ? 0 : (uintptr_t)p->vs, .poly_fill = 1};
    gpl_lib_get(LIB_PR, &pk, &prk, sizeof prk);
    GplFsKey fsk = {.kind = LIB_FS, .fxh = p->xh[1], .fallback_fs = p->xh[1] ? 0 : (uintptr_t)p->fs, .samples = 1, .a2c = 0};
    gpl_lib_get(LIB_FS, &pk, &fsk, sizeof fsk);
    if (p->fi && p->fi->msl && (strstr(p->fi->msl, "discard") || strstr(p->fi->msl, "demote"))) {
        pk.a2c = 1;
        fsk.a2c = 1;
        gpl_lib_get(LIB_FS, &pk, &fsk, sizeof fsk);
    }
}

static void warm_build(void *arg) {  // one recorded program and its pipelines (a worker, low priority)
    WarmProg *w = arg;
    if (atomic_exchange(&w->taken, 1)) return;  // (already built: the game needed it first, warm_find)
    Prog *p = w->p;
    p->vi = xlat_load(w->vxh);
    p->fi = p->vi ? xlat_load(w->fxh) : NULL;
    if (p->vi && p->fi && p->vi->msl && p->fi->msl) {
        p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
        compile_program(p);
    } else {
        if (!p->vi) p->vi = calloc(1, sizeof *p->vi);  // (gone from cache/xlat: never ready, the game's own builds instead)
        if (!p->fi) p->fi = calloc(1, sizeof *p->fi);
        set_state(&p->state, 2);
    }
    const bool use_gpl = warm_mode_gpl();
    for (int i = 0; i < w->npipes; i++) {
        if (atomic_load(&p->state) == 1) build_pipeline_ex(w->pipes[i], use_gpl);
        else set_state(&w->pipes[i]->state, 2);
    }
    if (use_gpl && w->npipes == 0 && atomic_load(&p->state) == 1) gpl_prelink_program(p);
    warm_done(1);
}

// The program the game binds, if it was prebuilt: its translations' hashes as translate_program would compute them
static Prog *warm_find(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey) {
    if (!nwarm_progs || maxwell_dbg_code) return NULL;
    maxwell_gmem_base = HEAP_BASE;  // (as translate_program: part of the hash)
    maxwell_gmem_size = HEAP_MAX;
    const uint8_t *vc = (const uint8_t *)(uintptr_t)np->stages[0].code_addr, *fc = (const uint8_t *)(uintptr_t)np->stages[1].code_addr;
    size_t vmax = np->stages[0].const_offset ? np->stages[0].const_offset : 0x10000;
    size_t fmax = np->stages[1].const_offset ? np->stages[1].const_offset : 0x10000;
    size_t vn = maxwell_input_size(vc, vmax, STAGE_VERTEX);
    if (!vn) return NULL;
    uint64_t vxh = xlat_hash(vc, vn, STAGE_VERTEX, vkey);
    ShaderKey fk = *fkey;
    if (!warm_vs_mask(vxh, &fk.vs_out_mask)) return NULL;
    size_t fn = maxwell_input_size(fc, fmax, STAGE_FRAGMENT);
    if (!fn) return NULL;
    WarmProg *w = warm_prog_slot(vxh, xlat_hash(fc, fn, STAGE_FRAGMENT, &fk), false);
    if (!w) return NULL;
    if (!atomic_load(&w->taken)) run_job(warm_build, w);  // (needed now: ahead of the rest of the prewarm)
    return w->p;
}

// At the first draw: the recorded programs and pipelines, queued to be built
static void warm_cs_start(void);
static void warm_start(void) {
    static bool started;
    if (started || warm_off()) return;
    started = true;
    warm_cs_start();
    warm_t0 = SDL_GetTicksNS();
    FILE *f = fopen("cache/warm.bin", "rb");
    if (f) {
        uint32_t hdr[4] = {0};
        if (fread(hdr, sizeof hdr, 1, f) != 1 || hdr[0] != WARM_MAGIC || hdr[1] != WARM_VERSION || hdr[2] != sizeof(WarmRec)) {
            fclose(f);
            LOG("[shader] cache/warm.bin is from another version: starting a new one\n");
            remove("cache/warm.bin");
        } else {
            WarmRec r;
            warm_pipes = calloc(WARM_PIPES, sizeof *warm_pipes);
            WarmRec *live = malloc(WARM_PIPES * sizeof *live);  // (records whose translations are still cached)
            int nlive = 0, ndead = 0;
            pthread_mutex_lock(&warm_lock);
            while (fread(&r, sizeof r, 1, f) == 1 && nwarm_pipes < WARM_PIPES) {
                bool have = warm_prog_slot(r.xh[0], r.xh[1], false) != NULL;
                if (!have) {
                    char p0[64], p1[64];
                    struct stat sb;
                    snprintf(p0, sizeof p0, "cache/xlat/%016llx.bin", (unsigned long long)r.xh[0]);
                    snprintf(p1, sizeof p1, "cache/xlat/%016llx.bin", (unsigned long long)r.xh[1]);
                    if (stat(p0, &sb) || stat(p1, &sb)) { ndead++; continue; }
                }
                if (g_vk.dyn_vi) pipe_key_strip_vi(&r.k);
                if (!warm_seen_add(hash_words(0xcbf29ce484222325ull, &r, sizeof r))) continue;
                WarmProg *w = warm_prog_slot(r.xh[0], r.xh[1], true);
                if (!w) continue;
                live[nlive++] = r;
                if (!w->p) {
                    w->p = calloc(1, sizeof *w->p);
                    w->p->warm = true;
                    w->p->xh[0] = r.xh[0];
                    w->p->xh[1] = r.xh[1];
                    w->vs_out_mask = r.vs_out_mask;
                }
                Pipe *pp = calloc(1, sizeof *pp);
                pp->k = r.k;
                pp->k.prog = w->p;
                if (w->npipes == w->cap) { w->cap = w->cap ? w->cap * 2 : 4; w->pipes = realloc(w->pipes, w->cap * sizeof *w->pipes); }
                w->pipes[w->npipes++] = pp;
                warm_pipes[nwarm_pipes++] = pp;
                warm_insert(pp);
            }
            fclose(f);
            if (ndead) {  // (the file without them)
                FILE *o = fopen("cache/warm.bin.tmp", "wb");
                bool ok = o && fwrite(hdr, sizeof hdr, 1, o) == 1 && (int)fwrite(live, sizeof *live, nlive, o) == nlive;
                if (o && fclose(o)) ok = false;
                if (ok) { remove("cache/warm.bin"); ok = !rename("cache/warm.bin.tmp", "cache/warm.bin"); }
                if (!ok) remove("cache/warm.bin.tmp");
                LOG("[shader] prewarm: %d records dropped (their translations are from an older translator)\n", ndead);
            }
            pthread_mutex_unlock(&warm_lock);
            free(live);
        }
    }
    {   // Additional (VS, FS) shader pairs from --prepare-shaders: warm modules + GPL stage libs so unseen state combos fast-link inline.
        typedef struct { uint64_t xh[2]; uint32_t vs_out_mask, pad; } WarmPairRec;
        FILE *pf = fopen("cache/warm_pairs.bin", "rb");
        if (pf) {
            uint32_t phdr[4] = {0};
            if (fread(phdr, sizeof phdr, 1, pf) == 1 && phdr[0] == 0x53525057u && phdr[1] == 1u && phdr[2] == sizeof(WarmPairRec)) {
                WarmPairRec pr;
                int npairs_added = 0;
                while (fread(&pr, sizeof pr, 1, pf) == 1 && nwarm_progs < WARM_PROGS / 2 - 64) {
                    if (!pr.xh[0] || !pr.xh[1]) continue;
                    if (warm_prog_slot(pr.xh[0], pr.xh[1], false)) continue;
                    char p0[64], p1[64];
                    struct stat sb;
                    snprintf(p0, sizeof p0, "cache/xlat/%016llx.bin", (unsigned long long)pr.xh[0]);
                    snprintf(p1, sizeof p1, "cache/xlat/%016llx.bin", (unsigned long long)pr.xh[1]);
                    if (stat(p0, &sb) || stat(p1, &sb)) continue;
                    WarmProg *w = warm_prog_slot(pr.xh[0], pr.xh[1], true);
                    if (!w) continue;
                    w->p = calloc(1, sizeof *w->p);
                    w->p->warm = true;
                    w->p->xh[0] = pr.xh[0];
                    w->p->xh[1] = pr.xh[1];
                    w->vs_out_mask = pr.vs_out_mask;
                    npairs_added++;
                }
                if (npairs_added) LOG("[shader] prewarm: +%d prepared shader pairs queued for GPL stage cache\n", npairs_added);
            }
            fclose(pf);
        }
    }
    if (!nwarm_progs) return;
    LOG("[shader] prewarm: building %d programs, %d pipelines from earlier sessions (mode=%s)\n",
        nwarm_progs, nwarm_pipes, warm_mode_gpl() ? "gpl" : "mono");
    atomic_store(&warm_left, nwarm_progs);
    preparation_total = nwarm_progs;
    if (complete_frames_on()) preparation_status();
    for (int i = 0; i < WARM_PROGS; i++)
        if (warm_progs[i].p) run_job_at(warm_build, &warm_progs[i], true);
    if (complete_frames_on()) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 120;
        pthread_mutex_lock(&built_lock);
        while (atomic_load(&warm_left) > 0)
            if (pthread_cond_timedwait(&built_cond, &built_lock, &until)) break;
        bool ready = atomic_load(&warm_left) == 0;
        pthread_mutex_unlock(&built_lock);
        if (!ready) FATAL("[preparation] timed out; inspect worker diagnostics\n");
    }
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static int nfeedback;
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_why[i] = snap_reason; st.tex_bind_gen++; }
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

static uint64_t shader_texture_handle(int stage, uint32_t offset, uint32_t sampler_offset) {
    if (offset >= 0x168 && offset < 0x568 && (offset - 0x168) % 8 == 0) {
        uint32_t slot = (offset - 0x168) / 8;
        uint64_t texture = st.separate_tex[stage][slot];
        uint32_t sampler_slot = sampler_offset ? (sampler_offset - 0x568) / 8 : slot;
        uint64_t sampler = sampler_slot < 32 ? st.separate_sampler[stage][sampler_slot] : 0;
        return (texture & 0xfffff) | (sampler & 0xfff00000);
    }
    if (offset < 0x20 || (offset - 0x20) % 8) return 0;
    uint32_t slot = (offset - 0x20) / 8;
    return slot < 32 ? st.tex[stage][slot] : 0;
}

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    uint64_t h = shader_texture_handle(stage, st_->handle_offset, st_->bindless_offset);
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// Synchronize companion depth/stencil UI-scale flag when paired with a same-dimension color target.
static void sync_rt_ui_depth(const RtState *rt) {
    if (!rt || rt->ncolor <= 0 || !rt->color[0] || !rt->depth || !renderer_format_is_depth(rt->depth->format)) return;
    if (rt->depth->width != rt->color[0]->width || rt->depth->height != rt->color[0]->height) return;
    bool want_ui = renderer_texture_uses_ui_scale(rt->color[0]);
    if (rt->depth->is_ui_depth == want_ui) return;
    if (naliases) alias_before_write(rt->depth, 0, "ui-scale");
    rt->depth->is_ui_depth = want_ui;
}

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    if (pr == st.fb_prog && st.fb_gen == st.tex_bind_gen) return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!is_attachment(t)) continue;
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && si >= 0 && (snap_ok[si] || self_write) && existing) {
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            flush_pending_clears();
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, 0, 1}, .dstSubresource = {src->aspect, 0, 0, 1},
                              .extent = {src->width, src->height, 1}};
            vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = true;
            st.rt_dirty = true;
        }
    st.fb_prog = nfeedback == 0 ? (void *)pr : NULL;
    st.fb_gen = st.tex_bind_gen;
}

// ================================================================== resource binding
// Persistent zero buffer (Phase 5B): eliminates per-draw transient ring copies for null UBOs,
// null vertex streams, and ZERO_BINDING ({0, 0, 0, 1} at ZERO_VEC4_OFF).
#define ZERO_BUF_ZEROS  0x10000ull
#define ZERO_VEC4_OFF   0x10000ull
#define UNIT_RSCALE_OFF 0x10100ull
#define ZERO_BUF_SIZE   (ZERO_BUF_ZEROS + 1024ull)
static VkBuffer g_zero_buf;
static VmaAllocation g_zero_mem;

static VkBuffer vk_zero_buffer(void) {
    if (g_zero_buf) return g_zero_buf;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = ZERO_BUF_SIZE,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &g_zero_buf, &g_zero_mem, &info));
    memset(info.pMappedData, 0, ZERO_BUF_SIZE);
    static const float zvec4[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    memcpy((uint8_t *)info.pMappedData + ZERO_VEC4_OFF, zvec4, sizeof zvec4);
    float unit_rs[66][4] = {{0}};
    unit_rs[0][0] = unit_rs[0][1] = 1.0f;
    for (int t = 0; t < 64; t++) unit_rs[1 + t][0] = unit_rs[1 + t][1] = 1.0f;
    memcpy((uint8_t *)info.pMappedData + UNIT_RSCALE_OFF, unit_rs, sizeof unit_rs);
    vmaFlushAllocation(g_vk.vma, g_zero_mem, 0, ZERO_BUF_SIZE);
    return g_zero_buf;
}

static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Persistent UBO slab cache for immutable shader compiler constants (`cbuf k=1` / `ss->const_snap`).
// Keeps buffer/offset invariant across draws so `g_desc_cache` and `SS_DESC` hit cleanly without per-draw ring copies.
#define CSNAP_CHUNK_SIZE (4ull << 20)
#define CSNAP_TAB 4096
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used; } ConstChunk;
static ConstChunk *csnap_chunks;
static int ncsnap_chunks, csnap_active = -1;
static struct { uint64_t h1, h2, size; VkSpan span; } csnap_tab[CSNAP_TAB];
static uint32_t g_csnap_gen = 1;
#define CSNAP_ID_TAB 2048
static struct { uint64_t id, size; uint32_t gen; VkSpan span; } csnap_id_tab[CSNAP_ID_TAB];

static void csnap_reset(void) {
    for (int i = 0; i < ncsnap_chunks; i++)
        if (csnap_chunks[i].buf) vmaDestroyBuffer(g_vk.vma, csnap_chunks[i].buf, csnap_chunks[i].mem);
    free(csnap_chunks);
    csnap_chunks = NULL;
    ncsnap_chunks = 0;
    csnap_active = -1;
    g_csnap_gen++;
    memset(csnap_tab, 0, sizeof csnap_tab);
}

static VkSpan csnap_span(const void *data, uint64_t size) {
    if (!size) size = 16;
    if (size > CSNAP_CHUNK_SIZE) return vk_transient_copy(data, size, 256);
    uint64_t h1 = hash_words(0xcbf29ce484222325ull, data, size);
    uint64_t h2 = hash_words(0x9E3779B97F4A7C15ull ^ size, data, size);
    if (!h1) h1 = 1;
    uint32_t slot = (uint32_t)(h1 ^ (h1 >> 32)) & (CSNAP_TAB - 1);
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (CSNAP_TAB - 1)) {
        if (csnap_tab[slot].size == size && csnap_tab[slot].h1 == h1 && csnap_tab[slot].h2 == h2)
            return csnap_tab[slot].span;
        if (!csnap_tab[slot].size) break;
    }
    VkSpan s = {0};
    bool fit = false;
    if (csnap_active >= 0) {
        ConstChunk *c = &csnap_chunks[csnap_active];
        uint64_t off = (c->used + 255ull) & ~255ull;
        if (off + size <= c->size) {
            memcpy(c->ptr + off, data, size);
            c->used = off + size;
            s = (VkSpan){c->buf, off, c->ptr + off};
            fit = true;
        }
    }
    if (!fit) {
        ConstChunk *arr = realloc(csnap_chunks, (size_t)(ncsnap_chunks + 1) * sizeof *csnap_chunks);
        if (!arr) return vk_transient_copy(data, size, 256);
        csnap_chunks = arr;
        ConstChunk *c = &csnap_chunks[ncsnap_chunks];
        memset(c, 0, sizeof *c);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = CSNAP_CHUNK_SIZE,
                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                               VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info) != VK_SUCCESS)
            return vk_transient_copy(data, size, 256);
        c->ptr = info.pMappedData;
        c->size = CSNAP_CHUNK_SIZE;
        c->used = size;
        memcpy(c->ptr, data, size);
        s = (VkSpan){c->buf, 0, c->ptr};
        csnap_active = ncsnap_chunks++;
    }
    csnap_tab[slot].h1 = h1;
    csnap_tab[slot].h2 = h2;
    csnap_tab[slot].size = size;
    csnap_tab[slot].span = s;
    return s;
}

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into persistent/transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    if (k == 0) {
        if (stage != 5) {
            uint64_t seq = vk_pending_seq();
            uint64_t size = si->cbuf_size[0] > 0x800 ? 0x800 : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
            if (st.drv_memo[stage].seq == seq && st.drv_memo[stage].sbuf_gen == st.sbuf_gen[stage] &&
                st.drv_memo[stage].size == size) {
                return st.drv_memo[stage].info;
            }
            uint32_t drv[0x800 / 4] = {0};
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[stage][i].addr;
                e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                e[2] = (uint32_t)st.sbuf[stage][i].size;
            }
            VkDescriptorBufferInfo info = ubo_span(copy_dedupe(stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
            st.drv_memo[stage].seq = seq;
            st.drv_memo[stage].sbuf_gen = st.sbuf_gen[stage];
            st.drv_memo[stage].size = size;
            st.drv_memo[stage].info = info;
            return info;
        }
        uint32_t drv[0x800 / 4] = {0};
        drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
        for (int i = 0; i < 16; i++) {
            uint32_t *u = &drv[(0x210 + 16 * i) / 4];
            u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
            uint32_t *e = &drv[(0x310 + 16 * i) / 4];
            e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500) size = 0x500;
        return ubo_span(copy_dedupe(DEDUPE_DRV_C, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : (si->cbuf_size[1] ? si->cbuf_size[1] : 16);
        if (ss->const_snap && size <= ss->const_snap_size) {
            if (ss->const_snap_id) {
                uint32_t idx = (uint32_t)((ss->const_snap_id * 0x9E3779B97F4A7C15ull) >> 53) & (CSNAP_ID_TAB - 1);
                if (csnap_id_tab[idx].gen == g_csnap_gen && csnap_id_tab[idx].id == ss->const_snap_id &&
                    csnap_id_tab[idx].size == size) {
                    return ubo_span(csnap_id_tab[idx].span, size);
                }
                VkSpan s = csnap_span(ss->const_snap, size);
                csnap_id_tab[idx].gen = g_csnap_gen;
                csnap_id_tab[idx].id = ss->const_snap_id;
                csnap_id_tab[idx].size = size;
                csnap_id_tab[idx].span = s;
                return ubo_span(s, size);
            }
            return ubo_span(csnap_span(ss->const_snap, size), size);
        }
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) {
        uint64_t zsz = size > ZERO_BUF_ZEROS ? ZERO_BUF_ZEROS : size;
        return ubo_span((VkSpan){vk_zero_buffer(), 0, NULL}, zsz);
    }
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    static int full = -1;  // (test) LARECOMP_CBUF_FULL=1: dynamically indexed cbufs bound as a full 64 KB of guest memory
    if (full < 0) full = getenv("LARECOMP_CBUF_FULL") != NULL;
    if (full && (si->cbuf_dynamic & (1u << k))) size = 0x10000;
    else if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    static int cbuf_memo_on = -1;
    if (cbuf_memo_on < 0) {
        const char *e = getenv("ENGAGE_CBUF_STAGE_MEMO");
        cbuf_memo_on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    if (cbuf_memo_on && stage != 5 && idx >= 0 && idx < 18) {
        static struct {
            uint64_t seq, gen, addr, size;
            uint32_t list_gen;
            VkDescriptorBufferInfo info;
        } cmemo[2][18];
        int sg = stage == 1 ? 1 : 0;
        uint64_t seq = vk_pending_seq();
        if (cmemo[sg][idx].seq == seq && cmemo[sg][idx].gen == gcopy_gen &&
            cmemo[sg][idx].list_gen == gcopy_list_gen &&
            cmemo[sg][idx].addr == r.addr && cmemo[sg][idx].size == size) {
            return cmemo[sg][idx].info;
        }
        VkDescriptorBufferInfo info = ubo_span(guest_copy(r.addr, size), size);
        cmemo[sg][idx].seq = seq;
        cmemo[sg][idx].gen = gcopy_gen;
        cmemo[sg][idx].list_gen = gcopy_list_gen;
        cmemo[sg][idx].addr = r.addr;
        cmemo[sg][idx].size = size;
        cmemo[sg][idx].info = info;
        return info;
    }
    return ubo_span(guest_copy(r.addr, size), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;
static bool gmem_managed;
static bool gmem_coherent;

static uint32_t host_coherent_mem_type(uint32_t bits, bool *out_coherent) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t first = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((f & need) != need) continue;
        if (first == UINT32_MAX) first = i;
        if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
            if (out_coherent) *out_coherent = true;
            return i;
        }
    }
    if (first != UINT32_MAX) {
        if (out_coherent) *out_coherent = true;
        return first;
    }
    if (out_coherent) *out_coherent = false;
    return (uint32_t)__builtin_ctz(bits);
}

// Called on the main thread before any guest code runs, while the reserved heap is empty.
// Ordinary Vulkan memory avoids the AMD USERPTR/HMM walk on every command submission.
void vk_guest_heap_prepare(void) {
    if (!getenv("FE3H_MANAGED_HEAP") || !g_vk.dev || gmem_managed) return;
    if (!g_vk.placed_heap) { LOG("[managed-heap] unavailable, using host import\n"); return; }
    if (gmem_buf) FATAL("managed heap must be installed before guest execution\n");
    PFN_vkMapMemory2KHR map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkMapMemory2KHR");
    if (!map2) { LOG("[managed-heap] vkMapMemory2KHR missing\n"); return; }
    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT placed = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &placed};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    if (!placed.minPlacedMemoryMapAlignment || HEAP_BASE % placed.minPlacedMemoryMapAlignment) {
        LOG("[managed-heap] incompatible placement alignment\n"); return;
    }
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = HEAP_MAX,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) return;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        VkMemoryPropertyFlags flags = mp.memoryTypes[i].propertyFlags;
        VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (!(req.memoryTypeBits & (1u << i)) || (flags & need) != need) continue;
        if (type == UINT32_MAX) type = i;
        if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) { type = i; break; }
    }
    if (type == UINT32_MAX || req.size > HEAP_MAX || req.size % placed.minPlacedMemoryMapAlignment) {
        vkDestroyBuffer(g_vk.dev, buf, NULL); LOG("[managed-heap] compatible memory type/size unavailable\n"); return;
    }
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = HEAP_MAX, .memoryTypeIndex = type};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) { vkDestroyBuffer(g_vk.dev, buf, NULL); return; }
    if (vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS) { vkDestroyBuffer(g_vk.dev, buf, NULL); vkFreeMemory(g_vk.dev, mem, NULL); return; }
    VkMemoryMapPlacedInfoEXT address = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = (void *)(uintptr_t)HEAP_BASE};
    VkMemoryMapInfoKHR mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .pNext = &address,
        .flags = VK_MEMORY_MAP_PLACED_BIT_EXT, .memory = mem, .offset = 0, .size = VK_WHOLE_SIZE};
    void *mapped = NULL;
    VkResult result = map2(g_vk.dev, &mi, &mapped);
    if (result != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, buf, NULL); vkFreeMemory(g_vk.dev, mem, NULL);
        LOG("[managed-heap] mapping failed (%d), retaining anonymous heap\n", result); return;
    }
    if (mapped != (void *)(uintptr_t)HEAP_BASE) FATAL("placed heap returned wrong address\n");
    memset(mapped, 0, HEAP_MAX);
    gmem_buf = buf; gmem_mem = mem; gmem_size = HEAP_MAX; gmem_managed = true; gmem_coherent = true;
#ifdef __linux__
    // Validate the shared backing before the guest uses it: CPU write -> GPU copy -> CPU read.
    volatile uint32_t *probe = mapped;
    probe[0] = 0x6d6f723au; probe[1] = 0;
    VkCommandBuffer cb = vk_cmd();
    VkBufferCopy cp = {0, 4, 4};
    vkCmdCopyBuffer(cb, buf, buf, 1, &cp);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &dep);
    renderer_submit(); vk_wait_seq(submit_seq);
    if (probe[1] != probe[0]) FATAL("managed heap CPU/GPU backing mismatch\n");
    int fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    uint32_t readback = 0;
    ssize_t nr = fd >= 0 ? pread(fd, &readback, 4, (off_t)HEAP_BASE) : -1;
    if (fd >= 0) close(fd);
    if (nr != 4 || readback != probe[0]) FATAL("managed heap cannot be read by movie path probe\n");
    probe[0] = probe[1] = 0;
    LOG("[managed-heap] CPU/GPU coherence and movie path read checks passed\n");
#endif
    LOG("[managed-heap] Vulkan allocation at guest address: %llu MB, type %u, flags %#x; no USERPTR import\n",
        (unsigned long long)(HEAP_MAX >> 20), type, mp.memoryTypes[type].propertyFlags);
}

// Called only after guest threads, reset hooks and kernel state are stopped, before replacing guest mappings.
void vk_guest_heap_release(void) {
    if (!gmem_managed) return;
    vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
    vkUnmapMemory(g_vk.dev, gmem_mem);
    vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    gmem_buf = VK_NULL_HANDLE; gmem_mem = VK_NULL_HANDLE; gmem_size = 0; gmem_managed = false;
}


static bool gmem_import(uint64_t size) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)HEAP_BASE};
    bool coherent = false;
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = host_coherent_mem_type(mp.memoryTypeBits, &coherent)};
    VkDeviceMemory mem;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_wait_seq(submit_seq);
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_coherent = coherent;
    LOG("[vk] guest heap imported for shader global memory: %llu MB\n", (unsigned long long)(size >> 20));
    return true;
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import;
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (!off && want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    return (VkDescriptorBufferInfo){vk_zero_buffer(), 0, 4096};
}

// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;

static VkDescriptorBufferInfo gfast_info(void) {
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || !gmem_buf) return;
    struct { uint64_t lo, hi; } r[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers, 256-aligned
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE + sz > gmem_size) continue;
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > gmem_size) hi = gmem_size;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    vkCmdCopyBuffer(cb, gmem_buf, gfast_buf, (uint32_t)m, cp);
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
static void gfast_finish(VkCommandBuffer cb) {
    if (!gfast_n) return;
    VkBufferCopy back[GMAP_MAX];
    for (int i = 0; i < gfast_n; i++) back[i] = (VkBufferCopy){gfast_cp[i].dstOffset, gfast_cp[i].srcOffset, gfast_cp[i].size};
    vk_full_barrier(cb);
    vkCmdCopyBuffer(cb, gfast_buf, gmem_buf, (uint32_t)gfast_n, back);
    vk_full_barrier(cb);
    gfast_n = 0;
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
// Phase 5B: covers both ALIAS_BASE (Engage NVN pools) and HEAP_BASE.
#define PT_BASE  ALIAS_BASE
#define PT_END   (HEAP_BASE + HEAP_MAX)
#define PT_PAGES ((PT_END - PT_BASE) / VC_PAGE)
static inline uint64_t pt_idx(uint64_t addr) { return (addr - PT_BASE) / VC_PAGE; }

static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(PT_PAGES, sizeof *vc_page_gen);
    vc_page_gpu = calloc(PT_PAGES, 1);
    vc_page_gen[pt_idx(HEAP_BASE)] = ++vc_gen;  // (the probe took page 0's tracking)
    LOG("[vk] page write tracking active (ALIAS_BASE + HEAP_BASE)\n");
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside tracked guest memory, or pages the GPU writes).
// *now: the generation to pass next time.
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size || !pt_init()) return -1;
    uint64_t end = addr + size;
    if (end < addr) return -1;
    bool in_alias = (addr >= ALIAS_BASE && end <= ALIAS_BASE + ALIAS_SIZE);
    bool in_heap = (addr >= HEAP_BASE && end <= HEAP_BASE + HEAP_MAX);
    if (!in_alias && !in_heap) return -1;
    uint64_t lo_addr = addr & ~(VC_PAGE - 1), hi_addr = (end + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(lo_addr, hi_addr - lo_addr, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) {
        for (uint64_t a = lo_addr; a < hi_addr; a += VC_PAGE) vc_page_gen[pt_idx(a)] = g;
    } else {
        for (int k = 0; k < n; k++) vc_page_gen[pt_idx(pages[k])] = g;
    }
    *now = g;
    int changed = 0;
    for (uint64_t a = lo_addr; a < hi_addr; a += VC_PAGE) {
        uint64_t idx = pt_idx(a);
        if (vc_page_gpu[idx]) return -1;
        if (vc_page_gen[idx] > since) changed = 1;
    }
    return changed;
}

// Heap pages [lo, hi) (offsets from HEAP_BASE) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    uint64_t base_p = pt_idx(HEAP_BASE);
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++)
        vc_page_gpu[base_p + p] = 1;
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || !gmem_buf || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (hi > gmem_size) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        uint64_t hp0 = pt_idx(HEAP_BASE);
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[hp0 + p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t hp0 = pt_idx(HEAP_BASE);
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[hp0 + p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[pt_idx(pages[k])] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[hp0 + p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc) {
            vkCmdCopyBuffer(cb, gmem_buf, e->buf, (uint32_t)nc, cp);
            for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// ================================================================== zero-copy ALIAS_BASE NVN pool imports (Phase 5B)
// Engage allocates its NVN memory pools in ALIAS_BASE (0x70C0000000..0x7200000000).
// Importing active pools lazily via VK_EXT_external_memory_host eliminates per-draw CPU
// vertex/index copies and CPU index scans. Rollback: ENGAGE_ALIAS_DIRECT=0.
#define ALIAS_POOL_MAX 512
#define ALIAS_DEAD_MAX 256
#define ALIAS_PRE_Q 256
typedef struct {
    uint64_t base, size, id, last_seq;
    VkBuffer buf;
    VkDeviceMemory mem;
    bool coherent;
    bool active;
    bool import_failed;
    bool importing;
    bool preimport_queued;
} AliasPool;
static AliasPool g_alias_pools[ALIAS_POOL_MAX];
static int g_alias_last = -1;
static uint64_t g_alias_next_id = 1;
static pthread_mutex_t g_alias_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_alias_imp_cv = PTHREAD_COND_INITIALIZER;

typedef struct { VkBuffer buf; VkDeviceMemory mem; uint64_t retire_seq, base, size; } AliasDead;
static AliasDead g_alias_dead[ALIAS_DEAD_MAX];
static int g_alias_ndead;
static pthread_mutex_t g_alias_dead_lock = PTHREAD_MUTEX_INITIALIZER;
#define ALIAS_RECYCLED_MAX 64
static uint64_t g_alias_recycled[ALIAS_RECYCLED_MAX];
static int g_alias_recycled_pos;

static bool alias_is_recycled_locked(uint64_t base) {
    for (int i = 0; i < ALIAS_RECYCLED_MAX; i++)
        if (g_alias_recycled[i] == base) return true;
    return false;
}
static void alias_mark_recycled_locked(uint64_t base) {
    if (!base || alias_is_recycled_locked(base)) return;
    g_alias_recycled[g_alias_recycled_pos] = base;
    g_alias_recycled_pos = (g_alias_recycled_pos + 1) % ALIAS_RECYCLED_MAX;
}

static struct { uint64_t addr, size; } g_alias_pre_q[ALIAS_PRE_Q];
static int g_alias_pre_head, g_alias_pre_count;
static pthread_mutex_t g_alias_pre_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_alias_pre_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t g_alias_pre_once = PTHREAD_ONCE_INIT;

static bool alias_direct_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_ALIAS_DIRECT");
        on = (e && strcmp(e, "0") == 0) ? 0 : 1;
    }
    return on != 0;
}

static bool alias_defer_free_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_ALIAS_DEFER_FREE");
        on = (e && strcmp(e, "0") == 0) ? 0 : 1;
    }
    return on != 0;
}

static bool alias_preimport_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_ALIAS_PREIMPORT");
        on = (e && atoi(e) != 0) ? 1 : 0;  // off by default: eager import pins unused texture/CPU pools (~800 MB)
    }
    return on != 0;
}

static bool alias_buf_preimport_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_ALIAS_BUF_PREIMPORT");
        on = (!e || atoi(e) != 0) ? 1 : 0;  // selective background import for pools actually backing NVN buffers
    }
    return on != 0;
}

static bool merge_alias_pools_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_MERGE_ALIAS_POOLS");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static uint64_t alias_safe_pending_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq + 1;
    pthread_mutex_unlock(&seq_lock);
    return s;
}

static void alias_collect_dead(bool force) {
    VkBuffer bufs[ALIAS_DEAD_MAX];
    VkDeviceMemory mems[ALIAS_DEAD_MAX];
    int n = 0;
    uint64_t done = force ? UINT64_MAX : vk_completed_seq();
    pthread_mutex_lock(&g_alias_dead_lock);
    int keep = 0;
    for (int i = 0; i < g_alias_ndead; i++) {
        if (force || done >= g_alias_dead[i].retire_seq) {
            bufs[n] = g_alias_dead[i].buf;
            mems[n] = g_alias_dead[i].mem;
            n++;
        } else {
            g_alias_dead[keep++] = g_alias_dead[i];
        }
    }
    g_alias_ndead = keep;
    pthread_mutex_unlock(&g_alias_dead_lock);
    if (g_vk.dev) {
        for (int i = 0; i < n; i++) {
            if (bufs[i]) vkDestroyBuffer(g_vk.dev, bufs[i], NULL);
            if (mems[i]) vkFreeMemory(g_vk.dev, mems[i], NULL);
        }
    }
}

static void alias_collect_dead_range(uint64_t addr, uint64_t size, bool already_synced) {
    VkBuffer bufs[ALIAS_DEAD_MAX];
    VkDeviceMemory mems[ALIAS_DEAD_MAX];
    int n = 0;
    uint64_t end = addr + size;
    uint64_t done = already_synced ? UINT64_MAX : vk_completed_seq();
    bool need_sync = false;
    pthread_mutex_lock(&g_alias_dead_lock);
    for (int i = 0; i < g_alias_ndead; i++) {
        AliasDead *d = &g_alias_dead[i];
        bool overlaps = d->size && d->base < end && d->base + d->size > addr;
        if (overlaps && done < d->retire_seq) { need_sync = true; break; }
    }
    pthread_mutex_unlock(&g_alias_dead_lock);
    if (need_sync && g_vk.dev) {
        if (drain_guard_on()) vk_async_drain();
        vk_backend_lock();
        renderer_sync();
        vk_backend_unlock();
        done = UINT64_MAX;
    }
    pthread_mutex_lock(&g_alias_dead_lock);
    int keep = 0;
    for (int i = 0; i < g_alias_ndead; i++) {
        AliasDead *d = &g_alias_dead[i];
        bool overlaps = d->size && d->base < end && d->base + d->size > addr;
        if (overlaps || done >= d->retire_seq) {
            bufs[n] = d->buf;
            mems[n] = d->mem;
            n++;
        } else {
            g_alias_dead[keep++] = *d;
        }
    }
    g_alias_ndead = keep;
    pthread_mutex_unlock(&g_alias_dead_lock);
    if (g_vk.dev) {
        for (int i = 0; i < n; i++) {
            if (bufs[i]) vkDestroyBuffer(g_vk.dev, bufs[i], NULL);
            if (mems[i]) vkFreeMemory(g_vk.dev, mems[i], NULL);
        }
    }
}

static void alias_defer_dead(const VkBuffer *bufs, const VkDeviceMemory *mems, const uint64_t *seqs,
                             const uint64_t *bases, const uint64_t *sizes, int count) {
    if (!count) return;
    VkBuffer overflow_buf[64];
    VkDeviceMemory overflow_mem[64];
    int nover = 0;
    uint64_t min_wait_seq = UINT64_MAX;
    uint64_t cur_pending = alias_safe_pending_seq();
    pthread_mutex_lock(&g_alias_dead_lock);
    for (int i = 0; i < count; i++) {
        uint64_t rseq = seqs[i] > cur_pending ? seqs[i] + 1 : cur_pending + 1;
        if (g_alias_ndead < ALIAS_DEAD_MAX) {
            g_alias_dead[g_alias_ndead++] = (AliasDead){bufs[i], mems[i], rseq, bases[i], sizes[i]};
        } else if (nover < 64) {
            overflow_buf[nover] = bufs[i];
            overflow_mem[nover] = mems[i];
            if (rseq < min_wait_seq) min_wait_seq = rseq;
            nover++;
        }
    }
    pthread_mutex_unlock(&g_alias_dead_lock);
    if (nover > 0 && g_vk.dev) {
        if (drain_guard_on()) vk_async_drain();
        vk_backend_lock();
        renderer_sync();
        vk_backend_unlock();
        for (int i = 0; i < nover; i++) {
            if (overflow_buf[i]) vkDestroyBuffer(g_vk.dev, overflow_buf[i], NULL);
            if (overflow_mem[i]) vkFreeMemory(g_vk.dev, overflow_mem[i], NULL);
        }
    }
}

static bool alias_pool_import_raw(uint64_t base, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem, bool *out_coherent) {
    if (!g_vk.dev || !g_vk.host_import || !size) return false;
    static VkDevice cached_dev;
    static PFN_vkGetMemoryHostPointerPropertiesEXT cached_props;
    if (cached_dev != g_vk.dev) {
        cached_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
        cached_dev = g_vk.dev;
    }
    PFN_vkGetMemoryHostPointerPropertiesEXT props = cached_props;
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                        (void *)(uintptr_t)base, &mp) != VK_SUCCESS || !mp.memoryTypeBits)
        return false;
    bool coherent = false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)base};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = host_coherent_mem_type(mp.memoryTypeBits, &coherent)};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) {
        vkFreeMemory(g_vk.dev, mem, NULL);
        return false;
    }
    if (vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        vkFreeMemory(g_vk.dev, mem, NULL);
        return false;
    }
    *out_buf = buf;
    *out_mem = mem;
    if (out_coherent) *out_coherent = coherent;
    LOG("[vk] alias pool imported zero-copy: %llx (%llu MB)\n",
        (unsigned long long)base, (unsigned long long)(size >> 20));
    return true;
}

static AliasPool *alias_import_slot_locked(AliasPool *p) {
    uint64_t b = p->base, sz = p->size, pid = p->id;
    while (p->active && p->id == pid && p->importing)
        pthread_cond_wait(&g_alias_imp_cv, &g_alias_pool_lock);
    AliasPool *cur = NULL;
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        if (g_alias_pools[i].active && g_alias_pools[i].id == pid) { cur = &g_alias_pools[i]; break; }
    }
    if (!cur) return NULL;
    if (cur->buf) return cur;
    if (cur->import_failed) return NULL;
    b = cur->base; sz = cur->size;
    cur->importing = true;
    pthread_mutex_unlock(&g_alias_pool_lock);

    VkBuffer nbuf = VK_NULL_HANDLE;
    VkDeviceMemory nmem = VK_NULL_HANDLE;
    bool coherent = false;
    bool ok = alias_pool_import_raw(b, sz, &nbuf, &nmem, &coherent);

    pthread_mutex_lock(&g_alias_pool_lock);
    AliasPool *match = NULL;
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        if (g_alias_pools[i].active && g_alias_pools[i].id == pid) {
            match = &g_alias_pools[i];
            break;
        }
    }
    if (match && match->base == b && match->size == sz && !match->buf && !match->import_failed) {
        match->importing = false;
        if (ok) {
            match->buf = nbuf;
            match->mem = nmem;
            match->coherent = coherent;
        } else {
            match->import_failed = true;
        }
        pthread_cond_broadcast(&g_alias_imp_cv);
        return match->buf ? match : NULL;
    }
    if (match) match->importing = false;
    pthread_cond_broadcast(&g_alias_imp_cv);
    if (ok && g_vk.dev) {
        vkDestroyBuffer(g_vk.dev, nbuf, NULL);
        vkFreeMemory(g_vk.dev, nmem, NULL);
    }
    return (match && match->buf) ? match : NULL;
}

static void *alias_preimport_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_alias_pre_mu);
        while (g_alias_pre_count == 0) pthread_cond_wait(&g_alias_pre_cv, &g_alias_pre_mu);
        uint64_t addr = g_alias_pre_q[g_alias_pre_head].addr;
        uint64_t size = g_alias_pre_q[g_alias_pre_head].size;
        g_alias_pre_head = (g_alias_pre_head + 1) % ALIAS_PRE_Q;
        g_alias_pre_count--;
        pthread_mutex_unlock(&g_alias_pre_mu);
        if (!g_vk.dev || !g_vk.host_import || !size) continue;

        pthread_mutex_lock(&g_alias_pool_lock);
        AliasPool *target = NULL;
        for (int i = 0; i < ALIAS_POOL_MAX; i++) {
            AliasPool *p = &g_alias_pools[i];
            if (p->active && !p->buf && !p->import_failed && !p->importing &&
                addr >= p->base && addr + size <= p->base + p->size) {
                target = p;
                break;
            }
        }
        if (target) alias_import_slot_locked(target);
        pthread_mutex_unlock(&g_alias_pool_lock);
    }
    return NULL;
}

static void alias_preimport_init(void) {
    pthread_t th;
    if (pthread_create(&th, NULL, alias_preimport_worker, NULL) == 0) pthread_detach(th);
}

static void alias_preimport_enqueue_raw(uint64_t addr, uint64_t size) {
    if (!alias_direct_on() || !g_vk.dev || !g_vk.host_import || !size) return;
    pthread_once(&g_alias_pre_once, alias_preimport_init);
    pthread_mutex_lock(&g_alias_pre_mu);
    if (g_alias_pre_count < ALIAS_PRE_Q) {
        int tail = (g_alias_pre_head + g_alias_pre_count) % ALIAS_PRE_Q;
        g_alias_pre_q[tail].addr = addr;
        g_alias_pre_q[tail].size = size;
        g_alias_pre_count++;
        pthread_cond_signal(&g_alias_pre_cv);
    }
    pthread_mutex_unlock(&g_alias_pre_mu);
}

static void alias_preimport_enqueue(uint64_t addr, uint64_t size) {
    if (!alias_preimport_on()) return;
    alias_preimport_enqueue_raw(addr, size);
}

void vk_alias_pool_preimport_hint(uint64_t addr, uint64_t size) {
    if (!alias_buf_preimport_on() || !alias_direct_on() || !g_vk.dev || !g_vk.host_import || !size) return;
    if (addr < ALIAS_BASE || addr + size < addr || addr + size > ALIAS_BASE + ALIAS_SIZE) return;
    uint64_t qbase = 0, qsize = 0;
    pthread_mutex_lock(&g_alias_pool_lock);
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        AliasPool *p = &g_alias_pools[i];
        if (p->active && addr >= p->base && addr + size <= p->base + p->size) {
            if (!p->buf && !p->importing && !p->import_failed && !p->preimport_queued &&
                !alias_is_recycled_locked(p->base)) {
                p->preimport_queued = true;
                qbase = p->base;
                qsize = p->size;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_alias_pool_lock);
    if (qsize) alias_preimport_enqueue_raw(qbase, qsize);
}

static void alias_add_range_locked(uint64_t base, uint64_t size) {
    if (!size) return;
    int free_i = -1, unimported_i = -1;
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        if (g_alias_pools[i].active && g_alias_pools[i].base <= base &&
            g_alias_pools[i].base + g_alias_pools[i].size >= base + size)
            return;
        if (!g_alias_pools[i].active && free_i < 0) free_i = i;
        else if (g_alias_pools[i].active && !g_alias_pools[i].buf && !g_alias_pools[i].importing && unimported_i < 0)
            unimported_i = i;
    }
    int slot = free_i >= 0 ? free_i : unimported_i;
    if (slot >= 0) g_alias_pools[slot] = (AliasPool){.base = base, .size = size, .id = g_alias_next_id++, .active = true};
}

void vk_alias_pool_register(uint64_t storage, uint64_t size) {
    if (!size || storage < ALIAS_BASE || storage + size < storage || storage + size > ALIAS_BASE + ALIAS_SIZE) return;
    if ((storage & 4095ull) || (size & 4095ull)) return;
    pthread_mutex_lock(&g_alias_pool_lock);
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        if (g_alias_pools[i].active && g_alias_pools[i].base <= storage &&
            g_alias_pools[i].base + g_alias_pools[i].size >= storage + size) {
            pthread_mutex_unlock(&g_alias_pool_lock);
            return;
        }
    }
    if (merge_alias_pools_on()) {
        uint64_t m0 = storage, m1 = storage + size;
        int merged_into = -1;
        for (int i = 0; i < ALIAS_POOL_MAX; i++) {
            AliasPool *p = &g_alias_pools[i];
            if (!p->active || p->buf || p->import_failed || p->importing) continue;
            uint64_t p0 = p->base, p1 = p->base + p->size;
            if (m0 <= p1 && m1 >= p0) {
                if (p0 < m0) m0 = p0;
                if (p1 > m1) m1 = p1;
                if (merged_into < 0) {
                    merged_into = i;
                } else {
                    memset(p, 0, sizeof *p);
                    if (g_alias_last == i) g_alias_last = -1;
                }
            }
        }
        if (merged_into >= 0) {
            g_alias_pools[merged_into].base = m0;
            g_alias_pools[merged_into].size = m1 - m0;
            g_alias_pools[merged_into].id = g_alias_next_id++;
            g_alias_pools[merged_into].preimport_queued = false;
            pthread_mutex_unlock(&g_alias_pool_lock);
            alias_preimport_enqueue(m0, m1 - m0);
            return;
        }
    }
    alias_add_range_locked(storage, size);
    pthread_mutex_unlock(&g_alias_pool_lock);
    alias_preimport_enqueue(storage, size);
}

static bool alias_pool_unregister_impl(uint64_t addr, uint64_t size, bool force_sync) {
    if (!size || addr < ALIAS_BASE || addr + size < addr || addr >= ALIAS_BASE + ALIAS_SIZE) return false;
    uint64_t end = addr + size;
    VkBuffer dead_buf[64];
    VkDeviceMemory dead_mem[64];
    uint64_t dead_seq[64], dead_base[64], dead_size[64];
    uint64_t rem_base[64], rem_size[64];
    int ndead = 0, nrem = 0;

    pthread_mutex_lock(&g_alias_pool_lock);
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        AliasPool *p = &g_alias_pools[i];
        if (!p->active) continue;
        uint64_t p0 = p->base, p1 = p->base + p->size;
        if (p0 < end && p1 > addr) {
            alias_mark_recycled_locked(p0);
            if (p0 < addr && nrem < 64) { rem_base[nrem] = p0; rem_size[nrem] = addr - p0; nrem++; }
            if (p1 > end && nrem < 64) { rem_base[nrem] = end; rem_size[nrem] = p1 - end; nrem++; }
            if (p->buf && ndead < 64) {
                dead_buf[ndead] = p->buf;
                dead_mem[ndead] = p->mem;
                dead_seq[ndead] = p->last_seq;
                dead_base[ndead] = p0;
                dead_size[ndead] = p1 - p0;
                ndead++;
            }
            memset(p, 0, sizeof *p);
            if (g_alias_last == i) g_alias_last = -1;
        }
    }
    for (int i = 0; i < nrem; i++) alias_add_range_locked(rem_base[i], rem_size[i]);
    pthread_cond_broadcast(&g_alias_imp_cv);
    pthread_mutex_unlock(&g_alias_pool_lock);

    if (ndead > 0 && g_vk.dev) {
        if (!force_sync && alias_defer_free_on()) {
            alias_defer_dead(dead_buf, dead_mem, dead_seq, dead_base, dead_size, ndead);
            return false;
        }
        // Physical page unmap or rollback path: drain worker queue and wait GPU idle before freeing USERPTR.
        if (drain_guard_on()) vk_async_drain();
        vk_backend_lock();
        renderer_sync();
        for (int i = 0; i < ndead; i++) {
            vkDestroyBuffer(g_vk.dev, dead_buf[i], NULL);
            vkFreeMemory(g_vk.dev, dead_mem[i], NULL);
        }
        vk_backend_unlock();
        return true;
    }
    return false;
}

void vk_alias_pool_unregister(uint64_t addr, uint64_t size) {
    bool synced = alias_pool_unregister_impl(addr, size, true);
    alias_collect_dead_range(addr, size, synced);
}

void vk_alias_pool_unregister_deferred(uint64_t addr, uint64_t size) {
    (void)alias_pool_unregister_impl(addr, size, false);
}

void vk_alias_pool_unregister_sync(uint64_t addr, uint64_t size) {
    bool synced = alias_pool_unregister_impl(addr, size, true);
    alias_collect_dead_range(addr, size, synced);
}

static bool alias_lookup_buf(uint64_t addr, uint64_t size, bool require_coherent, VkBuffer *buf, VkDeviceSize *off) {
    if (!alias_direct_on() || !g_vk.host_import || !size) return false;
    uint64_t end = addr + size;
    if (end < addr || addr < ALIAS_BASE || end > ALIAS_BASE + ALIAS_SIZE) return false;
    uint64_t seq = vk_pending_seq();
    pthread_mutex_lock(&g_alias_pool_lock);
    if (g_alias_last >= 0 && g_alias_last < ALIAS_POOL_MAX) {
        AliasPool *lp = &g_alias_pools[g_alias_last];
        if (lp->active && addr >= lp->base && end <= lp->base + lp->size) {
            if (!lp->buf && !lp->import_failed) lp = alias_import_slot_locked(lp);
            if (lp && lp->active && addr >= lp->base && end <= lp->base + lp->size && lp->buf && (!require_coherent || lp->coherent)) {
                if (seq > lp->last_seq) lp->last_seq = seq;
                *buf = lp->buf;
                *off = addr - lp->base;
                pthread_mutex_unlock(&g_alias_pool_lock);
                return true;
            }
        }
    }
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        AliasPool *p = &g_alias_pools[i];
        if (!p->active || addr < p->base || end > p->base + p->size) continue;
        if (!p->buf && !p->import_failed) p = alias_import_slot_locked(p);
        if (p && p->active && addr >= p->base && end <= p->base + p->size && p->buf && (!require_coherent || p->coherent)) {
            g_alias_last = (int)(p - g_alias_pools);
            if (seq > p->last_seq) p->last_seq = seq;
            *buf = p->buf;
            *off = addr - p->base;
            pthread_mutex_unlock(&g_alias_pool_lock);
            return true;
        }
        break;
    }
    pthread_mutex_unlock(&g_alias_pool_lock);
    return false;
}

static bool alias_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    return alias_lookup_buf(addr, size, false, buf, off);
}

static bool alias_direct_copy(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    return alias_lookup_buf(addr, size, true, buf, off);
}

// Vertex / index data from imported guest pools (ALIAS_BASE or HEAP_BASE):
// read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. LARECOMP_VK_COPY_VERTICES=1 forces copies.
static uint64_t stat_copy_waits;
static bool copy_order_on(void) {  // ENGAGE_COPY_ORDER=0: copies overwrite data in use (old behaviour)
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_COPY_ORDER"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on != 0;
}
static bool guest_direct_ex(uint64_t addr, uint64_t size, uint64_t haz_addr, uint64_t haz_size,
                            VkBuffer *buf, VkDeviceSize *off, bool count_hazard) {
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
    if (copy) return false;
    if (copy_order_on() && copy_hazard_dynamic(haz_addr, haz_size, vk_frame_counter())) {
        if (count_hazard) {
            prof_copy_hazard_hits++;
            prof_copy_hazard_bytes += haz_size;
        }
        return false;
    }
    if (addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) {
        if (!alias_direct(addr, size, buf, off)) return false;
        if (copy_order_on()) copy_hazard_read(haz_addr, haz_size, vk_pending_seq());
        return true;
    }
    if (addr < HEAP_BASE) return false;
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (vcache_lookup(addr, size, buf, off)) return true;
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    if (copy_order_on()) copy_hazard_read(haz_addr, haz_size, vk_pending_seq());
    return true;
}
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    return guest_direct_ex(addr, size, addr, size, buf, off, true);
}

static bool log_waits_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_LOG_WAITS"); on = (e && atoi(e) != 0) ? 1 : 0; }
    return on != 0;
}

static bool gpu_buf_copy_on(void) {  // ENGAGE_GPU_BUF_COPY=0: always wait + CPU memmove
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_GPU_BUF_COPY"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on != 0;
}

static bool resolve_copy_dst(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off, bool *in_heap) {
    *buf = VK_NULL_HANDLE;
    *off = 0;
    *in_heap = false;
    if (addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) return alias_direct_copy(addr, size, buf, off);
    if (gmem_buf && gmem_coherent && addr >= HEAP_BASE && size <= gmem_size && addr - HEAP_BASE <= gmem_size - size) {
        *buf = gmem_buf;
        *off = addr - HEAP_BASE;
        *in_heap = true;
        return true;
    }
    return false;
}

static bool resolve_copy_src_buf(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    *buf = VK_NULL_HANDLE;
    *off = 0;
    if (addr >= ALIAS_BASE && addr < ALIAS_BASE + ALIAS_SIZE) return alias_direct(addr, size, buf, off);
    if (gmem_buf && addr >= HEAP_BASE && size <= gmem_size && addr - HEAP_BASE <= gmem_size - size) {
        *buf = gmem_buf;
        *off = addr - HEAP_BASE;
        return true;
    }
    return false;
}

static bool gpu_copy_no_quarantine_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_GPU_COPY_NO_QUARANTINE");
        on = (!e || atoi(e) != 0) ? 1 : 0;  // GPU-handled copies don't need dynamic quarantine (avoids readback+copy_wait cascade)
    }
    return on != 0;
}

// A buffer copy is made by the CPU when idle; when in-flight GPU work reads/writes dst, issue vkCmdCopyBuffer in
// FIFO order against host-coherent shared memory (zero CPU stall), falling back to vk_wait_seq + memmove if unmapped.
static void cmd_copy_buffer_to_buffer(uint64_t src, uint64_t dst, uint64_t size) {
    uint64_t done = vk_completed_seq();
    uint64_t pend = vk_pending_seq();
    uint64_t frame = vk_frame_counter();
    bool is_dyn = copy_order_on() && copy_hazard_dynamic(dst, size, frame);
    uint64_t read_seq = copy_order_on() ? copy_hazard_read_seq(dst, size) : 0;
    uint64_t dst_wseq = copy_hazard_write_seq(dst, size);
    uint64_t src_wseq = copy_hazard_write_seq(src, size);

    if (gpu_buf_copy_on() && !is_dyn && g_vk.dev && (read_seq > done || dst_wseq > done || src_wseq > done)) {
        VkBuffer dst_buf = VK_NULL_HANDLE, src_buf = VK_NULL_HANDLE;
        VkDeviceSize dst_off = 0, src_off = 0;
        bool dst_in_heap = false;
        if (resolve_copy_dst(dst, size, &dst_buf, &dst_off, &dst_in_heap)) {
            bool non_overlap = (src < dst) ? (dst - src >= size) : (src - dst >= size);
            if (src_wseq <= done && size <= (4ull << 20)) {
                VkSpan s = vk_transient_copy((const void *)(uintptr_t)src, size, 16);
                src_buf = s.buf;
                src_off = s.off;
            } else if (non_overlap) {
                resolve_copy_src_buf(src, size, &src_buf, &src_off);
            }
            if (dst_buf && src_buf) {
                if (dst_in_heap && vc_on) vc_mark_gpu(dst - HEAP_BASE, dst - HEAP_BASE + size);
                flush_pending_clears();
                vk_end_pass();
                VkCommandBuffer cb = vk_cmd();
                VkMemoryBarrier2 pre = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                    .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                };
                VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &pre};
                vkCmdPipelineBarrier2(cb, &di);
                VkBufferCopy region = {.srcOffset = src_off, .dstOffset = dst_off, .size = size};
                vkCmdCopyBuffer(cb, src_buf, dst_buf, 1, &region);
                VkMemoryBarrier2 post = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                    .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                    .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                };
                VkDependencyInfo di_post = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &post};
                vkCmdPipelineBarrier2(cb, &di_post);
                if (copy_order_on() && !gpu_copy_no_quarantine_on()) (void)copy_hazard_copy(dst, size, frame);
                copy_hazard_write(dst, size, pend);
                __atomic_store_n(&g_last_gpu_buf_copy_seq, pend, __ATOMIC_RELEASE);
                if (log_waits_on()) {
                    static int ngpu;
                    if (ngpu++ < 40)
                        LOG("[wait-audit] gpu_copy #%d frame=%llu src=%llx dst=%llx size=%llu seq=%llu rseq=%llu dwseq=%llu swseq=%llu\n",
                            ngpu, (unsigned long long)vk_frame_counter(),
                            (unsigned long long)src, (unsigned long long)dst, (unsigned long long)size,
                            (unsigned long long)pend, (unsigned long long)read_seq,
                            (unsigned long long)dst_wseq, (unsigned long long)src_wseq);
                }
                guest_copy_flush();
                st.ws_ubo_gen++;
                g_need_full_barrier = true;
                return;
            }
        }
    }

    uint64_t wait_seq = 0;
    if (copy_order_on()) wait_seq = copy_hazard_copy(dst, size, vk_frame_counter());
    if (dst_wseq > wait_seq) wait_seq = dst_wseq;
    if (src_wseq > wait_seq) wait_seq = src_wseq;
    if (wait_seq && done < wait_seq) {
        uint64_t t0 = log_waits_on() ? SDL_GetTicksNS() : 0;
        if (wait_seq >= pend) renderer_submit_now();
        wait_why = "buffer copy over data in use";
        __atomic_fetch_add(&stat_copy_waits, 1, __ATOMIC_RELAXED);
        vk_wait_seq(wait_seq);
        if (t0) {
            static int nlog;
            if (nlog++ < 80) {
                double ms = (SDL_GetTicksNS() - t0) * 1e-6;
                LOG("[wait-audit] copy_wait #%d frame=%llu src=%llx dst=%llx size=%llu seq=%llu pend=%llu done=%llu in_alias=%d in_heap=%d wait=%.2fms\n",
                    nlog, (unsigned long long)vk_frame_counter(),
                    (unsigned long long)src, (unsigned long long)dst, (unsigned long long)size,
                    (unsigned long long)wait_seq, (unsigned long long)pend, (unsigned long long)done,
                    (dst >= ALIAS_BASE && dst < ALIAS_BASE + ALIAS_SIZE) ? 1 : 0,
                    (dst >= HEAP_BASE && dst < HEAP_BASE + gmem_size) ? 1 : 0,
                    ms);
            }
        }
    }
    memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, size);
    guest_copy_flush();
    st.ws_ubo_gen++;
    g_need_full_barrier = true;
}

static int g_cs_n;  // (compute program table below)

static bool reset_cb_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_VK_RESET_CB"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on != 0;
}

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap/alias imports: their pages are replaced (re-imported on first use).
void vk_exec_reset(void) {
    // Discard any unsubmitted / half-recorded command buffers BEFORE destroying buffers/textures they reference.
    // Otherwise backend_clear_window() submits Boot-1 draws referencing freed alias pools -> AMDGPU GE1 page fault.
    if (reset_cb_on()) {
        for (int i = 0; i < SUBS; i++) {
            if (subs[i].main) vkResetCommandBuffer(subs[i].main, 0);
            if (subs[i].upload) vkResetCommandBuffer(subs[i].upload, 0);
            subs[i].main_begun = false;
            subs[i].upload_begun = false;
            subs[i].ts = false;
            for (int j = 0; j < subs[i].npools; j++)
                vkResetDescriptorPool(g_vk.dev, subs[i].pools[j], 0);
            subs[i].cur_pool = 0;
            subs[i].seq = 0;
        }
        in_pass = false;
        pass_depth_eq_view = VK_NULL_HANDLE;
        g_need_full_barrier = true;
        ss_forget();
        pthread_mutex_lock(&cq_lock);
        for (int i = 0; i < SUBS; i++) { cq[i].n = 0; cq[i].seq = 0; }
        pthread_mutex_unlock(&cq_lock);
        nfeedback = 0;
        memset(feedback_tex, 0, sizeof feedback_tex);
        memset(feedback_view, 0, sizeof feedback_view);
        memset(snap_tex, 0, sizeof snap_tex);
        memset(snap_ok, 0, sizeof snap_ok);
        for (int i = 0; i < nsnaps; i++) {
            if (snaps[i].copy.image) {
                vk_views_forget(&snaps[i].copy);
                vk_defer_image(snaps[i].copy.image, snaps[i].copy.mem);
            }
        }
        memset(snaps, 0, sizeof snaps);
        nsnaps = 0;
        extern uint32_t vk_view_gen;
        vk_view_gen++;
    }
    memset(prog_tab, 0, sizeof prog_tab);
    memset(pipe_tab, 0, sizeof pipe_tab);
    for (int i = 0; i < nwarm_pipes; i++) warm_insert(warm_pipes[i]);  // (by content: still valid)
    g_cs_n = 0;
    guest_copy_hard_reset();
    copy_hazard_reset();
    __atomic_store_n(&g_last_gpu_buf_copy_seq, 0, __ATOMIC_RELEASE);
    csnap_reset();
    pthread_mutex_lock(&g_alias_pool_lock);
    for (int i = 0; i < ALIAS_POOL_MAX; i++) {
        if (g_alias_pools[i].active && g_alias_pools[i].buf) {
            vkDestroyBuffer(g_vk.dev, g_alias_pools[i].buf, NULL);
            vkFreeMemory(g_vk.dev, g_alias_pools[i].mem, NULL);
        }
        memset(&g_alias_pools[i], 0, sizeof g_alias_pools[i]);
    }
    g_alias_last = -1;
    pthread_cond_broadcast(&g_alias_imp_cv);
    pthread_mutex_unlock(&g_alias_pool_lock);
    alias_collect_dead(true);
    if (gmem_buf && !gmem_managed) {
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    if (!gmem_managed) gmem_size = 0;
    gmem_tried = 0;
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, PT_PAGES);
    vc_epoch++;
    for (int i = 0; i < nchunks; i++) {
        chunks[i].seq = 0;
        chunks[i].used = 0;
        chunks[i].gen++;
        if (!chunks[i].gen) chunks[i].gen = 1;
    }
    active = -1;
    g_alias_last = -1;
    {
        extern void vk_desc_persist_reset(void);
        vk_desc_persist_reset();
    }
    st_defaults();
}

// Images (SUST in compute shaders): their 64-bit handles follow the 32 textures' in the bound handles (0x120 on),
// each the index of a texture pool entry registered as an image (nvnTexturePoolRegisterImage).
static bool image_entry_read(int stage, const ShaderTexture *st_, NvnTexEntry *out) {
    int slot = ((int)st_->handle_offset - 0x120) / 8;
    uint64_t h = (slot >= 0 && slot < 8) ? st.img[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h) return false;
    return nvn_tex_pool_read(st.tpool, tic, out);
}

// A storage view of the image (one level), or VK_NULL_HANDLE when it can't be stored to: its writes are kept as the
// GPU's (never re-uploaded from guest memory over them).
static VkImageView image_view(int stage, const ShaderTexture *st_) {
    NvnTexEntry ent;
    if (!image_entry_read(stage, st_, &ent)) return VK_NULL_HANDLE;
    NvnTexEntry *e = &ent;
    TexBackend *b = vk_require_native_storage(e->tex);  // native coordinates for actual image writes
    if (!b->storage_fmt || rt_kind(e->tex->format)) {  // (integer formats: the translator stores floats)
        static int nlog;
        if (nlog++ < 10) LOG("[vk] image %p (nvn fmt %#x flags %#x) isn't a storage image: compute store skipped\n", (void *)e->tex,
                             e->tex->format, e->tex->flags);
        return VK_NULL_HANDLE;
    }
    b->gpu_owned = true;
    uint32_t lv = e->has_view && (e->view.setmask & 1) ? e->view.base_level : 0;
    if (lv >= b->levels) lv = 0;
    VkImageViewType vt = st_->type == TEXTYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : st_->type == TEXTYPE_3D ? VK_IMAGE_VIEW_TYPE_3D
                       : st_->type == TEXTYPE_2D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    bool want3d = vt == VK_IMAGE_VIEW_TYPE_3D, have3d = b->base_type == VK_IMAGE_VIEW_TYPE_3D;
    if (want3d != have3d) return VK_NULL_HANDLE;
    static const VkComponentMapping id = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                          VK_COMPONENT_SWIZZLE_IDENTITY};
    uint32_t nly = vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? b->layers : 1;
    return vk_image_view(b, vt, b->storage_fmt, lv, 1, 0, have3d ? 1 : nly, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    uint64_t h = shader_texture_handle(stage, st_->handle_offset, st_->bindless_offset);
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;

    static int nomemo = -1;
    if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
    typedef struct {
        NvnDescPool *tpool, *spool;
        uint32_t tpool_gen, spool_gen, tic, tsc, vgen, swizzle;
        uint8_t type, af;
        uint64_t frame;
        NvnTexture *resolved;
        TexBackend *backing;
        VkImage image;
        VkImageView view;
        VkSampler smp;
        float sc[2], sx, sy;
        uint32_t wh[2];
    } TexFastMemo;
    #define TEX_FAST_SETS 4096
    #define TEX_FAST_WAYS 2
    static TexFastMemo fast_memo[TEX_FAST_SETS][TEX_FAST_WAYS];
    static uint8_t fast_rr[TEX_FAST_SETS];

    extern uint32_t vk_view_gen;
    extern uint64_t vk_frame_counter(void);
    uint64_t frame = vk_frame_counter();
    uint32_t tp_gen = nvn_desc_pool_gen(st.tpool);
    uint32_t sp_gen = nvn_desc_pool_gen(st.spool);
    uint8_t af_cur = (uint8_t)(g_settings.anisotropy & 0xFF);

    if (!nomemo && h && st.tpool && st.spool && !naliases && !nfeedback) {
        uint64_t mh = h ^ ((uint64_t)(uintptr_t)st.tpool * 0x9E3779B97F4A7C15ull) ^
                      ((uint64_t)(uintptr_t)st.spool * 0xC2B2AE3D27D4EB4Full) ^
                      ((uint64_t)st_->type * 0x165667B19E3779F9ull);
        uint32_t mset = (uint32_t)(mh ^ (mh >> 32)) & (TEX_FAST_SETS - 1);
        for (int w_i = 0; w_i < TEX_FAST_WAYS; w_i++) {
            TexFastMemo *m = &fast_memo[mset][w_i];
            if (m->tpool == st.tpool && m->spool == st.spool && m->tpool_gen == tp_gen && m->spool_gen == sp_gen &&
                m->tic == tic && m->tsc == tsc && m->type == (uint8_t)st_->type && m->af == af_cur && m->vgen == vk_view_gen &&
                m->backing && !m->backing->pending_rgba &&
                !__atomic_load_n(&m->backing->cpu_dirty, __ATOMIC_RELAXED)) {
                uint32_t swiz;
                memcpy(&swiz, m->resolved->swizzle, sizeof swiz);
                float rsx = 1, rsy = 1;
                if (m->backing->scalable) renderer_target_scale(m->resolved, &rsx, &rsy);
                if (m->swizzle == swiz && (!m->backing->scalable || (m->sx == rsx && m->sy == rsy))) {
                    if (m->frame != frame) {
                        vk_tex(m->resolved, false);
                        if (m->backing->image != m->image) break;
                        m->frame = frame;
                    }
                    sc[0] = m->sc[0]; sc[1] = m->sc[1];
                    wh[0] = m->wh[0]; wh[1] = m->wh[1];
                    *out = (VkDescriptorImageInfo){m->smp, m->view, VK_IMAGE_LAYOUT_GENERAL};
                    return;
                }
            }
        }
    }

    NvnTexEntry ent;
    NvnTexture *resolved = NULL;
    TexBackend *backing = NULL;
    uint32_t swizzle = 0;
    if (h && nvn_tex_pool_read(st.tpool, tic, &ent)) {
        NvnTexEntry *e = &ent;
        // Refresh first: vk_view is not a pure lookup. It also consumes pending
        // pixel uploads and checks/recreates the backing image. Memoize only
        // the view calculation, never those resource-visibility side effects.
        resolved = naliases ? alias_read(e->tex) : e->tex;
        backing = vk_tex(resolved, false);
        static struct { NvnTexture *tex; VkImage image; uint64_t vh, frame; uint32_t gen, swizzle; uint8_t type, has_view; VkImageView view; } memo[1024];
        uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0;
        memcpy(&swizzle, resolved->swizzle, sizeof swizzle);
        uint32_t ms = (uint32_t)((((uintptr_t)resolved >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
        if (!nomemo && memo[ms].tex == resolved && memo[ms].image == backing->image && memo[ms].swizzle == swizzle &&
            memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
            memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
            view = memo[ms].view;
        } else {
            view = vk_view(resolved, &e->view, e->has_view, false, st_->type);
            memo[ms].tex = resolved; memo[ms].image = backing->image; memo[ms].swizzle = swizzle;
            memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
            memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].view = view;
        }
        renderer_texture_scale(e->tex, &sc[0], &sc[1]);
        wh[0] = e->tex->width; wh[1] = e->tex->height;
        for (int k = 0; k < nfeedback; k++)
            if (e->tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                view = feedback_view[k];
                if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
            }
    }
    NvnSamplerDesc sdesc;
    bool mipmapped_tex = resolved && resolved->levels > 1;
    if (h && nvn_sampler_pool_read(st.spool, tsc, &sdesc))
        smp = vk_sampler_for(&sdesc, 0.0f, mipmapped_tex && stage == 1);
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    if (!nomemo && h && st.tpool && st.spool && resolved && backing && !naliases && !nfeedback) {
        uint64_t mh = h ^ ((uint64_t)(uintptr_t)st.tpool * 0x9E3779B97F4A7C15ull) ^
                      ((uint64_t)(uintptr_t)st.spool * 0xC2B2AE3D27D4EB4Full) ^
                      ((uint64_t)st_->type * 0x165667B19E3779F9ull);
        uint32_t mset = (uint32_t)(mh ^ (mh >> 32)) & (TEX_FAST_SETS - 1);
        int slot_w = -1;
        for (int w_i = 0; w_i < TEX_FAST_WAYS; w_i++) {
            TexFastMemo *m = &fast_memo[mset][w_i];
            if (!m->backing || (m->tpool == st.tpool && m->spool == st.spool && m->tic == tic && m->tsc == tsc && m->type == (uint8_t)st_->type)) {
                slot_w = w_i;
                break;
            }
        }
        if (slot_w < 0) slot_w = fast_rr[mset]++ & (TEX_FAST_WAYS - 1);
        float rsx, rsy;
        renderer_target_scale(resolved, &rsx, &rsy);
        fast_memo[mset][slot_w] = (TexFastMemo){
            .tpool = st.tpool, .spool = st.spool, .tpool_gen = tp_gen, .spool_gen = sp_gen,
            .tic = tic, .tsc = tsc, .vgen = vk_view_gen, .swizzle = swizzle,
            .type = (uint8_t)st_->type, .af = af_cur, .frame = frame, .resolved = resolved, .backing = backing,
            .image = backing->image, .view = view, .smp = smp, .sc = {sc[0], sc[1]}, .sx = rsx, .sy = rsy,
            .wh = {wh[0], wh[1]},
        };
    }
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

#define DESC_CACHE_SETS 2048
#define DESC_CACHE_SETS_LEGACY 512
#define DESC_CACHE_WAYS 4
#define DESC_ARENAS 16
typedef struct {
    VkDescriptorPool pool;
    uint32_t gen;
    uint64_t last_seq;
} DescArena;
static DescArena desc_arenas[DESC_ARENAS];
static int cur_desc_arena;

static bool desc_persist_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_DESC_PERSIST");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

static bool desc_compact_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_DESC_COMPACT");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

// Compact 56-byte entry (2048*4 = 448 KB, fits inside Zen2 L2/L3 vs 11.4 MB legacy table).
typedef struct {
    uint64_t seq, h1, h2;
    VkDescriptorSetLayout layout;
    VkDescriptorSet ds;
    uint32_t vgen, arena_gen;
    uint16_t n;
    uint8_t arena_id, persist;
} DescCacheCompact;
static DescCacheCompact g_desc_cache_c[DESC_CACHE_SETS][DESC_CACHE_WAYS];
static uint8_t g_desc_cache_c_rr[DESC_CACHE_SETS];

typedef struct {
    uint64_t seq, hash;
    uint32_t vgen, arena_gen;
    uint8_t arena_id;
    bool persist;
    int n;
    VkDescriptorSetLayout layout;
    VkDescriptorSet ds;
    uint32_t meta[MAX_BIND];
    uint64_t val[MAX_BIND][3];
} DescCacheEntry;
static DescCacheEntry g_desc_cache[DESC_CACHE_SETS_LEGACY][DESC_CACHE_WAYS];
static uint8_t g_desc_cache_rr[DESC_CACHE_SETS_LEGACY];

void vk_desc_persist_reset(void) {
    for (int i = 0; i < DESC_ARENAS; i++) {
        if (desc_arenas[i].pool && g_vk.dev) vkResetDescriptorPool(g_vk.dev, desc_arenas[i].pool, 0);
        desc_arenas[i].gen++;
        if (!desc_arenas[i].gen) desc_arenas[i].gen = 1;
        desc_arenas[i].last_seq = 0;
    }
    cur_desc_arena = 0;
    memset(g_desc_cache_c, 0, sizeof g_desc_cache_c);
    if (!desc_compact_on()) memset(g_desc_cache, 0, sizeof g_desc_cache);
}

static VkDescriptorSet vk_alloc_persist_set(VkDescriptorSetLayout layout, uint8_t *out_arena, uint32_t *out_gen,
                                            bool *out_persist) {
    for (int pass = 0; pass < 2; pass++) {
        DescArena *a = &desc_arenas[cur_desc_arena];
        if (!a->pool) {
            bool big = big_vk_caches_on();
            VkDescriptorPoolSize sizes[] = {
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, big ? 32768u : 16384u},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, big ? 4096u : 2048u},
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, big ? 32768u : 16384u},
                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 512},
                {VK_DESCRIPTOR_TYPE_SAMPLER, 512},
                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 512},
            };
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                             .maxSets = big ? 8192u : 4096u,
                                             .poolSizeCount = (uint32_t)(sizeof sizes / sizeof *sizes), .pPoolSizes = sizes};
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &a->pool));
            a->gen = 1;
            a->last_seq = 0;
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = a->pool, .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) {
            a->last_seq = vk_pending_seq();
            *out_arena = (uint8_t)cur_desc_arena;
            *out_gen = a->gen;
            *out_persist = true;
            return set;
        }
        if (pass > 0) break;
        // Prefer an uncreated or already-completed arena (0 GPU wait); never reset an arena in use by the current unsubmitted CB.
        uint64_t done = vk_completed_seq();
        int pick = -1;
        for (int off = 1; off <= DESC_ARENAS; off++) {
            int j = (cur_desc_arena + off) % DESC_ARENAS;
            if (!desc_arenas[j].pool || desc_arenas[j].last_seq <= done) { pick = j; break; }
        }
        if (pick < 0) {
            for (int off = 1; off <= DESC_ARENAS; off++) {
                int j = (cur_desc_arena + off) % DESC_ARENAS;
                if (desc_arenas[j].last_seq <= submit_seq) { pick = j; break; }
            }
        }
        if (pick < 0) break;
        cur_desc_arena = pick;
        DescArena *next = &desc_arenas[cur_desc_arena];
        if (next->pool) {
            if (next->last_seq > done) vk_wait_seq(next->last_seq);
            VK_CHECK(vkResetDescriptorPool(g_vk.dev, next->pool, 0));
            next->gen++;
            if (!next->gen) next->gen = 1;
            next->last_seq = 0;
        }
    }
    // Every persistent arena was touched in the current unsubmitted command buffer: fall back to per-submit pool safely.
    *out_arena = 0;
    *out_gen = 0;
    *out_persist = false;
    return vk_alloc_set(layout);
}

#define RSCALE_SETS 64
#define RSCALE_WAYS 4
typedef struct {
    uint64_t seq, gen, h;
    uint32_t nt, cidx, cgen;
    int sg;
    float mirror_w;
    float row0[4];
    float sc[64][2];
    VkSpan span;
} RScaleCacheEnt;
static RScaleCacheEnt g_rscale_cache[RSCALE_SETS][RSCALE_WAYS];
static uint8_t g_rscale_rr[RSCALE_SETS];

static inline void stage_fill_writes(VkWriteDescriptorSet *w, const uint32_t *meta,
                                     const VkDescriptorBufferInfo *bi, const VkDescriptorImageInfo *ii,
                                     int n, VkDescriptorSet ds) {
    for (int i = 0; i < n; i++) {
        VkDescriptorType dt = (VkDescriptorType)(meta[i] & 0xFFu);
        bool is_img = (dt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || dt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = meta[i] >> 8,
            .descriptorCount = 1,
            .descriptorType = dt,
            .pImageInfo = is_img ? &ii[i] : NULL,
            .pBufferInfo = is_img ? NULL : &bi[i],
        };
    }
}

static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[8], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii) {
    static int watch_buftex = -1, log_buftex = -1, desc_cache_on = -1, lazy_write_on = -1;
    if (watch_buftex < 0) watch_buftex = (getenv("LARECOMP_WATCH_BUFTEX") || getenv("LARECOMP_WATCH_ADDR")) ? 1 : 0;
    if (log_buftex < 0) log_buftex = getenv("LARECOMP_LOG_BUFTEX") ? 1 : 0;
    if (desc_cache_on < 0) {
        const char *e = getenv("ENGAGE_DESC_CACHE");
        desc_cache_on = !e || atoi(e) != 0;
    }
    if (lazy_write_on < 0) {
        const char *e = getenv("ENGAGE_DESC_LAZY_WRITE");
        lazy_write_on = !e || atoi(e) != 0;
    }

    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    uint32_t meta[MAX_BIND];
    uint64_t val[MAX_BIND][3];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
    int special_idx[4];
    int nspecial = 0;
    int bi_s = (p->set_part && set < 2) ? (int)p->set_off[set] : 0;
    int bi_e = (p->set_part && set < 2) ? (bi_s + (int)p->set_len[set]) : p->nbinds;
    for (int i = bi_s; i < bi_e; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && stage == 1 && b->binding == DEPTH_EQ_BINDING) {
            ii[n] = (VkDescriptorImageInfo){vk_default_sampler(false), pass_depth_eq_view, VK_IMAGE_LAYOUT_GENERAL};
            if (!lazy_write_on)
                w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                              .descriptorCount = 1, .descriptorType = b->type, .pImageInfo = &ii[n]};
            meta[n] = (b->binding << 8) | ((uint32_t)b->type & 0xFFu);
            val[n][0] = (uint64_t)(uintptr_t)ii[n].sampler;
            val[n][1] = (uint64_t)(uintptr_t)ii[n].imageView;
            val[n][2] = (uint64_t)ii[n].imageLayout;
            n++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            if (!lazy_write_on)
                w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                              .descriptorCount = 1, .descriptorType = b->type, .pImageInfo = &ii[n]};
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh);
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
            meta[n] = (b->binding << 8) | ((uint32_t)b->type & 0xFFu);
            val[n][0] = (uint64_t)(uintptr_t)ii[n].sampler;
            val[n][1] = (uint64_t)(uintptr_t)ii[n].imageView;
            val[n][2] = (uint64_t)ii[n].imageLayout;
            n++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && b->binding >= 32) {
            if (!lazy_write_on)
                w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                              .descriptorCount = 1, .descriptorType = b->type, .pImageInfo = &ii[n]};
            int ti = (int)b->binding - 32;
            VkImageView v = ti < si->ntex ? image_view(stage, &si->tex[ti]) : VK_NULL_HANDLE;  // (checked before: images_ready)
            ii[n] = (VkDescriptorImageInfo){VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
            meta[n] = (b->binding << 8) | ((uint32_t)b->type & 0xFFu);
            val[n][0] = 0;
            val[n][1] = (uint64_t)(uintptr_t)v;
            val[n][2] = (uint64_t)VK_IMAGE_LAYOUT_GENERAL;
            n++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding < 17) {
            if (!lazy_write_on)
                w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                              .descriptorCount = 1, .descriptorType = b->type, .pBufferInfo = &bi[n]};
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            meta[n] = (b->binding << 8) | ((uint32_t)b->type & 0xFFu);
            val[n][0] = (uint64_t)(uintptr_t)bi[n].buffer;
            val[n][1] = (uint64_t)bi[n].offset;
            val[n][2] = (uint64_t)bi[n].range;
            n++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            if (!lazy_write_on)
                w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                              .descriptorCount = 1, .descriptorType = b->type, .pBufferInfo = &bi[n]};
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
            meta[n] = (b->binding << 8) | ((uint32_t)b->type & 0xFFu);
            val[n][0] = (uint64_t)(uintptr_t)bi[n].buffer;
            val[n][1] = (uint64_t)bi[n].offset;
            val[n][2] = (uint64_t)bi[n].range;
            n++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
                   (b->binding == 18 || b->binding == 19 || b->binding == GMAP_BUFFER_INDEX) && nspecial < 4) {
            special_idx[nspecial++] = i;
        }
    }
    for (int si_i = 0; si_i < nspecial; si_i++) {
        VkBindingInfo *b = &p->binds[special_idx[si_i]];
        if (!lazy_write_on)
            w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                          .descriptorCount = 1, .descriptorType = b->type, .pBufferInfo = &bi[n]};
        if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            bool has_1d = false;
            if (stage != 1 || !p->fi_1d_checked || p->fi_has_1d) {
                for (int t = 0; t < si->ntex && t < 32; t++) {
                    if (si->tex[t].type == TEXTYPE_1D) { has_1d = true; break; }
                }
            }
            if (!has_1d) {
                uint32_t nt = (uint32_t)(si->ntex < 64 ? si->ntex : 64);
                bool unit_rs = !rscale_row0 && g_mirror_w == 0.0f;
                if (unit_rs) {
                    for (uint32_t t = 0; t < nt; t++) {
                        if (tex_sc[sg][t][0] != 1.0f || tex_sc[sg][t][1] != 1.0f) { unit_rs = false; break; }
                    }
                }
                if (unit_rs) {
                    bi[n] = (VkDescriptorBufferInfo){vk_zero_buffer(), UNIT_RSCALE_OFF, sizeof(float) * 66 * 4};
                } else {
                struct { uint32_t nt; float mirror_w; float row0[4]; float sc[64][2]; } rk;
                rk.nt = nt;
                rk.mirror_w = g_mirror_w;
                if (rscale_row0) memcpy(rk.row0, rscale_row0, 16);
                else { rk.row0[0] = 1; rk.row0[1] = 1; rk.row0[2] = 0; rk.row0[3] = 0; }
                for (uint32_t t = 0; t < nt; t++) { rk.sc[t][0] = tex_sc[sg][t][0]; rk.sc[t][1] = tex_sc[sg][t][1]; }
                size_t key_bytes = 24 + (size_t)nt * 8;
                uint64_t seq = vk_pending_seq();
                uint64_t rh = hash_words(0xcbf29ce484222325ull ^ ((uint64_t)sg * 0x9E3779B97F4A7C15ull), &rk, key_bytes);
                uint32_t rset = (uint32_t)(rh ^ (rh >> 17) ^ (rh >> 33)) & (RSCALE_SETS - 1);
                VkSpan rspan = {0};
                bool rhit = false;
                int rway = -1;
                bool rpersist = ubo_persist_on();
                for (int r_w = 0; r_w < RSCALE_WAYS; r_w++) {
                    RScaleCacheEnt *re = &g_rscale_cache[rset][r_w];
                    bool alive = re->gen == gcopy_gen &&
                                 (rpersist ? vk_chunk_alive_and_pin(re->cidx, re->cgen) : (re->seq == seq));
                    if (alive && re->h == rh && re->sg == sg && re->nt == nt &&
                        memcmp(&re->mirror_w, &rk.mirror_w, key_bytes - 4) == 0) {
                        re->seq = seq;
                        rspan = re->span;
                        rhit = true;
                        break;
                    }
                    if (rway < 0 && !alive) rway = r_w;
                }
                if (!rhit) {
                    if (rway < 0) rway = g_rscale_rr[rset]++ & (RSCALE_WAYS - 1);
                    float rs[66][4] = {{0}};
                    memcpy(rs[0], rk.row0, 16);
                    rs[65][0] = rk.mirror_w;
                    for (uint32_t t = 0; t < nt; t++) { rs[1 + t][0] = rk.sc[t][0]; rs[1 + t][1] = rk.sc[t][1]; }
                    uint32_t rcidx = 0, rcgen = 0;
                    rspan = copy_dedupe_ex(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256, &rcidx, &rcgen);
                    RScaleCacheEnt *re = &g_rscale_cache[rset][rway];
                    re->seq = seq; re->gen = gcopy_gen; re->h = rh; re->nt = nt; re->sg = sg;
                    re->cidx = rcidx; re->cgen = rcgen;
                    memcpy(&re->mirror_w, &rk.mirror_w, key_bytes - 4);
                    re->span = rspan;
                }
                bi[n] = ubo_span(rspan, sizeof(float) * 66 * 4);
                }
            } else {
                float rs[66][4] = {{1, 1, 0, 0}};  // ([65]: mirror mode, renderer.m)
                if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
                rs[65][0] = g_mirror_w;
                for (int t = 0; t < si->ntex && t < 64; t++) { rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; }
                for (int t = 0; t < si->ntex && t < 32; t++) {  // buffer textures (bfetch): heap byte offset, count | format << 24
                    if (si->tex[t].type != TEXTYPE_1D) continue;
                    NvnTexture *bt = shader_texture_object(stage, &si->tex[t]);
                    if (!bt || bt->target != 10) continue;
                    const FormatInfo *fi = nvn_format_info(bt->format);
                    uint64_t bytes = (uint64_t)bt->width * (fi && fi->bpb ? fi->bpb : 4);
                    uint32_t off = 0xFFFFFFFFu, cnt = (bt->width < 0xFFFFFFu ? bt->width : 0xFFFFFFu) | (bt->format & 0xFFu) << 24;
                    gmem_info();  // (imports the heap on first use)
                    if (bt->addr >= HEAP_BASE && bt->addr + bytes <= HEAP_BASE + gmem_size && gmem_buf) off = (uint32_t)(bt->addr - HEAP_BASE);
                    if (watch_buftex && stage == 5) {
                        static bool armed;
                        if (!armed && renderer_present_count() >= 60) {
                            extern uint64_t g_watch_lo, g_watch_hi;
                            extern void watch_arm(void);
                            armed = true;
                            g_watch_lo = bt->addr;
                            g_watch_hi = bt->addr + bytes;
                            const char *wa = getenv("LARECOMP_WATCH_ADDR");
                            if (wa) {
                                char *e;
                                g_watch_lo = strtoull(wa, &e, 16);
                                g_watch_hi = g_watch_lo + (*e == ',' ? strtoull(e + 1, NULL, 16) : 0x10);
                            }
                            LOG("[buftex] watching %llx..%llx\n", (unsigned long long)g_watch_lo, (unsigned long long)g_watch_hi);
                            watch_arm();
                        }
                    }
                    if (log_buftex) {
                        static struct { uint64_t addr, bytes, frame; int stage, slot; bool rescanned; } bl[64];
                        static int nbl;
                        uint64_t now = renderer_present_count();
                        for (int k = 0; k < nbl; k++) {
                            if (bl[k].rescanned || now < bl[k].frame + 3) continue;
                            bl[k].rescanned = true;
                            const uint32_t *wd = (const uint32_t *)(uintptr_t)bl[k].addr;
                            uint64_t nw = bl[k].bytes / 4, nz = 0, first = ~0ull;
                            for (uint64_t q = 0; q < nw; q++) if (wd[q]) { nz++; if (first == ~0ull) first = q; }
                            LOG("[buftex] f%llu: f%llu's stage %d slot %d buffer %llx now %llu of %llu words non-zero",
                                (unsigned long long)now, (unsigned long long)bl[k].frame, bl[k].stage, bl[k].slot,
                                (unsigned long long)bl[k].addr, (unsigned long long)nz, (unsigned long long)nw);
                            if (first != ~0ull) {
                                LOG(", from word %llu:", (unsigned long long)first);
                                for (uint64_t q = first; q < first + 8 && q < nw; q++) LOG(" %08x", wd[q]);
                            }
                            LOG("\n");
                        }
                        static uint64_t dbg_frame = ~0ull;
                        if (g_debug_frame && dbg_frame != now) dbg_frame = now, nbl = 0;
                        if (nbl < 64 && (g_debug_frame || (dbg_frame == ~0ull && now >= 60))) {
                            const uint32_t *wd = (const uint32_t *)(uintptr_t)bt->addr;
                            uint64_t nw = bytes / 4, nz = 0;
                            for (uint64_t q = 0; q < nw; q++) if (wd[q]) nz++;
                            LOG("[buftex] f%llu stage %d slot %d buffer %llx %u texels fmt %#x off %#x: %llu of %llu words non-zero when bound\n",
                                (unsigned long long)now, stage, t, (unsigned long long)bt->addr, bt->width, bt->format, off,
                                (unsigned long long)nz, (unsigned long long)nw);
                            bl[nbl].addr = bt->addr; bl[nbl].bytes = bytes; bl[nbl].frame = now;
                            bl[nbl].stage = stage; bl[nbl].slot = t; bl[nbl].rescanned = false;
                            nbl++;
                        }
                    }
                    memcpy(&rs[1 + t][2], &off, 4);
                    memcpy(&rs[1 + t][3], &cnt, 4);
                }
                bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
            }
        } else {
            if (!tint) {
                bi[n] = (VkDescriptorBufferInfo){vk_zero_buffer(), 0, 32};
            } else {
                bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint, 32, 256), 32);
            }
        }
        meta[n] = (b->binding << 8) | ((uint32_t)b->type & 0xFFu);
        val[n][0] = (uint64_t)(uintptr_t)bi[n].buffer;
        val[n][1] = (uint64_t)bi[n].offset;
        val[n][2] = (uint64_t)bi[n].range;
        n++;
    }
    if (desc_cache_on) {
        extern uint32_t vk_view_gen;
        bool persist = desc_persist_on();
        uint64_t sub_seq = sub()->seq;
        uint64_t cur_seq = persist ? vk_pending_seq() : sub_seq;
        uint32_t cur_vgen = vk_view_gen;
        if (desc_compact_on()) {
            uint64_t hm1 = 0, hm2 = 0, hv1 = 0, hv2 = 0;
            if (n) {
                hash_words2(meta, (size_t)n * sizeof meta[0], &hm1, &hm2);
                hash_words2(val, (size_t)n * sizeof val[0], &hv1, &hv2);
            }
            uint64_t h1 = (uint64_t)(uintptr_t)layout ^ ((uint64_t)n * 0x9E3779B97F4A7C15ull) ^ hm1 ^ (hv1 * 0xC2B2AE3D27D4EB4Full);
            uint64_t h2 = ((uint64_t)(uintptr_t)layout * 0x165667B19E3779F9ull) ^ hm2 ^ (hv2 * 0x9E3779B97F4A7C15ull);
            uint32_t dmask = big_vk_caches_on() ? (DESC_CACHE_SETS - 1) : 511u;
            uint32_t set = (uint32_t)(h1 ^ (h1 >> 17) ^ (h1 >> 33)) & dmask;
            int way = -1;
            for (int w_i = 0; w_i < DESC_CACHE_WAYS; w_i++) {
                DescCacheCompact *ce = &g_desc_cache_c[set][w_i];
                bool ce_alive = ce->persist
                    ? (persist && ce->arena_id < DESC_ARENAS && desc_arenas[ce->arena_id].gen == ce->arena_gen)
                    : (ce->seq == sub_seq);
                if (ce_alive && ce->vgen == cur_vgen && ce->h1 == h1 && ce->h2 == h2 &&
                    ce->layout == layout && ce->n == (uint16_t)n) {
                    if (ce->persist) desc_arenas[ce->arena_id].last_seq = cur_seq;
                    ce->seq = ce->persist ? cur_seq : sub_seq;
                    return ce->ds;
                }
                if (way < 0 && !ce_alive) way = w_i;
            }
            if (way < 0) way = g_desc_cache_c_rr[set]++ & (DESC_CACHE_WAYS - 1);
            DescCacheCompact *ce = &g_desc_cache_c[set][way];
            uint8_t aid = 0;
            uint32_t agen = 0;
            bool used_persist = false;
            VkDescriptorSet ds = persist ? vk_alloc_persist_set(layout, &aid, &agen, &used_persist) : vk_alloc_set(layout);
            if (lazy_write_on) stage_fill_writes(w, meta, bi, ii, n, ds);
            else for (int i = 0; i < n; i++) w[i].dstSet = ds;
            if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
            ce->seq = used_persist ? cur_seq : sub_seq;
            ce->h1 = h1;
            ce->h2 = h2;
            ce->layout = layout;
            ce->ds = ds;
            ce->vgen = cur_vgen;
            ce->arena_gen = agen;
            ce->n = (uint16_t)n;
            ce->arena_id = aid;
            ce->persist = used_persist ? 1u : 0u;
            return ds;
        }
        uint64_t h = (uint64_t)(uintptr_t)layout ^ ((uint64_t)n * 0x9E3779B97F4A7C15ull);
        if (n) {
            h = hash_words_mem(h, meta, (size_t)n * sizeof meta[0]);
            h = hash_words_mem(h, val, (size_t)n * sizeof val[0]);
        }
        uint32_t set = (uint32_t)(h ^ (h >> 17) ^ (h >> 33)) & (DESC_CACHE_SETS_LEGACY - 1);
        int way = -1;
        for (int w_i = 0; w_i < DESC_CACHE_WAYS; w_i++) {
            DescCacheEntry *ce = &g_desc_cache[set][w_i];
            bool ce_alive = ce->persist
                ? (persist && ce->arena_id < DESC_ARENAS && desc_arenas[ce->arena_id].gen == ce->arena_gen)
                : (ce->seq == sub_seq);
            if (ce_alive && ce->vgen == cur_vgen && ce->hash == h && ce->layout == layout && ce->n == n &&
                (!n || (memcmp(ce->meta, meta, (size_t)n * sizeof meta[0]) == 0 &&
                        memcmp(ce->val, val, (size_t)n * sizeof val[0]) == 0))) {
                if (ce->persist) desc_arenas[ce->arena_id].last_seq = cur_seq;
                ce->seq = ce->persist ? cur_seq : sub_seq;
                return ce->ds;
            }
            if (way < 0 && !ce_alive) way = w_i;
        }
        if (way < 0) way = g_desc_cache_rr[set]++ & (DESC_CACHE_WAYS - 1);
        DescCacheEntry *ce = &g_desc_cache[set][way];
        uint8_t aid = 0;
        uint32_t agen = 0;
        bool used_persist = false;
        VkDescriptorSet ds = persist ? vk_alloc_persist_set(layout, &aid, &agen, &used_persist) : vk_alloc_set(layout);
        if (lazy_write_on) stage_fill_writes(w, meta, bi, ii, n, ds);
        else for (int i = 0; i < n; i++) w[i].dstSet = ds;
        if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
        ce->seq = used_persist ? cur_seq : sub_seq;
        ce->vgen = cur_vgen;
        ce->hash = h;
        ce->layout = layout;
        ce->n = n;
        ce->ds = ds;
        ce->persist = used_persist;
        ce->arena_id = aid;
        ce->arena_gen = agen;
        if (n) {
            memcpy(ce->meta, meta, (size_t)n * sizeof meta[0]);
            memcpy(ce->val, val, (size_t)n * sizeof val[0]);
        }
        return ds;
    }
    VkDescriptorSet ds = vk_alloc_set(layout);
    if (lazy_write_on) stage_fill_writes(w, meta, bi, ii, n, ds);
    else for (int i = 0; i < n; i++) w[i].dstSet = ds;
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    return ds;
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; } CsProg;

static void warm_cs_record(const CsProg *cp);
static VkResult create_compute_pipeline(const CsProg *cp, VkShaderModule m, VkPipeline *out_pipe) {
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sg32 = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = 32};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .pNext = g_vk.cs_subgroup32 ? &sg32 : NULL,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    return vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, out_pipe);
}

static void build_compute(void *arg) {
    CsProg *cp = arg;
    size_t n = 0;
    uint64_t t0 = SDL_GetTicksNS();
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    uint64_t t_spirv = SDL_GetTicksNS();
    if (!spv) { set_state(&cp->p.state, 2); return; }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    if (!m) { set_state(&cp->p.state, 2); return; }
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkResult r = create_compute_pipeline(cp, m, &cp->pipe);
    slow_build_log("compute shader", cp->p.code[0], cp->si->num_insts, t0, t_spirv);
    atomic_fetch_add(&stat_compiles, 1);
    if (r == VK_SUCCESS) warm_cs_record(cp);
    set_state(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    if (r != VK_SUCCESS) LOG("[compute] pipeline failed: %d\n", r);
}

// Compute shaders in the prewarm too (cache/warm_cs.bin): each one built is recorded by its translation's hash and
// workgroup size, and built again at launch like the graphics pipelines above. Without it a battle effect's compute
// shaders (1-3 s each in AMD's driver the first time) were built only when the effect first played, and it was drawn
// without them that once (a combat art cut-in as outlines). Large ones on the large-shader threads, as in play.
#define WARM_CS_MAGIC 0x43524157u  // "WARC"
#define WARM_CS_VERSION 1
#define WARM_CS 2048               // (table size; at most half used)
typedef struct { uint64_t xh; uint32_t local[3], ninsts; } WarmCsRec;
typedef struct { WarmCsRec r; CsProg *cp; _Atomic int taken; } WarmCs;
static WarmCs warm_cs[WARM_CS];
static int nwarm_cs;
static FILE *warm_cs_file;

static WarmCs *warm_cs_slot(uint64_t xh, const uint32_t local[3], bool add) {
    uint32_t i = (uint32_t)pair_hash(xh, local[0] | (uint64_t)local[1] << 16 | (uint64_t)local[2] << 32) & (WARM_CS - 1);
    while (warm_cs[i].r.xh && (warm_cs[i].r.xh != xh || memcmp(warm_cs[i].r.local, local, 12)))
        i = (i + 1) & (WARM_CS - 1);
    if (warm_cs[i].r.xh) return &warm_cs[i];
    if (!add || nwarm_cs >= WARM_CS / 2) return NULL;
    nwarm_cs++;
    warm_cs[i].r.xh = xh;
    memcpy(warm_cs[i].r.local, local, 12);
    return &warm_cs[i];
}

static void warm_cs_record(const CsProg *cp) {
    if (warm_off() || !cp->p.xh[0]) return;
    pthread_mutex_lock(&warm_lock);
    WarmCs *w = warm_cs_slot(cp->p.xh[0], cp->local, false);
    if (!w && (w = warm_cs_slot(cp->p.xh[0], cp->local, true))) {  // (new: not in the file yet)
        w->r.ninsts = cp->si->num_insts;
        if (!warm_cs_file) {
            mkdir("cache", 0755);
            warm_cs_file = fopen("cache/warm_cs.bin", "ab");
            if (warm_cs_file && (fseek(warm_cs_file, 0, SEEK_END), ftell(warm_cs_file)) == 0) {
                uint32_t hdr[4] = {WARM_CS_MAGIC, WARM_CS_VERSION, (uint32_t)sizeof(WarmCsRec), 0};
                fwrite(hdr, sizeof hdr, 1, warm_cs_file);
            }
        }
        if (warm_cs_file) { fwrite(&w->r, sizeof w->r, 1, warm_cs_file); fflush(warm_cs_file); }
    }
    pthread_mutex_unlock(&warm_lock);
}

static void warm_cs_build(void *arg) {
    WarmCs *w = arg;
    if (atomic_exchange(&w->taken, 1)) return;  // (already built: the game needed it first, warm_cs_find)
    CsProg *cp = w->cp;
    cp->si = xlat_load(w->r.xh);
    if (!cp->si || !cp->si->msl) {
        if (!cp->si) cp->si = calloc(1, sizeof *cp->si);
        set_state(&cp->p.state, 2);
        return;
    }
    cp->p.vi = cp->si;
    build_compute(cp);
}

static void warm_cs_queue(WarmCs *w, bool low) {
    if (w->r.ninsts > 2000) run_heavy_job(warm_cs_build, w);
    else run_job_at(warm_cs_build, w, low);
}

static void warm_cs_start(void) {
    FILE *f = fopen("cache/warm_cs.bin", "rb");
    if (!f) return;
    uint32_t hdr[4] = {0};
    if (fread(hdr, sizeof hdr, 1, f) != 1 || hdr[0] != WARM_CS_MAGIC || hdr[1] != WARM_CS_VERSION || hdr[2] != sizeof(WarmCsRec)) {
        fclose(f);
        remove("cache/warm_cs.bin");
        return;
    }
    WarmCsRec r;
    int ndead = 0;
    pthread_mutex_lock(&warm_lock);
    while (fread(&r, sizeof r, 1, f) == 1) {
        char path[64];
        struct stat sb;
        snprintf(path, sizeof path, "cache/xlat/%016llx.bin", (unsigned long long)r.xh);
        if (stat(path, &sb)) { ndead++; continue; }  // (an older translator's: built again when met)
        if (warm_cs_slot(r.xh, r.local, false)) continue;
        WarmCs *w = warm_cs_slot(r.xh, r.local, true);
        if (!w) break;
        w->r = r;
        w->cp = calloc(1, sizeof *w->cp);
        w->cp->p.warm = true;
        w->cp->p.xh[0] = r.xh;
        w->cp->p.code[0] = r.xh;  // (for the slow build log)
        memcpy(w->cp->local, r.local, 12);
    }
    fclose(f);
    if (ndead) {  // (the file without them: the live table, rewritten)
        FILE *o = fopen("cache/warm_cs.bin.tmp", "wb");
        bool ok = o && fwrite(hdr, sizeof hdr, 1, o) == 1;
        for (int i = 0; ok && i < WARM_CS; i++)
            if (warm_cs[i].cp) ok = fwrite(&warm_cs[i].r, sizeof warm_cs[i].r, 1, o) == 1;
        if (o && fclose(o)) ok = false;
        if (ok) { remove("cache/warm_cs.bin"); ok = !rename("cache/warm_cs.bin.tmp", "cache/warm_cs.bin"); }
        if (!ok) remove("cache/warm_cs.bin.tmp");
    }
    pthread_mutex_unlock(&warm_lock);
    if (!nwarm_cs) return;
    LOG("[shader] prewarm: building %d compute shaders from earlier sessions\n", nwarm_cs);
    for (int i = 0; i < WARM_CS; i++)
        if (warm_cs[i].cp) warm_cs_queue(&warm_cs[i], true);
}

// The compute program the game binds, if it was prebuilt (by its translation's hash and workgroup size)
static CsProg *warm_cs_find(uint64_t xh, const uint32_t local[3]) {
    if (!nwarm_cs || !xh) return NULL;
    pthread_mutex_lock(&warm_lock);
    WarmCs *w = warm_cs_slot(xh, local, false);
    pthread_mutex_unlock(&warm_lock);
    if (!w || !w->cp) return NULL;
    if (!atomic_load(&w->taken)) warm_cs_queue(w, false);  // (needed now: ahead of the rest of the prewarm)
    return w->cp;
}

// ================================================================== offline pipeline seeding (--prepare-shaders)
struct VkOfflineProg { Prog prog; uint32_t vs_out_mask; };

void vk_warm_seed_begin(void) {
    (void)glsl_override("");
    pthread_mutex_lock(&warm_lock);
    FILE *wf = fopen("cache/warm.bin", "rb");
    if (wf) {
        uint32_t hdr[4] = {0};
        if (fread(hdr, sizeof hdr, 1, wf) == 1 && hdr[0] == WARM_MAGIC && hdr[1] == WARM_VERSION && hdr[2] == sizeof(WarmRec)) {
            WarmRec r;
            while (fread(&r, sizeof r, 1, wf) == 1)
                warm_seen_add(hash_words(0xcbf29ce484222325ull, &r, sizeof r));
            fclose(wf);
        } else {
            fclose(wf);
            remove("cache/warm.bin");
        }
    }
    FILE *cf = fopen("cache/warm_cs.bin", "rb");
    if (cf) {
        uint32_t hdr[4] = {0};
        if (fread(hdr, sizeof hdr, 1, cf) == 1 && hdr[0] == WARM_CS_MAGIC && hdr[1] == WARM_CS_VERSION && hdr[2] == sizeof(WarmCsRec)) {
            WarmCsRec r;
            while (fread(&r, sizeof r, 1, cf) == 1) {
                WarmCs *w = warm_cs_slot(r.xh, r.local, true);
                if (w && !w->r.ninsts) w->r.ninsts = r.ninsts;
            }
            fclose(cf);
        } else {
            fclose(cf);
            remove("cache/warm_cs.bin");
        }
    }
    pthread_mutex_unlock(&warm_lock);
}

void vk_warm_seed_end(void) {
    pthread_mutex_lock(&warm_lock);
    if (warm_file) { fclose(warm_file); warm_file = NULL; }
    if (warm_cs_file) { fclose(warm_cs_file); warm_cs_file = NULL; }
    pthread_mutex_unlock(&warm_lock);
}

VkOfflineProg *vk_offline_prog_create(uint64_t vxh, uint64_t fxh, uint32_t vs_out_mask) {
    VkOfflineProg *op = calloc(1, sizeof *op);
    if (!op) return NULL;
    Prog *p = &op->prog;
    p->xh[0] = vxh;
    p->xh[1] = fxh;
    op->vs_out_mask = vs_out_mask;
    p->vi = xlat_load(vxh);
    p->fi = p->vi ? xlat_load(fxh) : NULL;
    if (!p->vi || !p->fi || !p->vi->msl || !p->fi->msl) {
        vk_offline_prog_destroy(op);
        return NULL;
    }
    size_t nv = 0, nf = 0;
    uint32_t *sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
    uint32_t *sf = sv ? vk_glsl_to_spirv(glsl_override(p->fi->msl), STAGE_FRAGMENT, "fs", &nf) : NULL;
    if (!sv || !sf) {
        free(sv); free(sf);
        vk_offline_prog_destroy(op);
        return NULL;
    }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    free(sv);
    free(sf);
    if (!p->vs || !p->fs) {
        vk_offline_prog_destroy(op);
        return NULL;
    }
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    return op;
}

void vk_offline_prog_destroy(VkOfflineProg *op) {
    if (!op) return;
    Prog *p = &op->prog;
    if (p->layout) vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
    for (int i = 0; i < 2; i++) {
        if (p->half_layout[i]) vkDestroyPipelineLayout(g_vk.dev, p->half_layout[i], NULL);
        if (p->set_layout[i]) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[i], NULL);
    }
    if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
    if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
    maxwell_free(p->vi);
    maxwell_free(p->fi);
    free(op);
}

uint32_t vk_offline_prog_attr_mask(const VkOfflineProg *op) { return op && op->prog.vi ? op->prog.vi->attr_mask : 0; }
uint32_t vk_offline_prog_out_mask(const VkOfflineProg *op) { return op && op->prog.fi ? op->prog.fi->out_mask : 0; }

bool vk_offline_build_graphics(VkOfflineProg *op, const PipeKey *k_in) {
    if (!op || !k_in || !op->prog.vs || !op->prog.fs || !op->prog.layout) return false;
    Pipe pp = {0};
    pp.k = *k_in;
    pp.k.prog = &op->prog;
    VkResult r = g_vk.gpl ? gpl_build_pipeline(&pp.k, &pp.pipe) : VK_ERROR_UNKNOWN;
    if (r != VK_SUCCESS) r = create_graphics_pipeline(&pp.k, &pp.pipe);
    if (r != VK_SUCCESS) return false;
    warm_record(&pp);
    vkDestroyPipeline(g_vk.dev, pp.pipe, NULL);
    return true;
}

bool vk_offline_build_compute(uint64_t cxh, const uint32_t local[3]) {
    CsProg cp = {0};
    cp.p.xh[0] = cxh;
    memcpy(cp.local, local, sizeof cp.local);
    cp.si = xlat_load(cxh);
    if (!cp.si || !cp.si->msl) { maxwell_free(cp.si); return false; }
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(cp.si->msl, STAGE_COMPUTE, "cs", &n);
    if (!spv) { maxwell_free(cp.si); return false; }
    cp.p.nbinds = vk_reflect(spv, n, cp.p.binds, MAX_BIND);
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    if (!m) { maxwell_free(cp.si); return false; }
    cp.p.layout = make_layout(&cp.p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkResult r = create_compute_pipeline(&cp, m, &cp.pipe);
    if (r == VK_SUCCESS) {
        warm_cs_record(&cp);
        vkDestroyPipeline(g_vk.dev, cp.pipe, NULL);
    }
    vkDestroyPipelineLayout(g_vk.dev, cp.p.layout, NULL);
    vkDestroyDescriptorSetLayout(g_vk.dev, cp.p.set_layout[0], NULL);
    vkDestroyShaderModule(g_vk.dev, m, NULL);
    maxwell_free(cp.si);
    return r == VK_SUCCESS;
}

bool vk_gpl_supported(void) { return g_vk.gpl; }

bool vk_offline_prebuild_vs_lib(uint64_t vxh, uint8_t poly_fill) {
    if (!g_vk.gpl || !vxh) return false;
    ShaderInfo *vi = xlat_load(vxh);
    if (!vi || !vi->msl) { maxwell_free(vi); return false; }
    size_t nv = 0;
    uint32_t *sv = vk_glsl_to_spirv(vi->msl, STAGE_VERTEX, "vs", &nv);
    maxwell_free(vi);
    if (!sv) return false;

    VkBindingInfo binds[MAX_BIND];
    int nb = vk_reflect(sv, nv, binds, MAX_BIND);
    VkShaderModule vs = vk_module(sv, nv);
    free(sv);
    if (!vs) return false;

    VkDescriptorSetLayout sl0 = vk_set_layout(binds, nb, 0, VK_SHADER_STAGE_VERTEX_BIT);
    VkDescriptorSetLayout sets[2] = {sl0, VK_NULL_HANDLE};
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT,
        .setLayoutCount = 2, .pSetLayouts = sets};
    VkPipelineLayout lay0 = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    bool ok = false;
    if (vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &lay0) == VK_SUCCESS) {
        if (create_lib_pr(vs, lay0, poly_fill, &pipe) == VK_SUCCESS) {
            vkDestroyPipeline(g_vk.dev, pipe, NULL);
            ok = true;
        }
        vkDestroyPipelineLayout(g_vk.dev, lay0, NULL);
    }
    vkDestroyDescriptorSetLayout(g_vk.dev, sl0, NULL);
    vkDestroyShaderModule(g_vk.dev, vs, NULL);
    return ok;
}

bool vk_offline_prebuild_fs_lib(uint64_t fxh, uint32_t samples, uint8_t a2c) {
    if (!g_vk.gpl || !fxh) return false;
    ShaderInfo *fi = xlat_load(fxh);
    if (!fi || !fi->msl) { maxwell_free(fi); return false; }
    size_t nf = 0;
    uint32_t *sf = vk_glsl_to_spirv(glsl_override(fi->msl), STAGE_FRAGMENT, "fs", &nf);
    maxwell_free(fi);
    if (!sf) return false;

    VkBindingInfo binds[MAX_BIND];
    int nb = vk_reflect(sf, nf, binds, MAX_BIND);
    VkShaderModule fs = vk_module(sf, nf);
    free(sf);
    if (!fs) return false;

    VkDescriptorSetLayout sl1 = vk_set_layout(binds, nb, 1, VK_SHADER_STAGE_FRAGMENT_BIT);
    VkDescriptorSetLayout sets[2] = {VK_NULL_HANDLE, sl1};
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT,
        .setLayoutCount = 2, .pSetLayouts = sets};
    VkPipelineLayout lay1 = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    bool ok = false;
    if (vkCreatePipelineLayout(g_vk.dev, &lci, NULL, &lay1) == VK_SUCCESS) {
        if (create_lib_fs(fs, lay1, samples ? samples : 1, a2c, &pipe) == VK_SUCCESS) {
            vkDestroyPipeline(g_vk.dev, pipe, NULL);
            ok = true;
        }
        vkDestroyPipelineLayout(g_vk.dev, lay1, NULL);
    }
    vkDestroyDescriptorSetLayout(g_vk.dev, sl1, NULL);
    vkDestroyShaderModule(g_vk.dev, fs, NULL);
    return ok;
}

VkFormat vk_depth24_stencil8_format(void) { return vk_format(0x35); }
VkFormat vk_vertex_format_supported(VkFormat f) { return vertex_format_supported(f); }
bool vk_divisor_supported(void) { return g_vk.divisor; }

static struct CsEnt { uint64_t addr, revision; uint32_t bufmask; CsProg *cp; } g_cs_tab[256];

// bufmask: texture slots bound to buffer textures (a variant reading them from the heap, see buffer_texture_mask)
static CsProg *compute_program(NvnProgram *np, uint32_t bufmask) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    struct CsEnt *tab = g_cs_tab;
    int n = g_cs_n;
    for (int i = 0; i < n; i++) if (tab[i].addr == ss->code_addr && tab[i].revision == ss->revision && tab[i].bufmask == bufmask) return tab[i].cp;
    CsProg *cp = calloc(1, sizeof *cp);
    if (n < 256) { tab[n].addr = ss->code_addr; tab[n].revision = ss->revision; tab[n].bufmask = bufmask; tab[n].cp = cp; g_cs_n = n + 1; }
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    ShaderKey k = {0};
    k.glsl = 1;
    key_set_buf_mask(&k, bufmask);
    cp->si = translate_cached((const uint8_t *)(uintptr_t)ss->code_addr, ss->const_offset ? ss->const_offset : 0x10000,
                              STAGE_COMPUTE, &k, &cp->p.xh[0]);
    cp->p.vi = cp->si;
    cp->p.code[0] = ss->code_addr;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        set_state(&cp->p.state, 2);
        return cp;
    }
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    CsProg *w = warm_cs_find(cp->p.xh[0], cp->local);
    if (w) {  // (prebuilt at launch, or building)
        if (n < 256) tab[n].cp = w;
        free(cp->si->msl);
        free(cp->si);
        free(cp);
        return w;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    // Very large ones (battle shaders of ~9,000 instructions with subroutine calls, as a branch state machine): the
    // driver's compile of them never finished, and held every other build behind it - no new shader was ready for
    // the rest of the session (the combat art cut-ins among them). Those aren't built (skipped as before they
    // translated); LARECOMP_VK_BIG_CS=1 builds them anyway. Large ones on their own thread, the rest on the workers.
    static int big = -1;
    if (big < 0) big = getenv("LARECOMP_VK_BIG_CS") != NULL;
    if (cp->si->num_insts > 4000 && !big) {
        static int nlog;
        if (nlog++ < 20) LOG("[compute] %llx: %u instructions, too large to build: skipped\n", (unsigned long long)ss->code_addr,
                             cp->si->num_insts);
        set_state(&cp->p.state, 2);
        return cp;
    }
    if (cp->si->num_insts > 2000) {
        LOG("[compute] %llx: %u instructions, building on a thread for large shaders\n", (unsigned long long)ss->code_addr,
            cp->si->num_insts);
        run_heavy_job(build_compute, cp);
    }
    else run_job(build_compute, cp);
    return cp;
}

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    // (the compute program as bound: not a combination with whatever graphics programs are bound, which would build
    // the same compute shader again for every graphics combination)
    NvnProgram *csp = st.stage_prog[5] ? st.stage_prog[5] : st.program;
    CsProg *cp = compute_program(csp, 0);
    if (!cp || !wait_built(&cp->p.state, &cp->p.waited_ns))
        SKIP(SK_CS_PROG, "compute code %llx state %d\n", (unsigned long long)st.program->stages[5].code_addr, cp ? atomic_load(&cp->p.state) : -1);
    {
        uint32_t m = buffer_texture_mask(5, cp->si);
        if (m) {
            cp = compute_program(csp, m);
            if (!cp || !wait_built(&cp->p.state, &cp->p.waited_ns)) SKIP(SK_CS_PROG, "buffer-texture compute variant building\n");
        }
    }
    {   // LARECOMP_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("LARECOMP_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) SKIP(SK_CS_DEBUG, "%llx\n", (unsigned long long)skip);
    }
    if (cp->si->uses_gmem && getenv("LARECOMP_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    bool images = false;  // (SUST) every image the shader stores to: storable, else the dispatch is skipped
    for (int i = 0; i < cp->si->ntex; i++)
        if (cp->si->tex[i].is_image) {
            images = true;
            if (!image_view(5, &cp->si->tex[i])) SKIP(SK_CS_PROG, "image %d not storable\n", i);
        }
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, gx, gy, gz);
    if (images) vk_full_barrier(cb);  // (its image stores, before they're sampled)
    if (cp->si->uses_gmem_map && cp->si->uses_gmem_store) gfast_finish(cb);
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5);
    stat_dispatches++;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

static void draw_(CmdRec *r, bool indexed);
static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    draw_(r, indexed);
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;
static void draw_(CmdRec *r, bool indexed) {
    if (!r->x[2]) return;
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) SKIP(SK_NO_PROG, "draw mode %llu with no program bound\n", (unsigned long long)r->x[0]);
    bool flip_y = nvn_window_origin() == 0;
    bool flip_x = false;
    uint32_t origin_depth = (uint32_t)flip_y | ((uint32_t)(nvn_depth_mode() == 0) << 1);
    Prog *pr;
    if (st.last_base_pr && !(st.dirty & ST_PROG) && st.last_origin_depth == origin_depth) {
        pr = (Prog *)st.last_base_pr;
    } else {
        ShaderKey vkey = {0}, fkey = {0};
        vkey.glsl = fkey.glsl = 1;
        vkey.flip_y = fkey.flip_y = flip_y;
        vkey.depth_minus_one = (origin_depth & 2u) != 0;
        for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)vk_nvn_attr_kind(st.attrib[i] & 0xFF);
        for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
        pr = get_program(st.program, &vkey, &fkey);
        if (!pr || !wait_built(&pr->state, &pr->waited_ns))
            SKIP(SK_PROG, "vs %llx fs %llx state %d\n", (unsigned long long)st.program->stages[0].code_addr,
                 (unsigned long long)st.program->stages[1].code_addr, pr ? atomic_load(&pr->state) : -1);
        st.last_base_pr = pr;
        st.last_eq_base = NULL;
        st.last_eq_pr = NULL;
        st.last_eq_checked = 0;
        st.last_origin_depth = origin_depth;
        st.last_vkey = vkey;
        st.last_fkey = fkey;
        st.dirty &= ~ST_PROG;
    }
    if (!pr->fi_1d_checked) {
        bool has_1d = false;
        if (pr->fi) {
            for (int i = 0; i < pr->fi->ntex; i++) {
                if (pr->fi->tex[i].type == TEXTYPE_1D) { has_1d = true; break; }
            }
        }
        pr->fi_has_1d = has_1d;
        pr->fi_1d_checked = 1;
    }
    ShaderKey var_vkey = {0}, var_fkey = {0};
    bool have_var_keys = false;
    if (pr->fi_has_1d) {   // buffer textures bound to the fragment shader's 1D slots: the variant that reads them from the guest heap
        uint32_t m = buffer_texture_mask(1, pr->fi);
        if (m) {
            var_vkey = st.last_vkey;
            var_fkey = st.last_fkey;
            have_var_keys = true;
            key_set_buf_mask(&var_fkey, m);
            pr = get_program(st.program, &var_vkey, &var_fkey);
            if (!pr || !wait_built(&pr->state, &pr->waited_ns)) SKIP(SK_PROG, "buffer-texture variant building\n");
            if (!pr->fi_1d_checked) {
                bool has_1d = false;
                if (pr->fi) {
                    for (int i = 0; i < pr->fi->ntex; i++) {
                        if (pr->fi->tex[i].type == TEXTYPE_1D) { has_1d = true; break; }
                    }
                }
                pr->fi_has_1d = has_1d;
                pr->fi_1d_checked = 1;
            }
        }
    }
    g_mirror_w = 0;
    {   // mirror mode (runtime/hle/mirror.c; as renderer.m): the scene's composite into the window image is mirrored
        extern bool mirror_draw(bool composite);
        bool composite = false;
        if (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && !(st.color_state[0] & 1) &&
            r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height && pr->fi->ntex) {
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            composite = t0 && t0->width == st.rt.color[0]->width && t0->height == st.rt.color[0]->height;
        }
        if (mirror_draw(composite)) {
            if (!have_var_keys) { var_vkey = st.last_vkey; var_fkey = st.last_fkey; }
            have_var_keys = true;
            var_vkey.flip_x = var_fkey.flip_x = true;
            flip_x = true;
            pr = get_program(st.program, &var_vkey, &var_fkey);
            if (!pr || !wait_built(&pr->state, &pr->waited_ns)) SKIP(SK_PROG_MIRROR, "\n");
            g_mirror_w = (float)st.rt.color[0]->width;
        }
    }
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_revision, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs || st.program->stages[1].revision != last_revision) {
            last_fs = fs;
            last_revision = st.program->stages[1].revision;
            last_hash = (fs && guest_mem_validate_range(fs + 0x30, 0x200, 1, GMEM_PERM_R) == GMEM_OK)
                            ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
        }
        static uint64_t skip[16];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 16;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) SKIP(SK_FS_LIST, "%016llx\n", (unsigned long long)last_hash);
        extern bool pot_level_active(void);
        if (last_hash == 0xa2177dbb72197bd9ull && pot_level_active()) SKIP(SK_POT, "\n");
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr && st.ubuf[0][5].size == 320 &&
            (st.ubuf[0][5].addr != st.ws_last_addr || st.ubuf[0][5].size != st.ws_last_size || st.ws_ubo_gen != st.ws_last_gen)) {
            st.ws_last_addr = st.ubuf[0][5].addr;
            st.ws_last_size = st.ubuf[0][5].size;
            st.ws_last_gen = st.ws_ubo_gen;
            if (guest_mem_validate_range(st.ubuf[0][5].addr, st.ubuf[0][5].size, 1, GMEM_PERM_R) == GMEM_OK)
                widescreen_scene_ubo((const float *)(uintptr_t)st.ubuf[0][5].addr, st.ubuf[0][5].size);
        }
    }
    if (g_debug_frame) debug_draw(pr, r, indexed);
    if (ct_on()) ct_draw(pr, "draw");
    alias_draw_check();
    resolve_feedback(pr);
    VkImageView depth_eq_view = depth_equal_view(pr->fi);
    Prog *plain_pr = pr;
    if (depth_eq_view) {  // (never waited for: until it is built the draw uses the one-sided tolerance alone)
        static int fast_eq = -1;
        if (fast_eq < 0) {
            const char *e = getenv("ENGAGE_FAST_DEPTH_EQ_LOOKUP");
            fast_eq = (!e || atoi(e) != 0) ? 1 : 0;
        }
        Prog *eq = NULL;
        if (fast_eq && !have_var_keys && st.last_eq_base == st.last_base_pr && st.last_eq_checked) {
            eq = (Prog *)st.last_eq_pr;
        } else {
            if (!have_var_keys) { var_vkey = st.last_vkey; var_fkey = st.last_fkey; }
            var_fkey.glsl |= SHADER_KEY_GLSL_DEPTH_EQ;
            eq = get_program(st.program, &var_vkey, &var_fkey);
            if (!have_var_keys && eq && atomic_load(&eq->state) == 1) {
                st.last_eq_base = st.last_base_pr;
                st.last_eq_pr = eq;
                st.last_eq_checked = 1;
            }
        }
        if (eq && atomic_load(&eq->state) == 1 && eq->has_depth_eq) pr = eq;
        else depth_eq_view = VK_NULL_HANDLE;
    }
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    begin_pass_mode(depth_eq_view);
    VkCommandBuffer cb = vk_cmd();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) SKIP(SK_TOPO, "draw mode %u\n", mode);

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    Pipe *pp;
    DynViState dvi;
    bool fast_pk = fast_pipe_key_on() && g_vk.dyn_vi;
select_pipeline:
    if (fast_pk) {
        if (!(st.dirty & ST_VI) && st.last_dvi_mask == pr->vi->attr_mask) {
            dvi = st_last_dvi;
        } else {
            memset(&dvi, 0, sizeof dvi);
            uint32_t am = pr->vi->attr_mask;
            while (am) {
                int i = __builtin_ctz(am);
                am &= am - 1;
                dvi.attr_mask |= 1u << i;
                uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
                uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
                if (i >= st.nattrib || fmt == 0 || stream >= 16) {
                    dvi.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
                    dvi.attr_bind[i] = ZERO_BINDING;
                    dvi.used_streams |= 1u << ZERO_BINDING;
                    continue;
                }
                dvi.attr_fmt[i] = vertex_format_supported(vk_nvn_vertex_format(fmt));
                dvi.attr_off[i] = off;
                dvi.attr_bind[i] = stream;
                dvi.used_streams |= 1u << stream;
            }
            uint32_t us = dvi.used_streams & 0xFFFFu;
            while (us) {
                int s = __builtin_ctz(us);
                us &= us - 1;
                dvi.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
                dvi.divisor[s] = s < st.nstream && dvi.stride[s] ? st.stream[s][1] : 0;
                if (dvi.divisor[s] > 1 && !g_vk.divisor) dvi.divisor[s] = 1;
            }
            st_last_dvi = dvi;
            st.last_dvi_mask = pr->vi->attr_mask;
            st.dirty &= ~ST_VI;
        }
    }
    if (st.last_pp && st.last_pipe_pr == pr && st.last_pipe_cls == cls && st.last_pass_gen == st.pass_gen &&
        !(st.dirty & (fast_pk ? ST_PIPE : (ST_PIPE | ST_VI)))) {
        pp = (Pipe *)st.last_pp;
        if (!fast_pk) dvi = st_last_dvi;
    } else {
        PipeKey k;
        if (fast_pk) {
            // Only zero and populate the 156 non-VI bytes (528 VI bytes are unused under dyn_vi).
            memset(&k, 0, offsetof(PipeKey, attr_fmt));
            memset(&k.blend[0][0], 0, sizeof(k) - offsetof(PipeKey, blend));
        } else {
            memset(&k, 0, sizeof k);
        }
        k.prog = pr;
        k.ncolor = pass_ncolor;
        memcpy(k.color, pass_color, sizeof k.color);
        k.depth = pass_depth;
        k.stencil = pass_stencil;
        k.samples = pass_samples;
        if (!fast_pk) {
            memset(&dvi, 0, sizeof dvi);
            for (int i = 0; i < 32; i++) {
                if (!(pr->vi->attr_mask & (1u << i))) continue;
                dvi.attr_mask |= 1u << i;
                uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
                uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
                if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
                    dvi.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
                    dvi.attr_bind[i] = ZERO_BINDING;
                    dvi.used_streams |= 1u << ZERO_BINDING;
                    continue;
                }
                dvi.attr_fmt[i] = vertex_format_supported(vk_nvn_vertex_format(fmt));
                dvi.attr_off[i] = off;
                dvi.attr_bind[i] = stream;
                dvi.used_streams |= 1u << stream;
            }
            for (int s = 0; s < 16; s++) {
                if (!(dvi.used_streams & (1u << s))) continue;
                dvi.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
                dvi.divisor[s] = s < st.nstream && dvi.stride[s] ? st.stream[s][1] : 0;
                if (dvi.divisor[s] > 1 && !g_vk.divisor) dvi.divisor[s] = 1;
            }
            if (!g_vk.dyn_vi) {
                memcpy(k.attr_fmt, dvi.attr_fmt, sizeof k.attr_fmt);
                memcpy(k.attr_off, dvi.attr_off, sizeof k.attr_off);
                memcpy(k.attr_bind, dvi.attr_bind, sizeof k.attr_bind);
                k.attr_mask = dvi.attr_mask;
                memcpy(k.stride, dvi.stride, sizeof k.stride);
                memcpy(k.divisor, dvi.divisor, sizeof k.divisor);
                k.used_streams = dvi.used_streams;
            }
        }
        for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
            if (!st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
            // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
            // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
            k.write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
            if (((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format)) {
                k.blend_on |= (uint8_t)(1u << i);
                memcpy(k.blend[i], st.blend[i], 8);
            }
        }
        k.a2c = st.ms[0xC] != 0;
        k.topo_class = cls;
        k.poly_fill = st.poly[2] != 1;
        uint64_t ph = pipe_key_hash(&k);
        uint32_t pslot = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
        while (pipe_tab[pslot].key && pipe_tab[pslot].key != ph) pslot = (pslot + 1) & (PIPE_TAB - 1);
        pp = pipe_tab[pslot].pipe;
        if (!pp) {
            pp = calloc(1, sizeof *pp);
            if (fast_pk) pipe_key_strip_vi(&k);
            pp->k = k;
            pipe_tab[pslot].key = ph;
            pipe_tab[pslot].pipe = pp;
            if (g_vk.gpl && !sync_shaders() && gpl_stage_libs_hot(&pp->k)) {
                build_pipeline(pp);
            } else {
                run_job(build_pipeline, pp);
            }
        }
        if (depth_eq_view && atomic_load(&pp->state) != 1) {  // (the variant's pipeline: not waited for either)
            depth_eq_view = VK_NULL_HANDLE;
            pr = plain_pr;
            begin_pass();
            cb = vk_cmd();
            goto select_pipeline;
        }
        if (!wait_built(&pp->state, &pp->waited_ns)) SKIP(SK_PIPE, "state %d\n", atomic_load(&pp->state));
        st.last_pipe_pr = pr;
        st.last_pipe_cls = cls;
        st.last_pass_gen = st.pass_gen;
        st.last_pp = pp;
        if (!fast_pk) {
            st_last_dvi = dvi;
            st.last_dvi_mask = pr->vi->attr_mask;
            st.dirty &= ~(ST_PIPE | ST_VI);
        } else {
            st.dirty &= ~ST_PIPE;
        }
    }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) { ss.pipe = pp->pipe; vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp->pipe); }
    if (g_vk.dyn_vi && ss_need(SS_VI, memcmp(&ss.vi, &dvi, sizeof dvi) == 0)) {
        ss.vi = dvi;
        VkVertexInputBindingDescription2EXT vb2[17];
        VkVertexInputAttributeDescription2EXT va2[32];
        uint32_t nb = 0, na = 0;
        for (uint32_t s = 0; s < 17; s++) {
            if (!(dvi.used_streams & (1u << s))) continue;
            bool inst = dvi.divisor[s] != 0;
            uint32_t div = inst ? (dvi.divisor[s] > 1 && g_vk.divisor ? dvi.divisor[s] : 1u) : 1u;
            vb2[nb++] = (VkVertexInputBindingDescription2EXT){
                .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
                .binding = s,
                .stride = dvi.stride[s],
                .inputRate = inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
                .divisor = div,
            };
        }
        for (uint32_t i = 0; i < 32; i++) {
            if (!(dvi.attr_mask & (1u << i))) continue;
            va2[na++] = (VkVertexInputAttributeDescription2EXT){
                .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                .location = i,
                .binding = dvi.attr_bind[i],
                .format = (VkFormat)dvi.attr_fmt[i],
                .offset = dvi.attr_off[i],
            };
        }
        g_vk.set_vertex_input(cb, nb, vb2, na, va2);
    }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
    // (test) LARECOMP_NO_DEPTH_TEST_FS=<fragment shader hash>[,...]: those draws only, without depth test: their whole
    // shape on top of everything (is stray geometry misplaced, or just not hidden?)
    static uint64_t nodt_fs[8];
    static int nnodt_fs = -1;
    if (nnodt_fs < 0) {
        nnodt_fs = 0;
        for (const char *p = getenv("LARECOMP_NO_DEPTH_TEST_FS"); p && *p && nnodt_fs < 8;) {
            nodt_fs[nnodt_fs++] = strtoull(p, (char **)&p, 16);
            while (*p == ',') p++;
        }
    }
    bool nodt_here = false;
    for (int i = 0; i < nnodt_fs; i++) nodt_here |= g_cur_fs_hash == nodt_fs[i];
    bool dt = st.ds[0] && !nodt && !nodt_here && pass_depth;
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; vkCmdSetDepthTestEnable(cb, dt); }
    VkBool32 dw = dt && st.ds[1];
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; vkCmdSetDepthWriteEnable(cb, dw); }
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    TexBackend *depth_b = st.rt.depth ? (TexBackend *)st.rt.depth->backend : NULL;
    if (dw && depth_b) {
        if (dop == VK_COMPARE_OP_GREATER || dop == VK_COMPARE_OP_GREATER_OR_EQUAL) depth_b->depth_reversed = true;
        else if (dop == VK_COMPARE_OP_LESS || dop == VK_COMPARE_OP_LESS_OR_EQUAL) depth_b->depth_reversed = false;
    }
    // a DEPTH24 target standing in as float depth (0x33 always, 0x35 where the GPU has no D24S8 like AMD RADV / Metal):
    // far Reversed-Z depths have ~60-1000x finer float32 ULP precision than D24_UNORM, so 1-4 ULP differences between
    // separate pre-pass and color-pass vertex shaders fail strict EQUAL and leave black foliage/flowers.
    bool d24_as_float = st.rt.depth && (st.rt.depth->format == 0x33 ||
                        (st.rt.depth->format == 0x35 && pass_depth == VK_FORMAT_D32_SFLOAT_S8_UINT));
    // LARECOMP_VK_EQUAL_TOL: unset (2) = auto on d24_as_float, 0 = off, 1 = force on.
    static int tol = -1;
    if (tol < 0) {
        const char *e = getenv("LARECOMP_VK_EQUAL_TOL");
        tol = e ? (atoi(e) != 0 ? 1 : 0) : 2;
    }
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && (tol == 1 || (tol == 2 && d24_as_float));
    bool rev_z = depth_b && depth_b->depth_reversed;
    if (equal_tol) dop = rev_z ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; vkCmdSetDepthCompareOp(cb, dop); }
    if (depth_eq_view) {
        static bool reported;
        if (!reported) { reported = true; LOG("[vk] two-sided depth EQUAL active for emulated D24\n"); }
    }
    if (g_debug_frame && dop != VK_COMPARE_OP_ALWAYS && compare_fn(st.ds[2]) == VK_COMPARE_OP_EQUAL)
        LOG("[draw]   depth EQUAL: two-sided %d\n", depth_eq_view != VK_NULL_HANDLE);
    bool sten = st.ds[3] && pass_stencil;
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; vkCmdSetStencilTestEnable(cb, sten); }
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            vkCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            vkCmdSetStencilCompareMask(cb, face, v[4]);
            vkCmdSetStencilWriteMask(cb, face, v[5]);
            vkCmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); vkCmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    if (flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; vkCmdSetCullMode(cb, cm); }
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; vkCmdSetFrontFace(cb, ff); }
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; vkCmdSetPrimitiveTopology(cb, tp); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; vkCmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool guest_bias = (st.poly[3] & 4) && !off;
        bool on = guest_bias;
        if (guest_bias) memcpy(f, st.poly_offset, sizeof f);
        // Use native float ULPs (not 2^-24 UNORM steps) for EQUAL tolerance when the guest didn't set poly_offset:
        // scale-invariant with z so foliage/geometry stops flickering without letting background walls paint through.
        bool use_unorm = d24_as_float;
        if (equal_tol) {
            static float tol_ulps = -1.0f;
            if (tol_ulps < 0.0f) {
                const char *u = getenv("LARECOMP_VK_EQUAL_TOL_ULPS");
                tol_ulps = u ? (float)atof(u) : 16.0f;
            }
            if (!guest_bias) {
                use_unorm = false;
                f[1] += rev_z ? tol_ulps : -tol_ulps;
            } else {
                f[1] += rev_z ? 1.0f : -1.0f;
            }
            on = true;
        }
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; vkCmdSetDepthBiasEnable(cb, on); }
        float key[4] = {f[0], f[1], f[2], use_unorm ? 1.0f : 0.0f};
        if (ss_need(SS_DB, !memcmp(ss.db, key, sizeof key))) {
            memcpy(ss.db, key, sizeof key);
            if (g_vk.bias_unorm) {
                VkDepthBiasRepresentationInfoEXT rep = {.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT,
                    .depthBiasRepresentation = use_unorm
                        ? VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT
                        : VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORMAT_EXT,
                    .depthBiasExact = g_vk.bias_exact};
                VkDepthBiasInfoEXT bi = {.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, .pNext = &rep, .depthBiasConstantFactor = f[1],
                                         .depthBiasClamp = f[2], .depthBiasSlopeFactor = f[0]};
                g_vk.set_bias2(cb, &bi);
            } else {
                vkCmdSetDepthBias(cb, f[1], f[2], f[0]);
            }
        }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    {   // the Items page's cursor brackets while the cursor is on the companion card (runtime/hle/pets.c)
        extern bool pets_hide_item_cursor(void);
        extern bool texpatch_is_item_cursor(int id);
        if (pets_hide_item_cursor())
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && texpatch_is_item_cursor(b->tp - 1)) SKIP(SK_CURSOR, "\n");
            }
    }
    float tint[8] = {0};
    if (pr->fi->uses_tint) {
        extern bool pot_tint(const float *m, float tint[8], uint64_t mesh);
        extern bool pot_glow_active(void);
        if (st.ubuf[0][2].addr && st.ubuf[0][2].size >= 48 && pot_glow_active() &&
            guest_mem_validate_range(st.ubuf[0][2].addr, 48, 1, GMEM_PERM_R) == GMEM_OK)
            pot_tint((const float *)(uintptr_t)st.ubuf[0][2].addr, tint, st.vbuf[0].addr);
        // the gold Escape Bottle (runtime/hle/escape.c): draws sampling the bottle's item icon / model map
        // and the HUD hearts (heart colour, Cosmetics tab)
        static int skip_empty_tp = -1;
        if (skip_empty_tp < 0) {
            const char *e = getenv("ENGAGE_SKIP_EMPTY_TEXPATCH");
            skip_empty_tp = (!e || atoi(e) != 0) ? 1 : 0;
        }
        extern int texpatch_known_count(void);
        if (!skip_empty_tp || texpatch_known_count() > 0) {
            extern int texpatch_bottle_kind(int id);
            extern int texpatch_heart_kind(int id);
            extern void texpatch_heart_tint(int kind, float tint[8]);
            int bottle = 0, heart = 0;
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && !bottle) bottle = texpatch_bottle_kind(b->tp - 1);
                if (b && b->tp > 0 && !heart) heart = texpatch_heart_kind(b->tp - 1);
            }
            if (heart) texpatch_heart_tint(heart, tint);
            if (bottle) {
                extern void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]);
                int u = bottle == 3 ? 3 : 0;  // (the fairy model: its bone matrices, for where it stands - souls.c)
                if (st.ubuf[0][u].addr && st.ubuf[0][u].size &&
                    guest_mem_validate_range(st.ubuf[0][u].addr, st.ubuf[0][u].size, 1, GMEM_PERM_R) == GMEM_OK)
                    escape_bottle_tint(bottle, (const float *)(uintptr_t)st.ubuf[0][u].addr, (uint32_t)st.ubuf[0][u].size, tint);
            }
        }
    }
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL);
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
    }
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = vk_frame_counter();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12 &&
            guest_mem_validate_range(st.ubuf[1][0].addr, 12, 1, GMEM_PERM_R) == GMEM_OK) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == vk_frame_counter());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        set_viewport(vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii);
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    if (ss_need(SS_DESC, ss.desc_layout == pr->layout && ss.desc_set[0] == vset && ss.desc_set[1] == fset)) {
        ss.desc_layout = pr->layout;
        ss.desc_set[0] = vset;
        ss.desc_set[1] = fset;
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, 0, NULL);
    }
    if (pr->vi->uses_gmem_store) { vc_mark_sbufs(0); g_pass_wrote_shader = true; }
    if (pr->fi->uses_gmem_store) { vc_mark_sbufs(1); g_pass_wrote_shader = true; }

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0, min_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient((uint64_t)icount * 4 + 4, 4);
            if (icount) memcpy(ib.ptr, e, (uint64_t)icount * 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        uint32_t raw_isz = itype == 0 ? 1 : (itype == 1 ? 2 : 4);
        uint64_t ibytes = (uint64_t)count * raw_isz;
        if (!iaddr || !ibytes || guest_mem_validate_range(iaddr, ibytes, 1, GMEM_PERM_R) != GMEM_OK) {
            SKIP(SK_BAD_IB, "addr %llx bytes %llu\n", (unsigned long long)iaddr, (unsigned long long)ibytes);
        }
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient(ibytes + 4, 4);
                memcpy(ib.ptr, src, ibytes);
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient((uint64_t)icount * 4 + 4, 4);
            if (icount) memcpy(ib.ptr, e, (uint64_t)icount * 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        vkCmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    for (uint32_t us_vb = dvi.used_streams; us_vb; ) {
        int s = __builtin_ctz(us_vb);
        us_vb &= us_vb - 1;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            sp = (VkSpan){vk_zero_buffer(), ZERO_VEC4_OFF, NULL};
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_direct_ex(v.addr, v.size, v.addr, v.size, &dbuf, &doff, !vbuf_precise_hazard_on())) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy (and precise hazard range)
                uint32_t lo_i = UINT32_MAX;
                if (scan_isz == 2) {
                    const uint16_t *q = scan_src;
                    for (uint32_t i = 0; i < icount; i++) {
                        uint32_t idx = q[i];
                        if (idx == (uint16_t)scan_restart) continue;
                        if (idx > max_index) max_index = idx;
                        if (idx < lo_i) lo_i = idx;
                    }
                } else {
                    const uint32_t *q = scan_src;
                    for (uint32_t i = 0; i < icount; i++) {
                        uint32_t idx = q[i];
                        if (idx == scan_restart) continue;
                        if (idx > max_index) max_index = idx;
                        if (idx < lo_i) lo_i = idx;
                    }
                }
                min_index = lo_i == UINT32_MAX ? 0 : lo_i;
                if (base_vertex > 0) min_index += (uint32_t)base_vertex;
                else if (base_vertex < 0) min_index = 0;
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = dvi.stride[s], need, haz_off = 0;
            if (!stride) {
                need = 256;
            } else if (dvi.divisor[s]) {
                haz_off = ((uint64_t)base_inst / dvi.divisor[s]) * stride;
                need = ((uint64_t)base_inst + inst + dvi.divisor[s] - 1) / dvi.divisor[s] * stride + 256;
            } else {
                uint64_t lo_v = indexed ? (uint64_t)min_index : (uint64_t)first;
                haz_off = lo_v * stride;
                need = (uint64_t)max_index * stride + 256;
            }
            if (v.size && need > v.size) need = v.size;
            if (haz_off >= need) haz_off = 0;
            uint64_t haz_len = (need > haz_off) ? (need - haz_off) : (need ? need : 16);
            if (vbuf_precise_hazard_on() && v.addr && v.size &&
                guest_direct_ex(v.addr, v.size, v.addr + haz_off, haz_len, &dbuf, &doff, true)) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (!v.addr) sp = (VkSpan){vk_zero_buffer(), 0, NULL};
            else sp = guest_copy(v.addr, need ? need : 16);
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    // model matrix in vertex storage buffer 0, indexed by instance id): drawn as runs of instances, gold runs tinted
    // (as renderer.m; gl_InstanceIndex includes the base instance, so a run [b + k, b + k + n) draws exactly those).
    enum { MAX_RUNS = 64 };
    uint32_t run_at[MAX_RUNS], run_n[MAX_RUNS];
    bool run_gold[MAX_RUNS];
    int nruns = 0;
    if (pr->fi->uses_tint && inst > 1 && st.sbuf[0][0].addr) {
        extern bool pot_glow_active(void);
        extern bool pot_instance_gold(const float *m);
        uint64_t recs = st.sbuf[0][0].size / 64;
        if (pot_glow_active() && (uint64_t)base_inst + inst <= recs &&
            guest_mem_validate_range(st.sbuf[0][0].addr, ((uint64_t)base_inst + inst) * 64, 1, GMEM_PERM_R) == GMEM_OK) {
            const float *m = (const float *)(uintptr_t)st.sbuf[0][0].addr;
            for (uint32_t i = 0; i < inst; i++) {
                bool g = pot_instance_gold(m + (size_t)(base_inst + i) * 16);
                if (nruns && run_gold[nruns - 1] == g) { run_n[nruns - 1]++; continue; }
                if (nruns == MAX_RUNS) { nruns = 0; break; }  // (too fragmented: draw as is)
                run_at[nruns] = i; run_n[nruns] = 1; run_gold[nruns] = g; nruns++;
            }
            if (nruns == 1 && !run_gold[0]) nruns = 0;
        }
    }
    if (!nruns) { run_at[0] = 0; run_n[0] = inst; nruns = 1; run_gold[0] = false; }
    for (int ri = 0; ri < nruns; ri++) {
        if (nruns > 1 || run_gold[0]) {  // this run's tint: a fragment set of its own
            float rtint[8] = {0};
            extern void pot_gold_tint(float tint[8]);
            if (run_gold[ri]) pot_gold_tint(rtint);
            VkDescriptorSet rset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, rtint, 0, 0, 0, fii);
            ss.desc_set[1] = rset;
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &rset, 0, NULL);
        }
        if (gp_per_draw < 0) gp_per_draw = getenv("LARECOMP_GPUPROF_DRAWS") ? 1 : 0;
        if (gp_per_draw > 0 && g_gpuprof_frame) gp_mark(cb, "draw fs %016llx", (unsigned long long)g_cur_fs_hash);
        if (!use_index) vkCmdDraw(cb, count, run_n[ri], first, base_inst + run_at[ri]);
        else vkCmdDrawIndexed(cb, icount, run_n[ri], 0, base_vertex, base_inst + run_at[ri]);
    }
    stat_draws++;
    __atomic_store_n(&cum_draws, cum_draws + 1, __ATOMIC_RELAXED);
    if (g_gpuprof_frame && gp_n && gp_per_draw <= 0) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
    }
}

// (frame capture) LARECOMP_DUMP_FS=<fragment shader hash>[,...]: the data of those draws into build/dump/: the vertex
// streams, index buffer, vertex-stage uniform buffers and compiler constants as raw files, and what they are in
// d<NNN>_info.txt - to run a translated shader on the CPU with the game's own inputs.
static void dump_file(const char *path, uint64_t addr, uint64_t size) {
    if (!addr || !size) return;
    if (size > (64ull << 20)) size = 64ull << 20;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite((const void *)(uintptr_t)addr, 1, size, f);
    fclose(f);
}
static void dump_draw(Prog *pr, CmdRec *r, bool indexed) {
    static uint64_t want[16];
    static int nwant = -1, ndump;
    if (nwant < 0) {
        nwant = 0;
        for (const char *p = getenv("LARECOMP_DUMP_FS"); p && *p && nwant < 16;) {
            want[nwant++] = strtoull(p, (char **)&p, 16);
            while (*p == ',') p++;
        }
    }
    bool hit = false;
    for (int i = 0; i < nwant; i++) hit |= want[i] == g_cur_fs_hash;
    if (!hit) return;
    mkdir("build/dump", 0755);
    int n = ndump++;
    char path[256];
    snprintf(path, sizeof path, "build/dump/d%03d_info.txt", n);
    FILE *f = fopen(path, "w");
    if (!f) return;
    NvnShaderStage *vs = &st.program->stages[0];
    fprintf(f, "fs_hash %016llx\nvs %llx\nfs %llx\nindexed %d\nmode %llu\ncount %llu\n", (unsigned long long)g_cur_fs_hash,
            (unsigned long long)vs->code_addr, (unsigned long long)st.program->stages[1].code_addr, indexed,
            (unsigned long long)r->x[0], (unsigned long long)r->x[2]);
    if (indexed) {
        uint32_t itype = (uint32_t)r->x[1], isz = itype == 0 ? 1 : itype == 1 ? 2 : 4;
        fprintf(f, "index_type %u\nbase_vertex %d\n", itype, (int32_t)r->x[4]);
        snprintf(path, sizeof path, "build/dump/d%03d_index.bin", n);
        dump_file(path, r->x[3], (uint64_t)r->x[2] * isz);
    } else {
        fprintf(f, "first %llu\n", (unsigned long long)r->x[1]);
    }
    uint32_t streams = 0;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
        fprintf(f, "attr %d fmt 0x%x stream %u offset %u\n", i, a & 0xFF, (a >> 8) & 0x1F, a >> 13);
        if ((a & 0xFF) && ((a >> 8) & 0x1F) < 16) streams |= 1u << ((a >> 8) & 0x1F);
    }
    for (int s = 0; s < 16; s++) {
        if (!(streams & (1u << s))) continue;
        fprintf(f, "stream %d stride %u divisor %u size %llu\n", s, s < st.nstream ? st.stream[s][0] : 0, s < st.nstream ? st.stream[s][1] : 0,
                (unsigned long long)st.vbuf[s].size);
        snprintf(path, sizeof path, "build/dump/d%03d_stream%d.bin", n, s);
        dump_file(path, st.vbuf[s].addr, st.vbuf[s].size);
    }
    for (int i = 0; i < 18; i++) {
        if (!st.ubuf[0][i].addr) continue;
        fprintf(f, "cbuf %d size %llu\n", i + 3, (unsigned long long)st.ubuf[0][i].size);
        snprintf(path, sizeof path, "build/dump/d%03d_cb%d.bin", n, i + 3);
        dump_file(path, st.ubuf[0][i].addr, st.ubuf[0][i].size);
    }
    fprintf(f, "cb1 size %u\n", vs->const_size);
    snprintf(path, sizeof path, "build/dump/d%03d_cb1.bin", n);
    dump_file(path, vs->code_addr + vs->const_offset, vs->const_size);
    fclose(f);
    LOG("[dump] d%03d: fs %016llx vs %llx\n", n, (unsigned long long)g_cur_fs_hash, (unsigned long long)vs->code_addr);
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    dump_draw(pr, r, indexed);
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" %ux%u/f%#x", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (st.poly[3] & 4)
        LOG("[draw]   depth bias: slope %g units %g clamp %g\n", st.poly_offset[0], st.poly_offset[1], st.poly_offset[2]);
    LOG("[draw]   ds %02x %02x %02x %02x %02x %02x %02x %02x | stencil ref %u/%u mask %#x/%#x vmask %#x/%#x | depth range %g %g\n",
        st.ds[0], st.ds[1], st.ds[2], st.ds[3], st.ds[4], st.ds[5], st.ds[6], st.ds[7], st.stencil_ref[0], st.stencil_ref[1],
        st.stencil_mask[0], st.stencil_mask[1], st.stencil_vmask[0], st.stencil_vmask[1], st.depth_range[0][0], st.depth_range[0][1]);
    for (int sg = 0; sg < 2; sg++) {  // the bound uniform buffers (cbuf index - 3) and their sizes
        LOG("[draw]   %s ubufs:", sg ? "fs" : "vs");
        for (int i = 0; i < 18; i++)
            if (st.ubuf[sg][i].addr) LOG(" c%d=%llx+%#llx", i + 3, (unsigned long long)st.ubuf[sg][i].addr, (unsigned long long)st.ubuf[sg][i].size);
        LOG(" | dynamic %#x\n", sg ? pr->fi->cbuf_dynamic : pr->vi->cbuf_dynamic);
    }
    if (pr->vi->attr_mask) {  // the vertex inputs: NVN format, stream, offset; the streams' strides
        LOG("[draw]   attribs:");
        for (int i = 0; i < 32; i++) {
            if (!(pr->vi->attr_mask & (1u << i))) continue;
            uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
            LOG(" a%d=f%#x/s%u+%u", i, a & 0xFF, (a >> 8) & 0x1F, a >> 13);
        }
        LOG(" | strides:");
        for (int s = 0; s < st.nstream && s < 16; s++) if (st.stream[s][0]) LOG(" s%d=%u", s, st.stream[s][0]);
        LOG("\n");
    }
    if (getenv("LARECOMP_DEBUG_VSCB")) {  // (test, read by build/vseval) vertex uniform blocks c1, c3-c8 as raw bits
        for (int c = 0; c < 6; c++) {
            if (!st.ubuf[0][c].addr) continue;
            const uint32_t *u = (const uint32_t *)(uintptr_t)st.ubuf[0][c].addr;
            LOG("[draw]   vcb%d %llx:", c + 3, (unsigned long long)st.ubuf[0][c].addr);
            for (int k = 0; k < 1024 && k * 4 < (int)st.ubuf[0][c].size; k++) LOG(" %08x", u[k]);
            LOG("\n");
        }
        {   // c1: the compiler constants stored with the shader code (as cbuf_info binds them)
            const NvnShaderStage *ss = &st.program->stages[0];
            uint32_t n = ss->const_size ? ss->const_size : (pr->vi->cbuf_size[1] ? pr->vi->cbuf_size[1] : 16);
            const uint32_t *u = ss->const_snap && n <= ss->const_snap_size ? (const uint32_t *)ss->const_snap
                              : (const uint32_t *)(uintptr_t)(ss->code_addr + ss->const_offset);
            LOG("[draw]   vcb1 const:");
            for (uint32_t k = 0; k < 256 && k * 4 < n; k++) LOG(" %08x", u[k]);
            LOG("\n");
        }
        LOG("[draw]   ib %llx count %llu base %lld vb0 %llx\n", (unsigned long long)(indexed ? r->x[3] : 0),
            (unsigned long long)r->x[2], (long long)(indexed ? (int64_t)r->x[4] : 0), (unsigned long long)st.vbuf[0].addr);
    }
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int c = 0; c < 18; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1) || !st.ubuf[1][c].addr) continue;
            const float *u = (const float *)(uintptr_t)st.ubuf[1][c].addr;
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)st.ubuf[1][c].addr, (unsigned)st.ubuf[1][c].size);
            for (int k = 0; k < 256 && k * 4 < (int)st.ubuf[1][c].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s\n", i, (void *)t, t->width, t->height, t->format,
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "");
        uint64_t handle = shader_texture_handle(1, pr->fi->tex[i].handle_offset, pr->fi->tex[i].bindless_offset);
        LOG("[draw]   texbind%d: handle %llx offset %#x sampler %#x pool %llx addr %llx flags %#x\n", i,
            (unsigned long long)handle, pr->fi->tex[i].handle_offset, pr->fi->tex[i].bindless_offset,
            (unsigned long long)(st.tpool ? st.tpool->addr : 0), (unsigned long long)t->addr, t->flags);
    }
    // LARECOMP_DUMP_TEX=<fs hash>[,...] and/or min:<n> (any fragment shader sampling at least n textures): with F9, save
    // the textures the draw samples as build/tex_<hash>_<i>.png (depth as _d / _s; level 0, first layer, clamped to 0..1)
    const char *dt = getenv("LARECOMP_DUMP_TEX");
    if (dt && *dt) {
        bool want = false;
        for (const char *p = dt; *p;) {
            if (!strncmp(p, "min:", 4)) {
                if (pr->fi->ntex >= atoi(p + 4)) want = true;
            } else if (strtoull(p, NULL, 16) == g_cur_fs_hash) {
                want = true;
            }
            while (*p && *p != ',') p++;
            while (*p == ',') p++;
        }
        static uint64_t done[32];
        static int ndone;
        static uint64_t done_frame = ~0ull;
        if (done_frame != vk_frame_counter()) done_frame = vk_frame_counter(), ndone = 0;
        for (int k = 0; k < ndone; k++) if (done[k] == g_cur_fs_hash) want = false;
        if (want && ndone < 32) {
            extern uint32_t g_save_layer;
            done[ndone++] = g_cur_fs_hash;
            void renderer_save_depth_tex(TexBackend *b, const char *prefix);
            for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                TexBackend *b = t ? (TexBackend *)t->backend : NULL;
                if (!b || !b->image || b->width > 8192 || b->height > 8192 || b->height < 2) continue;  // (not texel buffers)
                char path[96];
                snprintf(path, sizeof path, "build/tex_%016llx_%d", (unsigned long long)g_cur_fs_hash, i);
                if (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) {
                    renderer_save_depth_tex(b, path);
                } else if (b->layers > 1 && b->depth == 1) {  // every layer (up to 64): _L<k>.png
                    for (uint32_t ly = 0; ly < b->layers && ly < 64; ly++) {
                        char p2[128];
                        snprintf(p2, sizeof p2, "%s_L%u.png", path, ly);
                        g_save_layer = ly;
                        renderer_save_texture_tex(b, p2);
                    }
                    g_save_layer = 0;
                } else {
                    strcat(path, ".png");
                    renderer_save_texture_tex(b, path);
                }
                LOG("[dumptex] %s: %ux%u f%#x layers %u depth %u target %u\n", path, t->width, t->height, t->format, b->layers,
                    b->depth, t->target);
            }
        }
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    if (t->target == 10) {
        // A buffer texture is its memory: shaders read it from the heap (bfetch), not from an image. FE3H uploads its
        // per-frame light tables this way.
        const FormatInfo *bf = nvn_format_info(t->format);
        uint32_t bpb = bf && bf->bpb ? bf->bpb : 4;
        uint64_t x = dst->region[0] > 0 ? (uint64_t)dst->region[0] : 0;
        uint64_t w = dst->region[3] > 0 ? (uint64_t)dst->region[3] : t->width;
        if (x + w > t->width) w = x < t->width ? t->width - x : 0;
        static int nlog;
        if (nlog++ < 8)
            LOG("[vk] buffer -> buffer texture %llx (%u texels fmt %#x): texels %llu+%llu from %llx\n", (unsigned long long)t->addr,
                t->width, t->format, (unsigned long long)x, (unsigned long long)w, (unsigned long long)src);
        if (t->addr && w &&
            guest_mem_validate_range(t->addr + x * bpb, w * bpb, 1, GMEM_PERM_RW) == GMEM_OK &&
            guest_mem_validate_range(src, w * bpb, 1, GMEM_PERM_R) == GMEM_OK) {
            vk_sync_gpu_buf_writes(src, w * bpb);
            vk_sync_gpu_buf_writes(t->addr + x * bpb, w * bpb);
            memmove((void *)(uintptr_t)(t->addr + x * bpb), (const void *)(uintptr_t)src, w * bpb);
        }
        return;
    }
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    bool full_overwrite = (rg[0] == 0 && rg[1] == 0 && rg[2] == 0 && level == 0 && t->levels <= 1 &&
                           (uint32_t)rg[3] == t->width && (uint32_t)rg[4] == t->height &&
                           (uint32_t)rg[5] >= (t->depth ? t->depth : 1));
    TexBackend *b = vk_tex(t, full_overwrite);  // skip prior CPU upload when overwriting entire image
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t src_span = (nz > 0 && hb > 0) ? (uint64_t)(nz - 1) * img + (uint64_t)(hb - 1) * row + (uint64_t)wb * fi->bpb : 0;
    if (!src_span || guest_mem_validate_range(src, src_span, 1, GMEM_PERM_R) != GMEM_OK) return;
    vk_sync_gpu_buf_writes(src, src_span);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst || dst < HEAP_BASE) return;
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    if (total && guest_mem_validate_range(dst, total, 1, GMEM_PERM_RW) == GMEM_OK)
        memcpy((void *)(uintptr_t)dst, out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    if ((s->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && (d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
        d->depth_reversed = s->depth_reversed;
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

static VkPipeline present_pipeline(VkFormat fmt) {
    static struct { VkFormat f; VkPipeline p; } cache[4];
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].f == fmt) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader("present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    extern uint32_t g_save_layer;
    uint32_t ly = g_save_layer < b->layers ? g_save_layer : 0;
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, ly, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}
uint32_t g_save_layer;  // (frame capture) the array layer renderer_save_texture_tex saves

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static VkPipeline post_pipeline(const char *fs) {
    static struct { const char *fs; VkPipeline p; } cache[8];
    for (int i = 0; i < 8; i++) if (cache[i].p && cache[i].fs == fs) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 8; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h (RGBA8, kept until the size changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS.
static TexBackend *post_image(int i, uint32_t w, uint32_t h) {
    static TexBackend img[5];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = VK_FORMAT_R8G8B8A8_UNORM; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

static bool exact_post_barrier_on(void) {  // ENGAGE_EXACT_POST_BARRIER=0: legacy vk_full_barrier per post pass
    static int exact = -1;
    if (exact < 0) { const char *e = getenv("ENGAGE_EXACT_POST_BARRIER"); exact = (!e || atoi(e) != 0) ? 1 : 0; }
    return exact != 0;
}

static void post_barrier_img(VkCommandBuffer cb, const TexBackend *img) {
    if (!img || !img->image) return;
    if (!exact_post_barrier_on()) { vk_full_barrier(cb); return; }
    VkImageMemoryBarrier2 ib = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img->image,
        .subresourceRange = {img->aspect, 0, img->levels ? img->levels : 1, 0, img->layers ? img->layers : 1},
    };
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
    vkCmdPipelineBarrier2(cb, &di);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        post_barrier_img(cb, d);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass(VkCommandBuffer cb, const char *fs, const TexBackend *wait_src, const VkImageView *srcs, int n,
                      TexBackend *dst, const float pc[8], bool clear) {
    VkPipeline pipe = post_pipeline(fs);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    post_barrier_img(cb, wait_src);
    if (g_gpuprof_frame) gp_mark(cb, "post: %s %ux%u", fs, dst->width, dst->height);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

static bool post_prepass_enabled(void) {
    static int on = -1;
    if (on < 0) on = !getenv("ENGAGE_POST_PREPASS") || atoi(getenv("ENGAGE_POST_PREPASS")) != 0;
    return on != 0;
}

static float post_sharpness(void) {
    static const float stops[4] = {-1.0f, 0.7f, 0.2f, 0.0f};  // off, low, AMD default (0.2 stops), high
    return g_settings.sharpness >= 0 && g_settings.sharpness < 4 ? stops[g_settings.sharpness] : 0.2f;
}

// The view the present samples: the game image, or its anti-aliased / upscaled / sharpened version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport). Runs outside the swapchain render pass by default.
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d, bool *downsampled) {
    VkImageView v = raw_view(b);
    bool smaa = g_settings.antialias == AA_SMAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    bool up = ow > b->width + 1 || oh > b->height + 1;
    *downsampled = !up && (ow + 1 < b->width || oh + 1 < b->height);
    float st_stops = post_sharpness();
    bool fsr = up && g_settings.upscaler == UPSCALE_FSR1 && g_settings.fsr1_mode != FSR1_OFF;
    bool sharpen = st_stops >= 0.0f && (fsr || *downsampled || g_settings.sharpness != SHARP_DEFAULT);
    bool prepass = post_prepass_enabled();
    if (!smaa && !fsr && !sharpen) {
        if (prepass) post_barrier_img(cb, b);
        return v;
    }
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    if (!prepass) vk_frame_suspend();
    TexBackend *src_tex = b;
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", src_tex, in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", edges, wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", weights, bi, 2, out, m, false);
        v = post_view(out);
        src_tex = out;
    }
    if (fsr) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", src_tex, ei, 1, e, pe, false);
        v = post_view(e);
        src_tex = e;
    }
    if (sharpen) {
        uint32_t sw = fsr ? ow : b->width, sh = fsr ? oh : b->height;
        TexBackend *r = post_image(4, sw, sh);
        float pr[8] = {exp2f(-st_stops), 0, 0, 0, (float)sw, (float)sh};
        VkImageView ri_[3] = {v};
        post_pass(cb, "rcas.frag", src_tex, ri_, 1, r, pr, false);
        v = post_view(r);
        src_tex = r;
    }
    post_barrier_img(cb, src_tex);
    if (!prepass) vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1, psh = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs || (int)sharpen != psh)
            LOG("[post] %ux%u%s%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : "",
                sharpen ? " rcas" : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr; psh = (int)sharpen;
    }
    return v;
}

// Prepares the source view (SMAA / FSR 1) BEFORE the swapchain render pass opens.
VkImageView vk_present_prepare(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh,
                               float pv[8], bool *downsampled) {
    (void)vx; (void)vy;
    *downsampled = false;
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return VK_NULL_HANDLE;
    double ow = pv[6] > 0 ? vw / pv[6] : vw, oh = pv[7] > 0 ? vh / pv[7] : vh;
    return post_process(cb, b, ow, oh, downsampled);
}

// Inside the window image's rendering (device.c vk_frame_start_render): blits `src` into (vx, vy, vw, vh).
void vk_present_blit(VkCommandBuffer cb, TexBackend *b, VkImageView src, float vx, float vy, float vw, float vh,
                     float pv[8], bool downsampled) {
    if (!b || !b->image || !src || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    double x = vx, y = vy, w_fit = vw, h_fit = vh;
    bool nearest = !downsampled && output_integer_viewport(b->width, b->height, pv + 4, &x, &y, &w_fit, &h_fit);
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(!nearest), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {(float)x, (float)y, (float)w_fit, (float)h_fit, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    float pvf[12];
    memcpy(pvf, pv, 32);
    settings_color_params(&pvf[8]);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pvf);
    if (g_gpuprof_frame) gp_mark(cb, "present blit %ux%u", g_vk.sc_extent.width, g_vk.sc_extent.height);
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// (frame capture) A depth / stencil target as two PNGs: <prefix>_d.png, the depth stretched over the range it holds
// (white = largest), and <prefix>_s.png, each stencil value its own grey (value * 37 mod 256; 0 black).
void renderer_save_depth_tex(TexBackend *b, const char *prefix) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    uint32_t w = b->width, h = b->height;
    bool f32 = b->format == VK_FORMAT_D32_SFLOAT || b->format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    bool d16 = b->format == VK_FORMAT_D16_UNORM;
    bool has_s = (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t dbytes = (uint64_t)w * h * (d16 ? 2 : 4);
    // (one readback buffer: depth at 0, stencil after it)
    VkSpan dout = vk_readback(dbytes + (has_s ? (uint64_t)w * h : 0)), sout = dout;
    sout.off = dout.off + dbytes;
    sout.ptr = (uint8_t *)dout.ptr + dbytes;
    VkBufferImageCopy c = {.bufferOffset = dout.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, dout.buf, 1, &c);
    if (has_s) {
        VkBufferImageCopy cs = {.bufferOffset = sout.off, .imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, sout.buf, 1, &cs);
    }
    renderer_flush();
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return;
    double lo = 1e30, hi = -1e30;
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        double v = f32 ? ((const float *)dout.ptr)[i] : d16 ? ((const uint16_t *)dout.ptr)[i] / 65535.0
                                                            : (((const uint32_t *)dout.ptr)[i] & 0xFFFFFF) / 16777215.0;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
        double v = f32 ? ((const float *)dout.ptr)[i] : d16 ? ((const uint16_t *)dout.ptr)[i] / 65535.0
                                                            : (((const uint32_t *)dout.ptr)[i] & 0xFFFFFF) / 16777215.0;
        uint8_t g = hi > lo ? (uint8_t)((v - lo) / (hi - lo) * 255.0 + 0.5) : 0;
        px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = g;
        px[i * 4 + 3] = 255;
    }
    char path[300];
    snprintf(path, sizeof path, "%s_d.png", prefix);
    vk_save_png(path, px, w, h);
    LOG("[capture] %s: depth %.9g .. %.9g\n", path, lo, hi);
    if (has_s) {
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) {
            uint8_t g = (uint8_t)(((const uint8_t *)sout.ptr)[i] * 37u);
            px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = g;
        }
        snprintf(path, sizeof path, "%s_s.png", prefix);
        vk_save_png(path, px, w, h);
    }
    free(px);
}

void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[12] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0,
                    crop[0], crop[1], crop[2], crop[3], 1.0f, 1.0f, 1.0f, 0.0f};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pv);
    if (g_gpuprof_frame) gp_mark(cb, "present blit %ux%u", g_vk.sc_extent.width, g_vk.sc_extent.height);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
static void exec_list(uint64_t handle, int depth) {
    if (depth == 0) {
        st.copy_row_stride = 0;
        st.copy_image_stride = 0;
        st.tex_bind_gen++;
        st.ws_ubo_gen++;
    }
    uint64_t p = handle;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: bind_program((NvnProgram *)(uintptr_t)r->x[0], (uint32_t)r->x[1]); break;
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); st.dirty |= ST_PIPE; break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); st.dirty |= ST_PIPE; break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); st.dirty |= ST_PIPE; break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); st.dirty |= ST_PIPE; break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); st.dirty |= ST_PIPE; break;
        case CMD_BIND_VERTEX_ATTRIB:
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            st.dirty |= ST_PROG | ST_VI;
            break;
        case CMD_BIND_VERTEX_STREAM:
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            st.dirty |= ST_VI;
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            if (r->x[0] == 0) st.ws_ubo_gen++;
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            if (r->x[0] < 6) st.sbuf_gen[r->x[0]]++;
            break;
        case CMD_BIND_TEXTURES_DEFERRED:
            x = (r->x[3] && r->x[2] <= 32 && guest_mem_validate_range(r->x[3], r->x[2] * 8, 8, GMEM_PERM_R) == GMEM_OK)
                    ? (void *)(uintptr_t)r->x[3] : NULL;
            // fall through: deferred arrays are read at submit, not at record
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                if (x) memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
                else st.tex[r->x[0]][r->x[1] + i] = 0;
            st.tex_bind_gen++;
            break;
        case CMD_BIND_SEPARATE_TEXTURES_DEFERRED:
            x = (r->x[3] && r->x[2] <= 128 && guest_mem_validate_range(r->x[3], r->x[2] * 8, 8, GMEM_PERM_R) == GMEM_OK)
                    ? (void *)(uintptr_t)r->x[3] : NULL;
            // fall through
        case CMD_BIND_SEPARATE_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 128 && r->x[0] < 6; i++)
                if (x) memcpy(&st.separate_tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
                else st.separate_tex[r->x[0]][r->x[1] + i] = 0;
            st.tex_bind_gen++;
            break;
        case CMD_BIND_SEPARATE_SAMPLERS_DEFERRED:
            x = (r->x[3] && r->x[2] <= 32 && guest_mem_validate_range(r->x[3], r->x[2] * 8, 8, GMEM_PERM_R) == GMEM_OK)
                    ? (void *)(uintptr_t)r->x[3] : NULL;
            // fall through
        case CMD_BIND_SEPARATE_SAMPLERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                if (x) memcpy(&st.separate_sampler[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
                else st.separate_sampler[r->x[0]][r->x[1] + i] = 0;
            st.tex_bind_gen++;
            break;
        case CMD_BIND_IMAGES_DEFERRED:
            x = (r->x[3] && r->x[2] <= 8 && guest_mem_validate_range(r->x[3], r->x[2] * 8, 8, GMEM_PERM_R) == GMEM_OK)
                    ? (void *)(uintptr_t)r->x[3] : NULL;
            // fall through
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                if (x) memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
                else st.img[r->x[0]][r->x[1] + i] = 0;
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; st.tex_bind_gen++; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState next_rt;
            memset(&next_rt, 0, sizeof next_rt);
            next_rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < next_rt.ncolor; i++) {
                next_rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                if (rt->has_view[i]) {
                    next_rt.cview[i] = rt->views[i];
                    next_rt.has_cview[i] = 1;
                }
            }
            next_rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            if (rt->has_dview) {
                next_rt.dview = rt->dview;
                next_rt.has_dview = 1;
            }
            static int always = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&st.rt, &next_rt, sizeof next_rt)) {
                flush_pending_clears();
                sync_rt_ui_depth(&next_rt);
                st.rt = next_rt;
                st.rt_dirty = true;
                st.dirty |= ST_PROG | ST_PIPE;
                st.tex_bind_gen++;
            }
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (getenv("LARECOMP_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index >= 0 && index < st.rt.ncolor && st.rt.color[index]) {
                NvnTexture *ct = st.rt.color[index];
                bool full_sc = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 &&
                               (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)ct->width &&
                               (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)ct->height;
                if ((!in_pass || st.rt_dirty) && ((uint32_t)r->x[2] & 0xF) == 0xF && full_sc &&
                    (int)r->x[5] == 0 && !rt_kind(ct->format)) {
                    st.clear_color_mask |= 1u << index;
                    memcpy(st.clear_color_val[index], x, 16);
                    st.rt_dirty = true;
                } else {
                    clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
                }
            }
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            flush_pending_clears();
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            st.dirty |= ST_PROG | ST_PIPE;
            st.tex_bind_gen++;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth) {
                sync_rt_ui_depth(&st.rt);
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                if (naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                    VkImageAspectFlags full = 0;
                    if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                    if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                    if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                    if (ct_on())
                        LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                            (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                            st.rt.dview.setmask, st.rt.ncolor);
                    alias_before_write(d, full, "clear");
                }
                bool has_stencil = renderer_format_has_stencil(d->format);
                bool clr_d = r->x[0] != 0;
                bool clr_s = has_stencil && r->x[2] != 0;
                if ((!in_pass || st.rt_dirty) && whole && (!clr_s || (r->x[2] & 0xFF) == 0xFF)) {
                    if (clr_d) { st.clear_depth = true; st.clear_depth_val = r->f[0]; }
                    if (clr_s) { st.clear_stencil = true; st.clear_stencil_val = (uint32_t)r->x[1]; }
                    st.rt_dirty = true;
                } else {
                    clear(-1, 0, NULL, 0, clr_d, r->f[0], clr_s, (uint32_t)r->x[1], (uint32_t)r->x[2]);
                }
            }
            break;
        case CMD_DISPATCH: flush_pending_clears(); dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); g_need_full_barrier = true; break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            if (r->x[3] && guest_mem_validate_range(r->x[0] + r->x[2], r->x[3], 1, GMEM_PERM_RW) == GMEM_OK) {
                vk_sync_gpu_buf_writes(r->x[0] + r->x[2], r->x[3]);
                memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
                guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
                st.ws_ubo_gen++;
            }
            break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            if (r->x[1] || r->x[4]) nvn_sync_set_seq_token(r->x[1], r->x[4], r->x[5], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out || guest_mem_validate_range(r->x[1], 16, 8, GMEM_PERM_RW) != GMEM_OK) break;
            out[0] = 0;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { flush_pending_clears(); const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); g_need_full_barrier = true; break; }
        case CMD_DOWNSAMPLE: { flush_pending_clears(); const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); g_need_full_barrier = true; break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: flush_pending_clears(); copy_buffer_to_texture(r->x[0], x); g_need_full_barrier = true; break;
        case CMD_COPY_TEXTURE_TO_BUFFER: flush_pending_clears(); copy_texture_to_buffer(x, r->x[3]); g_need_full_barrier = true; break;
        case CMD_CLEAR_BUFFER: {  // (buffer address, size, 32-bit value): as the copies, on the CPU once the GPU is idle
            static int nlog;
            if (nlog++ < 8) LOG("[nvn] ClearBuffer %llx size %llu value %#x\n", (unsigned long long)r->x[0], (unsigned long long)r->x[1], (uint32_t)r->x[2]);
            if (!r->x[0] || !r->x[1] || r->x[1] > (256ull << 20) ||
                guest_mem_validate_range(r->x[0], r->x[1], 4, GMEM_PERM_RW) != GMEM_OK)
                break;
            wait_why = "clear buffer";
            renderer_flush();
            uint32_t *d = (uint32_t *)(uintptr_t)r->x[0], v = (uint32_t)r->x[2];
            for (uint64_t i = 0; i < r->x[1] / 4; i++) d[i] = v;
            break;
        }
        case CMD_COPY_BUFFER_TO_BUFFER:
            if (r->x[2] &&
                guest_mem_validate_range(r->x[1], r->x[2], 1, GMEM_PERM_RW) == GMEM_OK &&
                guest_mem_validate_range(r->x[0], r->x[2], 1, GMEM_PERM_R) == GMEM_OK) {
                cmd_copy_buffer_to_buffer(r->x[0], r->x[1], r->x[2]);
            }
            break;
        default: break;
        }
        p += r->size;
    }
}

static void backend_execute_acquired(const void *commands, uint64_t handle) {
    vk_backend_lock();
    PROF_T0();
    exec_list((uintptr_t)commands, 0);
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else if (!vk_batch_submits_on()) renderer_submit_now();
    else if (!in_pass && (sub()->npools >= 12 || cq[cur_sub].n >= CQ_MAX - 4)) renderer_submit_now();
    else guest_copy_flush();  // batched lists: CPU may mutate guest UBOs between submissions
    nvn_command_release(handle);
    vk_backend_unlock();
}

void backend_execute(uint64_t handle) {
    const void *commands = nvn_command_acquire(handle, NULL);
    if (!commands) {
        static int nlog;
        if (nlog++ < 16) LOG("[nvn-diag] skipped expired command handle %llx at queue submit\n", (unsigned long long)handle);
        return;
    }
    if (vk_async_submit_on() && !vk_in_worker) {
        VkWorkItem item = {VK_WORK_EXEC, handle, commands, 0, 0};
        vk_work_push(&item);
        return;
    }
    backend_execute_acquired(commands, handle);
}
