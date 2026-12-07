#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "guest_mem.h"

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

// Symbols exported by runtime/hle/libc_fast.c
void hle_fast_memcmp(Cpu *c);
void hle_fast_memcpy(Cpu *c);
void hle_fast_memmove(Cpu *c);
void hle_fast_memset(Cpu *c);
void hle_fast_memchr(Cpu *c);
void hle_fast_strlen(Cpu *c);
void hle_fast_strcmp(Cpu *c);
void hle_fast_strncmp(Cpu *c);
void hle_fast_strchr(Cpu *c);
void hle_fast_get_current_thread(Cpu *c, int sym_slot, const char *sym_name);
void hle_fast_get_tls_value(Cpu *c, int sym_slot, const char *sym_name);
void hle_fast_pthread_getspecific(Cpu *c, int sym_slot, const char *sym_name);
void hle_fast_powf(Cpu *c);
void hle_fast_sinf(Cpu *c);
void hle_fast_modff(Cpu *c);
bool hle_libc_fast_allow(const char *name);

// Test backing store (aligned to 4 KB pages cleanly for page-boundary tests;
// only the first 8192 bytes of g_page_a are registered in guest_mem).
static __attribute__((aligned(4096))) uint8_t g_page_a[12288];
static __attribute__((aligned(4096))) uint8_t g_page_ro[4096];
static __attribute__((aligned(4096))) uint8_t g_heap_buf[4096];
static struct __attribute__((aligned(4096))) {
    uint32_t tls_slot;
    uint32_t pad;
    struct { uint64_t dtor; uint64_t seq; } tsd_keys[128];
} g_tls_globals;

static int g_heap_enabled;
bool heaps_contains_range(uint64_t addr, size_t size) {
    if (!g_heap_enabled || !size) return false;
    uint64_t b0 = (uint64_t)(uintptr_t)g_heap_buf;
    uint64_t b1 = b0 + 512;
    return addr >= b0 && size <= b1 - addr;
}

static uint64_t g_fallback_addr;
static int g_fallback_calls;
static uint64_t g_fallback_ret;

uint64_t loader_find_symbol(const char *name) {
    if (!strcmp(name, "__pthread_info_tlsSlot")) return (uint64_t)(uintptr_t)&g_tls_globals.tls_slot;
    if (!strcmp(name, "__nnmusl_tsd_keys")) return (uint64_t)(uintptr_t)g_tls_globals.tsd_keys;
    if (!strcmp(name, "memcmp")) return 0x1001;
    if (!strcmp(name, "memcpy")) return 0x1002;
    if (!strcmp(name, "memmove")) return 0x1003;
    if (!strcmp(name, "memset")) return 0x1004;
    if (!strcmp(name, "memchr")) return 0x1005;
    if (!strcmp(name, "strlen")) return 0x1006;
    if (!strcmp(name, "strcmp")) return 0x1007;
    if (!strcmp(name, "strncmp")) return 0x1008;
    if (!strcmp(name, "strchr")) return 0x1009;
    if (!strcmp(name, "_ZN2nn2os16GetCurrentThreadEv")) return 0x2001;
    if (!strcmp(name, "_ZN2nn2os11GetTlsValueENS0_7TlsSlotE")) return 0x2002;
    if (!strcmp(name, "pthread_getspecific")) return 0x2003;
    if (!strcmp(name, "__nnmusl_GetTlsValue")) return 0x2004;
    if (!strcmp(name, "powf")) return 0x3001;
    if (!strcmp(name, "modff")) return 0x3002;
    return 0;
}

void guest_call(Cpu *c, uint64_t addr) {
    g_fallback_addr = addr;
    g_fallback_calls++;
    c->x[0] = g_fallback_ret;
}

void rt_fatal_trace(void) {
    abort();
}

static void reset_fallbacks(uint64_t ret_val) {
    g_fallback_addr = 0;
    g_fallback_calls = 0;
    g_fallback_ret = ret_val;
}

