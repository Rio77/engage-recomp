// Guest address -> recompiled function lookup, and host (HLE) function registry.
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gamelib.h"
#include "hle.h"
#include "hle/skyline.h"
#include "modlib.h"

#define DISPATCH_PAGE_SHIFT 14u
#define DISPATCH_PAGE_SIZE  (1u << DISPATCH_PAGE_SHIFT)
#define DISPATCH_PAGE_MASK  (DISPATCH_PAGE_SIZE - 1u)

typedef struct {
    const uint64_t *addrs;
    const GuestFn *fns;
    uint64_t count, lo, hi;
    uint32_t **pages;
    uint64_t npages;
} FnTable;
#define NTABLES (3 + MAX_MODULES)  // the game's modules, then the mods' (runtime/modlib.c)
static FnTable tables[NTABLES];

// HLE stubs live at fake addresses HLE_BASE + 16*i
#define MAX_HLE 4096
typedef struct { const char *name; HostFn fn; } HleSlot;
static HleSlot hle_slots[MAX_HLE];
static int hle_count;

// Overrides of recompiled guest functions (by address)
#define MAX_OVERRIDE 1024
static struct { uint64_t addr; HostFn fn; const char *name; } overrides[MAX_OVERRIDE];
static int override_count;

// Host implementations registered by name (runtime/hle/*.c fill this via HLE_FUNC)
typedef struct { const char *name; HostFn fn; } HleImpl;
#ifdef __APPLE__
extern const HleImpl __start_hle_impls[] __asm__("section$start$__DATA$__hle_impls");
extern const HleImpl __stop_hle_impls[] __asm__("section$end$__DATA$__hle_impls");
#elif defined(__linux__)
extern const HleImpl __start_hle_impls[], __stop_hle_impls[];  // (ELF: defined by the linker)
#else
// PE/COFF: the linker sorts .hle$a < .hle$m (entries, hle.h) < .hle$z by the text after '$'.
__attribute__((section(".hle$a"), used)) static const HleImpl __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImpl __stop_hle_impls[1];
#endif

__attribute__((weak)) bool hle_libc_fast_allow(const char *name);

HostFn hle_lookup_impl(const char *name) {
    const char *skip = getenv("LARECOMP_HLE_SKIP");  // debugging: disable HLE for names containing this
    if (skip && strstr(name, skip)) return NULL;
    if (hle_libc_fast_allow && !hle_libc_fast_allow(name)) return NULL;
    const HleImpl *start = __start_hle_impls, *stop = __stop_hle_impls;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    for (const HleImpl *p = start; p < stop; p++)
        if (p->name && !strcmp(p->name, name)) return p->fn;
    return NULL;
}

static void hle_unimplemented(Cpu *c);

uint64_t hle_register(const char *name, HostFn fn) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;  // (Cobalt's hooks register trampolines as the game runs)
    pthread_mutex_lock(&m);
    for (int i = 0; i < hle_count; i++)
        if (!strcmp(hle_slots[i].name, name)) { pthread_mutex_unlock(&m); return HLE_BASE + 16ull * i; }
    if (hle_count == MAX_HLE) FATAL("too many HLE stubs\n");
    int i = hle_count;
    hle_slots[i].name = strdup(name);
    hle_slots[i].fn = fn;
    __atomic_store_n(&hle_count, i + 1, __ATOMIC_RELEASE);  // (the slot before the count: dispatch_slow reads it)
    pthread_mutex_unlock(&m);
    return HLE_BASE + 16ull * i;
}

void hle_override(uint64_t addr, HostFn fn, const char *name) {
    for (int i = 0; i < override_count; i++) {
        if (overrides[i].addr == addr) {
            overrides[i].fn = fn;
            overrides[i].name = name;
            dispatch_forget(addr);
            return;
        }
    }
    if (override_count == MAX_OVERRIDE) FATAL("too many overrides\n");
    overrides[override_count].addr = addr;
    overrides[override_count].fn = fn;
    overrides[override_count].name = name;
    override_count++;
    dispatch_forget(addr);
}

void hle_override_remove(uint64_t addr) {
    for (int i = 0; i < override_count; i++) {
        if (overrides[i].addr == addr) {
            overrides[i] = overrides[--override_count];
            dispatch_forget(addr);
            return;
        }
    }
}

