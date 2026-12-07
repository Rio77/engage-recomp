// Native host HLE fast-paths for Switch SDK libc memory/string primitives and TLS/pthread getters.
// Falls back cleanly to guest_call on any unvalidated range or lazy-init state.
// A/B toggles:
//   ENGAGE_HLE_LIBC=0 : disable memory/string fast-paths
//   ENGAGE_HLE_TLS=0  : disable nn::os / pthread TLS fast-paths
//   ENGAGE_HLE_MATH=0 : disable native libm fast-paths (powf, sinf, cosf, ...)
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../guest_mem.h"
#include "../hle.h"

uint64_t loader_find_symbol(const char *name);
void guest_call(Cpu *c, uint64_t addr);
bool heaps_contains_range(uint64_t addr, size_t size);

static int libc_flag = -1;
static int tls_flag = -1;
static int nnos_tls_flag = -1;
static int math_flag = -1;
static int tls_cache_flag = -1;

static inline bool tls_cache_enabled(void) {
    int v = __atomic_load_n(&tls_cache_flag, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("ENGAGE_HLE_TLS_CACHE");
        v = (!e || atoi(e) != 0) ? 1 : 0;
        __atomic_store_n(&tls_cache_flag, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}

static inline bool math_enabled(void) {
    int v = __atomic_load_n(&math_flag, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("ENGAGE_HLE_MATH");
        v = (!e || atoi(e) != 0) ? 1 : 0;
        __atomic_store_n(&math_flag, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}

static inline bool libc_enabled(void) {
    int v = __atomic_load_n(&libc_flag, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("ENGAGE_HLE_LIBC");
        v = (!e || atoi(e) != 0) ? 1 : 0;
        __atomic_store_n(&libc_flag, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}

static inline bool tls_enabled(void) {
    int v = __atomic_load_n(&tls_flag, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("ENGAGE_HLE_TLS");
        v = (!e || atoi(e) != 0) ? 1 : 0;
        __atomic_store_n(&tls_flag, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}

// nn::os::GetCurrentThread (3 insns) and nn::os::GetTlsValue (5 insns) are faster inline
// in recompiled guest code than paying rt_dispatch + guest_mem_validate_range; keep opt-in.
static inline bool nnos_tls_enabled(void) {
    int v = __atomic_load_n(&nnos_tls_flag, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("ENGAGE_HLE_NNOS_TLS");
        v = (e && atoi(e) != 0) ? 1 : 0;
        __atomic_store_n(&nnos_tls_flag, v, __ATOMIC_RELAXED);
    }
    return v != 0;
}

static bool is_libc_name(const char *name) {
    static const char *const libc_names[] = {
        "memcmp", "memcpy", "memmove", "memset", "memchr",
        "strlen", "strcmp", "strncmp", "strchr", NULL
    };
    for (int i = 0; libc_names[i]; i++)
        if (!strcmp(name, libc_names[i])) return true;
    return false;
}

static bool is_nnos_tls_name(const char *name) {
    static const char *const nnos_names[] = {
        "_ZN2nn2os16GetCurrentThreadEv",
        "nnosGetCurrentThread",
        "_ZN2nn2os11GetTlsValueENS0_7TlsSlotE",
        "nnosGetTlsValue",
        NULL
    };
    for (int i = 0; nnos_names[i]; i++)
        if (!strcmp(name, nnos_names[i])) return true;
    return false;
}

static bool is_pthread_tls_name(const char *name) {
    return !strcmp(name, "pthread_getspecific") || !strcmp(name, "__nnmusl_GetTlsValue");
}

static bool is_math_name(const char *name) {
    static const char *const math_names[] = {
        "powf", "pow", "expf", "exp", "exp2f", "exp2", "logf", "log", "log2f", "log2",
        "log10f", "log10", "sinf", "sin", "cosf", "cos", "tanf", "tan", "asinf", "asin",
        "acosf", "acos", "atanf", "atan", "atan2f", "atan2", "fmodf", "fmod", "modff", NULL
    };
    for (int i = 0; math_names[i]; i++)
        if (!strcmp(name, math_names[i])) return true;
    return false;
}

bool hle_libc_fast_owns(const char *name) {
    if (!name) return false;
    return is_libc_name(name) || is_pthread_tls_name(name) || is_nnos_tls_name(name) || is_math_name(name);
}

bool hle_libc_fast_allow(const char *name) {
    if (!name) return true;
    if (is_libc_name(name)) return libc_enabled();
    if (is_pthread_tls_name(name)) return tls_enabled();
    if (is_nnos_tls_name(name)) return tls_enabled() && nnos_tls_enabled();
    if (is_math_name(name)) return math_enabled();
    return true;
}

// Per-boot cached guest symbol addresses cleared on in-place reboot.
enum {
    SYM_MEMCMP = 0, SYM_MEMCPY, SYM_MEMMOVE, SYM_MEMSET, SYM_MEMCHR,
    SYM_STRLEN, SYM_STRCMP, SYM_STRNCMP, SYM_STRCHR,
    SYM_GET_CUR_THREAD, SYM_NNOS_CUR_THREAD,
    SYM_GET_TLS_VALUE, SYM_NNOS_TLS_VALUE,
    SYM_PTHREAD_GETSPEC, SYM_NNMUSL_GET_TLS,
    SYM_TLS_SLOT_VAR, SYM_TSD_KEYS_VAR,
    SYM_POWF, SYM_POW, SYM_EXPF, SYM_EXP, SYM_EXP2F, SYM_EXP2, SYM_LOGF, SYM_LOG,
    SYM_LOG2F, SYM_LOG2, SYM_LOG10F, SYM_LOG10, SYM_SINF, SYM_SIN, SYM_COSF, SYM_COS,
    SYM_TANF, SYM_TAN, SYM_ASINF, SYM_ASIN, SYM_ACOSF, SYM_ACOS, SYM_ATANF, SYM_ATAN,
    SYM_ATAN2F, SYM_ATAN2, SYM_FMODF, SYM_FMOD, SYM_MODFF,
    SYM_COUNT
};
static _Atomic uint64_t g_sym_cache[SYM_COUNT];
static _Atomic bool g_tls_globals_ok;
static _Atomic uint64_t g_libc_reset_gen = 1;

typedef struct {
    uint64_t gmem_seq;
    uint64_t reset_gen;
    uint64_t tpidrro;
    uint64_t thread;
    uint64_t pdata_ptr;
    uint64_t pdata;
    uint64_t tsd_keys_var;
} TlsPthreadCache;
static _Thread_local TlsPthreadCache g_tls_pt_cache;

RT_ON_RESET(libc_fast_reset) {
    for (int i = 0; i < SYM_COUNT; i++)
        atomic_store_explicit(&g_sym_cache[i], 0, memory_order_relaxed);
    atomic_store_explicit(&g_tls_globals_ok, false, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_libc_reset_gen, 1, memory_order_release);
}

static uint64_t sym_addr(int slot, const char *name) {
    uint64_t a = atomic_load_explicit(&g_sym_cache[slot], memory_order_relaxed);
    if (__builtin_expect(!a, 0)) {
        a = loader_find_symbol(name);
        if (a) atomic_store_explicit(&g_sym_cache[slot], a, memory_order_relaxed);
    }
    return a;
}

static __attribute__((noinline)) void fallback_guest(Cpu *c, int slot, const char *name) {
    uint64_t a = sym_addr(slot, name);
    if (!a) FATAL("libc_fast: missing guest fallback for %s\n", name);
    uint64_t lr = c->x[30];
    guest_call(c, a);
    c->x[30] = lr;
}

static inline bool range_ok(uint64_t addr, size_t size, uint32_t perm) {
    if (!size) return true;
    if (!addr || size > UINT64_MAX - addr) return false;
    if (addr >= HLE_HEAP && addr + size <= HLE_HEAP + HLE_HEAP_SIZE) return true;
    if (guest_mem_validate_range(addr, size, 1, perm) == GMEM_OK) return true;
    return heaps_contains_range(addr, size);
}

// Validate up to the remaining bytes in the 4 KB page containing addr, shrinking
// cleanly for sub-page tail allocations (e.g. non-page-multiple unit heap tails).
static inline size_t readable_page_chunk(uint64_t addr, size_t cap) {
    if (!addr || !cap) return 0;
    size_t rem = 0x1000u - (size_t)(addr & 0xfffu);
    if (rem > cap) rem = cap;
    if (range_ok(addr, rem, GMEM_PERM_R)) return rem;
    // Shrink binary-wise in case of a smaller sub-page unit-heap block.
    while (rem > 1) {
        rem >>= 1;
        if (range_ok(addr, rem, GMEM_PERM_R)) return rem;
    }
    return range_ok(addr, 1, GMEM_PERM_R) ? 1 : 0;
}

void hle_fast_memcmp(Cpu *c) {
    size_t n = (size_t)c->x[2];
    if (!n) { c->x[0] = 0; return; }
    uint64_t a = c->x[0], b = c->x[1];
    if (__builtin_expect(!range_ok(a, n, GMEM_PERM_R) || !range_ok(b, n, GMEM_PERM_R), 0)) {
        fallback_guest(c, SYM_MEMCMP, "memcmp");
        return;
    }
    int r = memcmp((const void *)(uintptr_t)a, (const void *)(uintptr_t)b, n);
    c->x[0] = (uint64_t)(int64_t)r;
}
HLE_FUNC("memcmp", hle_memcmp) { hle_fast_memcmp(c); }

void hle_fast_memcpy(Cpu *c) {
    uint64_t dst = c->x[0], src = c->x[1];
    size_t n = (size_t)c->x[2];
    if (!n || dst == src) return;
    if (__builtin_expect(!range_ok(dst, n, GMEM_PERM_RW) || !range_ok(src, n, GMEM_PERM_R), 0)) {
        fallback_guest(c, SYM_MEMCPY, "memcpy");
        return;
    }
    memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n);
    c->x[0] = dst;
}
HLE_FUNC("memcpy", hle_memcpy) { hle_fast_memcpy(c); }

void hle_fast_memmove(Cpu *c) {
    uint64_t dst = c->x[0], src = c->x[1];
    size_t n = (size_t)c->x[2];
    if (!n || dst == src) return;
    if (__builtin_expect(!range_ok(dst, n, GMEM_PERM_RW) || !range_ok(src, n, GMEM_PERM_R), 0)) {
        fallback_guest(c, SYM_MEMMOVE, "memmove");
        return;
    }
    memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n);
    c->x[0] = dst;
}
HLE_FUNC("memmove", hle_memmove) { hle_fast_memmove(c); }

void hle_fast_memset(Cpu *c) {
    uint64_t dst = c->x[0];
    int val = (int)(uint8_t)c->x[1];
    size_t n = (size_t)c->x[2];
    if (!n) return;
    if (__builtin_expect(!range_ok(dst, n, GMEM_PERM_RW), 0)) {
        fallback_guest(c, SYM_MEMSET, "memset");
        return;
    }
    memset((void *)(uintptr_t)dst, val, n);
    c->x[0] = dst;
}
HLE_FUNC("memset", hle_memset) { hle_fast_memset(c); }

void hle_fast_memchr(Cpu *c) {
    uint64_t s = c->x[0];
    int ch = (int)(uint8_t)c->x[1];
    size_t n = (size_t)c->x[2];
    if (!n) { c->x[0] = 0; return; }
    if (__builtin_expect(!range_ok(s, n, GMEM_PERM_R), 0)) {
        fallback_guest(c, SYM_MEMCHR, "memchr");
        return;
    }
    const void *hit = memchr((const void *)(uintptr_t)s, ch, n);
    c->x[0] = (uint64_t)(uintptr_t)hit;
}
HLE_FUNC("memchr", hle_memchr) { hle_fast_memchr(c); }

void hle_fast_strlen(Cpu *c) {
    uint64_t s = c->x[0];
    uint64_t p = s;
    size_t total = 0;
    for (;;) {
        size_t chunk = readable_page_chunk(p, 0x1000u);
        if (__builtin_expect(!chunk, 0)) {
            fallback_guest(c, SYM_STRLEN, "strlen");
            return;
        }
        size_t l = strnlen((const char *)(uintptr_t)p, chunk);
        total += l;
        if (l < chunk) {
            c->x[0] = total;
            return;
        }
        if (__builtin_expect(chunk > UINT64_MAX - p, 0)) {
            fallback_guest(c, SYM_STRLEN, "strlen");
            return;
        }
        p += chunk;
    }
}
HLE_FUNC("strlen", hle_strlen) { hle_fast_strlen(c); }

void hle_fast_strcmp(Cpu *c) {
    uint64_t a = c->x[0], b = c->x[1];
    if (a == b && range_ok(a, 1, GMEM_PERM_R)) { c->x[0] = 0; return; }
    for (;;) {
        size_t ca = readable_page_chunk(a, 0x1000u);
        size_t cb = readable_page_chunk(b, 0x1000u);
        size_t chunk = ca < cb ? ca : cb;
        if (__builtin_expect(!chunk, 0)) {
            fallback_guest(c, SYM_STRCMP, "strcmp");
            return;
        }
        const char *pa = (const char *)(uintptr_t)a;
        const char *pb = (const char *)(uintptr_t)b;
        size_t la = strnlen(pa, chunk);
        size_t lb = strnlen(pb, chunk);
        size_t cmp_len = la < lb ? la : lb;
        if (cmp_len) {
            int r = memcmp(pa, pb, cmp_len);
            if (r != 0) { c->x[0] = (uint64_t)(int64_t)r; return; }
        }
        if (la != lb) {
            int r = la < lb ? -(int)(uint8_t)pb[la] : (int)(uint8_t)pa[lb];
            c->x[0] = (uint64_t)(int64_t)r;
            return;
        }
        if (la < chunk) {
            c->x[0] = 0;
            return;
        }
        a += chunk;
        b += chunk;
    }
}
HLE_FUNC("strcmp", hle_strcmp) { hle_fast_strcmp(c); }

void hle_fast_strncmp(Cpu *c) {
    size_t n = (size_t)c->x[2];
    if (!n) { c->x[0] = 0; return; }
    uint64_t a = c->x[0], b = c->x[1];
    if (a == b && range_ok(a, 1, GMEM_PERM_R)) { c->x[0] = 0; return; }
    while (n) {
        size_t ca = readable_page_chunk(a, n);
        size_t cb = readable_page_chunk(b, n);
        size_t chunk = ca < cb ? ca : cb;
        if (__builtin_expect(!chunk, 0)) {
            fallback_guest(c, SYM_STRNCMP, "strncmp");
            return;
        }
        const char *pa = (const char *)(uintptr_t)a;
        const char *pb = (const char *)(uintptr_t)b;
        size_t la = strnlen(pa, chunk);
        size_t lb = strnlen(pb, chunk);
        size_t cmp_len = la < lb ? la : lb;
        if (cmp_len) {
            int r = memcmp(pa, pb, cmp_len);
            if (r != 0) { c->x[0] = (uint64_t)(int64_t)r; return; }
        }
        if (la != lb) {
            int r = la < lb ? -(int)(uint8_t)pb[la] : (int)(uint8_t)pa[lb];
            c->x[0] = (uint64_t)(int64_t)r;
            return;
        }
        if (la < chunk) {
            c->x[0] = 0;
            return;
        }
        a += chunk;
        b += chunk;
        n -= chunk;
    }
    c->x[0] = 0;
}
HLE_FUNC("strncmp", hle_strncmp) { hle_fast_strncmp(c); }

void hle_fast_strchr(Cpu *c) {
    uint64_t p = c->x[0];
    uint8_t ch = (uint8_t)c->x[1];
    for (;;) {
        size_t chunk = readable_page_chunk(p, 0x1000u);
        if (__builtin_expect(!chunk, 0)) {
            fallback_guest(c, SYM_STRCHR, "strchr");
            return;
        }
        const char *ps = (const char *)(uintptr_t)p;
        size_t l = strnlen(ps, chunk);
        size_t search = l < chunk ? l + 1 : chunk;
        const void *hit = memchr(ps, ch, search);
        if (hit) {
            c->x[0] = (uint64_t)(uintptr_t)hit;
            return;
        }
        if (l < chunk) {
            c->x[0] = 0;
            return;
        }
        p += chunk;
    }
}
HLE_FUNC("strchr", hle_strchr) { hle_fast_strchr(c); }

static inline bool read_current_thread(Cpu *c, uint64_t *out_thread) {
    uint64_t tpidrro = c->tpidrro;
    if (__builtin_expect(!tpidrro || (tpidrro & 7u), 0)) return false;
    if (__builtin_expect(!range_ok(tpidrro + 0x1f8u, 8, GMEM_PERM_R), 0)) return false;
    *out_thread = *(const uint64_t *)(uintptr_t)(tpidrro + 0x1f8u);
    return true;
}

void hle_fast_get_current_thread(Cpu *c, int sym_slot, const char *sym_name) {
    uint64_t thread = 0;
    if (__builtin_expect(!read_current_thread(c, &thread), 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    c->x[0] = thread;
}

HLE_FUNC("_ZN2nn2os16GetCurrentThreadEv", hle_get_cur_thread) {
    hle_fast_get_current_thread(c, SYM_GET_CUR_THREAD, "_ZN2nn2os16GetCurrentThreadEv");
}
HLE_FUNC("nnosGetCurrentThread", hle_nnos_cur_thread) {
    hle_fast_get_current_thread(c, SYM_NNOS_CUR_THREAD, "nnosGetCurrentThread");
}

void hle_fast_get_tls_value(Cpu *c, int sym_slot, const char *sym_name) {
    uint32_t slot = (uint32_t)c->x[0];
    uint64_t thread = 0;
    if (__builtin_expect(slot >= 32u || !read_current_thread(c, &thread) || !thread || (thread & 7u), 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    uint64_t addr = thread + 0x80u + (uint64_t)slot * 8u;
    if (__builtin_expect(!range_ok(addr, 8, GMEM_PERM_R), 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    c->x[0] = *(const uint64_t *)(uintptr_t)addr;
}

HLE_FUNC("_ZN2nn2os11GetTlsValueENS0_7TlsSlotE", hle_get_tls_value) {
    hle_fast_get_tls_value(c, SYM_GET_TLS_VALUE, "_ZN2nn2os11GetTlsValueENS0_7TlsSlotE");
}
HLE_FUNC("nnosGetTlsValue", hle_nnos_tls_value) {
    hle_fast_get_tls_value(c, SYM_NNOS_TLS_VALUE, "nnosGetTlsValue");
}

void hle_fast_pthread_getspecific(Cpu *c, int sym_slot, const char *sym_name) {
    uint32_t key = (uint32_t)c->x[0];
    if (__builtin_expect(key > 0x7fu, 0)) {
        c->x[0] = 0;
        return;
    }
    uint64_t cur_seq = guest_mem_seq();
    uint64_t cur_gen = atomic_load_explicit(&g_libc_reset_gen, memory_order_relaxed);
    if (__builtin_expect(tls_cache_enabled() && g_tls_pt_cache.pdata != 0 &&
                         g_tls_pt_cache.tpidrro == c->tpidrro &&
                         g_tls_pt_cache.gmem_seq == cur_seq &&
                         g_tls_pt_cache.reset_gen == cur_gen &&
                         (cur_seq & 1u) == 0, 1)) {
        if (__builtin_expect(*(const uint64_t *)(uintptr_t)(g_tls_pt_cache.tpidrro + 0x1f8u) == g_tls_pt_cache.thread &&
                             *(const uint64_t *)(uintptr_t)g_tls_pt_cache.pdata_ptr == g_tls_pt_cache.pdata, 1)) {
            uint64_t entry_addr = g_tls_pt_cache.pdata + 0xd0u + (uint64_t)key * 16u;
            uint64_t val = *(const uint64_t *)(uintptr_t)entry_addr;
            uint64_t seq = *(const uint64_t *)(uintptr_t)(entry_addr + 8u);
            if (!(seq & 1ull)) {
                c->x[0] = 0;
                return;
            }
            uint64_t expected_seq = *(const uint64_t *)(uintptr_t)(g_tls_pt_cache.tsd_keys_var + (uint64_t)key * 16u + 8u);
            c->x[0] = (seq == expected_seq) ? val : 0;
            return;
        }
        g_tls_pt_cache.pdata = 0;
    }
    uint64_t tls_slot_var = sym_addr(SYM_TLS_SLOT_VAR, "__pthread_info_tlsSlot");
    uint64_t tsd_keys_var = sym_addr(SYM_TSD_KEYS_VAR, "__nnmusl_tsd_keys");
    if (__builtin_expect(!tls_slot_var || !tsd_keys_var, 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    if (__builtin_expect(!atomic_load_explicit(&g_tls_globals_ok, memory_order_acquire), 0)) {
        if (!range_ok(tls_slot_var, 4, GMEM_PERM_R) ||
            !range_ok(tsd_keys_var, 128u * 16u, GMEM_PERM_R)) {
            fallback_guest(c, sym_slot, sym_name);
            return;
        }
        atomic_store_explicit(&g_tls_globals_ok, true, memory_order_release);
    }
    uint64_t thread = 0;
    if (__builtin_expect(!read_current_thread(c, &thread) || !thread || (thread & 7u), 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    uint32_t tls_slot = *(const uint32_t *)(uintptr_t)tls_slot_var;
    if (__builtin_expect(tls_slot == 0x10u || tls_slot >= 32u, 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    uint64_t pdata_ptr = thread + 0x80u + (uint64_t)tls_slot * 8u;
    if (__builtin_expect(!range_ok(pdata_ptr, 8, GMEM_PERM_R), 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    uint64_t pdata = *(const uint64_t *)(uintptr_t)pdata_ptr;
    if (__builtin_expect(!pdata || (pdata & 7u), 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    uint64_t entry_addr = pdata + 0xd0u + (uint64_t)key * 16u;
    if (__builtin_expect(!range_ok(entry_addr, 16, GMEM_PERM_R), 0)) {
        fallback_guest(c, sym_slot, sym_name);
        return;
    }
    if (tls_cache_enabled() && (cur_seq & 1u) == 0 &&
        guest_mem_seq() == cur_seq &&
        range_ok(pdata + 0xd0u, 128u * 16u, GMEM_PERM_R)) {
        g_tls_pt_cache = (TlsPthreadCache){
            .gmem_seq = cur_seq,
            .reset_gen = cur_gen,
            .tpidrro = c->tpidrro,
            .thread = thread,
            .pdata_ptr = pdata_ptr,
            .pdata = pdata,
            .tsd_keys_var = tsd_keys_var,
        };
    }
    uint64_t val = *(const uint64_t *)(uintptr_t)entry_addr;
    uint64_t seq = *(const uint64_t *)(uintptr_t)(entry_addr + 8u);
    if (!(seq & 1ull)) {
        c->x[0] = 0;
        return;
    }
    uint64_t key_seq_addr = tsd_keys_var + (uint64_t)key * 16u + 8u;
    uint64_t expected_seq = *(const uint64_t *)(uintptr_t)key_seq_addr;
    c->x[0] = (seq == expected_seq) ? val : 0;
}

HLE_FUNC("pthread_getspecific", hle_pthread_getspecific) {
    hle_fast_pthread_getspecific(c, SYM_PTHREAD_GETSPEC, "pthread_getspecific");
}
HLE_FUNC("__nnmusl_GetTlsValue", hle_nnmusl_get_tls) {
    hle_fast_pthread_getspecific(c, SYM_NNMUSL_GET_TLS, "__nnmusl_GetTlsValue");
}

// ------------------------------------------------------------------ native libm HLE (ENGAGE_HLE_MATH)
// Respects ARM64 FPCR.FZ (bit 24) and falls back cleanly to guest code on non-default FPCR.RMode (bits 23:22).
#define LIBC_FPCR_FZ (1u << 24)
#define LIBC_FPCR_RM (3u << 22)

static inline float hle_f32_get(const Cpu *c, int reg) {
    uint32_t u = (uint32_t)c->v[reg];
    if ((c->fpcr & LIBC_FPCR_FZ) && (u & 0x7fffffffu) < 0x00800000u) u &= 0x80000000u;
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}
static inline void hle_f32_put(Cpu *c, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    if ((c->fpcr & LIBC_FPCR_FZ) && (u & 0x7fffffffu) < 0x00800000u) u &= 0x80000000u;
    c->v[0] = (__uint128_t)u;
}
static inline double hle_f64_get(const Cpu *c, int reg) {
    uint64_t u = (uint64_t)c->v[reg];
    if ((c->fpcr & LIBC_FPCR_FZ) && (u & 0x7fffffffffffffffull) < 0x0010000000000000ull) u &= 0x8000000000000000ull;
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}
static inline void hle_f64_put(Cpu *c, double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    if ((c->fpcr & LIBC_FPCR_FZ) && (u & 0x7fffffffffffffffull) < 0x0010000000000000ull) u &= 0x8000000000000000ull;
    c->v[0] = (__uint128_t)u;
}

#define DEF_HLE_F32_1(NAME, SYM, CFN) \
    void hle_fast_##NAME(Cpu *c) { \
        if (__builtin_expect((c->fpcr & LIBC_FPCR_RM) != 0, 0)) { fallback_guest(c, SYM, #NAME); return; } \
        hle_f32_put(c, CFN(hle_f32_get(c, 0))); \
    } \
    HLE_FUNC(#NAME, hle_math_##NAME) { hle_fast_##NAME(c); }

#define DEF_HLE_F32_2(NAME, SYM, CFN) \
    void hle_fast_##NAME(Cpu *c) { \
        if (__builtin_expect((c->fpcr & LIBC_FPCR_RM) != 0, 0)) { fallback_guest(c, SYM, #NAME); return; } \
        hle_f32_put(c, CFN(hle_f32_get(c, 0), hle_f32_get(c, 1))); \
    } \
    HLE_FUNC(#NAME, hle_math_##NAME) { hle_fast_##NAME(c); }

#define DEF_HLE_F64_1(NAME, SYM, CFN) \
    void hle_fast_##NAME(Cpu *c) { \
        if (__builtin_expect((c->fpcr & LIBC_FPCR_RM) != 0, 0)) { fallback_guest(c, SYM, #NAME); return; } \
        hle_f64_put(c, CFN(hle_f64_get(c, 0))); \
    } \
    HLE_FUNC(#NAME, hle_math_##NAME) { hle_fast_##NAME(c); }

#define DEF_HLE_F64_2(NAME, SYM, CFN) \
    void hle_fast_##NAME(Cpu *c) { \
        if (__builtin_expect((c->fpcr & LIBC_FPCR_RM) != 0, 0)) { fallback_guest(c, SYM, #NAME); return; } \
        hle_f64_put(c, CFN(hle_f64_get(c, 0), hle_f64_get(c, 1))); \
    } \
    HLE_FUNC(#NAME, hle_math_##NAME) { hle_fast_##NAME(c); }

DEF_HLE_F32_2(powf,   SYM_POWF,   powf)
DEF_HLE_F64_2(pow,    SYM_POW,    pow)
DEF_HLE_F32_1(expf,   SYM_EXPF,   expf)
DEF_HLE_F64_1(exp,    SYM_EXP,    exp)
DEF_HLE_F32_1(exp2f,  SYM_EXP2F,  exp2f)
DEF_HLE_F64_1(exp2,   SYM_EXP2,   exp2)
DEF_HLE_F32_1(logf,   SYM_LOGF,   logf)
DEF_HLE_F64_1(log,    SYM_LOG,    log)
DEF_HLE_F32_1(log2f,  SYM_LOG2F,  log2f)
DEF_HLE_F64_1(log2,   SYM_LOG2,   log2)
DEF_HLE_F32_1(log10f, SYM_LOG10F, log10f)
DEF_HLE_F64_1(log10,  SYM_LOG10,  log10)
DEF_HLE_F32_1(sinf,   SYM_SINF,   sinf)
DEF_HLE_F64_1(sin,    SYM_SIN,    sin)
DEF_HLE_F32_1(cosf,   SYM_COSF,   cosf)
DEF_HLE_F64_1(cos,    SYM_COS,    cos)
DEF_HLE_F32_1(tanf,   SYM_TANF,   tanf)
DEF_HLE_F64_1(tan,    SYM_TAN,    tan)
DEF_HLE_F32_1(asinf,  SYM_ASINF,  asinf)
DEF_HLE_F64_1(asin,   SYM_ASIN,   asin)
DEF_HLE_F32_1(acosf,  SYM_ACOSF,  acosf)
DEF_HLE_F64_1(acos,   SYM_ACOS,   acos)
DEF_HLE_F32_1(atanf,  SYM_ATANF,  atanf)
DEF_HLE_F64_1(atan,   SYM_ATAN,   atan)
DEF_HLE_F32_2(atan2f, SYM_ATAN2F, atan2f)
DEF_HLE_F64_2(atan2,  SYM_ATAN2,  atan2)
DEF_HLE_F32_2(fmodf,  SYM_FMODF,  fmodf)
DEF_HLE_F64_2(fmod,   SYM_FMOD,   fmod)

void hle_fast_modff(Cpu *c) {
    uint64_t iptr = c->x[0];
    if (__builtin_expect((c->fpcr & LIBC_FPCR_RM) != 0 || !range_ok(iptr, 4, GMEM_PERM_RW), 0)) {
        fallback_guest(c, SYM_MODFF, "modff");
        return;
    }
    float ip = 0.0f;
    float frac = modff(hle_f32_get(c, 0), &ip);
    uint32_t iu;
    memcpy(&iu, &ip, sizeof iu);
    if ((c->fpcr & LIBC_FPCR_FZ) && (iu & 0x7fffffffu) < 0x00800000u) iu &= 0x80000000u;
    memcpy((void *)(uintptr_t)iptr, &iu, 4);
    hle_f32_put(c, frac);
}
HLE_FUNC("modff", hle_math_modff) { hle_fast_modff(c); }
