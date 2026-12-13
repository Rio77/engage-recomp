// Skyline's API for Cobalt (runtime/hle/skyline.h): hooks as redirections in the dispatcher, sky_memcpy into code
// as compiled-in instruction variants, the main module's regions.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "../gamelib.h"
#include "../paths.h"
#include "../rt.h"
#include "cheatvm.h"
#include "skyline.h"

#define MAX_HOOKS 2048
#define MAX_INLINE_HOOKS 256
#define MAX_PATCH_WORDS 512
#define HASH_SIZE 8192  // (a power of two, well above MAX_HOOKS: short probes)

static SkylineHook hooks[MAX_HOOKS];
static int nhooks;
static struct { uint64_t addr, callback; } inline_entries[MAX_INLINE_HOOKS];
static int ninline_hooks;
static struct { uint64_t off; uint32_t word; } recorded_patches[MAX_PATCH_WORDS];
static int nrecorded_patches;
static uint64_t *g_cov_hooks, *g_cov_inlines;
static int g_ncov_hooks, g_ncov_inlines;
static bool g_cov_loaded;
static bool g_plugins_loaded;  // set once Cobalt logs "Finished loading all plugins"
// open addressing, hook index + 1 (0: empty); by target, and by "original" trampoline
static int by_target[HASH_SIZE], by_trampoline[HASH_SIZE];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int missing;
static __thread uint64_t g_skip_hook_pc;

static bool hooks_enabled(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_PLUGIN_HOOKS"); on = !e || strcmp(e, "0") != 0; }
    return on != 0;
}

static bool in_main_text(uint64_t addr) {
    if (!g_nmodules) return false;
    const Module *m = &g_modules[0];
    return addr >= m->base + m->text_off && addr < m->base + m->text_off + m->text_size;
}

static void load_addr_list(const char *path, const char *fallback, uint64_t **out, int *nout) {
    FILE *f = (path && *path) ? fopen(path, "r") : NULL;
    if (!f && fallback) f = fopen(fallback, "r");
    if (!f) return;
    char line[256];
    int cap = 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (!strncmp(p, "indirect ", 9)) p += 9;
        unsigned long long off = 0;
        if (sscanf(p, "%llx", &off) != 1) continue;
        if (*nout == cap) {
            cap = cap ? cap * 2 : 128;
            uint64_t *n = realloc(*out, (size_t)cap * sizeof *n);
            if (!n) break;
            *out = n;
        }
        (*out)[(*nout)++] = MAIN_BASE + (uint64_t)off;
    }
    fclose(f);
}

static void ensure_covered_loaded(void) {
    if (g_cov_loaded) return;
    g_cov_loaded = true;
    char hf[1200] = "", inf[1200] = "";
    const char *gl = gamelib_path();
    if (gl && *gl) {
        snprintf(hf, sizeof hf, "%s.hooks", gl);
        snprintf(inf, sizeof inf, "%s.inline_hooks", gl);
    }
    load_addr_list(hf, "generated/main/hook_points.txt", &g_cov_hooks, &g_ncov_hooks);
    load_addr_list(inf, "generated/main/inline_hooks.txt", &g_cov_inlines, &g_ncov_inlines);
}

bool skyline_hook_covered(uint64_t addr) {
    if (!in_main_text(addr)) return true;  // SDK / HLE hooks go through PLT/rt_dispatch
    ensure_covered_loaded();
    for (int i = 0; i < g_ncov_hooks; i++)
        if (g_cov_hooks[i] == addr) return true;
    return false;
}

bool skyline_inline_covered(uint64_t addr) {
    if (!in_main_text(addr)) return true;
    ensure_covered_loaded();
    for (int i = 0; i < g_ncov_inlines; i++)
        if (g_cov_inlines[i] == addr) return true;
    return false;
}

int skyline_missing_hooks(void) {
    int n = skyline_hook_count(), miss = 0;
    for (int i = 0; i < n; i++)
        if (!skyline_hook_covered(hooks[i].target)) miss++;
    return miss;
}