static __thread uint64_t unimpl_pc;
static int unimpl_counts[MAX_HLE];
static void hle_unimplemented(Cpu *c) {
    int i = (int)((unimpl_pc - HLE_BASE) / 16);
    if (unimpl_counts[i]++ < 3)
        LOG("[hle] UNIMPLEMENTED %s (x0=%llx x1=%llx lr=%llx) -> returning 0\n", hle_slots[i].name, c->x[0],
            c->x[1], c->x[30]);
    c->x[0] = 0;
}

uint64_t guest_sym(const char *name) {
    // small cache: callers pass string literals, so pointer identity is a good key
    static struct { const char *name; uint64_t addr; } cache[64];
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64 && cache[i].name; i++)
        if (cache[i].name == name) { uint64_t a = cache[i].addr; pthread_mutex_unlock(&m); return a; }
    pthread_mutex_unlock(&m);
    uint64_t a = loader_find_symbol(name);
    if (!a) FATAL("guest symbol %s not found\n", name);
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64; i++) if (!cache[i].name) { cache[i].name = name; cache[i].addr = a; break; }
    pthread_mutex_unlock(&m);
    return a;
}

static uint64_t hle_next = HLE_HEAP;
RT_ON_RESET(hle_heap_reset) { hle_next = HLE_HEAP; }  // (guest memory, wiped by the reboot)

void *hle_alloc(uint64_t size) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    uint64_t a = hle_next;
    hle_next += (size + 63) & ~63ull;
    if (hle_next > HLE_HEAP + HLE_HEAP_SIZE) FATAL("HLE heap exhausted\n");
    pthread_mutex_unlock(&m);
    plat_commit(a, size);
    memset((void *)a, 0, size);
    return (void *)a;
}

static void build_table_index(FnTable *ft) {
    if (!ft->count || ft->hi < ft->lo || ((ft->hi - ft->lo) >> 2) > (128ull << 20)) return;
    uint64_t ninsns = ((ft->hi - ft->lo) >> 2) + 1u;
    uint64_t npages = (ninsns + DISPATCH_PAGE_SIZE - 1u) >> DISPATCH_PAGE_SHIFT;
    uint32_t **pages = calloc((size_t)npages, sizeof *pages);
    if (!pages) return;
    for (uint64_t i = 0; i < ft->count; i++) {
        uint64_t a = ft->addrs[i];
        if (a < ft->lo || a > ft->hi || (a & 3u)) continue;
        uint64_t rel = (a - ft->lo) >> 2;
        uint64_t pg = rel >> DISPATCH_PAGE_SHIFT;
        if (!pages[pg]) {
            pages[pg] = calloc(DISPATCH_PAGE_SIZE, sizeof(uint32_t));
            if (!pages[pg]) continue;
        }
        pages[pg][rel & DISPATCH_PAGE_MASK] = (uint32_t)(i + 1u);
    }
    ft->pages = pages;
    ft->npages = npages;
}

static unsigned g_dcache_mask = (1u << 11) - 1u;  // default 2048 2-way sets = 4096 entries = 64 KB (ENGAGE_DCACHE_BITS)
static int g_dcache_2way = 1;                     // A/B toggle: ENGAGE_DCACHE_2WAY=0 -> legacy 1-way direct-mapped

// The mods' modules loaded this boot (runtime/modlib.c): a table each, kept for the next boots (the library stays).
static void add_mod_tables(void) {
    for (int i = 3; i < g_nmodules; i++) {
        const ModLibModule *mm = modlib_module(g_modules[i].name);
        if (!mm || !*mm->count) continue;
        int t = 3;
        while (t < NTABLES && tables[t].count && tables[t].addrs != mm->addrs) t++;
        if (t == NTABLES || tables[t].count) continue;  // (no room, or already there)
        uint64_t n = *mm->count;
        tables[t] = (FnTable){mm->addrs, mm->fns, n, mm->addrs[0], mm->addrs[n - 1], NULL, 0};
        build_table_index(&tables[t]);
        LOG("[dispatch] %s: %llu functions\n", mm->name, (unsigned long long)n);
    }
}

