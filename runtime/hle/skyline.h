// Skyline's API, as Cobalt's module (subsdk9) exports it to itself and to its plugins: A64HookFunction, A64InlineHook,
// sky_memcpy, getRegionAddress, skyline_tcp_send_raw (runtime/hle/skyline.c). The generator compiles those functions
// of the module as calls to the hle_* functions there (tools/cobalt_hle.txt), so its own hooking engine never runs.
//
// A hook (A64HookFunction(target, replacement, &original)) is a redirection: a call to target that goes through the
// dispatcher (indirect calls, PLT calls, HLE functions) runs the replacement instead, and "original" is an address
// that runs what target ran before (the function itself, or the previous hook's replacement when it was hooked
// twice). Direct calls between recompiled functions don't go through the dispatcher.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t target;       // the hooked address
    uint64_t replacement;  // what runs instead (the last hook on target)
    uint64_t original;     // what the hook's "original" pointer runs
    int calls;             // redirections done so far (calls that went through the dispatcher)
} SkylineHook;

// A64HookFunction: hooks target, returns the address the hook's code calls for the original.
uint64_t skyline_hook(uint64_t target, uint64_t replacement);
bool skyline_hooked(uint64_t pc);  // (lock-free, for the dispatcher)
// The replacement for a hooked address (0: not hooked). Counts the call.
uint64_t skyline_redirect(uint64_t pc);
// Entry check compiled into hooked functions (tools/gen.py): returns replacement PC (0: run original).
uint64_t skyline_enter(uint64_t pc);
// A64InlineHook: registers a callback run before the instruction at addr with InlineCtx (x0..x29 on guest stack).
void skyline_inline_hook(uint64_t addr, uint64_t callback);
int skyline_inline_hook_count(void);
void skyline_inline_enter(Cpu *c, uint64_t addr);
// What an "original" trampoline address stands for (0: not one).
uint64_t skyline_trampoline_target(uint64_t pc);
int skyline_hook_count(void);
bool skyline_hook_info(int i, SkylineHook *out);

// sky_memcpy: writes size bytes at dst. In the main module's code, an instruction only changes what runs when it is
// compiled in as a variant (as the code mods' ones: runtime/hle/cheatvm.c); returns how many weren't (a rebuild).
int skyline_patch(uint64_t dst, const void *src, uint64_t size);
int skyline_missing_words(void);  // since the boot
int skyline_missing_hooks(void);         // main .text hooks not covered by .so.hooks
int skyline_missing_inline_hooks(void);  // main .text inline hooks not covered by .so.inline_hooks
bool skyline_hook_covered(uint64_t addr);
bool skyline_inline_covered(uint64_t addr);
void skyline_flush_needs(void);          // writes <data_root>/cache/cobalt-needs.txt

// getRegionAddress(region): the main module's text, rodata, data, bss, heap (Skyline's Region order).
uint64_t skyline_region(uint32_t region);

void skyline_reset(void);  // a reboot: no hooks, no patches

#ifdef __cplusplus
}
#endif