int skyline_missing_inline_hooks(void) {
    int n = skyline_inline_hook_count(), miss = 0;
    for (int i = 0; i < n; i++)
        if (!skyline_inline_covered(inline_entries[i].addr)) miss++;
    return miss;
}

void skyline_flush_needs(void) {
    const char *root = rt_data_root();
    if (!root || !*root) return;
    char dir[1200], tmp[1280], dst[1260];
    snprintf(dir, sizeof dir, "%s/cache", root);
    mkdir(dir, 0755);
    snprintf(dst, sizeof dst, "%s/cobalt-needs.txt", dir);
    snprintf(tmp, sizeof tmp, "%s/cobalt-needs.txt.tmp", dir);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    pthread_mutex_lock(&lock);
    uint64_t base = g_nmodules ? g_modules[0].base : MAIN_BASE;
    for (int i = 0; i < nhooks; i++)
        if (in_main_text(hooks[i].target))
            fprintf(f, "hook %llx\n", (unsigned long long)(hooks[i].target - base));
    for (int i = 0; i < ninline_hooks; i++)
        if (in_main_text(inline_entries[i].addr))
            fprintf(f, "inline %llx\n", (unsigned long long)(inline_entries[i].addr - base));
    for (int i = 0; i < nrecorded_patches; i++)
        fprintf(f, "patch %llx %08x\n", (unsigned long long)recorded_patches[i].off, recorded_patches[i].word);
    pthread_mutex_unlock(&lock);
    fclose(f);
#ifdef _WIN32
    if (!MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) remove(tmp);
#else
    if (rename(tmp, dst) != 0) remove(tmp);
#endif
}

static void record_patch_word(uint64_t off, uint32_t word) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nrecorded_patches; i++) {
        if (recorded_patches[i].off == off && recorded_patches[i].word == word) {
            pthread_mutex_unlock(&lock);
            return;
        }
    }
    if (nrecorded_patches < MAX_PATCH_WORDS) {
        recorded_patches[nrecorded_patches].off = off;
        recorded_patches[nrecorded_patches].word = word;
        nrecorded_patches++;
    }
    pthread_mutex_unlock(&lock);
}

static unsigned slot(uint64_t a) { return (unsigned)(((a >> 2) * 0x9E3779B97F4A7C15ull) >> 51) & (HASH_SIZE - 1); }

static int find(const int *table, uint64_t key, bool by_orig) {
    for (unsigned s = slot(key);; s = (s + 1) & (HASH_SIZE - 1)) {
        int i = __atomic_load_n(&table[s], __ATOMIC_ACQUIRE);
        if (!i) return -1;
        const SkylineHook *h = &hooks[i - 1];
        if ((by_orig ? h->original : h->target) == key) return i - 1;
    }
}

static void insert(int *table, uint64_t key, int i) {
    unsigned s = slot(key);
    while (table[s]) s = (s + 1) & (HASH_SIZE - 1);
    __atomic_store_n(&table[s], i + 1, __ATOMIC_RELEASE);
}

// An "original" trampoline: runs what the hook's target ran before (the recompiled function, or the host one).
static void call_original(Cpu *c) {
    uint64_t target = skyline_trampoline_target(c->pc);
    HostFn f = target ? dispatch_original(target) : NULL;
    if (!f) FATAL("[skyline] no original for %llx (target %llx)\n", (unsigned long long)c->pc,
                  (unsigned long long)target);
    c->pc = target;
    uint64_t prev = g_skip_hook_pc;
    g_skip_hook_pc = target;
    f(c);
    if (g_skip_hook_pc == target) g_skip_hook_pc = prev;
}