void dispatch_init(void) {  // (after gamelib_load)
    static bool built;
    if (built) { add_mod_tables(); return; }
    const char *tw_env = getenv("ENGAGE_DCACHE_2WAY");
    g_dcache_2way = (!tw_env || atoi(tw_env) != 0) ? 1 : 0;
    const char *bits_env = getenv("ENGAGE_DCACHE_BITS");
    if (bits_env && bits_env[0]) {
        int b = atoi(bits_env);
        if (g_dcache_2way) {
            if (b < 8) b = 8;
            if (b > 13) b = 13;
        } else {
            if (b < 10) b = 10;
            if (b > 13) b = 13;
        }
        g_dcache_mask = (1u << b) - 1u;
    } else {
        g_dcache_mask = g_dcache_2way ? ((1u << 11) - 1u) : ((1u << 13) - 1u);
    }
    const GameLibTables *g = gamelib_tables();
    uint64_t nm = *g->main_count, ns = *g->sdk_count;
    tables[0] = (FnTable){g->main_addrs, g->main_fns, nm, g->main_addrs[0], g->main_addrs[nm - 1], NULL, 0};
    tables[1] = (FnTable){g->sdk_addrs, g->sdk_fns, ns, g->sdk_addrs[0], g->sdk_addrs[ns - 1], NULL, 0};
    uint64_t n0 = *g->sub0_count;
    if (n0) tables[2] = (FnTable){g->sub0_addrs, g->sub0_fns, n0, g->sub0_addrs[0], g->sub0_addrs[n0 - 1], NULL, 0};
    for (int t = 0; t < NTABLES; t++) build_table_index(&tables[t]);
    built = true;
    add_mod_tables();
}

GuestFn dispatch_lookup(uint64_t addr) {
    for (int t = 0; t < NTABLES; t++) {
        FnTable *ft = &tables[t];
        if (!ft->count || addr < ft->lo || addr > ft->hi) continue;
        if (ft->pages && !(addr & 3u)) {
            uint64_t rel = (addr - ft->lo) >> 2;
            uint64_t pg = rel >> DISPATCH_PAGE_SHIFT;
            if (pg < ft->npages && ft->pages[pg]) {
                uint32_t idx = ft->pages[pg][rel & DISPATCH_PAGE_MASK];
                if (idx) return ft->fns[idx - 1u];
                return NULL;
            }
        }
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) return ft->fns[lo];
    }
    return NULL;
}

// 2-way set-associative thread-local cache in front of the O(1) module index.
// Each 32-byte set packs both ways into half a 64-byte cache line (zero extra cache-line fetches for way 1).
#define DCACHE_MAX 8192
typedef struct __attribute__((aligned(32))) {
    uint64_t addr0, addr1;
    GuestFn fn0, fn1;
} DcacheSet;
static __thread DcacheSet dcache[DCACHE_MAX];

static inline unsigned dcache_slot(uint64_t pc) {
    return (unsigned)((pc >> 2) ^ (pc >> 14)) & g_dcache_mask;
}

static inline void dcache_insert(unsigned h, uint64_t pc, GuestFn f) {
    DcacheSet *s = &dcache[h];
    if (g_dcache_2way && s->addr0 && s->addr0 != pc) {
        s->fn1 = s->fn0;
        s->addr1 = s->addr0;
    }
    s->fn0 = f;
    s->addr0 = pc;
}

static inline bool hle_dcache_on(void) {
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) {
        const char *e = getenv("ENGAGE_HLE_DCACHE");
        on = (!e || atoi(e) != 0) ? 1 : 0;
    }
    return on != 0;
}

// Every thread's cache, so a hook (runtime/hle/skyline.c) can make them all forget the address it redirects.
#define MAX_DCACHES 1024
static DcacheSet *dcaches[MAX_DCACHES];
static int ndcaches;
static bool dcaches_overflow;
static pthread_mutex_t dcaches_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t dcache_key;
static pthread_once_t dcache_key_once = PTHREAD_ONCE_INIT;
static __thread bool dcache_known;

static void dcache_gone(void *p) {  // (a thread ends)
    pthread_mutex_lock(&dcaches_lock);
    for (int i = 0; i < ndcaches; i++)
        if (dcaches[i] == p) { dcaches[i] = dcaches[--ndcaches]; break; }
    pthread_mutex_unlock(&dcaches_lock);
}
static void dcache_key_make(void) { pthread_key_create(&dcache_key, dcache_gone); }

static void dcache_register(void) {
    dcache_known = true;
    pthread_once(&dcache_key_once, dcache_key_make);
    pthread_setspecific(dcache_key, dcache);
    pthread_mutex_lock(&dcaches_lock);
    if (ndcaches < MAX_DCACHES) dcaches[ndcaches++] = dcache;
    else dcaches_overflow = true;
    pthread_mutex_unlock(&dcaches_lock);
}

