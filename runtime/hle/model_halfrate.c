// The unit info window's character portraits at 30 FPS when the game runs at 60, as on the Switch, unless
// Game > Extras > "Smooth Portraits" is on (then at 60).
//
// With the cursor on a unit, the info window's character image (App.UnitInfoCharaImageMaskOffset turns on a
// URP CustomOffscreenCamera) is rendered by a camera of its own - lights, culling and full post-processing, ~22 render
// passes - into a texture, every frame. On the Switch that is 30 times a second; at 60 FPS it costs ~2 W more on the
// Deck's APU (2026-12-02: 8.1 -> 10.0 W, GPU 55 -> 67 %, 35 -> 57 passes per frame). This renders it every other
// frame at 60 FPS (measured: 9.9 -> 9.1 W, GPU 73 -> 65 %): the texture keeps the last image in between, the rest
// of the game stays at 60.
//
// How: CustomOffscreenCamera.CustomBeginFrameRendering(context, cameras) - a RenderPipelineManager.beginFrameRendering
// handler (a delegate: an indirect call, so hle_override) - renders its camera with
// UniversalRenderPipeline.RenderSingleCamera. On a skipped frame the handler is not run. Each offscreen camera is
// rendered on the first frame it is seen (a new image is never late) and then every second frame. Frames are counted
// by UniversalRenderPipeline.Render (reached through the RenderPipeline vtable), which raises beginFrameRendering.
//
// A/B: ENGAGE_MODEL_HALFRATE=0 renders it every frame whatever the setting. ENGAGE_MODEL_HALFRATE_LOG=1 logs each
// offscreen camera seen (name, texture size) and the first skips.
#include <stdlib.h>
#include <string.h>

#include "../engage_timing.h"
#include "../hle.h"
#include "../settings.h"

#define URP_RENDER 0x7002ca64a0ull           // UniversalRenderPipeline::Render(renderContext, cameras)
#define OFFSCREEN_BEGIN_FRAME 0x7002a4d570ull  // CustomOffscreenCamera::CustomBeginFrameRendering(context, cameras)
#define OBJECT_GET_NAME 0x70032e8e90ull      // UnityEngine.Object::get_name()
#define CAMERA_GET_TARGET 0x7002c3b430ull    // UnityEngine.Camera::get_targetTexture()
#define TEXTURE_GET_WIDTH 0x70037894f0ull
#define TEXTURE_GET_HEIGHT 0x7003789580ull

#define MAX_SEEN 16

typedef struct {
    uint64_t self, native;  // the CustomOffscreenCamera and its native object (UnityEngine.Object.m_CachedPtr, +0x10)
    uint64_t last_frame;    // last frame it rendered
} Offscreen;

static Offscreen seen[MAX_SEEN];
static int nseen, next_slot;
static uint64_t frame;  // (game thread only: Render and its handlers run there)
static int on_env = -1, log_on = -1;

static bool env_flag(const char *name, int *cache, int def) {
    if (*cache < 0) { const char *e = getenv(name); *cache = e ? atoi(e) != 0 : def; }
    return *cache;
}

static void call_original(Cpu *c, uint64_t addr) {  // the recompiled function itself (guest_call would come back here)
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    dispatch_lookup(addr)(c);
    c->x[30] = lr;
}

static uint64_t call1(Cpu *c, uint64_t fn, uint64_t arg) {
    Cpu t = *c;
    t.x[0] = arg, t.x[1] = 0;
    guest_call(&t, fn);
    return t.x[0];
}

static void log_camera(Cpu *c, uint64_t self) {
    uint64_t cam = *(const uint64_t *)(uintptr_t)(self + 0x20);  // (the handler's own: [this+0x20], the camera)
    char name[96] = "";
    int w = 0, h = 0;
    if (cam) {
        uint64_t s = call1(c, OBJECT_GET_NAME, cam);
        if (s) {
            int32_t n = *(const int32_t *)(uintptr_t)(s + 0x10);
            const uint16_t *u = (const uint16_t *)(uintptr_t)(s + 0x14);
            int i = 0;
            for (; i < n && i < (int)sizeof name - 1; i++) name[i] = u[i] < 128 ? (char)u[i] : '?';
            name[i] = 0;
        }
        uint64_t rt = call1(c, CAMERA_GET_TARGET, cam);
        if (rt) w = (int)call1(c, TEXTURE_GET_WIDTH, rt), h = (int)call1(c, TEXTURE_GET_HEIGHT, rt);
    }
    LOG("[model-halfrate] frame %llu offscreen camera \"%s\" texture %dx%d\n", (unsigned long long)frame, name, w, h);
}

static void urp_render(Cpu *c) {
    frame++;
    call_original(c, URP_RENDER);
}

static void offscreen_begin_frame(Cpu *c) {
    uint64_t self = c->x[0];
    bool active = env_flag("ENGAGE_MODEL_HALFRATE", &on_env, 1) && !g_settings.smooth_portraits && engage_timing_fps() == 60;
    if (!self) { call_original(c, OFFSCREEN_BEGIN_FRAME); return; }
    uint64_t native = *(const uint64_t *)(uintptr_t)(self + 0x10);
    Offscreen *o = NULL;
    for (int i = 0; i < nseen && !o; i++)
        if (seen[i].self == self && seen[i].native == native) o = &seen[i];
    if (!o) {
        o = nseen < MAX_SEEN ? &seen[nseen++] : &seen[next_slot++ % MAX_SEEN];
        *o = (Offscreen){.self = self, .native = native};
        if (env_flag("ENGAGE_MODEL_HALFRATE_LOG", &log_on, 0)) log_camera(c, self);
    }
    if (active && o->last_frame == frame - 1) {  // rendered last frame: skip this one
        static int nlog;
        if (log_on > 0 && nlog < 10) { nlog++; LOG("[model-halfrate] frame %llu skipped\n", (unsigned long long)frame); }
        return;
    }
    o->last_frame = frame;
    call_original(c, OFFSCREEN_BEGIN_FRAME);
}

__attribute__((constructor)) static void model_halfrate_register(void) {
    hle_override(URP_RENDER, urp_render, "UniversalRenderPipeline.Render");
    hle_override(OFFSCREEN_BEGIN_FRAME, offscreen_begin_frame, "CustomOffscreenCamera.CustomBeginFrameRendering");
}
