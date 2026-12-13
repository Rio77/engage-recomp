// Code mods: IPS / IPS32 and IPSwitch .pchtxt patches for main in <data root>/mods/<mod>/ (tools/modpatch.py is the
// generator's and installer's side and reads them the same way).
//
// Where they come from: Atmosphere's exefs_patches (<mod>/.../<build id>.ips, main's build id = Engage 2.0.0; patches
// for other modules or versions are listed as ignored), Cobalt's (*.ips at the mod's root, any name: main) and
// IPSwitch's (*.pchtxt, the blocks whose @nsobid is main's). A folder whose name starts with '.' is off, as in Cobalt:
// F1 > Mods lists it too and switches mods by renaming their folders (the next boot applies it). The generator
// compiles the switched-off mods' code in too (each on its own), so switching one on needs no rebuild.
// Mods apply in name order; where two patch the same byte the later one wins. Offsets count the NSO's 0x100-byte
// header, as Atmosphere's do.
//
// What a mod writes decides what it needs:
// - data (.rodata / .data): written into memory here, at load, before relocation (when Atmosphere patches); nothing
//   to compile.
// - code (.text): the recompiled code is C, so a patched instruction only takes effect if the game library has it
//   compiled in as a variant (its .so.cheats: the generator compiles the mods' and the cheats' code patches in, see
//   tools/gen.py main_variants); the variant is then picked at run time (cheat_word, runtime/hle/cheatvm.c).
//   A mod with an instruction that isn't compiled in isn't applied at all (half a mod could break the game): the
//   game says so and F1 > Quit > Close and Rebuild compiles it in (incremental: only the code it touches).
//
// Game files (RomFS, as Atmosphere's LayeredFS): a mod's romfs/ folder (also under contents/<title id>/, or one folder
// down, as zips often wrap it) or, as Cobalt lays mods out, Data/ at the mod's root, replaces the game's files of the
// same path and adds new ones (runtime/services/fs.c serves them). Cobalt's own features (plugins/*.nro, patches/:
// XML / text merging) aren't supported: the mod is listed with what's missing.
//
// A/B: ENGAGE_MODS=0 applies none. LARECOMP_MODS=<folder> reads the mods from there instead.
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "../rt.h"
#include "../modlib.h"
#include "../paths.h"
#include "cheatvm.h"
#include "cobalt.h"
#include "modpatch.h"
#include "skyline.h"

#define NSO_HEADER 0x100
#define MAX_MODS 128

typedef struct { int64_t off; uint32_t len; uint8_t *data; } Rec;  // (module offset)
typedef struct {
    char name[96];     // shown (no leading dot)
    char folder[100];  // its folder now (renamed by modpatch_set_on)
    Rec *recs;
    int nrecs, cap;
    uint64_t seen[32];  // hashes of the patch files used: the same file again (root and exefs/, as GameBanana zips
    int nseen;          // ship it, for Atmosphere and for emulators) is skipped
    ModPatchInfo info;
} Mod;

static Mod g_mods[MAX_MODS];
static int g_nmods;

// ---- RomFS: each mod's files (path in the game's RomFS -> host file), then the table of the applied ones
typedef struct { char *path, *host; int mod; } RomEntry;
static RomEntry *g_rom;  // all mods' while scanning; then the applied ones, sorted, one per path (later mods win)
static int g_nrom, g_rom_cap;

static void add_rec(Mod *m, int64_t off, const uint8_t *data, uint32_t len) {
    if (!len) return;
    if (m->nrecs == m->cap) {
        int cap = m->cap ? m->cap * 2 : 16;
        Rec *n = realloc(m->recs, (size_t)cap * sizeof *n);
        if (!n) return;
        m->recs = n, m->cap = cap;
    }
    uint8_t *d = malloc(len);
    if (!d) return;
    memcpy(d, data, len);
    m->recs[m->nrecs++] = (Rec){off - NSO_HEADER, len, d};
}