void dispatch_forget(uint64_t pc) {
    unsigned h = dcache_slot(pc);
    pthread_mutex_lock(&dcaches_lock);
    for (int i = 0; i < ndcaches; i++) {
        if (__atomic_load_n(&dcaches[i][h].addr0, __ATOMIC_RELAXED) == pc)
            __atomic_store_n(&dcaches[i][h].addr0, 0, __ATOMIC_RELAXED);
        if (__atomic_load_n(&dcaches[i][h].addr1, __ATOMIC_RELAXED) == pc)
            __atomic_store_n(&dcaches[i][h].addr1, 0, __ATOMIC_RELAXED);
    }
    if (dcaches_overflow) LOG("[dispatch] too many threads: %llx may still run unhooked\n", (unsigned long long)pc);
    pthread_mutex_unlock(&dcaches_lock);
}

HostFn dispatch_original(uint64_t addr) {
    if (addr >= HLE_BASE && addr < HLE_BASE + HLE_SIZE) {
        int i = (int)((addr - HLE_BASE) / 16);
        return i < hle_count ? hle_slots[i].fn : NULL;
    }
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == addr) return overrides[i].fn;
    return dispatch_lookup(addr);
}

// A hooked address (runtime/hle/skyline.c): its replacement runs, with the caller's return address.
static void hook_enter(Cpu *c) {
    uint64_t r = skyline_redirect(c->pc);
    if (!r) {  // (unhooked since: the reset of an in-place reboot)
        HostFn f = dispatch_original(c->pc);
        if (!f) FATAL("no function at %llx\n", (unsigned long long)c->pc);
        __attribute__((musttail)) return f(c);
    }
    c->pc = r;
    __attribute__((musttail)) return rt_dispatch(c);
}

__attribute__((noinline)) static GuestFn dispatch_slow(Cpu *c) {
    uint64_t pc = c->pc;
    unsigned h = dcache_slot(pc);
    if (__builtin_expect(!dcache_known, 0)) dcache_register();
    if (__builtin_expect(skyline_hook_count() != 0, 0) && skyline_hooked(pc)) {
        dcache_insert(h, pc, hook_enter);
        return hook_enter;
    }
    if (pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE) {
        rt_unwind_point();
        int i = (int)((pc - HLE_BASE) / 16);
        if (i < hle_count) {
            if (hle_slots[i].fn) {
                if (hle_dcache_on()) dcache_insert(h, pc, hle_slots[i].fn);
                return hle_slots[i].fn;
            }
            unimpl_pc = pc;
            return hle_unimplemented;
        }
    }
    for (int i = 0; i < override_count; i++) {
        if (overrides[i].addr == pc) {
            if (hle_dcache_on()) dcache_insert(h, pc, overrides[i].fn);
            return overrides[i].fn;
        }
    }
    GuestFn f = dispatch_lookup(pc);
    if (!f) {
        uint64_t off;
        const char *s = loader_symbol_at(c->x[30], &off);
        FATAL("no function at %llx (lr=%llx %s+%llx)\n", pc, c->x[30], s ? s : "?", off);
    }
    dcache_insert(h, pc, f);
    return f;
}

// A cache miss / an HLE call: looked up, then tail-called. Kept out of rt_dispatch so the cached path needs no stack
// frame: with the lookup inlined, every guest indirect call saved and restored registers on the way through (it was
// 17% of the game thread's samples in Mabe on an M-series Mac, with the macOS TLS call).
__attribute__((noinline, cold)) static void dispatch_miss(Cpu *c) {
    GuestFn f = dispatch_slow(c);
    __attribute__((musttail)) return f(c);
}

__attribute__((noinline, cold)) static void dispatch_unwind_and_go(Cpu *c) {
    rt_unwind_point();
    __attribute__((musttail)) return dispatch_miss(c);
}

// Always tail-calls, so chains of indirect jumps don't grow the host stack.
void rt_dispatch(Cpu *c) {
    if (__builtin_expect(g_rt_unwind != 0, 0))
        __attribute__((musttail)) return dispatch_unwind_and_go(c);
    uint64_t pc = c->pc;
    unsigned h = dcache_slot(pc);
    if (__builtin_expect(dcache[h].addr0 == pc, 1)) {
        GuestFn f = dcache[h].fn0;
        __attribute__((musttail)) return f(c);
    }
    if (g_dcache_2way && __builtin_expect(dcache[h].addr1 == pc, 1)) {
        GuestFn f = dcache[h].fn1;
        __attribute__((musttail)) return f(c);
    }
    __attribute__((musttail)) return dispatch_miss(c);
}

