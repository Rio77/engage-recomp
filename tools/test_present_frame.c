// The render side's frame number follows the presentation queue: while the worker still executes frame N, the guest
// having queued N's present must not turn it into N+1 (per-frame state, e.g. "cleared this frame", would restart mid-frame).
// SPDX-License-Identifier: MIT
#include "../runtime/nvn/vulkan/device.c"

Settings g_settings;
static bool queue_takes = true;
static int queued, executed;
static uint64_t queued_frame;
bool vk_async_enqueue_present(NvnTexture *t, const int crop[4], uint32_t w, uint32_t h, uint64_t frame, bool menu) {
    (void)t; (void)crop; (void)w; (void)h; (void)menu;
    if (!queue_takes) return false;
    queued++; queued_frame = frame;
    return true;
}
static TexBackend backing;
TexBackend *vk_tex(NvnTexture *t, bool render) { (void)t; (void)render; executed++; return &backing; }
void vk_async_drain(void) {}
void vk_backend_lock(void) {}
void vk_backend_unlock(void) {}
void vk_end_pass(void) {}
void renderer_submit_now(void) {}
void vk_prof_frame(uint64_t f, uint64_t ns) { (void)f; (void)ns; }
void vk_frametime_note_present(uint64_t f, uint64_t ns) { (void)f; (void)ns; }
const char *game_level_name(void) { return ""; }
const char *renderer_stats(void) { return ""; }
volatile int g_debug_frame_request;
bool g_debug_frame, g_gpuprof_frame;

void cheatvm_frame(void) {}
void fnprof_frame(uint64_t f) { (void)f; }
void input_frame(uint64_t f) { (void)f; }
void vk_pace_frame(void) {}
void vk_level_change_check(void) {}
void reboot_test_frame(uint64_t f) { (void)f; }
int menu_take_pending_reboot(void) { return 0; }
void rt_request_reboot(int k) { (void)k; }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main(void) {
    static NvnTexture tex;
    const char *off = getenv("ENGAGE_FRAME_AT_WORKER");
    if (off && !atoi(off)) {  // rollback switch: the old behaviour
        backend_present(&tex);
        CHECK(queued == 1 && vk_frame_counter() == 1);
        puts("present frame (switch off): ok");
        return 0;
    }
    backend_present(&tex);                       // queued, the worker is still busy with frame 0
    CHECK(queued == 1 && queued_frame == 0);
    CHECK(renderer_present_count() == 1);        // the guest side counts at once
    CHECK(vk_frame_counter() == 0);              // the render side does not
    vk_present_worker_exec(&tex, (int[4]){-1, -1, -1, -1}, 0, 0, 0, false);
    CHECK(executed == 1 && vk_frame_counter() == 1);
    queue_takes = false;                         // synchronous presents: both advance together
    backend_present(&tex);
    CHECK(renderer_present_count() == 2 && vk_frame_counter() == 2);
    puts("present frame: ok");
    return 0;
}