// IPS ('PATCH' .. 'EOF', 3-byte offsets) or IPS32 ('IPS32' .. 'EEOF'); false: not one, or truncated
static bool parse_ips(const uint8_t *p, size_t n, Mod *m) {
    int width;
    const char *end;
    if (n >= 5 && !memcmp(p, "IPS32", 5)) width = 4, end = "EEOF";
    else if (n >= 5 && !memcmp(p, "PATCH", 5)) width = 3, end = "EOF";
    else return false;
    size_t el = strlen(end), pos = 5;
    int first = m->nrecs;
    for (;;) {
        if (pos + el <= n && !memcmp(p + pos, end, el)) return true;
        if (pos + width + 2 > n) break;
        uint64_t off = 0;
        for (int i = 0; i < width; i++) off = off << 8 | p[pos + i];
        uint32_t size = (uint32_t)p[pos + width] << 8 | p[pos + width + 1];
        pos += width + 2;
        if (size) {
            if (pos + size > n) break;
            add_rec(m, (int64_t)off, p + pos, size);
            pos += size;
        } else {
            if (pos + 3 > n) break;
            uint32_t count = (uint32_t)p[pos] << 8 | p[pos + 1];
            uint8_t *rle = malloc(count ? count : 1);
            if (!rle) break;
            memset(rle, p[pos + 2], count);
            add_rec(m, (int64_t)off, rle, count);
            free(rle);
            pos += 3;
        }
    }
    for (int i = first; i < m->nrecs; i++) free(m->recs[i].data);  // (a broken file: none of it)
    m->nrecs = first;
    return false;
}

static bool same_id(const char *a, const char *b) {  // build ids in hex, trailing zeros optional
    for (int i = 0; i < 64; i++) {
        char x = *a ? (char)tolower((unsigned char)*a++) : '0', y = *b ? (char)tolower((unsigned char)*b++) : '0';
        if (x != y) return false;
    }
    return !*a && !*b;
}

static bool hex_stem(const char *s, size_t n) {
    if (n < 16 || n > 64) return false;
    for (size_t i = 0; i < n; i++)
        if (!isxdigit((unsigned char)s[i])) return false;
    return true;
}

// 1: used, 0: for another build id (or none named), -1: unreadable
static int parse_pchtxt(char *text, const char *bid, Mod *m) {
    bool enabled = false, named = false;
    int64_t shift = 0;
    int first = m->nrecs;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *c = strstr(line, "//");
        if (c) *c = 0;
        while (isspace((unsigned char)*line)) line++;
        char *e = line + strlen(line);
        while (e > line && isspace((unsigned char)e[-1])) *--e = 0;
        if (!*line || *line == '#') continue;
        if (*line == '@') {
            if (!strncasecmp(line, "@nsobid-", 8)) {
                named = true;
                if (!same_id(line + 8, bid)) goto other;
            } else if (!strncasecmp(line, "@flag", 5)) {
                char key[32] = "";
                long long v = 0;
                if (sscanf(line + 5, "%31s %lli", key, &v) == 2 && !strcasecmp(key, "offset_shift")) shift = v;
            } else if (!strcasecmp(line, "@enabled")) enabled = true;
            else if (!strcasecmp(line, "@disabled")) enabled = false;
            else if (!strcasecmp(line, "@stop")) break;
            continue;
        }
        if (!enabled) continue;
        char *v = line;
        while (isxdigit((unsigned char)*v)) v++;
        if (v == line || !isspace((unsigned char)*v)) continue;
        int64_t off = (int64_t)strtoull(line, NULL, 16) + shift;
        while (isspace((unsigned char)*v)) v++;
        uint8_t buf[1024];
        size_t len = 0;
        if (*v == '"') {
            for (v++; *v && *v != '"' && len < sizeof buf - 1; v++) {
                char ch = *v;
                if (ch == '\\' && v[1]) {
                    v++;
                    ch = *v == 'n' ? '\n' : *v == 't' ? '\t' : *v == '0' ? 0 : *v == 'r' ? '\r' : *v;
                }
                buf[len++] = (uint8_t)ch;
            }
            buf[len++] = 0;
        } else {
            size_t n = 0;
            while (isxdigit((unsigned char)v[n])) n++;
            if (n % 2 || n / 2 > sizeof buf) continue;
            for (size_t i = 0; i < n; i += 2) {
                char h[3] = {v[i], v[i + 1], 0};
                buf[len++] = (uint8_t)strtoul(h, NULL, 16);
            }
        }
        add_rec(m, off, buf, (uint32_t)len);
    }
    if (named) return 1;
