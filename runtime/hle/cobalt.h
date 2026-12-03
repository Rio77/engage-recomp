// Cobalt (github.com/Raytwo/Cobalt), Fire Emblem Engage's mod loader, run as on a Switch with Atmosphere: its exefs
// module (subsdk9, from its release zip extracted into <data root>/mods like any mod) is loaded at COBALT_BASE as
// one more module, its code is the mods library's (runtime/modlib.h), Skyline's API is the runtime's
// (runtime/hle/skyline.c). ENGAGE_COBALT=0: not loaded.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "../cpu.h"

#define COBALT_BASE 0x7018000000ull  // (free: between subsdk0 and the HLE stubs)
#define COBALT_TITLE_EXEFS "atmosphere/contents/0100A6301214E000/exefs/subsdk9"
// A stand-in for the Switch's rtld, the module before main: exlaunch (in Cobalt) numbers the modules it finds in
// memory from the first (rtld = 0, main = 1). Host memory just below the guest window: code, rodata, data.
#define COBALT_RTLD_BASE 0x6FFFFF0000ull
#define COBALT_RTLD_TEXT 0x4000ull
#define COBALT_RTLD_RO 0x4000ull
#define COBALT_RTLD_DATA 0x8000ull

#ifdef __cplusplus
extern "C" {
#endif

// Finds Cobalt's module in mods_dir (<mod>/atmosphere/contents/<Engage>/exefs/subsdk9; folders starting with '.'
// are off). false: none.
bool cobalt_find(const char *mods_dir, char *out, size_t out_size);
// At load (runtime/loader.c), after the game's modules: loads Cobalt's when there is one and the mods library has
// its code. false: not loaded (logged why).
bool cobalt_load(void);
// The rtld stand-in's address while Cobalt is loaded (0: none), for the kernel's memory map (runtime/kernel.c).
uint64_t cobalt_fake_rtld(void);
// The host's function for one of Cobalt's imports (NULL: the game's SDK serves it).
void (*cobalt_import(const char *name))(Cpu *c);
// Maps a Switch SD card path (e.g. "/engage/mods/...", "/engage/cobalt/...") when Cobalt is active:
// returns true if redirected into out (<data_root>/mods or <data_root>/cobalt-sd/...), false to use default sdcard.
bool cobalt_sd_path(const char *data_root, const char *sd_path, char *out, size_t out_size);
// True while Cobalt is loaded for this boot.
bool cobalt_is_loaded(void);

#ifdef __cplusplus
}
#endif
