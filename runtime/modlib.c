// Loads the mods' recompiled code (runtime/modlib.h).
#include "modlib.h"

#ifdef _WIN32
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_loadso.h>
#else
#include <dlfcn.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gamelib.h"
#include "rt.h"

static const ModLibTables *g_mods;

bool modlib_load(void) {
    static bool tried;
    if (tried) return g_mods != NULL;
    tried = true;
    char path[1200];
    const char *env = getenv("LARECOMP_MODS_LIB");
    if (env && *env) {
        snprintf(path, sizeof path, "%s", env);
    } else {
        const char *game = gamelib_path();
        if (!game) return false;
        snprintf(path, sizeof path, "%s", game);
        char *slash = strrchr(path, '/');
#ifdef _WIN32
        char *backslash = strrchr(path, '\\');
        if (backslash && (!slash || backslash > slash)) slash = backslash;
#endif
        snprintf(slash ? slash + 1 : path, sizeof path - (size_t)(slash ? slash + 1 - path : 0), "%s", MODLIB_NAME);
    }
    FILE *f = gamelib_open_file(path);
    if (!f) return false;
    fclose(f);
#ifdef _WIN32
    SDL_SharedObject *h = SDL_LoadObject(path);
    if (!h) { LOG("[modlib] %s\n", SDL_GetError()); return false; }
    ModLibEntry entry = (ModLibEntry)SDL_LoadFunction(h, MODLIB_ENTRY);
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { LOG("[modlib] %s\n", dlerror()); return false; }
    ModLibEntry entry = (ModLibEntry)dlsym(h, MODLIB_ENTRY);
#endif
    const ModLibTables *t = entry ? entry() : NULL;
    if (!t || t->abi != MODLIB_ABI || !t->id || strcmp(t->id, GAMELIB_ID)) {
        LOG("[modlib] %s was built for another version: not used\n", path);
#ifdef _WIN32
        SDL_UnloadObject(h);
#else
        dlclose(h);
#endif
        return false;
    }
    g_mods = t;
    for (uint32_t i = 0; i < t->nmodules; i++)
        LOG("[modlib] %s: %s (build %.16s, %llu functions at %llx)\n", path, t->modules[i].name,
            t->modules[i].build_id, (unsigned long long)*t->modules[i].count, (unsigned long long)t->modules[i].base);
    return true;
}

const ModLibModule *modlib_module(const char *name) {
    if (!g_mods || !name) return NULL;
    for (uint32_t i = 0; i < g_mods->nmodules; i++)
        if (!strcmp(g_mods->modules[i].name, name)) return &g_mods->modules[i];
    return NULL;
}

const ModLibModule *modlib_module_by_build_id(const char *build_id) {
    if (!g_mods || !build_id || !*build_id) return NULL;
    for (uint32_t i = 0; i < g_mods->nmodules; i++)
        if (g_mods->modules[i].build_id && !strcmp(g_mods->modules[i].build_id, build_id)) return &g_mods->modules[i];
    return NULL;
}