other:
    for (int i = first; i < m->nrecs; i++) free(m->recs[i].data);
    m->nrecs = first;
    return 0;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static const char *shown(const char *folder) { return folder[0] == '.' ? folder + 1 : folder; }
static int cmp_shown(const void *a, const void *b) { return strcmp(shown(*(char *const *)a), shown(*(char *const *)b)); }
static char g_dir[1100];  // the mods folder this boot read

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static void rom_add(const char *path, const char *host, int mod) {
    if (g_nrom == g_rom_cap) {
        int cap = g_rom_cap ? g_rom_cap * 2 : 256;
        RomEntry *n = realloc(g_rom, (size_t)cap * sizeof *n);
        if (!n) return;
        g_rom = n, g_rom_cap = cap;
    }
    g_rom[g_nrom].path = strdup(path), g_rom[g_nrom].host = strdup(host), g_rom[g_nrom++].mod = mod;
}

// every file under host (a mod's RomFS root) as rel/...
static void rom_walk(const char *host, const char *rel, int mod, int depth) {
    if (depth > 24) return;
    DIR *d = opendir(host);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "__MACOSX")) continue;
        char h[1400], r[1100];
        snprintf(h, sizeof h, "%s/%s", host, e->d_name);
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", e->d_name);
        struct stat st;
        if (stat(h, &st)) continue;
        if (S_ISDIR(st.st_mode)) rom_walk(h, r, mod, depth + 1);
        else if (S_ISREG(st.st_mode)) { rom_add(r, h, mod); g_mods[mod].info.romfs_files++; }
    }
    closedir(d);
}

static bool child_dir(const char *dir, const char *name, char *out, size_t cap) {  // (name ignoring case)
    DIR *d = opendir(dir);
    if (!d) return false;
    bool found = false;
    for (struct dirent *e; (e = readdir(d));)
        if (!strcasecmp(e->d_name, name)) {
            snprintf(out, cap, "%s/%s", dir, e->d_name);
            found = is_dir(out);
            if (found) break;
        }
    closedir(d);
    return found;
}

