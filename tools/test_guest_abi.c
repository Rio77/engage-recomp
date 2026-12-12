// What generated code must keep true with CPU_ARG (__restrict) and FN_ENTER (runtime/cpu.h): a pause is seen inside
// an inlined loop, the slow path finds every register stored in the Cpu (the GC reads it there) and clobbers none,
// and an exception landing sees what the unwinder wrote. Built with GENFLAGS, the guest half noinline in its own unit
// (-DGUEST) so the compiler cannot look through the calls. Also: a STLR is ordered before a later LDAR (without it two
// threads that publish and then check whether the other sleeps can both miss: Unity's render thread lost wake-ups).
#include <setjmp.h>
#include <stdint.h>
#include "cpu.h"
#include "engage_unwind.h"

extern volatile uint64_t g_spin;
void host_call(Cpu *c);

#ifdef GUEST
void f_leaf(CPU_ARG) { FN_ENTER(0x100); c->x[5] = c->x[4] + 1; c->x[4] += 1; }
void f_loop(CPU_ARG) { while (g_spin) f_leaf(c); }
void f_gc_caller(CPU_ARG) { c->x[5] = c->x[4] + 1; c->sp -= 16; FN_ENTER(0x200);  /* (as an inlined callee) */ c->x[5] *= 3; c->sp += 16; }
void f_live(CPU_ARG) {  // values live in registers across the slow path
    uint64_t a = c->x[0], b = c->x[1], d = c->x[2], e = c->x[3], g = c->x[6], h = c->x[7], i = c->x[8], k = c->x[9];
    FN_ENTER(0x300);
    c->x[10] = a + 3 * b + 5 * d + 7 * e + 11 * g + 13 * h + 17 * i + 19 * k;
}
void f_publish_check(CPU_ARG) { stl32(c->x[0], 1); c->x[2] = (uint64_t)(lda32(c->x[1])); }
void f_spin(CPU_ARG) {  // ldr w8, [x9]; cbnz w8, . (a spin wait on plain loads, as the generator emits it)
L_spin:;
    { uint64_t ea = c->x[9] + 0x0ull; uint64_t v = LDV32(ea); c->x[8] = (uint64_t)(v); }
    if ((uint32_t)c->x[8] != 0) { goto L_spin; }
}
void f_spin_barrier(CPU_ARG) {  // the same in a loop whose barrier is kept
L_spin:;
    { uint64_t ea = c->x[9] + 0x0ull; uint64_t v = LD32(ea); c->x[8] = (uint64_t)(v); }
    if ((uint32_t)c->x[8] != 0) { RT_LOOP(); goto L_spin; }
}
void f_spin_store(CPU_ARG) {  // str w10, [x9]; ldr w8, [x9, #4]; cbz w8, . (tell the other thread, wait for its answer)
L_spin:;
    { uint64_t ea = c->x[9] + 0x0ull; STV32(ea, (uint32_t)c->x[10]); }
    { uint64_t ea = c->x[9] + 0x4ull; uint64_t v = LDV32(ea); c->x[8] = (uint64_t)(v); }
    if ((uint32_t)c->x[8] == 0) { goto L_spin; }
}
void f_store(CPU_ARG) { ST64(c->x[0], 77); c->x[1] = c->x[0]; ST64(c->x[0] + 8, c->x[1]); }
void f_throw(CPU_ARG) {
    FN_ENTER(0x7000001000);
    c->sp -= 32; c->x[29] = c->sp; c->x[0] = 7; c->x[19] = 41;
    c->x[30] = 0x7000001010ull;
    ENGAGE_EH_CALL(c, 0x7000001000ull, 0x7000002000ull, host_call(c));
    c->x[2] = c->x[0]; c->sp += 32; return;
L_dispatch:
    switch (c->pc) { case 0x7000001020ull: goto L_lp; default: break; }
    c->x[2] = 0xbad; return;
L_lp:
    c->x[2] = c->x[0]; c->x[3] = c->x[19]; c->sp += 32;
}
#else
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
volatile uint64_t g_spin = 1;
void f_loop(Cpu *), f_gc_caller(Cpu *), f_live(Cpu *), f_store(Cpu *), f_throw(Cpu *);
void rt_fatal_trace(void) { abort(); }
static Cpu cpu;
static volatile int hits;
static uint64_t seen_x5, seen_sp;
static int mode;
__attribute__((noinline)) static void slow(uint64_t a) {
    hits++;
    if (a == 0x100) g_spin = 0;
    if (a == 0x200) { seen_x5 = cpu.x[5]; seen_sp = cpu.sp; }
    char buf[64]; snprintf(buf, sizeof buf, "%d %g", hits, (double)hits);  // uses every caller-saved register
}
CPU_PRESERVE_MOST __attribute__((cold)) void fnprof_hit_cpu(Cpu *c, uint64_t a) { CHECK(c == &cpu); slow(a); }
void engage_resume_exception(Cpu *c);
void host_call(Cpu *c) {
    if (mode == 0) { c->x[0] = 5; return; }
    c->x[0] = 99; c->x[19] = 42; c->x[30] = 0x7000001020ull;  // what the SDK's unwinder leaves for a landing pad
    engage_resume_exception(c);
}
static void *loop(void *a) { (void)a; f_loop(&cpu); return NULL; }
void f_publish_check(CPU_ARG);
void f_spin(CPU_ARG);
void f_spin_barrier(CPU_ARG);
void f_spin_store(CPU_ARG);
static uint32_t spin_flag = 1, spin_done;
static uint32_t chat[2];
static void *spin_store_thread(void *arg) {
    static _Alignas(64) Cpu c4;
    (void)arg;
    c4.x[9] = (uintptr_t)chat;
    c4.x[10] = 7;
    f_spin_store(&c4);
    __atomic_store_n(&spin_done, 3, __ATOMIC_SEQ_CST);
    return NULL;
}
static void *spin_barrier_thread(void *arg) {
    static _Alignas(64) Cpu c5;
    (void)arg;
    c5.x[9] = (uintptr_t)&spin_flag;
    f_spin_barrier(&c5);
    __atomic_store_n(&spin_done, 2, __ATOMIC_SEQ_CST);
    return NULL;
}
static void *spin_thread(void *arg) {
    static _Alignas(64) Cpu c3;
    (void)arg;
    c3.x[9] = (uintptr_t)&spin_flag;
    f_spin(&c3);
    __atomic_store_n(&spin_done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}
static _Alignas(64) uint32_t sb_x;
static _Alignas(64) uint32_t sb_y;
static _Alignas(64) uint32_t sb_go;
static _Alignas(64) uint32_t sb_done;
static _Alignas(64) uint32_t sb_r;
enum { SB_ROUNDS = 1000000 };
static void *sb_thread(void *arg) {
    static _Alignas(64) Cpu c2;
    (void)arg;
    for (uint32_t i = 1; i <= SB_ROUNDS; i++) {
        while (__atomic_load_n(&sb_go, __ATOMIC_ACQUIRE) != i) __builtin_ia32_pause();
        c2.x[0] = (uintptr_t)&sb_y; c2.x[1] = (uintptr_t)&sb_x; f_publish_check(&c2);
        sb_r = (uint32_t)c2.x[2];
        __atomic_store_n(&sb_done, i, __ATOMIC_RELEASE);
    }
    return NULL;
}
static int store_buffering(void) {
    static _Alignas(64) Cpu c1;
    pthread_t t;
    int both_missed = 0;
    pthread_create(&t, NULL, sb_thread, NULL);
    for (uint32_t i = 1; i <= SB_ROUNDS; i++) {
        __atomic_store_n(&sb_x, 0, __ATOMIC_SEQ_CST); __atomic_store_n(&sb_y, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&sb_go, i, __ATOMIC_SEQ_CST);
        for (volatile int k = (int)(i & 63); k > 0; k--) ;  // (sweep the alignment of the two threads)
        c1.x[0] = (uintptr_t)&sb_x; c1.x[1] = (uintptr_t)&sb_y; f_publish_check(&c1);
        while (__atomic_load_n(&sb_done, __ATOMIC_ACQUIRE) != i) __builtin_ia32_pause();
        both_missed += c1.x[2] == 0 && sb_r == 0;
    }
    pthread_join(t, NULL);
    return both_missed;
}

#ifdef _WIN32
static void CALLBACK watchdog(PVOID context, BOOLEAN timed_out) {
    (void)context;
    (void)timed_out;
    _Exit(124);
}
#endif

int main(void) {
#ifdef _WIN32
    HANDLE timer;
    CHECK(CreateTimerQueueTimer(&timer, NULL, watchdog, NULL, 60000, 0, WT_EXECUTEONLYONCE));
#else
    alarm(60);
#endif
    pthread_t t;
    pthread_create(&t, NULL, loop, NULL);
    usleep(50000);
    CHECK(hits == 0);
    __atomic_store_n(&cpu.poll_flag, 1, __ATOMIC_SEQ_CST);  // a pause requested while the loop runs
    for (int i = 0; i < 200 && !hits; i++) usleep(10000);
    CHECK(hits > 0);
    pthread_join(t, NULL);

    cpu.x[4] = 10; cpu.sp = 1000; f_gc_caller(&cpu);
    CHECK(seen_x5 == 11 && seen_sp == 984 && cpu.x[5] == 33 && cpu.sp == 1000);
    uint64_t want = 0, k[] = {1, 3, 5, 7, 11, 13, 17, 19}; int r[] = {0, 1, 2, 3, 6, 7, 8, 9};
    for (int i = 0; i < 8; i++) { cpu.x[r[i]] = 1000 + i; want += k[i] * (1000 + i); }
    f_live(&cpu); CHECK(cpu.x[10] == want);
    uint64_t mem[2] = {0, 0}; cpu.x[0] = (uintptr_t)mem; f_store(&cpu);
    CHECK(mem[0] == 77 && mem[1] == (uintptr_t)mem);
    for (int flag = 0; flag < 2; flag++) {
        cpu.poll_flag = flag;
        for (mode = 0; mode < 2; mode++) for (int n = 0; n < 3; n++) {
            cpu.sp = 4096; cpu.pc = 0; f_throw(&cpu);
            CHECK(cpu.sp == 4096);
            if (mode == 0) CHECK(cpu.x[2] == 5); else CHECK(cpu.x[2] == 99 && cpu.x[3] == 42);
        }
    }
    pthread_create(&t, NULL, spin_thread, NULL);
    usleep(50000);
    CHECK(!__atomic_load_n(&spin_done, __ATOMIC_SEQ_CST));
    __atomic_store_n(&spin_flag, 0, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 200 && !__atomic_load_n(&spin_done, __ATOMIC_SEQ_CST); i++) usleep(10000);
    CHECK(__atomic_load_n(&spin_done, __ATOMIC_SEQ_CST));  // (else the flag's load was moved out of the loop)
    __atomic_store_n(&spin_flag, 1, __ATOMIC_SEQ_CST);
    pthread_create(&t, NULL, spin_barrier_thread, NULL);
    usleep(50000);
    __atomic_store_n(&spin_flag, 0, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 200 && __atomic_load_n(&spin_done, __ATOMIC_SEQ_CST) != 2; i++) usleep(10000);
    CHECK(__atomic_load_n(&spin_done, __ATOMIC_SEQ_CST) == 2);
    pthread_create(&t, NULL, spin_store_thread, NULL);
    for (int i = 0; i < 200 && __atomic_load_n(&chat[0], __ATOMIC_SEQ_CST) != 7; i++) usleep(10000);
    CHECK(__atomic_load_n(&chat[0], __ATOMIC_SEQ_CST) == 7);  // (else the store was moved out of the loop)
    __atomic_store_n(&chat[1], 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 200 && __atomic_load_n(&spin_done, __ATOMIC_SEQ_CST) != 3; i++) usleep(10000);
    CHECK(__atomic_load_n(&spin_done, __ATOMIC_SEQ_CST) == 3);
    int both_missed = store_buffering();
    if (both_missed) fprintf(stderr, "STLR/LDAR reordered %d times\n", both_missed);
    CHECK(both_missed == 0);
    puts("guest abi: ok");
    return 0;
}
#endif