void guest_call(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    rt_dispatch(c);
    c->x[30] = lr;
}

// Host pc -> recompiled guest function containing it ("f_<addr>"), for hosts without symbol lookup.
static int cmp_host(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    static uint64_t (*byhost)[2];  // {host address, guest address}, sorted by host address
    static uint64_t n;
    static __thread char name[32];
    if (!byhost) {
        uint64_t total = 0, k = 0;
        for (int t = 0; t < NTABLES; t++) total += tables[t].count;
        uint64_t (*v)[2] = malloc(total * sizeof *v);
        if (!v) return NULL;
        for (int t = 0; t < NTABLES; t++)
            for (uint64_t i = 0; i < tables[t].count; i++) {
                v[k][0] = (uint64_t)(uintptr_t)tables[t].fns[i];
                v[k++][1] = tables[t].addrs[i];
            }
        qsort(v, k, sizeof *v, cmp_host);
        n = k;
        byhost = v;
    }
    uint64_t lo = 0, hi = n;  // last entry with host address <= pc
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (byhost[mid][0] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || pc - byhost[lo - 1][0] > 0x100000) return NULL;
    snprintf(name, sizeof name, "f_%llx", (unsigned long long)byhost[lo - 1][1]);
    if (offset) *offset = pc - byhost[lo - 1][0];
    return name;
}

static const char *host_sym(uint64_t pc, uint64_t *offset) {
    // (game functions first: they live in fe3hgame.dll, which the OS lookup can only name as a whole)
    const char *s = rt_host_fn_name(pc, offset);
    return s ? s : plat_symbol(pc, offset);
}

void rt_fatal_trace(void) {
    fprintf(stderr, "host backtrace (guest functions are f_<addr>):\n");
    plat_print_backtrace();
    Cpu *c = kernel_current_cpu();
    if (c) {
        fprintf(stderr, "guest: sp=%llx lr=%llx\n", c->sp, c->x[30]);
        for (int i = 0; i < 31; i += 4)
            fprintf(stderr, "  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx\n", i, c->x[i], i + 1,
                    c->x[i + 1], i + 2, c->x[i + 2], i + 3, c->x[i + 3]);
        // host-implemented (HLE) functions the registers point at: a crash in host code is usually inside one
        uint64_t seen[32];
        int nseen = 0;
        for (int i = 0; i < 32; i++) {
            uint64_t v = i < 31 ? c->x[i] : c->pc;
            if (v < HLE_BASE || v >= HLE_BASE + 16ull * hle_count || (v & 15)) continue;
            bool dup = false;
            for (int k = 0; k < nseen; k++) dup |= seen[k] == v;
            if (dup) continue;
            seen[nseen++] = v;
            char reg[8];
            if (i < 31) snprintf(reg, sizeof reg, "x%d", i);
            else snprintf(reg, sizeof reg, "pc");
            fprintf(stderr, "  %s = %llx -> HLE %s\n", reg, v, hle_slots[(v - HLE_BASE) / 16].name);
        }
        // the guest call chain (frame pointers), with sdk names where known
        fprintf(stderr, "guest call chain:\n");
        uint64_t pc = c->x[30], fp = c->x[29];
        for (int i = 0; i < 16 && pc; i++) {
            uint64_t off = 0;
            const char *s = loader_symbol_at(pc, &off);
            if (s) fprintf(stderr, "  #%-2d %llx %s+%llx\n", i, pc, s, off);
            else fprintf(stderr, "  #%-2d %llx\n", i, pc);
            if (fp < GUEST_LO || fp >= GUEST_HI || (fp & 7)) break;
            pc = ((uint64_t *)(uintptr_t)fp)[1];
            fp = ((uint64_t *)(uintptr_t)fp)[0];
        }
    }
    plat_fatal_notice();
    // our crash handler also catches SIGABRT: without this abort() re-entered it forever (a 5 GB log)
    signal(SIGABRT, SIG_DFL);
    abort();
}

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    FATAL("undefined instruction / trap at %llx\n", pc);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    (void)c;
    FATAL("brk #%u at %llx\n", imm, pc);
}