static bool is_reg_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static bool read_header_build_id(const char *path, bool is_nro, char out[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t h[0x60];
    bool ok = fread(h, 1, sizeof h, f) == sizeof h &&
              (is_nro ? !memcmp(h + 0x10, "NRO0", 4) : !memcmp(h, "NSO0", 4));
    fclose(f);
    if (!ok) return false;
    int n = 32;
    while (n > 0 && h[0x40 + n - 1] == 0) n--;
    for (int i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", h[0x40 + i]);
    out[2 * n] = 0;
    return n > 0;
}

static void check_nro_plugin(const char *path, int mod) {
    g_mods[mod].info.cobalt++;
    g_mods[mod].info.cobalt_plugins++;
    char bid[65];
    if (read_header_build_id(path, true, bid)) {
        if (!modlib_load() || !modlib_module_by_build_id(bid)) g_mods[mod].info.missing_plugins++;
    }
}

// a mod's game files: <dir>/romfs, <dir>/contents/<title id>/romfs, <dir>/atmosphere/contents/<title id>/romfs, or
// Cobalt's <dir>/Data (its root is the RomFS root); else the same one folder down. Cobalt parts are counted.
static void find_romfs(const char *dir, int mod, int depth) {
    char p[1400], q[1400];
    if (depth == 0) {
        snprintf(p, sizeof p, "%s/%s", dir, COBALT_TITLE_EXEFS);
        if (is_reg_file(p)) {
            g_mods[mod].info.is_cobalt = true;
            g_mods[mod].info.cobalt++;
            char bid[65];
            const ModLibModule *mm = modlib_load() ? modlib_module("subsdk9") : NULL;
            if (!read_header_build_id(p, false, bid) || !mm || strcmp(mm->build_id, bid) || mm->base != COBALT_BASE)
                g_mods[mod].info.missing_plugins++;
            else if (!skyline_hook_covered(MAIN_BASE + 0x40bc00ull))
                g_mods[mod].info.missing_plugins++;
            return;
        }
    }
    if (child_dir(dir, "romfs", p, sizeof p)) { rom_walk(p, "", mod, 0); return; }
    if ((child_dir(dir, "atmosphere", q, sizeof q) && child_dir(q, "contents", p, sizeof p)) ||
        child_dir(dir, "contents", p, sizeof p)) {
        if (child_dir(p, "0100A6301214E000", q, sizeof q) && child_dir(q, "romfs", p, sizeof p)) rom_walk(p, "", mod, 0);
        return;
    }
    if (child_dir(dir, "Data", p, sizeof p)) {
        char sa[1400], cat[1500], pd[1400];
        if (child_dir(p, "StreamingAssets", sa, sizeof sa)) {
            snprintf(cat, sizeof cat, "%s/aa/Switch/catalog.json", sa);
            bool has_cobalt_parts = cobalt_is_loaded() || is_reg_file(cat) || child_dir(dir, "patches", pd, sizeof pd);
            if (has_cobalt_parts) {
                // Cobalt serves <mod>/Data/StreamingAssets (including Addressables catalog.json bundles):
                // never overlay into native RomFS when Cobalt is active or when the mod carries Cobalt catalogs/patches.
                g_mods[mod].info.cobalt++;
                g_mods[mod].info.cobalt_patches++;
            } else {
                snprintf(q, sizeof q, "%s", p);
                const char *name = strrchr(q, '/') + 1;  // (keep the folder's own case: "Data")
                char rel[64];
                snprintf(rel, sizeof rel, "%s", name);
                rom_walk(p, rel, mod, 0);
            }
        }
    }
    if (child_dir(dir, "patches", p, sizeof p)) {
        g_mods[mod].info.cobalt++;
        g_mods[mod].info.cobalt_patches++;
    }
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "__MACOSX")) continue;
        size_t n = strlen(e->d_name);
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (n > 4 && !strcasecmp(e->d_name + n - 4, ".nro")) check_nro_plugin(p, mod);
        else if (!strcasecmp(e->d_name, "plugins") && is_dir(p)) {
            DIR *pd = opendir(p);
            for (struct dirent *f; pd && (f = readdir(pd));) {
                size_t k = strlen(f->d_name);
                if (k > 4 && !strcasecmp(f->d_name + k - 4, ".nro")) {
                    snprintf(q, sizeof q, "%s/%s", p, f->d_name);
                    check_nro_plugin(q, mod);
                }
            }
            if (pd) closedir(pd);
        } else if (depth == 0 && g_mods[mod].info.romfs_files == 0 && is_dir(p) && strcasecmp(e->d_name, "exefs") &&
                   strcasecmp(e->d_name, "exefs_patches") && strcasecmp(e->d_name, "patches"))
            find_romfs(p, mod, depth + 1);  // (a zip's own folder inside the mod's)
    }
    closedir(d);
}

static uint8_t *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = len >= 0 ? malloc((size_t)len + 1) : NULL;
    if (p && fread(p, 1, (size_t)len, f) != (size_t)len) { free(p); p = NULL; }
    fclose(f);
    if (p) p[len] = 0, *n = (size_t)len;
    return p;
}

static bool seen_before(Mod *m, const uint8_t *p, size_t len) {
    uint64_t h = 1469598103934665603ull ^ len;
    for (size_t i = 0; i < len; i++) h = (h ^ p[i]) * 1099511628211ull;
    for (int i = 0; i < m->nseen; i++)
        if (m->seen[i] == h) return true;
    if (m->nseen < (int)(sizeof m->seen / sizeof m->seen[0])) m->seen[m->nseen++] = h;
    return false;
}

