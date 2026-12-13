// The mods' recompiled code: engagemods.so, built from the mods the player installed (Cobalt's exefs module so far:
// runtime/hle/cobalt.c), next to the game's library (runtime/gamelib.h) and loaded at startup when there is one.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "cpu.h"

#ifdef _WIN32
#define MODLIB_NAME "engagemods.dll"
#else
#define MODLIB_NAME "engagemods.so"
#endif
#define MODLIB_ABI 1
#define MODLIB_ENTRY "lasmods_tables"

typedef struct {
    const char *name;      // the module (as loaded: "subsdk9")
    const char *build_id;  // of the file it was compiled from, hex (trailing zero bytes dropped)
    uint64_t base;         // the address it was compiled for
    const uint64_t *addrs;  // sorted guest addresses
    const GuestFn *fns;     // the functions at them
    const uint64_t *count;
} ModLibModule;

typedef struct {
    uint32_t abi;    // MODLIB_ABI
    const char *id;  // GAMELIB_ID (the headers it was compiled against)
    uint32_t nmodules;
    const ModLibModule *modules;
} ModLibTables;

typedef const ModLibTables *(*ModLibEntry)(void);

#ifdef __cplusplus
extern "C" {
#endif

// Loads LARECOMP_MODS_LIB, else engagemods.so next to the game's library (once). false: none, or unusable (logged).
bool modlib_load(void);
// The compiled module of that name (NULL: none, or no library).
const ModLibModule *modlib_module(const char *name);
// The compiled module matching an NSO/NRO build_id hex string (NULL: none).
const ModLibModule *modlib_module_by_build_id(const char *build_id);

#ifdef __cplusplus
}
#endif