int main(void) {
    uint64_t a0 = (uint64_t)(uintptr_t)g_page_a;
    uint64_t r0 = (uint64_t)(uintptr_t)g_page_ro;
    uint64_t h0 = (uint64_t)(uintptr_t)g_heap_buf;
    uint64_t t0 = (uint64_t)(uintptr_t)&g_tls_globals;
    uint64_t lo = a0;
    if (r0 < lo) lo = r0;
    if (h0 < lo) lo = h0;
    if (t0 < lo) lo = t0;
    uint64_t hi = a0 + sizeof(g_page_a);
    if (r0 + sizeof(g_page_ro) > hi) hi = r0 + sizeof(g_page_ro);
    if (h0 + sizeof(g_heap_buf) > hi) hi = h0 + sizeof(g_heap_buf);
    if (t0 + 4096 > hi) hi = t0 + 4096;

    GuestRegion regs[3] = {
        {a0, 8192, 1, GMEM_PERM_RW},
        {r0, sizeof(g_page_ro), 1, GMEM_PERM_R},
        {t0, 4096, 1, GMEM_PERM_RW},
    };
    for (int i = 0; i < 3; i++)
        for (int j = i + 1; j < 3; j++)
            if (regs[j].addr < regs[i].addr) {
                GuestRegion tmp = regs[i]; regs[i] = regs[j]; regs[j] = tmp;
            }
    guest_mem_test_set_regions(regs, 3, lo, hi);

    Cpu c;
    memset(&c, 0, sizeof c);

    // 1. memcmp: unsigned bytes > 127, equality, n == 0, fallback on unmapped
    memset(g_page_a, 0, sizeof g_page_a);
    g_page_a[0] = 0x80;
    g_page_a[16] = 0x7f;
    reset_fallbacks(999);
    c.x[0] = a0; c.x[1] = a0 + 16; c.x[2] = 1;
    hle_fast_memcmp(&c);
    CHECK(g_fallback_calls == 0);
    CHECK((int32_t)c.x[0] > 0);

    c.x[0] = a0 + 16; c.x[1] = a0; c.x[2] = 1;
    hle_fast_memcmp(&c);
    CHECK((int32_t)c.x[0] < 0);

    c.x[0] = a0; c.x[1] = a0; c.x[2] = 0;
    hle_fast_memcmp(&c);
    CHECK(c.x[0] == 0);

    c.x[0] = 0; c.x[1] = a0; c.x[2] = 4;
    hle_fast_memcmp(&c);
    CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x1001 && c.x[0] == 999);

    // 2. memcpy & memmove: forward/backward overlap, RO dst fallback, unit-heap buffer hit
    for (int i = 0; i < 32; i++) g_page_a[i] = (uint8_t)(i + 1);
    reset_fallbacks(0);
    c.x[0] = a0 + 4; c.x[1] = a0; c.x[2] = 16;
    hle_fast_memcpy(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == a0 + 4);
    for (int i = 0; i < 16; i++) CHECK(g_page_a[4 + i] == (uint8_t)(i + 1));

    c.x[0] = a0; c.x[1] = a0 + 4; c.x[2] = 16;
    hle_fast_memmove(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == a0);
    for (int i = 0; i < 16; i++) CHECK(g_page_a[i] == (uint8_t)(i + 1));

    // Read-only dst must trigger fallback
    reset_fallbacks(0);
    c.x[0] = r0; c.x[1] = a0; c.x[2] = 8;
    hle_fast_memcpy(&c);
    CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x1002);

    // Unit heap host memory support via heaps_contains_range
    g_heap_enabled = 1;
    reset_fallbacks(0);
    c.x[0] = h0; c.x[1] = 0x5a; c.x[2] = 64;
    hle_fast_memset(&c);
    CHECK(g_fallback_calls == 0);
    for (int i = 0; i < 64; i++) CHECK(g_heap_buf[i] == 0x5a);
    g_heap_enabled = 0;

    // Reset test fallback check: without heaps_contains_range, h0 must fall back
    reset_fallbacks(0);
    c.x[0] = h0; c.x[1] = 0xaa; c.x[2] = 64;
    hle_fast_memset(&c);
    CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x1004);

    // 3. memchr
    memcpy(g_page_a, "hello-world", 12);
    reset_fallbacks(0);
    c.x[0] = a0; c.x[1] = 'w'; c.x[2] = 11;
    hle_fast_memchr(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == a0 + 6);
    c.x[0] = a0; c.x[1] = 'z'; c.x[2] = 11;
    hle_fast_memchr(&c);
    CHECK(c.x[0] == 0);
    c.x[0] = a0; c.x[1] = 'h'; c.x[2] = 0;
    hle_fast_memchr(&c);
    CHECK(c.x[0] == 0);

    // 4. strlen, strcmp, strncmp, strchr crossing 4 KB boundary cleanly + unmapped tail fallback
    memset(g_page_a + 4090, 'x', 20);
    g_page_a[4110] = '\0';
    reset_fallbacks(0);
    c.x[0] = a0 + 4090;
    hle_fast_strlen(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == 20);

    // Unterminated string running past end of g_page_a (size 8192) into unmapped must fall back cleanly
    memset(g_page_a + 8180, 'a', 12);
    reset_fallbacks(77);
    c.x[0] = a0 + 8180;
    hle_fast_strlen(&c);
    CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x1006 && c.x[0] == 77);

    // strcmp / strncmp including unsigned >127 and n==0
    memcpy(g_page_a + 100, "abc\x80", 5);
    memcpy(g_page_a + 200, "abc\x7f", 5);
    reset_fallbacks(0);
    c.x[0] = a0 + 100; c.x[1] = a0 + 200;
    hle_fast_strcmp(&c);
    CHECK(g_fallback_calls == 0 && (int32_t)c.x[0] > 0);
    c.x[0] = a0 + 100; c.x[1] = a0 + 200; c.x[2] = 3;
    hle_fast_strncmp(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == 0);
    c.x[0] = a0 + 100; c.x[1] = a0 + 200; c.x[2] = 0;
    hle_fast_strncmp(&c);
    CHECK(c.x[0] == 0);

    // strchr including finding '\0'
    memcpy(g_page_a + 300, "abc", 4);
    reset_fallbacks(0);
    c.x[0] = a0 + 300; c.x[1] = 'b';
    hle_fast_strchr(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == a0 + 301);
    c.x[0] = a0 + 300; c.x[1] = '\0';
    hle_fast_strchr(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == a0 + 303);
    c.x[0] = a0 + 300; c.x[1] = 'z';
    hle_fast_strchr(&c);
    CHECK(g_fallback_calls == 0 && c.x[0] == 0);

    // 5. Switch SDK TLS + pthread_getspecific layout tests
    // Layout inside g_page_a:
    //   [0x0000..0x0400): tpidrro block (tpidrro + 0x1f8 -> thread)
    //   [0x0400..0x0800): ThreadType (thread + 0x80 + slot * 8)
    //   [0x0800..0x1800): pthread_data_t (pdata + 0xd0 + key * 16 = val, +0xd8 = seq)
    memset(g_page_a, 0, sizeof g_page_a);
    uint64_t tpidrro = a0;
    uint64_t thread = a0 + 0x400;
    uint64_t pdata = a0 + 0x800;
    *(uint64_t *)(uintptr_t)(tpidrro + 0x1f8) = thread;
    *(uint64_t *)(uintptr_t)(thread + 0x80 + 5 * 8) = 0xdeadbeefcafebabeULL;
    g_tls_globals.tls_slot = 3;
    *(uint64_t *)(uintptr_t)(thread + 0x80 + 3 * 8) = pdata;
    // key 7 valid: bit 0 set and matches g_tls_globals.tsd_keys[7].seq
    g_tls_globals.tsd_keys[7].seq = 0x103;
    *(uint64_t *)(uintptr_t)(pdata + 0xd0 + 7 * 16) = 0x123456789abcdef0ULL;
    *(uint64_t *)(uintptr_t)(pdata + 0xd8 + 7 * 16) = 0x103;
    // key 8 stale seq
    g_tls_globals.tsd_keys[8].seq = 0x205;
    *(uint64_t *)(uintptr_t)(pdata + 0xd0 + 8 * 16) = 0x9999ULL;
    *(uint64_t *)(uintptr_t)(pdata + 0xd8 + 8 * 16) = 0x203;
    // key 9 unset (even seq)
    g_tls_globals.tsd_keys[9].seq = 0x302;
    *(uint64_t *)(uintptr_t)(pdata + 0xd0 + 9 * 16) = 0x8888ULL;
    *(uint64_t *)(uintptr_t)(pdata + 0xd8 + 9 * 16) = 0x302;

    c.tpidrro = tpidrro;
    reset_fallbacks(0);
    hle_fast_get_current_thread(&c, 9, "_ZN2nn2os16GetCurrentThreadEv");
    CHECK(g_fallback_calls == 0 && c.x[0] == thread);

    c.x[0] = 5;
    hle_fast_get_tls_value(&c, 11, "_ZN2nn2os11GetTlsValueENS0_7TlsSlotE");
    CHECK(g_fallback_calls == 0 && c.x[0] == 0xdeadbeefcafebabeULL);

    c.x[0] = 32;  // out of bounds -> fallback
    reset_fallbacks(0x555);
    hle_fast_get_tls_value(&c, 11, "_ZN2nn2os11GetTlsValueENS0_7TlsSlotE");
    CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x2002 && c.x[0] == 0x555);

    reset_fallbacks(0);
    c.x[0] = 7;
    hle_fast_pthread_getspecific(&c, 13, "pthread_getspecific");
    CHECK(g_fallback_calls == 0 && c.x[0] == 0x123456789abcdef0ULL);

    c.x[0] = 8;  // seq mismatch -> 0 without fallback
    hle_fast_pthread_getspecific(&c, 13, "pthread_getspecific");
    CHECK(g_fallback_calls == 0 && c.x[0] == 0);

    c.x[0] = 9;  // bit 0 clear -> 0 without fallback
    hle_fast_pthread_getspecific(&c, 13, "pthread_getspecific");
    CHECK(g_fallback_calls == 0 && c.x[0] == 0);

    c.x[0] = 0x80;  // key > 0x7f -> 0 without fallback
    hle_fast_pthread_getspecific(&c, 13, "pthread_getspecific");
    CHECK(g_fallback_calls == 0 && c.x[0] == 0);

    // pdata == 0 -> must trigger fallback
    *(uint64_t *)(uintptr_t)(thread + 0x80 + 3 * 8) = 0;
    reset_fallbacks(0xabc);
    c.x[0] = 7;
    hle_fast_pthread_getspecific(&c, 13, "pthread_getspecific");
    CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x2003 && c.x[0] == 0xabc);

    // tls_slot == 0x10 (uninitialized sentinel) -> must trigger fallback
    *(uint64_t *)(uintptr_t)(thread + 0x80 + 3 * 8) = pdata;
    g_tls_globals.tls_slot = 0x10;
    reset_fallbacks(0xdef);
    c.x[0] = 7;
    hle_fast_pthread_getspecific(&c, 13, "pthread_getspecific");
    CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x2003 && c.x[0] == 0xdef);

    // 6. Native libm HLE (powf, sinf, modff, FPCR.FZ flush, FPCR.RM fallback)
    {
        float f_a = 2.0f, f_b = 3.5f, f_out = 0.0f;
        uint32_t ua, ub, uo;
        memcpy(&ua, &f_a, 4); memcpy(&ub, &f_b, 4);
        c.fpcr = 0;
        c.v[0] = ua; c.v[1] = ub;
        reset_fallbacks(0);
        hle_fast_powf(&c);
        CHECK(g_fallback_calls == 0);
        uo = (uint32_t)c.v[0]; memcpy(&f_out, &uo, 4);
        CHECK((c.v[0] >> 32) == 0);
        CHECK(f_out > 11.31f && f_out < 11.32f);

        // FPCR.FZ flushes subnormal input to +0.0 -> powf(0, 2) == 0
        c.fpcr = 1u << 24;
        c.v[0] = 1u;  // smallest positive subnormal float
        f_b = 2.0f; memcpy(&ub, &f_b, 4); c.v[1] = ub;
        hle_fast_powf(&c);
        CHECK(g_fallback_calls == 0 && (uint32_t)c.v[0] == 0u);

        // Non-default FPCR.RM must fall back cleanly to guest
        c.fpcr = 1u << 22;
        reset_fallbacks(0);
        hle_fast_powf(&c);
        CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x3001);

        // modff writes integral part to validated guest pointer, falls back on RO
        c.fpcr = 0;
        float f_m = 3.25f; memcpy(&ua, &f_m, 4);
        c.v[0] = ua; c.x[0] = a0 + 512;
        reset_fallbacks(0);
        hle_fast_modff(&c);
        CHECK(g_fallback_calls == 0);
        uo = (uint32_t)c.v[0]; memcpy(&f_out, &uo, 4);
        float ip = 0.0f; memcpy(&ip, g_page_a + 512, 4);
        CHECK(ip == 3.0f && f_out == 0.25f);

        c.v[0] = ua; c.x[0] = r0;
        reset_fallbacks(0);
        hle_fast_modff(&c);
        CHECK(g_fallback_calls == 1 && g_fallback_addr == 0x3002);
    }

    if (getenv("TEST_EXPECT_LIBC_OFF")) {
        CHECK(hle_libc_fast_allow("memcmp") == false);
        CHECK(hle_libc_fast_allow("strlen") == false);
        CHECK(hle_libc_fast_allow("pthread_getspecific") == true);
        CHECK(hle_libc_fast_allow("powf") == true);
    } else if (getenv("TEST_EXPECT_TLS_OFF")) {
        CHECK(hle_libc_fast_allow("memcmp") == true);
        CHECK(hle_libc_fast_allow("pthread_getspecific") == false);
        CHECK(hle_libc_fast_allow("__nnmusl_GetTlsValue") == false);
        CHECK(hle_libc_fast_allow("_ZN2nn2os11GetTlsValueENS0_7TlsSlotE") == false);
        CHECK(hle_libc_fast_allow("powf") == true);
    } else if (getenv("TEST_EXPECT_MATH_OFF")) {
        CHECK(hle_libc_fast_allow("memcmp") == true);
        CHECK(hle_libc_fast_allow("powf") == false);
        CHECK(hle_libc_fast_allow("sinf") == false);
        CHECK(hle_libc_fast_allow("modff") == false);
    } else {
        CHECK(hle_libc_fast_allow("memcmp") == true);
        CHECK(hle_libc_fast_allow("pthread_getspecific") == true);
        CHECK(hle_libc_fast_allow("__nnmusl_GetTlsValue") == true);
        CHECK(hle_libc_fast_allow("_ZN2nn2os11GetTlsValueENS0_7TlsSlotE") == false);
        CHECK(hle_libc_fast_allow("powf") == true);
        CHECK(hle_libc_fast_allow("modff") == true);
    }

    guest_mem_test_clear();
    printf("PASS test_libc_hle\n");
    return 0;
}
