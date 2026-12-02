// Function-entry profiler. LARECOMP_FNPROF=<from>:<to> counts guest function entries (every generated
// function calls FN_ENTER) between those presented frames, then writes build/fnprof.txt (addr count, most
// called first). Diffing two runs shows which game functions a change brings in; counts also show hot code.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "hle.h"
#include "platform.h"

// Dynamic rendezvous: guest threads take FN_ENTER's slow path only on a GC pause or while profiling/tracing
// (Cpu.poll_flag of every thread: runtime/kernel.c).
extern pthread_mutex_t g_klock;
extern void kernel_set_poll_flag(bool on);  // caller holds g_klock
static _Atomic bool profile_entries;
static _Atomic bool g_fnprof_pause;
static _Atomic bool g_fnprof_env;
extern void engage_thread_pause_poll(uint64_t pc);

// The sources are read under g_klock: a profile window closing must not clear the flags over a pause just requested.
static void fnprof_sync_active(bool klock_held) {
    if (!klock_held) pthread_mutex_lock(&g_klock);
    kernel_set_poll_flag(atomic_load_explicit(&g_fnprof_pause, memory_order_acquire) ||
                         atomic_load_explicit(&profile_entries, memory_order_acquire) ||
                         atomic_load_explicit(&g_fnprof_env, memory_order_acquire));
    if (!klock_held) pthread_mutex_unlock(&g_klock);
}

void fnprof_set_pause_active(bool active) {  // caller holds g_klock
    atomic_store_explicit(&g_fnprof_pause, active, memory_order_release);
    fnprof_sync_active(true);
}

#define NSLOT (1 << 18)
static struct { _Atomic uint64_t addr; _Atomic uint64_t count; } slots[NSLOT];

// LARECOMP_FNPROF_BT=<hex addr>[,...]: also print the host backtrace (guest functions are f_<addr>) the first time
// each listed function is entered inside the window - who calls it
static uint64_t bt_addrs[256];
static int bt_n = -1;
static _Atomic uint8_t bt_done[256];

uint64_t g_bt_first_x0;

static void bt_check(uint64_t a, uint64_t lr, uint64_t x0) {
    if (bt_n < 0) {
        bt_n = 0;
        const char *e = getenv("LARECOMP_FNPROF_BT");
        for (const char *p = e; p && *p && bt_n < 256;) {
            bt_addrs[bt_n++] = strtoull(p, (char **)&p, 16);
            while (*p == ',' || *p == ' ') p++;
        }
    }
    for (int i = 0; i < bt_n; i++)
        if (bt_addrs[i] == a && !atomic_exchange(&bt_done[i], 1)) {
            if (i == 0) g_bt_first_x0 = x0;
            uint64_t vt = x0 >= 0x7000000000ull && x0 < 0x7800000000ull ? *(uint64_t *)(uintptr_t)x0 : 0;
            uint64_t v100 = vt >= 0x7000000000ull && vt < 0x7800000000ull ? *(uint64_t *)(uintptr_t)(vt + 0x100) : 0;
            uint64_t p8 = x0 >= 0x7000000000ull && x0 < 0x7800000000ull ? *(uint64_t *)(uintptr_t)(x0 + 8) : 0;
            fprintf(stderr, "[fnprof-bt] %llx entered from guest lr %llx x0 %llx (vtable %llx, +0x100 %llx, [x0+8] %llx):\n",
                    (unsigned long long)a, (unsigned long long)lr, (unsigned long long)x0, (unsigned long long)vt,
                    (unsigned long long)v100, (unsigned long long)p8);
            plat_print_backtrace();  // (execinfo is macOS / glibc only)
        }
}

static bool guest_range(uint64_t address, uint64_t size) {
    return address >= GUEST_LO && address < GUEST_HI && size <= GUEST_HI - address;
}