// ---- crash reporting

// Debug data watchpoint: the page is protected; accesses in [lo, hi) are attributed to the host
// function (f_<guest addr>) doing them, then the page is reopened until the next re-arm.
uint64_t g_watch_lo, g_watch_hi;
static uint64_t watch_page;
static void *watch_thread(void *a) {
    (void)a;
    int r = plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE);
    fprintf(stderr, "[watch] page %llx protect -> %d\n", (unsigned long long)watch_page, r);
    for (;;) { plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE); usleep(100); }
    return NULL;
}
void watch_arm(void) {
    if (!g_watch_lo || watch_page) return;
    watch_page = g_watch_lo & ~(PLAT_PAGE - 1);
    pthread_t t;
    pthread_create(&t, NULL, watch_thread, NULL);
}

bool rt_fault_watch(uint64_t fa, uint64_t pc) {
    if (!watch_page || fa < watch_page || fa >= watch_page + PLAT_PAGE) return false;
    if (fa >= g_watch_lo && fa < g_watch_hi) {
        static char seen[64][48];
        static int nseen;
        const char *nm = host_sym(pc, NULL);
        if (!nm) nm = "?";
        char key[48];  // (each function + offset once)
        snprintf(key, sizeof key, "%.36s+%llx", nm, (unsigned long long)(fa - g_watch_lo));
        bool found = false;
        for (int i = 0; i < nseen; i++) found |= !strcmp(seen[i], key);
        static int all = -1, nall;
        if (all < 0) all = getenv("LARECOMP_WATCH_ALL") != NULL;
        if (all && found && nall++ < 300) found = false, nseen--;  // (LARECOMP_WATCH_ALL: every access, up to 300)
        if (!found && nseen < 64) {
            extern uint64_t renderer_present_count(void);
            snprintf(seen[nseen++], 48, "%s", key);
            fprintf(stderr, "[watch] f%llu +%#llx by %s\n", (unsigned long long)renderer_present_count(), fa - g_watch_lo, nm);
            Cpu *c = kernel_current_cpu();
            if (c) {  // the guest side: arguments and call chain (frame pointers)
                fprintf(stderr, "[watch]   x0 %llx x1 %llx x2 %llx x3 %llx | chain:", (unsigned long long)c->x[0],
                        (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
                uint64_t lr = c->x[30], fp = c->x[29];
                for (int i = 0; i < 8 && lr; i++) {
                    uint64_t off = 0;
                    const char *s = loader_symbol_at(lr, &off);
                    fprintf(stderr, " %llx", (unsigned long long)lr);
                    if (s && off < 0x1000) fprintf(stderr, "(%s+%llx)", s, (unsigned long long)off);
                    if (!fp || fp < 0x7000000000ull || fp >= 0x7800000000ull || (fp & 7)) break;
                    lr = ((const uint64_t *)(uintptr_t)fp)[1];
                    fp = ((const uint64_t *)(uintptr_t)fp)[0];
                }
                fprintf(stderr, "\n");
                if (c->x[1] >= 0x7000000000ull && c->x[1] < 0x7800000000ull && !(c->x[1] & 3)) {  // (a copy: its source)
                    const uint32_t *w = (const uint32_t *)(uintptr_t)c->x[1];
                    uint32_t nz = 0;
                    for (int i = 0; i < 256; i++) nz += w[i] != 0;
                    fprintf(stderr, "[watch]   at x1: %u of 256 words non-zero:", nz);
                    for (int i = 0; i < 16; i++) fprintf(stderr, " %08x", w[i]);
                    fprintf(stderr, "\n");
                }
            }
        }
    }
    plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_RW);
    return true;
}

void rt_fault_report(const char *what, uint64_t fa, uint64_t pc, uint64_t lr) {
    uint64_t po = 0, lo = 0;
    const char *ps = host_sym(pc, &po), *ls = host_sym(lr, &lo);
    fprintf(stderr, "\n*** %s accessing %#llx\n    host pc %llx (%s+%llx)\n    host lr %llx (%s)\n", what,
            (unsigned long long)fa, (unsigned long long)pc, ps ? ps : "?", (unsigned long long)po,
            (unsigned long long)lr, ls ? ls : "?");
    rt_fatal_trace();
}

void crash_handler_install(void) { plat_crash_handler_install(); }