// one folder of a mod: its files first, then its folders, each in name order (as tools/modpatch.py's os.walk)
static void walk(const char *dir, bool at_root, const char *bid, Mod *m) {
    DIR *d = opendir(dir);
    if (!d) return;
    char **names = NULL;
    int n = 0, cap = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "__MACOSX")) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char **nn = realloc(names, (size_t)cap * sizeof *nn);
            if (!nn) break;
            names = nn;
        }
        names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof *names, cmp_str);
    char path[1400];
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++) {
            snprintf(path, sizeof path, "%s/%s", dir, names[i]);
            bool sub = is_dir(path);
            if (pass == 1) {
                if (sub) walk(path, false, bid, m);
                continue;
            }
            if (sub) continue;
            const char *dot = strrchr(names[i], '.');
            if (!dot) continue;
            size_t stem = (size_t)(dot - names[i]);
            size_t len = 0;
            if (!strcasecmp(dot, ".ips")) {
                if (hex_stem(names[i], stem)) {
                    char id[65];
                    snprintf(id, sizeof id, "%.*s", (int)stem, names[i]);
                    if (!same_id(id, bid)) { m->info.ignored++; continue; }
                } else if (!at_root) {
                    continue;  // (Cobalt reads a named .ips only at the mod's root)
                }
                uint8_t *p = read_all(path, &len);
                if (p && seen_before(m, p, len)) { free(p); continue; }
                if (p && parse_ips(p, len, m)) m->info.files++;
                else m->info.ignored++, LOG("[mods] %s: %s isn't a readable IPS file\n", m->name, names[i]);
                free(p);
            } else if (!strcasecmp(dot, ".pchtxt")) {
                uint8_t *p = read_all(path, &len);
                if (p && seen_before(m, p, len)) { free(p); continue; }
                int r = p ? parse_pchtxt((char *)p, bid, m) : -1;
                if (r > 0) m->info.files++;
                else m->info.ignored++;
                free(p);
            }
        }
    for (int i = 0; i < n; i++) free(names[i]);
    free(names);
}

// ---- the final bytes of .text words (open addressing: module offset of the word -> bytes it gets)
typedef struct { int64_t key; uint8_t b[4], mask; bool used; } Word;
typedef struct { Word *t; size_t cap, n; } WordMap;

static Word *wm_get(WordMap *w, int64_t key, bool add) {
    if (add && (w->n + 1) * 2 > w->cap) {
        WordMap g = {calloc(w->cap ? w->cap * 2 : 1024, sizeof(Word)), w->cap ? w->cap * 2 : 1024, 0};
        if (!g.t) return NULL;
        for (size_t i = 0; i < w->cap; i++)
            if (w->t[i].used) *wm_get(&g, w->t[i].key, true) = w->t[i];
        free(w->t);
        *w = g;
    }
    if (!w->cap) return NULL;
    for (size_t h = (size_t)((uint64_t)key * 0x9E3779B97F4A7C15ull >> 20) & (w->cap - 1);; h = (h + 1) & (w->cap - 1)) {
        if (!w->t[h].used) {
            if (!add) return NULL;
            w->t[h].used = true, w->t[h].key = key, w->n++;
            return &w->t[h];
        }
        if (w->t[h].key == key) return &w->t[h];
    }
}

static void overlay(WordMap *w, const Mod *m, const Module *main) {
    for (int r = 0; r < m->nrecs; r++)
        for (uint32_t i = 0; i < m->recs[r].len; i++) {
            int64_t a = m->recs[r].off + i;
            if (a < (int64_t)main->text_off || a >= (int64_t)(main->text_off + main->text_size)) continue;
            Word *x = wm_get(w, a & ~3, true);
            if (!x) return;
            x->b[a & 3] = m->recs[r].data[i];
            x->mask |= (uint8_t)(1u << (a & 3));
        }
}

static uint32_t final_word(const Word *x, const Module *main, int64_t key) {
    uint8_t bs[4];
    memcpy(bs, (const uint8_t *)(uintptr_t)(main->base + (uint64_t)key), 4);  // (the original: not written yet)
    for (int i = 0; i < 4; i++)
        if (x->mask & (1u << i)) bs[i] = x->b[i];
    uint32_t v;
    memcpy(&v, bs, 4);
    return v;
}

static void rom_clear(void) {
    for (int i = 0; i < g_nrom; i++) free(g_rom[i].path), free(g_rom[i].host);
    free(g_rom);
    g_rom = NULL, g_nrom = g_rom_cap = 0;
}

static int rom_cmp(const void *a, const void *b) {
    const RomEntry *x = a, *y = b;
    int c = strcasecmp(x->path, y->path);
    return c ? c : (x->mod > y->mod) - (x->mod < y->mod);
}

static void clear(void) {
    rom_clear();
    for (int i = 0; i < g_nmods; i++) {
        for (int r = 0; r < g_mods[i].nrecs; r++) free(g_mods[i].recs[r].data);
        free(g_mods[i].recs);
    }
    memset(g_mods, 0, sizeof g_mods);
    g_nmods = 0;
}