uint64_t skyline_hook(uint64_t target, uint64_t replacement) {
    pthread_mutex_lock(&lock);
    int i = find(by_target, target, false);
    uint64_t original;
    if (i >= 0) {  // hooked again: the new replacement's original is the previous one
        original = hooks[i].replacement;
        __atomic_store_n(&hooks[i].replacement, replacement, __ATOMIC_RELEASE);
    } else if (nhooks == MAX_HOOKS) {
        pthread_mutex_unlock(&lock);
        LOG("[skyline] too many hooks: %llx not hooked\n", (unsigned long long)target);
        return target;
    } else {
        char name[64];
        snprintf(name, sizeof name, "<skyline original %llx>", (unsigned long long)target);
        original = hle_register(name, call_original);
        i = nhooks++;
        hooks[i] = (SkylineHook){target, replacement, original, 0};
        insert(by_target, target, i);
        insert(by_trampoline, original, i);
    }
    pthread_mutex_unlock(&lock);
    dispatch_forget(target);
    const char *s = loader_symbol_at(target, NULL);
    LOG("[skyline] hook %llx%s%s -> %llx (original %llx)\n", (unsigned long long)target, s ? " " : "", s ? s : "",
        (unsigned long long)replacement, (unsigned long long)original);
    if (g_plugins_loaded && in_main_text(target)) skyline_flush_needs();
    return original;
}

bool skyline_hooked(uint64_t pc) { return hooks_enabled() && find(by_target, pc, false) >= 0; }

uint64_t skyline_redirect(uint64_t pc) {
    if (!hooks_enabled()) return 0;
    int i = find(by_target, pc, false);
    if (i < 0) return 0;
    __atomic_fetch_add(&hooks[i].calls, 1, __ATOMIC_RELAXED);
    return __atomic_load_n(&hooks[i].replacement, __ATOMIC_ACQUIRE);
}

uint64_t skyline_enter(uint64_t pc) {
    if (__builtin_expect(g_skip_hook_pc == pc, 0)) {
        g_skip_hook_pc = 0;
        return 0;
    }
    if (__builtin_expect(skyline_hook_count() == 0, 0)) return 0;
    return skyline_redirect(pc);
}

void skyline_inline_hook(uint64_t addr, uint64_t callback) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < ninline_hooks; i++) {
        if (inline_entries[i].addr == addr) {
            __atomic_store_n(&inline_entries[i].callback, callback, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&lock);
            LOG("[skyline] inline hook %llx -> %llx (updated)\n", (unsigned long long)addr,
                (unsigned long long)callback);
            return;
        }
    }
    if (ninline_hooks < MAX_INLINE_HOOKS) {
        int i = ninline_hooks;
        inline_entries[i].addr = addr;
        inline_entries[i].callback = callback;
        __atomic_store_n(&ninline_hooks, i + 1, __ATOMIC_RELEASE);
    } else {
        LOG("[skyline] too many inline hooks: %llx not hooked\n", (unsigned long long)addr);
    }
    pthread_mutex_unlock(&lock);
    const char *s = loader_symbol_at(addr, NULL);
    LOG("[skyline] inline hook %llx%s%s -> %llx\n", (unsigned long long)addr, s ? " " : "", s ? s : "",
        (unsigned long long)callback);
    if (g_plugins_loaded && in_main_text(addr)) skyline_flush_needs();
}

int skyline_inline_hook_count(void) { return __atomic_load_n(&ninline_hooks, __ATOMIC_ACQUIRE); }

// Matches exlaunch's 0x26c0bc stub: spills x0..x29 to guest stack (InlineCtx), calls callback(ctx), reloads x0..x29,
// and preserves x30, sp, nzcv, and SIMD v0..v31 so the original instruction executes with the updated GPRs.
void skyline_inline_enter(Cpu *c, uint64_t addr) {
    if (__builtin_expect(!hooks_enabled(), 0)) return;
    int n = skyline_inline_hook_count();
    uint64_t cb = 0;
    for (int i = 0; i < n; i++) {
        if (inline_entries[i].addr == addr) {
            cb = __atomic_load_n(&inline_entries[i].callback, __ATOMIC_ACQUIRE);
            break;
        }
    }
    if (!cb) return;
    uint64_t saved_sp = c->sp, saved_lr = c->x[30], saved_nzcv = c->nzcv;
    __uint128_t saved_v[32];
    memcpy(saved_v, c->v, sizeof saved_v);
    uint64_t ctx = (saved_sp - 0x110) & ~15ull;
    memcpy((void *)(uintptr_t)ctx, c->x, 30 * sizeof(uint64_t));
    c->sp = ctx;
    c->x[0] = ctx;
    c->x[30] = 0;
    c->pc = cb;
    rt_dispatch(c);
    memcpy(c->x, (void *)(uintptr_t)ctx, 30 * sizeof(uint64_t));
    memcpy(c->v, saved_v, sizeof saved_v);
    c->x[30] = saved_lr;
    c->sp = saved_sp;
    c->nzcv = saved_nzcv;
}

