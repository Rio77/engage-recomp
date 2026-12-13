#include "gamelib.h"
#include "modlib.h"

// Imported from engage-recomp.exe through its actual import library.
const char *rt_data_root(void);

#ifdef MOD_FIXTURE
GAMELIB_EXPORT const ModLibTables *lasmods_tables(void) {
    static const ModLibTables tables = {MODLIB_ABI, GAMELIB_ID, 0, NULL};
    return rt_data_root() ? &tables : NULL;
}
#else
#ifndef FIXTURE_ABI
#define FIXTURE_ABI GAMELIB_ABI
#endif
GAMELIB_EXPORT const GameLibTables *lasgame_tables(void) {
    static const uint64_t count;
    static const GameLibTables tables = {
        .abi = FIXTURE_ABI,
        .id = GAMELIB_ID,
        .main_count = &count,
        .sdk_count = &count,
        .sub0_count = &count,
    };
    return rt_data_root() ? &tables : NULL;
}
#endif
