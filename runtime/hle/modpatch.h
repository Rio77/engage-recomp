// Code mods: IPS / IPS32 / .pchtxt patches for the game's main module in <data root>/mods/<mod>/ (runtime/hle/modpatch.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { MODPATCH_APPLIED, MODPATCH_NEEDS_REBUILD, MODPATCH_NOTHING, MODPATCH_OFF };

typedef struct {
    const char *name;   // the mod's folder (without the dot of a switched-off one)
    int status;         // MODPATCH_*, as this boot loaded it (OFF: its folder's name starts with a dot)
    bool on;            // switched on now (F1 can switch it: the folder is renamed, the next boot applies it)
    bool pending;       // switched since this boot: a restart applies it
    int files;          // patch files used
    int ignored;        // patch files for other modules / versions, or unreadable
    int code_bytes;     // bytes it writes into the code (.text: compiled in as instruction variants)
    int data_bytes;     // bytes it writes into data (.rodata / .data: written at load)
    int missing_words;  // instructions of its code not compiled in (NEEDS_REBUILD; for an OFF mod: if switched on)
    int romfs_files;      // game files it replaces or adds (its romfs/ folder, or Cobalt's Data/ at its root)
    int cobalt;           // total Cobalt-only items (patches/ + .nro plugins + .zip)
    int cobalt_patches;   // patches/ folder (XML / MSBT / Lua)
    int cobalt_plugins;   // .nro plugin files
    int missing_plugins;  // Cobalt subsdk9 or .nro plugins not yet compiled into engagemods.so
    bool is_cobalt;       // folder containing Cobalt's exefs/subsdk9
    bool is_zip;          // .zip mod archive (loaded by Cobalt)
} ModPatchInfo;

struct Module;
void modpatch_apply(struct Module *main_module);  // at load, before relocation (runtime/loader.c)
int modpatch_count(void);
bool modpatch_info(int i, ModPatchInfo *out);
int modpatch_needs_rebuild(void);  // mods switched on whose code isn't compiled in (applied after a rebuild)
bool modpatch_set_on(int i, bool on);
bool modpatch_is_cobalt_companion(const ModPatchInfo *mod);

// RomFS: the applied mods' game files (later mods win), for runtime/services/fs.c. The game's path ("Data/...",
// no leading slash; matched ignoring case) -> the file to read instead, or NULL.
const char *modpatch_romfs_file(const char *path);
int modpatch_romfs_count(void);
bool modpatch_romfs_entry(int i, const char **path, const char **host);  // (sorted by path, one per path)  // renames the mod's folder (a leading dot: off); false if that failed

// Release or remap open RomFS override handles before/after renaming a mod directory on Windows.
void fs_release_mod_handles(const char *mod_dir);
void fs_remap_mod_handles(const char *old_dir, const char *new_dir);

#ifdef __cplusplus
}
#endif
