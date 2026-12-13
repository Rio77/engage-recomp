// make test-modpatch: runtime/hle/modpatch.c over a fake main module and a mods folder made here (IPS, IPS32,
// pchtxt, a foreign build id, a switched-off folder): what it applies, what it leaves for a rebuild.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rt.h"
#include "modlib.h"
#include "hle/cobalt.h"
#include "hle/modpatch.h"
#include "hle/skyline.h"

// ---- the runtime around it
const char *rt_data_root(void) { return "/nonexistent"; }
void fs_release_mod_handles(const char *mod_dir) { (void)mod_dir; }
void fs_remap_mod_handles(const char *old_dir, const char *new_dir) { (void)old_dir; (void)new_dir; }
static struct { uint64_t addr; uint32_t word; } compiled_in[8], put[16];
static int ncompiled, nput;
static bool fake_cobalt_loaded;
static int fake_missing_hooks, fake_missing_inline, fake_missing_sky_words;
static char fake_modlib_bid[65];
static ModLibModule fake_modlib_mod;
static ModLibModule fake_modlib_cobalt;

bool cobalt_is_loaded(void) { return fake_cobalt_loaded; }
bool modlib_load(void) { return fake_cobalt_loaded || fake_modlib_bid[0] != 0; }
const ModLibModule *modlib_module(const char *name) {
    if (fake_cobalt_loaded && name && !strcmp(name, "subsdk9")) return &fake_modlib_cobalt;
    return NULL;
}
const ModLibModule *modlib_module_by_build_id(const char *build_id) {
    if (fake_modlib_bid[0] && build_id && !strcasecmp(fake_modlib_bid, build_id)) return &fake_modlib_mod;
    return NULL;
}
bool skyline_hook_covered(uint64_t addr) { (void)addr; return fake_cobalt_loaded; }
int skyline_missing_hooks(void) { return fake_missing_hooks; }
int skyline_missing_inline_hooks(void) { return fake_missing_inline; }
int skyline_missing_words(void) { return fake_missing_sky_words; }
bool cheatvm_compiled(uint64_t addr, uint32_t word) {
    for (int i = 0; i < ncompiled; i++)
        if (compiled_in[i].addr == addr && compiled_in[i].word == word) return true;
    return false;
}
void cheatvm_mod_word(uint64_t addr, uint32_t word) { put[nput].addr = addr, put[nput++].word = word; }
void cheatvm_mod_reset(void) {}

#define BID "8c08b9719e085f91847b5e0f935d9488"
static char dir[256];

static void write_file(const char *rel, const void *p, size_t n) {
    char path[512], sub[512];
    snprintf(path, sizeof path, "%s/%s", dir, rel);
    for (char *s = path + strlen(dir) + 1; (s = strchr(s, '/')); s++) {
        snprintf(sub, sizeof sub, "%.*s", (int)(s - path), path);
        mkdir(sub, 0755);
    }
    FILE *f = fopen(path, "wb");
    assert(f);
    fwrite(p, 1, n, f);
    fclose(f);
}

// an IPS / IPS32 with one record
static size_t ips(uint8_t *o, int ips32, uint32_t off, const void *data, uint16_t n) {
    size_t k = 0;
    memcpy(o, ips32 ? "IPS32" : "PATCH", 5), k = 5;
    for (int i = ips32 ? 3 : 2; i >= 0; i--) o[k++] = (uint8_t)(off >> (8 * i));
    o[k++] = (uint8_t)(n >> 8), o[k++] = (uint8_t)n;
    memcpy(o + k, data, n), k += n;
    const char *e = ips32 ? "EEOF" : "EOF";
    memcpy(o + k, e, strlen(e));
    return k + strlen(e);
}

static bool find(const char *name, ModPatchInfo *mi) {
    for (int i = 0; i < modpatch_count(); i++)
        if (modpatch_info(i, mi) && !strcmp(mi->name, name)) return true;
    return false;
}

