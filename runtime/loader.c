// NSO loading, relocation, and symbol resolution.
#include <stdlib.h>
#include <string.h>

#include "rt.h"
#include "hle/cobalt.h"
#include "hle/modpatch.h"

Module g_modules[MAX_MODULES];
int g_nmodules;

enum { DT_NULL = 0, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
       DT_JMPREL = 23, DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28 };
enum { R_ABS64 = 257, R_GLOB_DAT = 1025, R_JUMP_SLOT = 1026, R_RELATIVE = 1027 };

typedef struct { uint32_t name; uint8_t info, other; uint16_t shndx; uint64_t value, size; } Elf64Sym;
typedef struct { uint64_t off, info; int64_t addend; } Elf64Rela;

static size_t lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {
    const uint8_t *s = src, *se = src + srclen;
    uint8_t *d = dst, *de = dst + dstlen;
    while (s < se) {
        uint8_t tok = *s++;
        size_t lit = tok >> 4;
        if (lit == 15) { uint8_t b; do { b = *s++; lit += b; } while (b == 255); }
        if (d + lit > de || s + lit > se) break;
        memcpy(d, s, lit);
        d += lit; s += lit;
        if (s >= se) break;
        size_t off = s[0] | (s[1] << 8);
        s += 2;
        size_t ml = tok & 15;
        if (ml == 15) { uint8_t b; do { b = *s++; ml += b; } while (b == 255); }
        ml += 4;
        uint8_t *m = d - off;
        if (m < dst || d + ml > de) break;
        while (ml--) *d++ = *m++;
    }
    return d - dst;
}

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len);
    fread(p, 1, *len, f);
    fclose(f);
    return p;
}

static void parse_mod0(Module *m) {
    uint64_t base = m->base;
    uint32_t mod0 = *(uint32_t *)(base + 4);
    uint64_t mod = base + mod0;
    m->dynamic = mod + *(int32_t *)(mod + 4);
    for (uint64_t *d = (uint64_t *)m->dynamic; d[0] != DT_NULL; d += 2) {
        switch (d[0]) {
        case DT_SYMTAB: m->symtab = base + d[1]; break;
        case DT_STRTAB: m->strtab = base + d[1]; break;
        case DT_HASH: m->nsyms = *(uint32_t *)(base + d[1] + 4); break;
        case 12: m->init = base + d[1]; break;  // DT_INIT
        case 13: m->fini = base + d[1]; break;  // DT_FINI
        case DT_INIT_ARRAY: m->init_array = base + d[1]; break;
        case DT_INIT_ARRAYSZ: m->init_array_sz = d[1]; break;
        case DT_FINI_ARRAY: m->fini_array = base + d[1]; break;
        case DT_FINI_ARRAYSZ: m->fini_array_sz = d[1]; break;
        }
    }
}

static void load_nso(Module *m, const char *path, uint64_t base) {
    size_t len;
    uint8_t *raw = read_file(path, &len);
    if (!raw || memcmp(raw, "NSO0", 4)) FATAL("cannot load %s\n", path);
    uint32_t flags = *(uint32_t *)(raw + 0xC);
    uint32_t seg[3][3];  // file_off, mem_off, size
    for (int i = 0; i < 3; i++) memcpy(seg[i], raw + 0x10 + i * 0x10, 12);
    uint32_t bss = *(uint32_t *)(raw + 0x3C);
    uint64_t size = (seg[2][1] + seg[2][2] + bss + 0x3FFF) & ~0x3FFFull;
    plat_commit(base, size);  // inside the guest window: zero-filled, read/write
    for (int i = 0; i < 3; i++) {
        uint32_t csize = *(uint32_t *)(raw + 0x60 + i * 4);
        uint8_t *dst = (uint8_t *)base + seg[i][1];
        if (flags & (1 << i)) {
            size_t got = lz4_decompress(raw + seg[i][0], csize, dst, seg[i][2]);
            if (got != seg[i][2]) FATAL("lz4 %s seg %d: %zu != %u\n", path, i, got, seg[i][2]);
        } else {
            memcpy(dst, raw + seg[i][0], seg[i][2]);
        }
    }
    int idn = 32;
    while (idn > 0 && raw[0x40 + idn - 1] == 0) idn--;
    for (int i = 0; i < idn; i++) snprintf(m->build_id + 2 * i, 3, "%02x", raw[0x40 + i]);
    m->build_id[2 * idn] = 0;
    free(raw);
    m->base = base;
    m->size = size;
    m->text_off = seg[0][1]; m->text_size = seg[0][2];
    m->ro_off = seg[1][1];   m->ro_size = seg[1][2];
    m->data_off = seg[2][1]; m->data_size = seg[2][2] + bss;
    parse_mod0(m);
    LOG("loaded %-5s at %llx size %llx syms %llu\n", m->name, base, size, m->nsyms);
}

