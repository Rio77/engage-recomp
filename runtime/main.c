#include "gamebuild.h"
// LAS Recomp entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "gamelib.h"
#include "modlib.h"
#include "paths.h"
#include "cloud_save.h"
#include "settings.h"
#include "hle.h"
#include "kernel.h"
#include "rando.h"
#include "nvn/vulkan/prepare_shaders.h"

const char *g_romfs_dir;

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

static void rtld_init_sdk(Cpu *c) {
    module_init(c, &g_modules[1]);
}

// As rtld, in the reverse of the load order (main, subsdk0, subsdk9 = Cobalt's: runtime/hle/cobalt.c, sdk).
static void rtld_init_main(Cpu *c) {
    for (int i = g_nmodules - 1; i >= 3; i--) module_init(c, &g_modules[i]);
    module_init(c, &g_modules[2]);
    module_init(c, &g_modules[0]);
}

static void rtld_fini_main(Cpu *c) {
    int order[MAX_MODULES] = {0, 2}, n = 2;
    for (int i = 3; i < g_nmodules; i++) order[n++] = i;
    for (int i = 0; i < n; i++) {
        const Module *m = &g_modules[order[i]];
        if (m->fini) {
            guest_call(c, m->fini);
        } else {
            const uint64_t *array = (const uint64_t *)(uintptr_t)m->fini_array;
            for (size_t n = m->fini_array_sz / sizeof *array; n > 0; n--)
                if (array[n - 1]) guest_call(c, array[n - 1]);
        }
    }
}

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
__attribute__((constructor(101))) static void reserve_guest_space(void) {
    if (plat_reserve_guest(GUEST_LO, GUEST_HI)) return;
    const char *tries = getenv("LARECOMP_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_LO, GUEST_HI);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("LARECOMP_REEXEC", buf, 1);
    plat_exec(NULL);
    perror("re-exec");
    exit(1);
}

// ------------------------------------------------------------------ boot / in-place reboot
// Switching seeds (or vanilla) and going back to the start screen reboot the game inside this process: the window,
// GPU device, settings and shader caches stay. rt_request_reboot (menu, any thread) makes ui_run return on the
// main thread, which then: stops every guest thread (kernel_stop_threads: each unwinds at its next svc / HLE call /
// wait), resets the renderer (textures, address-keyed caches) and all per-boot host state (RT_ON_RESET hooks:
// services, HLE features, seed data, audio), empties the kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
void rt_request_reboot(int kind) {
    LOG("[reboot] requested (%s)\n",
        kind == RT_REBOOT_TITLE ? "start screen" : kind == RT_REBOOT_REBUILD ? "close and rebuild" : "boot");
    g_reboot = kind;
}
int rt_reboot_requested(void) { return g_reboot; }

// LARECOMP_REBOOT_AT=<frame>:<seed | vanilla | title>[,...] (test): at that presented frame, switch to the seed /
// vanilla in place, or go back to the start screen (with LARECOMP_LAUNCHER_AUTOPLAY it plays the saved choice).
// Frames count on across reboots. Called by the presenter every frame.
void reboot_test_frame(uint64_t frame) {
    static const char *next;
    static int init;
    if (!init) { init = 1; next = getenv("LARECOMP_REBOOT_AT"); }
    long at;
    char what[128];
    if (!next || !*next || sscanf(next, "%ld:%127[^,]", &at, what) != 2 || (long)frame < at) return;
    next = strchr(next, ',');
    if (next) next++;
    if (!strcmp(what, "title")) { rt_request_reboot(RT_REBOOT_TITLE); return; }
    // (a test run: the next boot's seed without saving it - larecomp.ini is the player's choice)
    strlcpy(g_settings.rando_seed, strcmp(what, "vanilla") ? what : "", sizeof g_settings.rando_seed);
    unsetenv("LARECOMP_RANDO_SEED");
    rt_request_reboot(RT_REBOOT_GAME);
}

#ifdef __APPLE__
extern const ResetFn __start_resets[] __asm__("section$start$__DATA$__rt_reset");
extern const ResetFn __stop_resets[] __asm__("section$end$__DATA$__rt_reset");
#elif defined(__linux__)
extern const ResetFn __start_resets[], __stop_resets[];  // (ELF: defined by the linker)
#else
// PE/COFF: .rst$a < .rst$m (entries, hle.h) < .rst$z (the linker sorts by the text after '$')
__attribute__((section(".rst$a"), used)) static const ResetFn __start_resets[1];
__attribute__((section(".rst$z"), used)) static const ResetFn __stop_resets[1];
#endif

void backend_reset(void);             // renderer: GPU idle, game textures and address-keyed caches dropped
void backend_guest_memory_reset(void);  // renderer: guest memory was replaced (re-wrap the heap)
void backend_clear_window(void);      // a black frame while the game is down

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_QUIT) {
            LOG("window closed\n");
            extern void audio_mute_for_exit(void);
            audio_mute_for_exit();
            cloud_save_shutdown();
            exit(0);
        }
}

static void teardown(void) {
    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(reboot_idle);
    backend_reset();        // drain async Vulkan worker & wait GPU idle before touching swapchain or menu/RT_ON_RESET
    backend_clear_window();
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    kernel_reset();
#ifdef __linux__
    { extern void backend_guest_memory_release(void); backend_guest_memory_release(); }
#endif
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
    backend_guest_memory_reset();
    g_nmodules = 0;
    g_reboot = RT_REBOOT_NONE;
    LOG("[reboot] game torn down in %llums (%d reset hooks)\n", (unsigned long long)((plat_now_ns() - t0) / 1000000), n);
}

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

    char why[512];
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    loader_load(exefs);
    { extern void settings_load(void); settings_load(); }
    kernel_init();
    dispatch_init();
    { extern void engage_ro_boot(void); engage_ro_boot(); }

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
        }
        fclose(f);
    }
    LOG("main thread: prio %d, stack 0x%x\n", prio, stack_size);

    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_S2_");
    if (!start) FATAL("nn::init::Start not found\n");
    uint64_t init_fn = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t game_init = hle_register("<rtld_init_main>", rtld_init_main);
    uint64_t game_fini = hle_register("<rtld_fini_main>", rtld_fini_main);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    kernel_run_main(t, t->handle, 0, init_fn, game_init, game_fini);
}