int main(void) {
    snprintf(dir, sizeof dir, "/tmp/test_modpatch_%d", (int)getpid());
    char first_dir[256], cmd0[300];
    snprintf(first_dir, sizeof first_dir, "%s", dir);
    mkdir(dir, 0755);
    setenv("LARECOMP_MODS", dir, 1);

    // main: .text 0..0x1000 (nops), data after
    static uint8_t image[0x2000] __attribute__((aligned(16)));
    for (int a = 0; a < 0x1000; a += 4) memcpy(image + a, "\x1f\x20\x03\xd5", 4);
    Module m = {0};
    m.base = (uint64_t)(uintptr_t)image, m.size = sizeof image;
    m.text_off = 0, m.text_size = 0x1000, m.data_off = 0x1000, m.data_size = 0x1000;
    snprintf(m.build_id, sizeof m.build_id, "%s", BID);

    uint8_t buf[256];
    size_t n;
    // A: Atmosphere-named IPS32, code (mov w0, #1 at 0x40), compiled in -> applied
    n = ips(buf, 1, 0x100 + 0x40, "\x20\x00\x80\x52", 4);
    write_file("A code/exefs_patches/x/" BID "00000000000000000000000000000000.ips", buf, n);
    // also one for another module: ignored
    n = ips(buf, 0, 0x100, "\xff", 1);
    write_file("A code/exefs_patches/x/56EC24747EC9E7F19B3EFB062483A19D1DA091A8.ips", buf, n);
    ncompiled = 1, compiled_in[0].addr = m.base + 0x40, compiled_in[0].word = 0x52800020;
    // B: Cobalt-style root IPS, data only -> applied with no compiled word
    n = ips(buf, 0, 0x100 + 0x1800, "\x2a\x2b", 2);
    write_file("B data/limit.ips", buf, n);
    // C: pchtxt, code not compiled in -> needs rebuild, nothing written
    const char *pch = "@nsobid-" BID "\n@flag offset_shift 0x100\n@enabled\n00000080 00008052\n@stop\n";
    write_file("C pch/p.pchtxt", pch, strlen(pch));
    n = ips(buf, 0, 0x100 + 0x1900, "\x77", 1);  // (and a data byte: C isn't applied at all)
    write_file("C pch/data.ips", buf, n);
    // .D: switched off
    n = ips(buf, 0, 0x100 + 0x1A00, "\x99", 1);
    write_file(".D off/x.ips", buf, n);

    // E: the same patch twice (folder root and exefs/, as GameBanana zips ship it) counts once; __MACOSX isn't a mod
    n = ips(buf, 1, 0x100 + 0x44, "\x20\x00\x80\x52", 4);
    write_file("E twice/" BID ".ips", buf, n);
    write_file("E twice/exefs/" BID ".ips", buf, n);
    write_file("__MACOSX/E twice/._x.pchtxt", "\x00\x05\x16\x07junk", 8);
    compiled_in[ncompiled].addr = m.base + 0x44, compiled_in[ncompiled++].word = 0x52800020;

    modpatch_apply(&m);

    assert(modpatch_count() == 5);
    ModPatchInfo E;
    assert(find("E twice", &E) && E.status == MODPATCH_APPLIED && E.files == 1 && E.code_bytes == 4 && !find("__MACOSX", &E));
    ModPatchInfo A, B, C, D;
    assert(find("A code", &A) && find("B data", &B) && find("C pch", &C) && find("D off", &D) && D.status == MODPATCH_OFF);
    const ModPatchInfo *a = &A, *b = &B, *c = &C;
    assert(a->status == MODPATCH_APPLIED && a->files == 1 && a->ignored == 1 && a->code_bytes == 4 && !a->data_bytes);
    assert(b->status == MODPATCH_APPLIED && b->data_bytes == 2 && !b->code_bytes);
    assert(c->status == MODPATCH_NEEDS_REBUILD && c->files == 2 && c->code_bytes == 4 && c->missing_words == 1);
    assert(modpatch_needs_rebuild() == 1);  // (C; D is off)
    // memory: A's code word and B's data written; C's and .D's not
    assert(!memcmp(image + 0x40, "\x20\x00\x80\x52", 4));
    assert(image[0x1800] == 0x2a && image[0x1801] == 0x2b);
    assert(!memcmp(image + 0x80, "\x1f\x20\x03\xd5", 4) && image[0x1900] == 0 && image[0x1A00] == 0);
    // the cheat VM got the applied mods' instructions only
    // (A's and E's instructions, in the word map's order)
    assert(nput == 2);
    for (int i = 0; i < nput; i++)
        assert((put[i].addr == m.base + 0x40 || put[i].addr == m.base + 0x44) && put[i].word == 0x52800020);

    // F1 > Mods: switching A off renames its folder (applied until the next boot), a switched-off folder is listed
    assert(modpatch_set_on(0, false));
    char pth[400];
    struct stat st;
    snprintf(pth, sizeof pth, "%s/.A code", dir);
    assert(!stat(pth, &st));
    assert(find("A code", &A) && !A.on && A.pending && A.status == MODPATCH_APPLIED);
    // (the next boot: A is off and not applied, .D off is listed too; image again as loaded)
    for (int a = 0; a < 0x1000; a += 4) memcpy(image + a, "\x1f\x20\x03\xd5", 4);
    memset(image + 0x1000, 0, 0x1000);
    nput = 0;
    modpatch_apply(&m);
    assert(modpatch_count() == 5);
    assert(find("A code", &A) && A.status == MODPATCH_OFF && !A.on && !A.pending);
    assert(find("D off", &D) && D.status == MODPATCH_OFF && D.data_bytes == 1);
    assert(!memcmp(image + 0x40, "\x1f\x20\x03\xd5", 4) && image[0x1A00] == 0);
    assert(nput == 1 && put[0].addr == m.base + 0x44);  // (E only)
    // C (needs a rebuild, not applied) switched off: nothing to restart for
    for (int i = 0; i < modpatch_count(); i++) {
        ModPatchInfo x;
        if (modpatch_info(i, &x) && !strcmp(x.name, "C pch")) {
            assert(modpatch_set_on(i, false) && modpatch_info(i, &x) && !x.on && !x.pending);
            assert(modpatch_needs_rebuild() == 0 && modpatch_set_on(i, true));
        }
    }
    // switching it on again: back to its name
    for (int i = 0; i < modpatch_count(); i++) {
        ModPatchInfo x;
        if (modpatch_info(i, &x) && !strcmp(x.name, "A code")) assert(modpatch_set_on(i, true));
    }
    snprintf(pth, sizeof pth, "%s/A code", dir);
    assert(!stat(pth, &st));

    // ENGAGE_MODS=0: none
    setenv("ENGAGE_MODS", "0", 1);
    modpatch_apply(&m);
    assert(modpatch_count() == 0);

    // RomFS: romfs/ (Atmosphere / emulators), Cobalt's Data/ at the root, a zip's folder inside the mod's, title-id
    // layout; later mods win; switched-off and Cobalt-only mods add nothing
    unsetenv("ENGAGE_MODS");
    char dir2[256];
    snprintf(dir2, sizeof dir2, "%s_romfs", dir);
    mkdir(dir2, 0755);
    snprintf(dir, sizeof dir, "%s", dir2);
    setenv("LARECOMP_MODS", dir, 1);
    write_file("R1/romfs/Data/StreamingAssets/a.bundle", "r1", 2);
    write_file("R1/romfs/Data/StreamingAssets/b.bundle", "r1", 2);
    write_file("R2 cobalt/Data/StreamingAssets/a.bundle", "r2", 2);
    write_file("R3 wrapped/Arena 100 exp/romfs/Data/c.bundle", "r3", 2);
    write_file("R4 tid/contents/0100A6301214E000/romfs/Data/d.bundle", "r4", 2);
    write_file(".R5 off/romfs/Data/StreamingAssets/b.bundle", "r5", 2);
    write_file("R6 plugin/plugins/libthing.nro", "x", 1);
    write_file("R6 plugin/patches/xml/God.xml", "x", 1);
    modpatch_apply(&m);
    ModPatchInfo r;
    assert(find("R1", &r) && r.status == MODPATCH_APPLIED && r.romfs_files == 2 && !r.files);
    assert(find("R3 wrapped", &r) && r.romfs_files == 1 && find("R4 tid", &r) && r.romfs_files == 1);
    assert(find("R5 off", &r) && r.status == MODPATCH_OFF);
    assert(find("R6 plugin", &r) && r.status == MODPATCH_NOTHING && r.cobalt == 2);
    assert(modpatch_romfs_count() == 4);
    const char *h = modpatch_romfs_file("data/streamingassets/A.bundle");  // (any case)
    assert(h && strstr(h, "/R2 cobalt/Data/StreamingAssets/a.bundle"));
    assert((h = modpatch_romfs_file("Data/StreamingAssets/b.bundle")) && strstr(h, "/R1/"));
    assert(modpatch_romfs_file("Data/c.bundle") && modpatch_romfs_file("Data/d.bundle") && !modpatch_romfs_file("Data/e"));
    // Cobalt loader + .zip + .nro plugin + RomFS coexistence (Cobalt serves Data/, native serves romfs/)
    uint8_t nso[0x80], nro[0x80];
    memset(nso, 0, sizeof nso);
    memcpy(nso, "NSO0", 4);
    for (int i = 0; i < 20; i++) nso[0x40 + i] = (uint8_t)(0xa0 + i);
    static char nso_bid[65];
    for (int i = 0; i < 20; i++) snprintf(nso_bid + i * 2, 3, "%02x", nso[0x40 + i]);
    fake_modlib_cobalt.name = "subsdk9";
    fake_modlib_cobalt.build_id = nso_bid;
    fake_modlib_cobalt.base = COBALT_BASE;

    memset(nro, 0, sizeof nro);
    memcpy(nro + 0x10, "NRO0", 4);
    for (int i = 0; i < 32; i++) nro[0x40 + i] = (uint8_t)(0x10 + i);  // deterministic 64-hex build_id
    char nro_bid[65];
    for (int i = 0; i < 32; i++) snprintf(nro_bid + i * 2, 3, "%02x", nro[0x40 + i]);

    write_file("Cobalt/atmosphere/contents/0100A6301214E000/exefs/subsdk9", nso, sizeof nso);
    write_file("ZArchive.zip", "PK\x03\x04dummy", 9);
    write_file("R6 plugin/plugins/libthing.nro", nro, sizeof nro);

    // Cobalt present in mods/ but not compiled/loaded yet -> Cobalt, zip, plugin all need rebuild
    fake_cobalt_loaded = false;
    fake_modlib_bid[0] = 0;
    modpatch_apply(&m);
    assert(find("Cobalt", &r) && r.is_cobalt && r.status == MODPATCH_NEEDS_REBUILD);
    assert(find("ZArchive.zip", &r) && r.is_zip && r.status == MODPATCH_NEEDS_REBUILD);
    assert(find("R6 plugin", &r) && r.cobalt_plugins == 1 && r.missing_plugins == 1 && r.status == MODPATCH_NEEDS_REBUILD);
    assert(modpatch_needs_rebuild() >= 3);

    // Cobalt loaded, plugin still missing -> Cobalt + zip applied, plugin needs rebuild, Data/ left to Cobalt
    fake_cobalt_loaded = true;
    modpatch_apply(&m);
    assert(find("Cobalt", &r) && r.is_cobalt && r.status == MODPATCH_APPLIED);
    assert(find("ZArchive.zip", &r) && r.is_zip && r.status == MODPATCH_APPLIED);
    assert(find("R6 plugin", &r) && r.cobalt_plugins == 1 && r.missing_plugins == 1 && r.status == MODPATCH_NEEDS_REBUILD);
    // RomFS coexistence: R1/romfs/... is still served natively, R2 cobalt/Data/... is left to Cobalt
    assert(modpatch_romfs_file("Data/StreamingAssets/b.bundle") != NULL);
    assert(strstr(modpatch_romfs_file("Data/StreamingAssets/a.bundle"), "/R1/") != NULL);
    assert(modpatch_needs_rebuild() == 1);  // only R6 plugin

    // Plugin compiled into modlib -> all applied, 0 rebuilds needed unless skyline reports missing hooks
    snprintf(fake_modlib_bid, sizeof fake_modlib_bid, "%s", nro_bid);
    modpatch_apply(&m);
    assert(find("R6 plugin", &r) && r.cobalt_plugins == 1 && r.missing_plugins == 0 && r.status == MODPATCH_APPLIED);
    assert(modpatch_needs_rebuild() == 0);

    // Missing skyline hook flags rebuild via Cobalt entry
    fake_missing_hooks = 2;
    assert(modpatch_needs_rebuild() == 1);
    fake_missing_hooks = 0;

    // Toggling a .zip mod renames the archive to .ZArchive.zip and back
    for (int i = 0; i < modpatch_count(); i++) {
        ModPatchInfo x;
        if (modpatch_info(i, &x) && !strcmp(x.name, "ZArchive.zip")) {
            assert(modpatch_set_on(i, false));
            char zp[400];
            snprintf(zp, sizeof zp, "%s/.ZArchive.zip", dir);
            assert(!stat(zp, &st));
            assert(modpatch_set_on(i, true));
            snprintf(zp, sizeof zp, "%s/ZArchive.zip", dir);
            assert(!stat(zp, &st));
        }
    }

    // Regression: Cobalt mod with Data/StreamingAssets/aa/Switch/catalog.json + patches/ when Cobalt is OFF
    // must NOT overlay catalog.json into native RomFS and must NOT report NEEDS_REBUILD.
    write_file("Gardevoir/Data/StreamingAssets/aa/Switch/catalog.json", "{}", 2);
    write_file("Gardevoir/patches/xml/God.xml", "<Book/>", 7);
    for (int i = 0; i < modpatch_count(); i++) {
        ModPatchInfo x;
        if (modpatch_info(i, &x) && x.is_cobalt) assert(modpatch_set_on(i, false));
    }
    fake_cobalt_loaded = false;
    modpatch_apply(&m);
    assert(find("Cobalt", &r) && r.is_cobalt && !r.on && r.status == MODPATCH_OFF);
    assert(find("Gardevoir", &r) && r.cobalt > 0 && r.romfs_files == 0 && r.status == MODPATCH_NOTHING);
    assert(modpatch_romfs_file("Data/StreamingAssets/aa/Switch/catalog.json") == NULL);
    assert(modpatch_needs_rebuild() == 0);

    snprintf(cmd0, sizeof cmd0, "rm -rf '%s'", dir2);
    if (system(cmd0)) {}

    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", first_dir);
    if (system(cmd)) {}
    printf("PASS test_modpatch\n");
    return 0;
}