void modpatch_apply(Module *main) {
    clear();
    const char *off = getenv("ENGAGE_MODS");
    if (off && !strcmp(off, "0")) return;
    cheatvm_mod_reset();  // (an in-place reboot loads them again)
    char *dir = g_dir;
    const char *env = getenv("LARECOMP_MODS");
    if (env && *env) snprintf(g_dir, sizeof g_dir, "%s", env);
    else snprintf(g_dir, sizeof g_dir, "%s/mods", rt_data_root());
    DIR *d = opendir(dir);
    if (!d) return;
    char *names[MAX_MODS];
    int n = 0;
    for (struct dirent *e; (e = readdir(d)) && n < MAX_MODS;) {
        char p[1400];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        size_t nl = strlen(e->d_name);
        bool is_zip = nl > 4 && !strcasecmp(e->d_name + nl - 4, ".zip") && is_reg_file(p);
        // (__MACOSX: the Finder's resource forks in zips made on a Mac, not a mod)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && *shown(e->d_name) && strcmp(shown(e->d_name), "__MACOSX") &&
            (is_dir(p) || is_zip))
            names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof *names, cmp_shown);
    for (int i = 0; i < n; i++) {
        Mod *m = &g_mods[g_nmods];
        memset(m, 0, sizeof *m);
        snprintf(m->name, sizeof m->name, "%s", shown(names[i]));
        snprintf(m->folder, sizeof m->folder, "%s", names[i]);
        m->info.name = m->name;
        m->info.on = names[i][0] != '.';
        char p[1400];
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        size_t nl = strlen(names[i]);
        if (nl > 4 && !strcasecmp(names[i] + nl - 4, ".zip") && is_reg_file(p)) {
            m->info.is_zip = true;
            m->info.cobalt++;
            m->info.cobalt_patches++;
        } else {
            walk(p, true, main->build_id, m);
            find_romfs(p, g_nmods, 0);
        }
        free(names[i]);
        if (m->info.files || m->info.ignored || m->info.romfs_files || m->info.cobalt) g_nmods++;
        else {  // (not a mod: drop the RomFS files it may have listed)
            while (g_nrom > 0 && g_rom[g_nrom - 1].mod == g_nmods) g_nrom--, free(g_rom[g_nrom].path), free(g_rom[g_nrom].host);
        }
    }

    bool cobalt_active = cobalt_is_loaded();
    bool cobalt_installed_on = false;
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].info.is_cobalt && g_mods[i].info.on) cobalt_installed_on = true;

    // which mods have all their code compiled in (each word as all the mods switched on leave it together, a switched-off
    // one's as it leaves them alone: tools/modpatch.py)
    WordMap all = {0};
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].info.on) overlay(&all, &g_mods[i], main);
    int64_t text_end = (int64_t)(main->text_off + main->text_size), size = (int64_t)main->size;
    for (int i = 0; i < g_nmods; i++) {
        Mod *m = &g_mods[i];
        WordMap mine = {0};
        overlay(&mine, m, main);
        for (int r = 0; r < m->nrecs; r++)
            for (uint32_t k = 0; k < m->recs[r].len; k++) {
                int64_t a = m->recs[r].off + k;
                if (a >= (int64_t)main->text_off && a < text_end) m->info.code_bytes++;
                else if (a >= 0 && a < size) m->info.data_bytes++;
            }
        for (size_t h = 0; h < mine.cap; h++) {
            if (!mine.t[h].used) continue;
            int64_t key = mine.t[h].key;
            uint32_t want = final_word(m->info.on ? wm_get(&all, key, false) : &mine.t[h], main, key), orig;
            memcpy(&orig, (const uint8_t *)(uintptr_t)(main->base + (uint64_t)key), 4);
            if (want != orig && !cheatvm_compiled(main->base + (uint64_t)key, want)) m->info.missing_words++;
        }
        free(mine.t);
        bool cobalt_usable = m->info.cobalt && (cobalt_active || cobalt_installed_on);
        if (m->info.is_cobalt) {
            m->info.status = !m->info.on ? MODPATCH_OFF
                           : (m->info.missing_plugins || !cobalt_active) ? MODPATCH_NEEDS_REBUILD : MODPATCH_APPLIED;
        } else if (!m->nrecs && !m->info.romfs_files && !cobalt_usable) {
            m->info.status = !m->info.on ? MODPATCH_OFF : MODPATCH_NOTHING;
        } else if (!m->info.on) {
            m->info.status = MODPATCH_OFF;
        } else if (m->info.missing_words || (cobalt_usable && (m->info.missing_plugins || !cobalt_active))) {
            m->info.status = MODPATCH_NEEDS_REBUILD;
        } else {
            m->info.status = MODPATCH_APPLIED;
        }
    }

    // the applied ones: their code words (from what they leave together), then their bytes into memory
    WordMap ok = {0};
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].info.status == MODPATCH_APPLIED) overlay(&ok, &g_mods[i], main);
    int nwords = 0, skipped = 0;
    struct { uint64_t addr; uint32_t word; } *words = ok.n ? malloc(ok.n * sizeof *words) : NULL;
    for (size_t h = 0; h < ok.cap && words; h++) {
        if (!ok.t[h].used) continue;
        int64_t key = ok.t[h].key;
        uint32_t want = final_word(&ok.t[h], main, key), orig;
        memcpy(&orig, (const uint8_t *)(uintptr_t)(main->base + (uint64_t)key), 4);
        if (want == orig) continue;
        if (!cheatvm_compiled(main->base + (uint64_t)key, want)) { skipped++; continue; }  // (overlap with an unapplied mod)
        words[nwords].addr = main->base + (uint64_t)key, words[nwords++].word = want;
    }
    free(ok.t);
    free(all.t);
    for (int i = 0; i < g_nmods; i++) {
        Mod *m = &g_mods[i];
        if (m->info.status == MODPATCH_APPLIED)
            for (int r = 0; r < m->nrecs; r++)
                for (uint32_t k = 0; k < m->recs[r].len; k++) {
                    int64_t a = m->recs[r].off + k;
                    if (a >= 0 && a < size) *(uint8_t *)(uintptr_t)(main->base + (uint64_t)a) = m->recs[r].data[k];
                }
        char cnote[96] = "";
        if (m->info.is_cobalt)
            snprintf(cnote, sizeof cnote, " (Cobalt loader%s)",
                     cobalt_active ? ": active" : (!m->info.on ? ": off" : ": needs rebuild"));
        else if (m->info.cobalt)
            snprintf(cnote, sizeof cnote, " (+ %d Cobalt plugin(s), %d patch(es))",
                     m->info.cobalt_plugins, m->info.cobalt_patches);
        LOG("[mods] %s: %d patch file(s)%s, code %d bytes, data %d bytes, %d game file(s)%s: %s\n", m->name,
            m->info.files, m->info.ignored ? " (+ some for other modules / versions, ignored)" : "", m->info.code_bytes,
            m->info.data_bytes, m->info.romfs_files, cnote,
            m->info.status == MODPATCH_APPLIED ? "applied"
            : m->info.status == MODPATCH_OFF ? (m->info.missing_words ? "off (its code isn't compiled in)" : "off")
            : m->info.status == MODPATCH_NOTHING ? (m->info.cobalt ? "inactive (Cobalt is off or not installed)"
                                                                   : "nothing for this game version")
                                                 : "NOT applied: needs rebuild (F1 > Quit > Close and Rebuild)");
    }
    for (int i = 0; i < nwords; i++) cheatvm_mod_word(words[i].addr, words[i].word);
    // the RomFS table: the applied mods' files, one per path, the last mod's
    int k = 0;
    for (int i = 0; i < g_nrom; i++) {
        if (g_mods[g_rom[i].mod].info.status == MODPATCH_APPLIED) g_rom[k++] = g_rom[i];
        else free(g_rom[i].path), free(g_rom[i].host);
    }
    g_nrom = k;
    qsort(g_rom, (size_t)g_nrom, sizeof *g_rom, rom_cmp);
    k = 0;
    for (int i = 0; i < g_nrom; i++) {
        if (i + 1 < g_nrom && !strcasecmp(g_rom[i].path, g_rom[i + 1].path)) {
            free(g_rom[i].path), free(g_rom[i].host);
            continue;
        }
        g_rom[k++] = g_rom[i];
    }
    g_nrom = k;
    if (g_nrom) LOG("[mods] %d game file(s) from mods\n", g_nrom);
    if (skipped) LOG("[mods] %d instruction(s) left as they were (shared with a mod that isn't applied)\n", skipped);
    free(words);
}