static void resolve_cli_path(const char *arg, char *out, size_t cap) {
    if (!arg || !*arg) { out[0] = 0; return; }
#ifndef _WIN32
    if (arg[0] == '/') { snprintf(out, cap, "%s", arg); return; }
    char cwd[1024];
    if (getcwd(cwd, sizeof cwd)) { snprintf(out, cap, "%s/%s", cwd, arg); return; }
#endif
    snprintf(out, cap, "%s", arg);
}

int main(int argc, char **argv) {
#ifndef TRANSLATOR_ID
#define TRANSLATOR_ID "dev"
#endif
    if (argc == 2 && !strcmp(argv[1], "--print-translator-id")) {
        puts(TRANSLATOR_ID);
        return 0;
    }
#ifdef _WIN32
    if (argc == 3 && !strcmp(argv[1], "--check-libraries")) {
        char why[1024];
        if (!gamelib_load(argv[2], why, sizeof why)) {
            fprintf(stderr, "%s\n", why);
            return 1;
        }
        if (!modlib_load()) {
            fprintf(stderr, "Could not load the companion mods library\n");
            return 1;
        }
        puts("Game and mods libraries loaded");
        return 0;
    }
#endif
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--prepare-shaders") || !strcmp(argv[i], "--build-game")) {
            setenv("LARECOMP_STDIO", "1", 1);
            break;
        }
    }
    plat_init();
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    const char *root = "extracted";  // (in the data root)
    bool build_only = false;
    bool prepare_only = false;
    bool skip_launcher = true;  // Diagnostic runtime has no FE3H launcher.
    static char arg_root[1024], seed_abs[1024], prog_abs[1024], data_root_abs[1024];
    PrepareOpts prep = {0};
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--build-game")) build_only = true;
        else if (!strcmp(argv[i], "--play")) skip_launcher = true;
        else if (!strcmp(argv[i], "--prepare-shaders") && i + 1 < argc) {
            prepare_only = true;
            resolve_cli_path(argv[++i], seed_abs, sizeof seed_abs);
            prep.seed_path = seed_abs;
        } else if (!strcmp(argv[i], "--progress-file") && i + 1 < argc) {
            resolve_cli_path(argv[++i], prog_abs, sizeof prog_abs);
            prep.progress_path = prog_abs;
        } else if (!strcmp(argv[i], "--data-root") && i + 1 < argc) {
            resolve_cli_path(argv[++i], data_root_abs, sizeof data_root_abs);
            setenv("LARECOMP_DATA_ROOT", data_root_abs, 1);
        } else if (!strcmp(argv[i], "--jobs") && i + 1 < argc) {
            prep.jobs = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--no-pipelines")) {
            prep.no_pipelines = true;
        } else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) root = argv[i];  // (relative to where we started)
        else if (argv[i][0] != '-') root = arg_root;
    }
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    if (getenv("LARECOMP_LAUNCHER_SHOT")) {
        cloud_save_boot();
        extern void launcher_run(const char *root);
        launcher_run(root);
        return 0;
    }
    if (prepare_only) return vk_prepare_shaders(&prep);
    if (build_only) {
        GameBuildOpts opts = {.jobs = 4};
        char why[1024] = {0};
        bool ok = gamebuild_run(root, &opts, why, sizeof why);
        if (!ok) fprintf(stderr, "[gamebuild] failed: %s\n", why);
        return ok ? 0 : 1;
    }
    for (bool title = !skip_launcher;;) {
        if (title) {  // start screen (runtime/ui/launcher.mm): game files setup, seed choice, settings
            extern void launcher_run(const char *root);
            launcher_run(root);
        }
#ifdef __linux__
        if (getenv("FE3H_MANAGED_HEAP")) {
            extern void ui_window_init(void);
            extern void vk_guest_heap_prepare(void);
            ui_window_init();
            vk_guest_heap_prepare();
        }
#endif
        cloud_save_boot();
        boot(root);
        const char *cobalt_probe = getenv("ENGAGE_COBALT_PROBE");
        if (cobalt_probe && strcmp(cobalt_probe, "0") != 0 && strcmp(cobalt_probe, "window") != 0) {
            // Headless probe waits up to 20s for Cobalt to finish loading plugins and _exit(0).
            uint64_t deadline = plat_now_ns() + 20000000000ull;
            while (plat_now_ns() < deadline) plat_sleep_until_ns(plat_now_ns() + 50000000ull);
            extern void skyline_flush_needs(void);
            skyline_flush_needs();
            LOG("[cobalt] probe timed out waiting for plugin load\n");
            fflush(stderr);
            _exit(2);
        }
        if (getenv("ENGAGE_TRACE_HEADLESS")) {
            for (;;) plat_sleep_until_ns(plat_now_ns() + 1000000000ull);
        }
        int kind = ui_run();  // window and input on the main thread; returns when a reboot is requested
        teardown();
        if (kind == RT_REBOOT_REBUILD) {
            FILE *mf = fopen(".rebuild-requested", "wb");
            if (mf) fclose(mf);
            return 42;
        }
        title = false;  // Engage reboots into its own title, never the inherited FE3H importer.
    }
}
