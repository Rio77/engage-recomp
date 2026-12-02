// Native host HLE fast-paths for Switch SDK libc memory/string primitives and TLS/pthread getters.
// Falls back cleanly to guest_call on any unvalidated range or lazy-init state.
// A/B toggles:
//   ENGAGE_HLE_LIBC=0 : disable memory/string fast-paths
//   ENGAGE_HLE_TLS=0  : disable nn::os / pthread TLS fast-paths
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

bool hle_libc_fast_owns(const char *name) {
    if (!name) return false;
    return is_libc_name(name) || is_pthread_tls_name(name) || is_nnos_tls_name(name);
}

bool hle_libc_fast_allow(const char *name) {
    if (!name) return true;
    if (is_libc_name(name)) return libc_enabled();
    if (is_pthread_tls_name(name)) return tls_enabled();
    if (is_nnos_tls_name(name)) return tls_enabled() && nnos_tls_enabled();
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
    SYM_COUNT
};
static _Atomic uint64_t g_sym_cache[SYM_COUNT];
static _Atomic bool g_tls_globals_ok;

RT_ON_RESET(libc_fast_reset) {
    for (int i = 0; i < SYM_COUNT; i++)
        atomic_store_explicit(&g_sym_cache[i], 0, memory_order_relaxed);
    atomic_store_explicit(&g_tls_globals_ok, false, memory_order_relaxed);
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