static Elf64Sym *sym(Module *m, uint64_t i) { return (Elf64Sym *)m->symtab + i; }
static const char *symname(Module *m, Elf64Sym *s) { return (const char *)(m->strtab + s->name); }

uint64_t loader_module_symbol(const Module *m, const char *name) {
    if (!m || !name) return 0;
    for (uint64_t i = 1; i < m->nsyms; i++) {
        Elf64Sym *s = (Elf64Sym *)m->symtab + i;
        if (s->shndx && !strcmp((const char *)(m->strtab + s->name), name)) return m->base + s->value;
    }
    return 0;
}

uint64_t loader_find_symbol(const char *name) {
    for (int mi = 0; mi < g_nmodules; mi++) {
        uint64_t a = loader_module_symbol(&g_modules[mi], name);
        if (a) return a;
    }
    return 0;
}

const char *loader_symbol_at(uint64_t addr, uint64_t *offset) {
    const char *best = NULL;
    uint64_t best_addr = 0;
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        if (addr < m->base || addr >= m->base + m->size) continue;
        for (uint64_t i = 1; i < m->nsyms; i++) {
            Elf64Sym *s = sym(m, i);
            uint64_t a = m->base + s->value;
            if (s->shndx && (s->info & 0xF) == 2 && a <= addr && a > best_addr) {
                best = symname(m, s);
                best_addr = a;
            }
        }
    }
    if (offset) *offset = addr - best_addr;
    return best;
}

static bool hle_plt_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("ENGAGE_HLE_PLT");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

__attribute__((weak)) bool hle_libc_fast_owns(const char *name);

static uint64_t resolve(Module *m, uint32_t symidx, bool is_plt) {
    Elf64Sym *s = sym(m, symidx);
    const char *name = symname(m, s);
    if (s->shndx) {
        if (is_plt && hle_plt_on() && strcmp(m->name, "subsdk0") != 0 &&
            (!hle_libc_fast_owns || hle_libc_fast_owns(name)) &&
            (s->info & 0xf) == 2 && (s->info >> 4) != 0 && (s->other & 3) == 0) {
            HostFn impl = hle_lookup_impl(name);
            if (impl) return hle_register(name, impl);
        }
        // Engage defines its own C++ allocation operators. SDK libc++ calls
        // them through default-visible weak PLT entries, which the main NSO
        // can override. Local and protected definitions keep their bindings.
        if ((s->info >> 4) == 2 && (s->other & 3) == 0) {
            for (int mi = 0; mi < g_nmodules; mi++) {
                Module *candidate = &g_modules[mi];
                for (uint64_t i = 1; i < candidate->nsyms; i++) {
                    Elf64Sym *export = sym(candidate, i);
                    unsigned bind = export->info >> 4, vis = export->other & 3;
                    if (export->shndx && (bind == 1 || bind == 2) && (vis == 0 || vis == 3)
                        && !strcmp(symname(candidate, export), name))
                        return candidate->base + export->value;
                }
            }
        }
        return m->base + s->value;
    }
    if (m->base >= COBALT_BASE) {  // SDK functions the host serves Cobalt and its plugins alone (runtime/hle/cobalt.c)
        HostFn own = cobalt_import(name);
        if (own) {
            char tagged[300];
            snprintf(tagged, sizeof tagged, "cobalt:%s", name);
            return hle_register(tagged, own);
        }
    }
    HostFn impl = hle_lookup_impl(name);
    if (impl) return hle_register(name, impl);  // host implementation wins over the guest SDK's
    uint64_t a = loader_find_symbol(name);
    if (a) return a;
    if ((s->info >> 4) == 2) return 0;  // weak undefined
    return hle_register(name, NULL);
}