int modpatch_count(void) { return g_nmods; }

const char *modpatch_romfs_file(const char *path) {
    int lo = 0, hi = g_nrom - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcasecmp(path, g_rom[mid].path);
        if (!c) return g_rom[mid].host;
        if (c < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return NULL;
}

int modpatch_romfs_count(void) { return g_nrom; }

bool modpatch_romfs_entry(int i, const char **path, const char **host) {
    if (i < 0 || i >= g_nrom) return false;
    *path = g_rom[i].path, *host = g_rom[i].host;
    return true;
}

bool modpatch_info(int i, ModPatchInfo *out) {
    if (i < 0 || i >= g_nmods) return false;
    *out = g_mods[i].info;
    return true;
}

static bool set_one_mod(int i, bool on) {
    if (i < 0 || i >= g_nmods) return false;
    Mod *m = &g_mods[i];
    if (m->info.on == on) return true;
    char from[1300], to[1300];
    snprintf(from, sizeof from, "%s/%s", g_dir, m->folder);
    snprintf(to, sizeof to, "%s/%s%s", g_dir, on ? "" : ".", m->name);
#ifdef _WIN32
    fs_release_mod_handles(from);
    wchar_t wide_from[1300], wide_to[1300];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, from, -1, wide_from, 1300) ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, to, -1, wide_to, 1300) ||
        !MoveFileW(wide_from, wide_to)) {
        LOG("[mods] couldn't rename %s to %s (Win32 error %lu)\n", from, to, GetLastError());
        return false;
    }
    fs_remap_mod_handles(from, to);
