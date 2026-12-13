// make test-skyline: runtime/hle/skyline.c (Skyline's API for Cobalt) over a fake main module: hooks and their
// "original" pointers (chained when a target is hooked twice), the dispatcher told to forget a hooked address,
// sky_memcpy into code (compiled-in instructions vs a rebuild) and data, getRegionAddress.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rt.h"
#include "hle/skyline.h"

// ---- the runtime around it
Module g_modules[MAX_MODULES];
int g_nmodules;
static uint64_t forgotten[16];
static int nforgotten;
void dispatch_forget(uint64_t pc) { forgotten[nforgotten++] = pc; }
static char names[16][64];
static int nnames;
uint64_t hle_register(const char *name, HostFn fn) {
    (void)fn;
    for (int i = 0; i < nnames; i++)
        if (!strcmp(names[i], name)) return HLE_BASE + 16ull * i;
    snprintf(names[nnames], sizeof names[0], "%s", name);
    return HLE_BASE + 16ull * nnames++;
}
HostFn dispatch_original(uint64_t addr) { (void)addr; return NULL; }
const char *loader_symbol_at(uint64_t addr, uint64_t *offset) { (void)addr, (void)offset; return NULL; }
static uint64_t last_dispatch_pc;
void rt_dispatch(Cpu *c) {
    last_dispatch_pc = c->pc;
    if (c->pc == 0x7020009999ull) {  // mock inline hook callback: reads x[0] as InlineCtx, edits x3, clobbers v0/nzcv
        uint64_t *ctx = (uint64_t *)(uintptr_t)c->x[0];
        assert(ctx[3] == 0x1111ull && ctx[29] == 0x2929ull);
        ctx[3] = 0x2222ull;
        c->nzcv = 0;
        c->v[0] = 0;
    }
}
void rt_fatal_trace(void) { abort(); }
const char *gamelib_path(void) { return NULL; }
static char g_test_root[256] = "";
const char *rt_data_root(void) { return g_test_root; }
static struct { uint64_t addr; uint32_t word; } compiled[4], put[8];
static int ncompiled, nput;
bool cheatvm_compiled(uint64_t addr, uint32_t word) {
    for (int i = 0; i < ncompiled; i++)
        if (compiled[i].addr == addr && compiled[i].word == word) return true;
    return false;
}
void cheatvm_mod_word(uint64_t addr, uint32_t word) { put[nput].addr = addr, put[nput++].word = word; }