uint64_t skyline_trampoline_target(uint64_t pc) {
    int i = find(by_trampoline, pc, true);
    return i < 0 ? 0 : hooks[i].target;
}

int skyline_hook_count(void) { return __atomic_load_n(&nhooks, __ATOMIC_ACQUIRE); }

bool skyline_hook_info(int i, SkylineHook *out) {
    if (i < 0 || i >= skyline_hook_count()) return false;
    *out = hooks[i];
    out->replacement = __atomic_load_n(&hooks[i].replacement, __ATOMIC_ACQUIRE);
    out->calls = __atomic_load_n(&hooks[i].calls, __ATOMIC_RELAXED);
    return true;
}

int skyline_patch(uint64_t dst, const void *src, uint64_t size) {
    const Module *m = &g_modules[0];
    uint64_t lo = m->base + m->text_off, hi = lo + m->text_size;
    uint64_t first = dst & ~3ull, end = (dst + size + 3) & ~3ull;
    uint32_t before[64];
    int nwords = 0;
    if (first < hi && end > lo && (end - first) / 4 <= 64)
        for (uint64_t a = first; a < end; a += 4) before[nwords++] = (a >= lo && a < hi) ? *(uint32_t *)a : 0;
    memcpy((void *)(uintptr_t)dst, src, size);
    int miss = 0;
    for (int k = 0; k < nwords; k++) {
        uint64_t a = first + 4ull * k;
        if (a < lo || a >= hi) continue;
        uint32_t w = *(uint32_t *)a;
        if (w == before[k]) continue;  // (unchanged)
        record_patch_word(a - m->base, w);
        if (cheatvm_compiled(a, w)) cheatvm_mod_word(a, w);
        else miss++;
    }
    if (first < hi && end > lo) {
        if ((end - first) / 4 > 64) {
            LOG("[skyline] sky_memcpy %llx size %llu into code: too big, not applied\n", (unsigned long long)dst,
                (unsigned long long)size);
        } else {
            LOG("[skyline] sky_memcpy main+%llx (%llu bytes)%s\n", (unsigned long long)(dst - m->base),
                (unsigned long long)size, miss ? ": not compiled in (needs a rebuild)" : "");
        }
    }
    __atomic_fetch_add(&missing, miss, __ATOMIC_RELAXED);
    return miss;
}

int skyline_missing_words(void) { return __atomic_load_n(&missing, __ATOMIC_RELAXED); }

uint64_t skyline_region(uint32_t region) {
    const Module *m = &g_modules[0];
    switch (region) {
    case 0: return m->base + m->text_off;
    case 1: return m->base + m->ro_off;
    case 2: return m->base + m->data_off;
    case 3: {  // bss: MOD0's bss start
        uint64_t mod0 = m->base + *(uint32_t *)(uintptr_t)(m->base + 4);
        return mod0 + *(int32_t *)(uintptr_t)(mod0 + 8);
    }
    case 4: return HEAP_BASE;
    }
    return 0;
}

void skyline_reset(void) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nhooks; i++) dispatch_forget(hooks[i].target);
    memset(by_target, 0, sizeof by_target);
    memset(by_trampoline, 0, sizeof by_trampoline);
    memset(inline_entries, 0, sizeof inline_entries);
    memset(recorded_patches, 0, sizeof recorded_patches);
    nhooks = 0;
    ninline_hooks = 0;
    nrecorded_patches = 0;
    missing = 0;
    g_plugins_loaded = false;
    pthread_mutex_unlock(&lock);
}