#else
    struct stat st;
    if (!stat(to, &st) || rename(from, to)) {
        LOG("[mods] couldn't rename %s to %s\n", from, to);
        return false;
    }
#endif
    snprintf(m->folder, sizeof m->folder, "%s%s", on ? "" : ".", m->name);
    m->info.on = on;
    m->info.pending = on != (m->info.status == MODPATCH_APPLIED);  // (one that wasn't applied: nothing to undo)
    LOG("[mods] %s switched %s (from the next boot)\n", m->name, on ? "on" : "off");
    return true;
}

bool modpatch_is_cobalt_companion(const ModPatchInfo *mod) {
#ifdef _WIN32
    return mod->is_zip && !strcasecmp(mod->name, "Skill-Mod.zip");
#else
    (void)mod;
    return false;
#endif
}

bool modpatch_set_on(int i, bool on) {
    if (i < 0 || i >= g_nmods) return false;
    if (!g_mods[i].info.is_cobalt) return set_one_mod(i, on);
    int companion = -1;
    for (int j = 0; j < g_nmods; j++) {
        if (!modpatch_is_cobalt_companion(&g_mods[j].info)) continue;
        if (companion >= 0) return false; // Both enabled and disabled copies exist.
        companion = j;
    }
    if (companion < 0) return set_one_mod(i, on);
    bool previously_on = g_mods[companion].info.on;
    if (!set_one_mod(companion, on)) return false;
    if (set_one_mod(i, on)) return true;
    if (!set_one_mod(companion, previously_on))
        LOG("[mods] could not restore Skill-Mod after Cobalt toggle failed\n");
    return false;
}

int modpatch_needs_rebuild(void) {
    bool cobalt_on = cobalt_is_loaded();
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].info.is_cobalt && g_mods[i].info.on) cobalt_on = true;
    int n = 0;
    for (int i = 0; i < g_nmods; i++) {
        const ModPatchInfo *mi = &g_mods[i].info;
        if (!mi->on) continue;
        bool cobalt_pending = mi->is_cobalt && cobalt_is_loaded() &&
                              (skyline_missing_hooks() > 0 || skyline_missing_inline_hooks() > 0 ||
                               skyline_missing_words() > 0);
        bool mod_cobalt_rb = cobalt_on && mi->missing_plugins > 0;
        if (mi->missing_words > 0 || mod_cobalt_rb || mi->status == MODPATCH_NEEDS_REBUILD || cobalt_pending)
            n++;
    }
    return n;
}