int main(void) {
    static uint8_t image[0x3000] __attribute__((aligned(16)));
    Module *m = &g_modules[g_nmodules++];
    m->name = "main";
    m->base = (uint64_t)(uintptr_t)image, m->size = sizeof image;
    m->text_off = 0, m->text_size = 0x1000, m->ro_off = 0x1000, m->ro_size = 0x800, m->data_off = 0x2000;
    m->data_size = 0x1000;
    uint64_t T = m->base + 0x100, U = m->base + 0x200;

    // a hook: calls to T run the replacement; "original" is a trampoline that stands for T
    uint64_t orig1 = skyline_hook(T, 0x7018001000);
    assert(skyline_redirect(T) == 0x7018001000 && skyline_redirect(U) == 0);
    assert(orig1 >= HLE_BASE && orig1 < HLE_BASE + HLE_SIZE && skyline_trampoline_target(orig1) == T);
    assert(nforgotten == 1 && forgotten[0] == T);  // (the dispatcher's caches forget T)
    // hooked again (a plugin over Cobalt): the new replacement runs, its original is the previous replacement
    uint64_t orig2 = skyline_hook(T, 0x7020000100);
    assert(orig2 == 0x7018001000 && skyline_redirect(T) == 0x7020000100);
    assert(skyline_hook_count() == 1);
    SkylineHook h;
    assert(skyline_hook_info(0, &h) && h.target == T && h.replacement == 0x7020000100 && h.original == orig1);
    assert(h.calls == 2);  // (the two skyline_redirect(T) above)
    // another target: its own trampoline
    uint64_t orig3 = skyline_hook(U, 0x7018002000);
    assert(orig3 != orig1 && skyline_trampoline_target(orig3) == U && skyline_hook_count() == 2);

    // sky_memcpy into code: the compiled-in instruction is applied, the other one needs a rebuild; both are written
    compiled[ncompiled].addr = m->base + 0x40, compiled[ncompiled++].word = 0x52800020;
    const uint8_t two[8] = {0x20, 0x00, 0x80, 0x52, 0x1f, 0x20, 0x03, 0xd5};
    assert(skyline_patch(m->base + 0x40, two, 8) == 1);
    assert(nput == 1 && put[0].addr == m->base + 0x40 && put[0].word == 0x52800020);
    assert(!memcmp(image + 0x40, two, 8) && skyline_missing_words() == 1);
    // into data: written, nothing to compile
    assert(skyline_patch(m->base + 0x2010, "\x7f", 1) == 0 && image[0x2010] == 0x7f && nput == 1);

    // getRegionAddress: Text, Rodata, Data
    assert(skyline_region(0) == m->base && skyline_region(1) == m->base + 0x1000 && skyline_region(2) == m->base + 0x2000);

    // a reboot: nothing hooked, the dispatcher forgets the hooked addresses
    nforgotten = 0;
    skyline_reset();
    assert(skyline_hook_count() == 0 && skyline_redirect(T) == 0 && skyline_trampoline_target(orig1) == 0);
    assert(nforgotten == 2 && skyline_missing_words() == 0);

    // exlaunch internal HookFunc wrapper: do_trampoline=1 returns trampoline, 0 returns 0 and still installs hook
    extern void hle_exl_hook_func(Cpu *c);
    static Cpu c;
    c.x[0] = T, c.x[1] = 0x7018003000, c.x[2] = 1;
    hle_exl_hook_func(&c);
    assert(c.x[0] >= HLE_BASE && skyline_trampoline_target(c.x[0]) == T && skyline_redirect(T) == 0x7018003000);
    // skyline_enter redirects normal calls, returns 0 for unhooked addresses
    assert(skyline_enter(T) == 0x7018003000 && skyline_enter(U) == 0);
    c.x[0] = U, c.x[1] = 0x7018004000, c.x[2] = 0;
    hle_exl_hook_func(&c);
    assert(c.x[0] == 0 && skyline_redirect(U) == 0x7018004000);

    // A64InlineHook + skyline_inline_enter: passes InlineCtx (x0..x29) on guest stack, preserves sp/lr/nzcv/v
    extern void hle_A64InlineHook(Cpu *c);
    static uint8_t fake_stack[0x400] __attribute__((aligned(16)));
    c.x[0] = T + 0x14, c.x[1] = 0x7020009999ull;
    hle_A64InlineHook(&c);
    assert(skyline_inline_hook_count() == 1);
    memset(&c, 0, sizeof c);
    c.sp = (uint64_t)(uintptr_t)(fake_stack + sizeof fake_stack);
    c.x[3] = 0x1111ull, c.x[29] = 0x2929ull, c.x[30] = 0x3030ull;
    c.nzcv = 0x60000000ull;
    c.v[0] = 0xdeadbeefull;
    skyline_inline_enter(&c, T + 0x14);
    assert(last_dispatch_pc == 0x7020009999ull);
    assert(c.x[3] == 0x2222ull && c.x[29] == 0x2929ull);
    assert(c.x[30] == 0x3030ull && c.sp == (uint64_t)(uintptr_t)(fake_stack + sizeof fake_stack));
    assert(c.nzcv == 0x60000000ull && c.v[0] == 0xdeadbeefull);

    skyline_reset();
    assert(skyline_inline_hook_count() == 0);

    // cobalt-needs.txt persistence (hook, inline, patch)
    char tmpdir[] = "test_skyline_XXXXXX";
    assert(mkdtemp(tmpdir));
    snprintf(g_test_root, sizeof g_test_root, "%s", tmpdir);
    skyline_hook(T, 0x7018005000);
    skyline_inline_hook(T + 0x10, 0x7020005000);
    const uint8_t one[4] = {0x1f, 0x20, 0x03, 0xd5};
    skyline_patch(m->base + 0x80, one, 4);
    skyline_flush_needs();
    char nf[512];
    snprintf(nf, sizeof nf, "%s/cache/cobalt-needs.txt", tmpdir);
    FILE *f = fopen(nf, "r");
    assert(f);
    char buf[512] = {0};
    size_t nr = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    assert(nr > 0 && strstr(buf, "hook 100\n") && strstr(buf, "inline 110\n") && strstr(buf, "patch 80 d503201f\n"));
    assert(unlink(nf) == 0);
    snprintf(nf, sizeof nf, "%s/cache", tmpdir);
    assert(rmdir(nf) == 0);
    assert(rmdir(tmpdir) == 0);
    skyline_reset();

    // ENGAGE_COBALT_QUIET_AUDIO_LOG filters per-sound Cobalt audio spam while preserving system/plugin messages.
    {
        extern void hle_skyline_tcp_send_raw(Cpu *c);
        char logf[] = "test_skyline_log_XXXXXX";
        int fd = mkstemp(logf);
        assert(fd >= 0);
        int saved_err = dup(STDERR_FILENO);
        assert(saved_err >= 0 && dup2(fd, STDERR_FILENO) >= 0);
        close(fd);
        const char *spam = "[GameSound] value_name: Person";
        const char *voice = "[PersonVoice False]: Event";
        const char *defv = "Getting Default voice: V_Test";
        const char *mgr = "[SoundManager] Event name: X";
        const char *keep = "[catalog] game base-catalog load: 12ms";
        const char *msgs[5] = {spam, voice, defv, mgr, keep};
        for (int i = 0; i < 5; i++) {
            memset(&c, 0, sizeof c);
            c.x[0] = (uint64_t)(uintptr_t)msgs[i];
            c.x[1] = strlen(msgs[i]);
            hle_skyline_tcp_send_raw(&c);
        }
        fflush(stderr);
        dup2(saved_err, STDERR_FILENO);
        close(saved_err);
        FILE *lf = fopen(logf, "r");
        assert(lf);
        char lbuf[512] = {0};
        size_t lnr = fread(lbuf, 1, sizeof lbuf - 1, lf);
        fclose(lf);
        unlink(logf);
        assert(lnr > 0 && strstr(lbuf, "base-catalog") && !strstr(lbuf, "GameSound") &&
               !strstr(lbuf, "PersonVoice") && !strstr(lbuf, "Getting Default") && !strstr(lbuf, "SoundManager"));
    }

    printf("PASS test_skyline\n");
    return 0;
}
