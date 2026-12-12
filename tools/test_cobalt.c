// make test-cobalt: runtime/hle/cobalt.c - finding Cobalt's exefs module among the player's mods (folders starting
// with '.' are off, as in Cobalt), and the SDK functions only Cobalt's imports get from the host (its TCP logger's
// sockets, the game's version, its error dialog); everything else is left to the game's SDK.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rt.h"
#include "hle/cobalt.h"
#include "modlib.h"

static void put(const char *path) {
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    for (char *p = dir + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(dir, 0755); *p = '/'; }
    FILE *f = fopen(path, "wb");
    assert(f);
    fputs("NSO0", f);
    fclose(f);
}

static void remove_fixture(char *path) {
    assert(unlink(path) == 0);
    for (char *slash = strrchr(path, '/'); slash; slash = strrchr(path, '/')) {
        *slash = 0;
        if (rmdir(path) != 0) break;
    }
}

int main(void) {
    char root[] = "test_cobalt_XXXXXX";
    assert(mkdtemp(root));
    char mods[600], p[1024], found[1024];
    snprintf(mods, sizeof mods, "%s/mods", root);
    mkdir(mods, 0755);

    // no Cobalt
    snprintf(p, sizeof p, "%s/Better Shop/romfs/Data/x.bundle", mods);
    put(p);
    assert(!cobalt_find(mods, found, sizeof found));
    // switched off (a leading dot): still none
    snprintf(p, sizeof p, "%s/.Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9", mods);
    put(p);
    assert(!cobalt_find(mods, found, sizeof found));
    // Cobalt's release zip extracted as a mod: found
    snprintf(p, sizeof p, "%s/Cobalt 1.31/atmosphere/contents/0100A6301214E000/exefs/subsdk9", mods);
    put(p);
    assert(cobalt_find(mods, found, sizeof found) && !strcmp(found, p));

    // the host's functions for Cobalt's imports: its logger's sockets, the version, the error dialog
    const char *own[] = {"_ZN2nn6socket10InitializeEPvmmi", "_ZN2nn6socket10InitializeERKNS0_6ConfigE",
                         "_ZN2nn6socket6SocketEiii", "nnsocketBind", "nnsocketListen", "nnsocketSetSockOpt",
                         "_ZN2nn6socket6AcceptEiP8sockaddrPj", "_ZN2nn6socket5CloseEi",
                         "_ZN2nn2oe17GetDisplayVersionEPNS0_14DisplayVersionE",
                         "_ZN2nn3err20ShowApplicationErrorERKNS0_19ApplicationErrorArgE"};
    for (unsigned i = 0; i < sizeof own / sizeof *own; i++) assert(cobalt_import(own[i]) != NULL);
    assert(!cobalt_import("malloc") && !cobalt_import("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci"));

    // GetDisplayVersion: "2.0.0", the version Cobalt checks for
    static Cpu c;
    char version[16];
    memset(version, 'x', sizeof version);
    c.x[0] = (uint64_t)(uintptr_t)version;
    cobalt_import("_ZN2nn2oe17GetDisplayVersionEPNS0_14DisplayVersionE")(&c);
    assert(!strcmp(version, "2.0.0"));
    // the logger's listening socket: created, bound, listening (Cobalt unwraps them: a failure would abort the game)
    c.x[0] = 2, c.x[1] = 1, c.x[2] = 0;
    cobalt_import("_ZN2nn6socket6SocketEiii")(&c);
    int fd = (int)c.x[0];
    assert(fd >= 0);
    c.x[0] = (uint64_t)fd;
    cobalt_import("nnsocketBind")(&c);
    assert((int)c.x[0] == 0);
    c.x[0] = (uint64_t)fd;
    cobalt_import("nnsocketListen")(&c);
    assert((int)c.x[0] == 0);

    // SD card path redirection: sd:/engage/mods -> <root>/mods, sd:/engage/... -> <root>/cobalt-sd/...,
    // with cache.lut fallback into the extracted Cobalt mod folder.
    char mapped[1200], lut[1024];
    assert(cobalt_sd_path(root, "/engage/mods", mapped, sizeof mapped));
    snprintf(p, sizeof p, "%s/mods", root);
    assert(!strcmp(mapped, p));
    assert(cobalt_sd_path(root, "/engage/mods/Free/patches/xml/God.xml", mapped, sizeof mapped));
    snprintf(p, sizeof p, "%s/mods/Free/patches/xml/God.xml", root);
    assert(!strcmp(mapped, p));
    assert(cobalt_sd_path(root, "/engage/config/settings.json", mapped, sizeof mapped));
    snprintf(p, sizeof p, "%s/cobalt-sd/engage/config/settings.json", root);
    assert(!strcmp(mapped, p));
    assert(!cobalt_sd_path(root, "/other/file.bin", mapped, sizeof mapped));
    snprintf(lut, sizeof lut, "%s/Cobalt 1.31/engage/cobalt/cache.lut", mods);
    put(lut);
    assert(cobalt_sd_path(root, "/engage/cobalt/cache.lut", mapped, sizeof mapped));
    assert(!strcmp(mapped, lut));

    remove_fixture(lut);
    snprintf(p, sizeof p, "%s/Cobalt 1.31/atmosphere/contents/0100A6301214E000/exefs/subsdk9", mods);
    remove_fixture(p);
    snprintf(p, sizeof p, "%s/.Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9", mods);
    remove_fixture(p);
    snprintf(p, sizeof p, "%s/Better Shop/romfs/Data/x.bundle", mods);
    remove_fixture(p);
    printf("PASS test_cobalt\n");
    return 0;
}

// ---- the runtime around it
Module g_modules[MAX_MODULES];
int g_nmodules;
Module *loader_add_module(const char *name, const char *path, uint64_t base) {
    (void)name, (void)path, (void)base;
    return NULL;
}
const char *rt_data_root(void) { return "/nonexistent"; }
bool modlib_load(void) { return false; }
const ModLibModule *modlib_module(const char *name) { (void)name; return NULL; }
void skyline_reset(void) {}
void rt_unwind_point(void) {}
void rt_fatal_trace(void) { abort(); }
GuestFn dispatch_lookup(uint64_t addr) { (void)addr; return NULL; }
void hle_override(uint64_t addr, HostFn fn, const char *name) { (void)addr, (void)fn, (void)name; }
void hle_override_remove(uint64_t addr) { (void)addr; }