static void relocate(Module *m) {
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0;
    for (uint64_t *d = (uint64_t *)m->dynamic; d[0] != DT_NULL; d += 2) {
        if (d[0] == DT_RELA) rela = m->base + d[1];
        if (d[0] == DT_RELASZ) relasz = d[1];
        if (d[0] == DT_JMPREL) jmprel = m->base + d[1];
        if (d[0] == DT_PLTRELSZ) pltsz = d[1];
    }
    int unresolved = 0;
    for (int pass = 0; pass < 2; pass++) {
        Elf64Rela *r = (Elf64Rela *)(pass ? jmprel : rela);
        uint64_t n = (pass ? pltsz : relasz) / sizeof(Elf64Rela);
        for (uint64_t i = 0; i < n; i++) {
            uint64_t *where = (uint64_t *)(m->base + r[i].off);
            uint32_t type = (uint32_t)r[i].info, si = r[i].info >> 32;
            switch (type) {
            case R_RELATIVE: *where = m->base + r[i].addend; break;
            case R_ABS64:
            case R_GLOB_DAT:
            case R_JUMP_SLOT: {
                uint64_t s = resolve(m, si, pass == 1);
                *where = s ? s + r[i].addend : 0;
                if (s >= HLE_BASE && s < HLE_BASE + HLE_SIZE) unresolved++;
                break;
            }
            default: FATAL("%s: reloc type %u\n", m->name, type);
            }
        }
    }
    LOG("relocated %-5s (%d imports bound to host stubs)\n", m->name, unresolved);
}

Module *loader_add_module(const char *name, const char *path, uint64_t base) {
    if (g_nmodules == MAX_MODULES) FATAL("too many modules: %s\n", path);
    Module *m = &g_modules[g_nmodules++];
    memset(m, 0, sizeof *m);
    m->name = name;
    load_nso(m, path, base);
    return m;
}

Module *loader_add_nro(const char *name, const void *image, uint64_t size, uint64_t bss_size, uint64_t base) {
    for (int i = 0; i < g_nmodules; i++)
        if (g_modules[i].base == base) return &g_modules[i];
    if (g_nmodules == MAX_MODULES) FATAL("too many modules: %s\n", name);
    const uint8_t *raw = (const uint8_t *)image;
    if (memcmp(raw + 0x10, "NRO0", 4)) FATAL("not an NRO: %s\n", name);
    uint32_t seg[3][2];
    for (int i = 0; i < 3; i++) memcpy(seg[i], raw + 0x20 + i * 8, 8);
    uint64_t total = (size + bss_size + 0x3FFFull) & ~0x3FFFull;
    plat_commit(base, total);
    memcpy((void *)(uintptr_t)base, raw, (size_t)size);
    if (total > size) memset((uint8_t *)(uintptr_t)base + size, 0, (size_t)(total - size));
    Module *m = &g_modules[g_nmodules++];
    memset(m, 0, sizeof *m);
    m->name = name;
    m->base = base;
    m->size = total;
    m->text_off = seg[0][0]; m->text_size = seg[0][1];
    m->ro_off = seg[1][0];   m->ro_size = seg[1][1];
    m->data_off = seg[2][0]; m->data_size = seg[2][1] + bss_size;
    int idn = 32;
    while (idn > 0 && raw[0x40 + idn - 1] == 0) idn--;
    for (int i = 0; i < idn; i++) snprintf(m->build_id + 2 * i, 3, "%02x", raw[0x40 + i]);
    m->build_id[2 * idn] = 0;
    parse_mod0(m);
    LOG("loaded NRO %-16s at %llx size %llx syms %llu\n", m->name, base, total, m->nsyms);
    relocate(m);
    dispatch_init();  // register this plugin's recompiled function table from engagemods.so
    return m;
}

void loader_load(const char *exefs) {
    char path[1024];
    static const struct { const char *name; uint64_t base; } mods[] = {
        {"main", MAIN_BASE}, {"sdk", SDK_BASE}, {"subsdk0", SUBSDK0_BASE}};
    for (unsigned i = 0; i < sizeof mods / sizeof *mods; i++) {
        Module *m = &g_modules[g_nmodules++];
        m->name = mods[i].name;
        snprintf(path, sizeof path, "%s/%s", exefs, m->name);
        load_nso(m, path, mods[i].base);
    }
    cobalt_load();  // Cobalt's module, if the player installed it (runtime/hle/cobalt.c)
    modpatch_apply(&g_modules[0]);  // code mods (<data root>/mods), before relocation as Atmosphere patches
    for (int i = 0; i < g_nmodules; i++) relocate(&g_modules[i]);
}