static void trace_managed_error(uint64_t object, uint64_t lr) {
    if (!guest_range(object, 0x60)) return;
    uint64_t klass = LD64(object);
    if (!guest_range(klass, 0x20)) return;
    uint64_t name = LD64(klass + 0x10);
    if (!guest_range(name, 96)) return;
    LOG("[engage-managed] %.96s at %llx\n", (const char *)(uintptr_t)name, lr);
    for (uint64_t offset = 0x10; offset < 0x60; offset += 8) {
        uint64_t candidate = LD64(object + offset);
        if (!guest_range(candidate, 20)) continue;
        uint32_t length = LD32(candidate + 16);
        if (!length || length > 384 || !guest_range(candidate + 20, 2 * length))
            continue;
        char line[385];
        bool printable = true;
        for (uint32_t i = 0; i < length; i++) {
            uint16_t ch = LD16(candidate + 20 + 2 * i);
            if (ch != '\t' && ch != '\n' && (ch < 0x20 || ch > 0x7e)) {
                printable = false;
                break;
            }
            line[i] = ch == '\n' ? ' ' : (char)ch;
        }
        if (printable) {
            line[length] = 0;
            LOG("[engage-managed] +%llx %s\n", offset, line);
        }
    }
}

static void fnprof_hit(uint64_t a, uint64_t lr, uint64_t x0) {
    if (a == 0x7000432ca4ull && ENV("ENGAGE_TRACE_EXCEPTIONS")) trace_managed_error(x0, lr);
    engage_thread_pause_poll(a);
    if (!profile_entries) return;
    if (bt_n) bt_check(a, lr, x0);
    uint32_t h = (uint32_t)((a >> 2) * 0x9E3779B1u) & (NSLOT - 1);
    for (int n = 0; n < NSLOT; n++, h = (h + 1) & (NSLOT - 1)) {
        uint64_t cur = atomic_load_explicit(&slots[h].addr, memory_order_relaxed);
        if (cur == a || (cur == 0 && atomic_compare_exchange_strong(&slots[h].addr, &cur, a)) || cur == a) {
            atomic_fetch_add_explicit(&slots[h].count, 1, memory_order_relaxed);
            return;
        }
    }
}

CPU_PRESERVE_MOST __attribute__((cold)) void fnprof_hit_cpu(Cpu *c, uint64_t addr) {
    fnprof_hit(addr, c->x[30], c->x[0]);
}

static int cmp(const void *x, const void *y) {
    uint64_t a = ((const uint64_t *)x)[1], b = ((const uint64_t *)y)[1];
    return a < b ? 1 : a > b ? -1 : 0;
}

void fnprof_frame(uint64_t frame) {
    static long from = -2, to;
    if (from == -2) {
        from = -1;
        const char *e = getenv("LARECOMP_FNPROF");
        if (e && sscanf(e, "%ld:%ld", &from, &to) != 2) from = -1;
    }
    if (from < 0) return;
    if ((long)frame == from) {
        atomic_store_explicit(&profile_entries, true, memory_order_release);
        fnprof_sync_active(false);
        LOG("[fnprof] on at frame %llu\n", (unsigned long long)frame);
    }
    if ((long)frame != to) return;
    atomic_store_explicit(&profile_entries, false, memory_order_release);
    fnprof_sync_active(false);
    uint64_t (*rows)[2] = malloc(sizeof(uint64_t[2]) * NSLOT);
    int n = 0;
    for (int i = 0; i < NSLOT; i++)
        if (slots[i].addr) { rows[n][0] = slots[i].addr; rows[n][1] = slots[i].count; n++; }
    qsort(rows, n, sizeof rows[0], cmp);
    const char *out = getenv("LARECOMP_FNPROF_OUT") ? getenv("LARECOMP_FNPROF_OUT") : "build/fnprof.txt";  // (parallel runs)
    FILE *f = fopen(out, "w");
    for (int i = 0; f && i < n; i++) fprintf(f, "%llx %llu\n", (unsigned long long)rows[i][0], (unsigned long long)rows[i][1]);
    if (f) fclose(f);
    free(rows);
    LOG("[fnprof] %d functions, written %s (frames %ld-%ld)\n", n, out, from, to);
    from = -1;
}

// LARECOMP_FNPROF=0:<to>: profile from process start (threads the game starts before the first frame)
__attribute__((constructor)) static void fnprof_early(void) {
    const char *e = getenv("LARECOMP_FNPROF");
    if (e && e[0] == '0' && e[1] == ':') atomic_store_explicit(&profile_entries, true, memory_order_release);
    const char *tr = getenv("ENGAGE_TRACE_EXCEPTIONS");
    if (tr && *tr && strcmp(tr, "0") != 0) atomic_store_explicit(&g_fnprof_env, true, memory_order_release);
    fnprof_sync_active(false);
}