// ---- the functions of Cobalt's module the generator compiles as calls here (tools/cobalt_hle.txt)
void hle_A64HookFunction(Cpu *c) {  // (const void *symbol, const void *replace, void **result)
    uint64_t original = skyline_hook(c->x[0], c->x[1]);
    if (c->x[2]) *(uint64_t *)(uintptr_t)c->x[2] = original;
}

// exlaunch's internal HookFunc(target, replacement, bool do_trampoline) -> original trampoline in x0:
// Cobalt's own Rust hooks call this directly instead of going through its A64HookFunction export.
void hle_exl_hook_func(Cpu *c) {
    uint64_t original = skyline_hook(c->x[0], c->x[1]);
    c->x[0] = (c->x[2] & 0xff) ? original : 0;
}

void hle_A64InlineHook(Cpu *c) {  // (const void *address, const void *callback)
    skyline_inline_hook(c->x[0], c->x[1]);
}

void hle_sky_memcpy(Cpu *c) {  // Result (void *dst, const void *src, size_t size)
    skyline_patch(c->x[0], (const void *)(uintptr_t)c->x[1], c->x[2]);
    c->x[0] = 0;
}

void hle_getRegionAddress(Cpu *c) {  // void *(Region)
    static int trace = -1, n;
    if (trace < 0) trace = getenv("ENGAGE_SKYLINE_TRACE") && strcmp(getenv("ENGAGE_SKYLINE_TRACE"), "0");
    uint32_t region = (uint32_t)c->x[0];
    c->x[0] = skyline_region(region);
    if (trace && n++ < 32) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)(g_modules[0].base + 0x40bc00);
        LOG("[skyline] getRegionAddress(%u) = %llx (lr %llx; main+40bc00: %02x %02x %02x %02x %02x %02x %02x %02x)\n",
            region, (unsigned long long)c->x[0], (unsigned long long)c->x[30], p[0], p[1], p[2], p[3], p[4], p[5], p[6],
            p[7]);
    }
}

static bool cobalt_quiet_audio_log(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_COBALT_QUIET_AUDIO_LOG"); on = (e && atoi(e) == 0) ? 0 : 1; }
    return on != 0;
}

static bool cobalt_is_audio_spam(const char *p, int n) {
    if (!p || n <= 0) return false;
    return (n >= 11 && !memcmp(p, "[GameSound]", 11)) ||
           (n >= 12 && !memcmp(p, "[PersonVoice", 12)) ||
           (n >= 22 && !memcmp(p, "Getting Default voice:", 22)) ||
           (n >= 14 && !memcmp(p, "[SoundManager]", 14));
}

static bool cobalt_plugins_ready(const char *message, int length) {
    static const char marker[] = "Finished loading all plugins";
    const int marker_length = sizeof marker - 1;
    for (int i = 0; i <= length - marker_length; ++i) {
        if (!memcmp(message + i, marker, marker_length)) return true;
    }
    return false;
}

void hle_skyline_tcp_send_raw(Cpu *c) {  // (const void *data, u64 size): Cobalt's println!
    int n = (int)(c->x[1] > 4096 ? 4096 : c->x[1]);
    const char *p = (const char *)(uintptr_t)c->x[0];
    if (!cobalt_quiet_audio_log() || !cobalt_is_audio_spam(p, n))
        LOG("[cobalt] %.*s%s", n, p, (n && p[n - 1] == '\n') ? "" : "\n");
    if (p && cobalt_plugins_ready(p, n)) {
        g_plugins_loaded = true;
        skyline_flush_needs();
        const char *probe = getenv("ENGAGE_COBALT_PROBE");
        if (probe && strcmp(probe, "0") != 0) {
            LOG("[cobalt] probe complete: %d hooks, %d inline hooks, %d patches\n",
                skyline_hook_count(), skyline_inline_hook_count(), nrecorded_patches);
            fflush(stderr);
            _exit(0);
        }
    }
}
