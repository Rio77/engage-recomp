// Guest CPU state and helpers used by recompiled code.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct __attribute__((aligned(16))) Cpu {
    uint64_t x[32];          // x0-x30 (x[31] unused; sp is separate)
    uint64_t sp;             // 256
    uint64_t pc;             // 264: target for indirect dispatch
    uint64_t nzcv;           // 272: flags in bits 31..28
    uint64_t tpidr;          // 280
    uint64_t tpidrro;        // 288
    uint64_t excl_addr;      // 296
    uint64_t excl_val;       // 304
    void *thread;            // 312: runtime thread object
    uint64_t fpcr;           // 320: guest FPCR/FPSR (portable FP/SIMD lowering only; the asm path uses the host's)
    uint64_t fpsr;           // 328
    uint8_t poll_flag;       // 336: nonzero = FN_ENTER takes the slow path (GC pause safepoint, profiler)
    uint8_t _pad[512 - 337];
    __uint128_t v[32];       // 512
} Cpu;

_Static_assert(offsetof(Cpu, sp) == 256, "sp");
_Static_assert(offsetof(Cpu, pc) == 264, "pc");
_Static_assert(offsetof(Cpu, nzcv) == 272, "nzcv");
_Static_assert(offsetof(Cpu, fpcr) == 320, "fpcr");
_Static_assert(offsetof(Cpu, fpsr) == 328, "fpsr");
_Static_assert(offsetof(Cpu, poll_flag) == 336, "poll_flag");
_Static_assert(offsetof(Cpu, v) == 512, "v");

// Parameter lists of generated code. Guest memory never overlaps the Cpu, so a store to it cannot change a register.
// The compiler only uses that (CPU_ARG: __restrict) for a pointer that does not escape, and every guest call passes
// c on: CPU_REF promises that callees do not keep it. It also gives up on a pointer with more than 100 uses: the
// build raises that limit (-capture-tracking-max-uses-to-explore, engage_build.py / Makefile GENFLAGS).
// With this a register may stay unstored across a call that is not given c: anything that reads the Cpu must be
// passed c, and a function that setjmp returns into twice must let c escape (ENGAGE_EH_CALL).
// (-DENGAGE_NO_RESTRICT: measure without it.)
#define CPU_REF Cpu * __attribute__((noescape)) c
#ifdef ENGAGE_NO_RESTRICT
#define CPU_ARG Cpu * __attribute__((noescape)) c
#else
#define CPU_ARG Cpu * __restrict __attribute__((noescape)) c
#endif

typedef void (*GuestFn)(Cpu *);

// ---- runtime services (runtime/*.c)
void rt_dispatch(CPU_REF);                 // call function at c->pc
void rt_svc(CPU_REF, uint32_t imm, uint64_t pc);
void rt_brk(CPU_REF, uint32_t imm, uint64_t pc) __attribute__((noreturn));
void rt_udf(CPU_REF, uint64_t pc) __attribute__((noreturn));
uint64_t rt_ticks(void);

#if defined(__aarch64__)
static inline uint64_t rt_get_fpcr(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
static inline uint64_t rt_get_fpsr(void) { uint64_t v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)); return v; }
static inline void rt_set_fpcr(uint64_t v) { __asm__ volatile("msr fpcr, %0" :: "r"(v)); }
static inline void rt_set_fpsr(uint64_t v) { __asm__ volatile("msr fpsr, %0" :: "r"(v)); }
#else
// Host FP state is not the guest's here: code lifted with --simd=c keeps FPCR/FPSR in Cpu (c->fpcr, zeroed
// with the Cpu), so the host-side reset in thread start-up has nothing to do.
static inline uint64_t rt_get_fpcr(void) { return 0; }
static inline uint64_t rt_get_fpsr(void) { return 0; }
static inline void rt_set_fpcr(uint64_t v) { (void)v; }
static inline void rt_set_fpsr(uint64_t v) { (void)v; }
#endif

// ---- memory: guest addresses are host addresses
typedef uint16_t __attribute__((aligned(1), may_alias)) u16u;
typedef uint32_t __attribute__((aligned(1), may_alias)) u32u;
typedef uint64_t __attribute__((aligned(1), may_alias)) u64u;
typedef uint8_t __attribute__((may_alias)) u8a;

// On every backward jump of generated code: guest memory may have changed (another thread), so loads in the loop are
// made again. Without it CPU_ARG lets the compiler move the load of a spin wait out of its loop, which then never ends
// (a store to a register used to be enough of a barrier). Registers (c) stay promoted: the asm is not given c.
#define RT_LOOP() __asm__ volatile("" : : : "memory")

// Function-entry safepoint and profiler (runtime/fnprof.c): one predictable branch per call when off.
// The flag is an atomic read: another thread sets it, and with __restrict the compiler could otherwise hoist the
// read out of a loop the function is inlined into, so a GC pause would never be seen there. (Not volatile: a volatile
// access counts as c escaping, which turns __restrict off.) The slow path takes c
// itself: the GC reads a paused thread's registers from its Cpu (kernel.c get_thread_context), so they must all be
// stored by then, and with __restrict only a callee that is given c forces that.
#if defined(__has_attribute)
#if __has_attribute(preserve_most)
#define CPU_PRESERVE_MOST __attribute__((preserve_most))
#endif
#endif
#ifndef CPU_PRESERVE_MOST
#define CPU_PRESERVE_MOST
#endif
CPU_PRESERVE_MOST __attribute__((cold)) void fnprof_hit_cpu(CPU_REF, uint64_t addr);
#define FN_ENTER(a) do { if (__builtin_expect(__atomic_load_n(&c->poll_flag, __ATOMIC_RELAXED), 0)) fnprof_hit_cpu(c, a); } while (0)

#define LD8(a)  (*(const u8a *)(uintptr_t)(a))
#define LD16(a) (*(const u16u *)(uintptr_t)(a))
#define LD32(a) (*(const u32u *)(uintptr_t)(a))
#define LD64(a) (*(const u64u *)(uintptr_t)(a))
#define ST8(a, v)  (*(u8a *)(uintptr_t)(a) = (uint8_t)(v))
#define ST16(a, v) (*(u16u *)(uintptr_t)(a) = (uint16_t)(v))
#define ST32(a, v) (*(u32u *)(uintptr_t)(a) = (uint32_t)(v))
#define ST64(a, v) (*(u64u *)(uintptr_t)(a) = (uint64_t)(v))
// The same for a loop without calls, which has no RT_LOOP (tools/gen.py relax_loops): made on every turn, in order.
#define LDV8(a)  (*(const volatile u8a *)(uintptr_t)(a))
#define LDV16(a) (*(const volatile u16u *)(uintptr_t)(a))
#define LDV32(a) (*(const volatile u32u *)(uintptr_t)(a))
#define LDV64(a) (*(const volatile u64u *)(uintptr_t)(a))
#define STV8(a, v)  (*(volatile u8a *)(uintptr_t)(a) = (uint8_t)(v))
#define STV16(a, v) (*(volatile u16u *)(uintptr_t)(a) = (uint16_t)(v))
#define STV32(a, v) (*(volatile u32u *)(uintptr_t)(a) = (uint32_t)(v))
#define STV64(a, v) (*(volatile u64u *)(uintptr_t)(a) = (uint64_t)(v))

// ARM orders a STLR before a later LDAR; release/acquire does not (x86 lets the load pass the buffered store). Unity's
// stream buffer sleeps on that order ("I need a signal"; is there really nothing new?): the render thread lost
// wake-ups and the game hung with every thread waiting. (-DENGAGE_STLR_RELEASE: the old lowering, to compare.)
#ifdef ENGAGE_STLR_RELEASE
#define GUEST_STLR __ATOMIC_RELEASE
#define GUEST_LDAR __ATOMIC_ACQUIRE
#else
#define GUEST_STLR __ATOMIC_SEQ_CST
#define GUEST_LDAR __ATOMIC_SEQ_CST
#endif

// ---- exclusive monitor (emulated with compare-and-swap)
#define EXCL(N, T)                                                                         \
    static inline uint64_t ldx##N(CPU_REF, uint64_t a) {                                    \
        T v = __atomic_load_n((T *)(uintptr_t)a, __ATOMIC_ACQUIRE);                        \
        c->excl_addr = a;                                                                  \
        c->excl_val = v;                                                                   \
        return v;                                                                          \
    }                                                                                      \
    static inline uint32_t stx##N(CPU_REF, uint64_t a, uint64_t v) {                        \
        if (c->excl_addr != a) return 1;                                                   \
        c->excl_addr = ~0ull;                                                              \
        T expected = (T)c->excl_val;                                                       \
        return !__atomic_compare_exchange_n((T *)(uintptr_t)a, &expected, (T)v, 0,         \
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);           \
    }                                                                                      \
    static inline uint64_t lda##N(uint64_t a) {                                            \
        return __atomic_load_n((T *)(uintptr_t)a, GUEST_LDAR);                             \
    }                                                                                      \
    static inline void stl##N(uint64_t a, uint64_t v) {                                    \
        __atomic_store_n((T *)(uintptr_t)a, (T)v, GUEST_STLR);                             \
    }
EXCL(8, uint8_t)
EXCL(16, uint16_t)
EXCL(32, uint32_t)
EXCL(64, uint64_t)

// ---- flags (packed NZCV in bits 31..28)
#define FLAG_N(c) (((c)->nzcv >> 31) & 1)
#define FLAG_Z(c) (((c)->nzcv >> 30) & 1)
#define FLAG_C(c) (((c)->nzcv >> 29) & 1)
#define FLAG_V(c) (((c)->nzcv >> 28) & 1)
#define COND_EQ(c) (FLAG_Z(c))
#define COND_NE(c) (!FLAG_Z(c))
#define COND_CS(c) (FLAG_C(c))
#define COND_CC(c) (!FLAG_C(c))
#define COND_MI(c) (FLAG_N(c))
#define COND_PL(c) (!FLAG_N(c))
#define COND_VS(c) (FLAG_V(c))
#define COND_VC(c) (!FLAG_V(c))
#define COND_HI(c) (FLAG_C(c) && !FLAG_Z(c))
#define COND_LS(c) (!(FLAG_C(c) && !FLAG_Z(c)))
#define COND_GE(c) (FLAG_N(c) == FLAG_V(c))
#define COND_LT(c) (FLAG_N(c) != FLAG_V(c))
#define COND_GT(c) (!FLAG_Z(c) && FLAG_N(c) == FLAG_V(c))
#define COND_LE(c) (!(!FLAG_Z(c) && FLAG_N(c) == FLAG_V(c)))

#define MKFLAGS(n, z, cy, v) \
    (((uint64_t)(n) << 31) | ((uint64_t)(z) << 30) | ((uint64_t)(cy) << 29) | ((uint64_t)(v) << 28))

static inline uint64_t adds64(CPU_REF, uint64_t a, uint64_t b) {
    uint64_t r = a + b;
    c->nzcv = MKFLAGS(r >> 63, r == 0, r < a, ((a ^ r) & (b ^ r)) >> 63);
    return r;
}
static inline uint64_t subs64(CPU_REF, uint64_t a, uint64_t b) {
    uint64_t r = a - b;
    c->nzcv = MKFLAGS(r >> 63, r == 0, a >= b, ((a ^ b) & (a ^ r)) >> 63);
    return r;
}
static inline uint32_t adds32(CPU_REF, uint32_t a, uint32_t b) {
    uint32_t r = a + b;
    c->nzcv = MKFLAGS(r >> 31, r == 0, r < a, ((a ^ r) & (b ^ r)) >> 31);
    return r;
}
static inline uint32_t subs32(CPU_REF, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    c->nzcv = MKFLAGS(r >> 31, r == 0, a >= b, ((a ^ b) & (a ^ r)) >> 31);
    return r;
}
static inline uint64_t logic64(CPU_REF, uint64_t r) { c->nzcv = MKFLAGS(r >> 63, r == 0, 0, 0); return r; }
static inline uint32_t logic32(CPU_REF, uint32_t r) { c->nzcv = MKFLAGS(r >> 31, r == 0, 0, 0); return r; }

#define ADC_IMPL(N, S)                                                                     \
    static inline uint##N##_t adc##N(CPU_REF, uint##N##_t a, uint##N##_t b) {               \
        return a + b + (uint##N##_t)FLAG_C(c);                                             \
    }                                                                                      \
    static inline uint##N##_t sbc##N(CPU_REF, uint##N##_t a, uint##N##_t b) {               \
        return a - b - 1 + (uint##N##_t)FLAG_C(c);                                         \
    }                                                                                      \
    static inline uint##N##_t adcs##N(CPU_REF, uint##N##_t a, uint##N##_t b) {              \
        uint##N##_t cin = FLAG_C(c), r = a + b + cin;                                      \
        int carry = cin ? r <= a : r < a;                                                  \
        c->nzcv = MKFLAGS(r >> (N - 1), r == 0, carry, ((a ^ r) & (b ^ r)) >> (N - 1));    \
        return r;                                                                          \
    }                                                                                      \
    static inline uint##N##_t sbcs##N(CPU_REF, uint##N##_t a, uint##N##_t b) {              \
        return adcs##N(c, a, (uint##N##_t)~b);                                             \
    }
ADC_IMPL(64, )
ADC_IMPL(32, )

// ---- local-variable flags (used by gen.py localize_nzcv to eliminate dead NZCV bit-packing across calls/returns)
#define FLAG_NL(nz) (((nz) >> 31) & 1)
#define FLAG_ZL(nz) (((nz) >> 30) & 1)
#define FLAG_CL(nz) (((nz) >> 29) & 1)
#define FLAG_VL(nz) (((nz) >> 28) & 1)
#define COND_EQ_L(nz) (FLAG_ZL(nz))
#define COND_NE_L(nz) (!FLAG_ZL(nz))
#define COND_CS_L(nz) (FLAG_CL(nz))
#define COND_CC_L(nz) (!FLAG_CL(nz))
#define COND_MI_L(nz) (FLAG_NL(nz))
#define COND_PL_L(nz) (!FLAG_NL(nz))
#define COND_VS_L(nz) (FLAG_VL(nz))
#define COND_VC_L(nz) (!FLAG_VL(nz))
#define COND_HI_L(nz) (FLAG_CL(nz) && !FLAG_ZL(nz))
#define COND_LS_L(nz) (!(FLAG_CL(nz) && !FLAG_ZL(nz)))
#define COND_GE_L(nz) (FLAG_NL(nz) == FLAG_VL(nz))
#define COND_LT_L(nz) (FLAG_NL(nz) != FLAG_VL(nz))
#define COND_GT_L(nz) (!FLAG_ZL(nz) && FLAG_NL(nz) == FLAG_VL(nz))
#define COND_LE_L(nz) (!(!FLAG_ZL(nz) && FLAG_NL(nz) == FLAG_VL(nz)))

static inline uint64_t adds64_l(uint64_t *nz, uint64_t a, uint64_t b) {
    uint64_t r = a + b;
    *nz = MKFLAGS(r >> 63, r == 0, r < a, ((a ^ r) & (b ^ r)) >> 63);
    return r;
}
static inline uint64_t subs64_l(uint64_t *nz, uint64_t a, uint64_t b) {
    uint64_t r = a - b;
    *nz = MKFLAGS(r >> 63, r == 0, a >= b, ((a ^ b) & (a ^ r)) >> 63);
    return r;
}
static inline uint32_t adds32_l(uint64_t *nz, uint32_t a, uint32_t b) {
    uint32_t r = a + b;
    *nz = MKFLAGS(r >> 31, r == 0, r < a, ((a ^ r) & (b ^ r)) >> 31);
    return r;
}
static inline uint32_t subs32_l(uint64_t *nz, uint32_t a, uint32_t b) {
    uint32_t r = a - b;
    *nz = MKFLAGS(r >> 31, r == 0, a >= b, ((a ^ b) & (a ^ r)) >> 31);
    return r;
}
static inline uint64_t logic64_l(uint64_t *nz, uint64_t r) { *nz = MKFLAGS(r >> 63, r == 0, 0, 0); return r; }
static inline uint32_t logic32_l(uint64_t *nz, uint32_t r) { *nz = MKFLAGS(r >> 31, r == 0, 0, 0); return r; }
#define ADC_IMPL_L(N)                                                                       \
    static inline uint##N##_t adc##N##_l(uint64_t nz, uint##N##_t a, uint##N##_t b) {       \
        return a + b + (uint##N##_t)FLAG_CL(nz);                                            \
    }                                                                                       \
    static inline uint##N##_t sbc##N##_l(uint64_t nz, uint##N##_t a, uint##N##_t b) {       \
        return a - b - 1 + (uint##N##_t)FLAG_CL(nz);                                        \
    }                                                                                       \
    static inline uint##N##_t adcs##N##_l(uint64_t *nz, uint##N##_t a, uint##N##_t b) {     \
        uint##N##_t cin = FLAG_CL(*nz), r = a + b + cin;                                    \
        int carry = cin ? r <= a : r < a;                                                   \
        *nz = MKFLAGS(r >> (N - 1), r == 0, carry, ((a ^ r) & (b ^ r)) >> (N - 1));         \
        return r;                                                                           \
    }                                                                                       \
    static inline uint##N##_t sbcs##N##_l(uint64_t *nz, uint##N##_t a, uint##N##_t b) {     \
        return adcs##N##_l(nz, a, (uint##N##_t)~b);                                         \
    }
ADC_IMPL_L(64)
ADC_IMPL_L(32)

// ---- bit ops
#define ROR64(v, r) ((uint64_t)(v) >> ((r) & 63) | (uint64_t)(v) << ((64 - ((r) & 63)) & 63))
#define ROR32(v, r) ((uint32_t)(v) >> ((r) & 31) | (uint32_t)(v) << ((32 - ((r) & 31)) & 31))
static inline uint64_t clz64(uint64_t v) { return v ? __builtin_clzll(v) : 64; }
static inline uint32_t clz32(uint32_t v) { return v ? __builtin_clz(v) : 32; }
static inline uint64_t cls64(uint64_t v) { return clz64(v ^ (uint64_t)((int64_t)v >> 1)) - 1; }
static inline uint32_t cls32(uint32_t v) { return clz32(v ^ (uint32_t)((int32_t)v >> 1)) - 1; }
static inline uint64_t rbit64(uint64_t v) { return __builtin_bitreverse64(v); }
static inline uint32_t rbit32(uint32_t v) { return __builtin_bitreverse32(v); }
static inline uint32_t rev16_32(uint32_t v) { return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu); }
static inline uint64_t rev16_64(uint64_t v) {
    return ((v & 0x00ff00ff00ff00ffull) << 8) | ((v >> 8) & 0x00ff00ff00ff00ffull);
}
static inline uint64_t rev32_64(uint64_t v) {
    return ((uint64_t)__builtin_bswap32((uint32_t)v)) | ((uint64_t)__builtin_bswap32((uint32_t)(v >> 32)) << 32);
}
static inline uint64_t udiv64(uint64_t a, uint64_t b) { return b ? a / b : 0; }
static inline uint32_t udiv32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
static inline uint64_t sdiv64(uint64_t a, uint64_t b) {
    if (!b) return 0;
    if ((int64_t)a == INT64_MIN && (int64_t)b == -1) return a;
    return (uint64_t)((int64_t)a / (int64_t)b);
}
static inline uint32_t sdiv32(uint32_t a, uint32_t b) {
    if (!b) return 0;
    if ((int32_t)a == INT32_MIN && (int32_t)b == -1) return a;
    return (uint32_t)((int32_t)a / (int32_t)b);
}

// Portable FP/SIMD helpers for code lifted with --simd=c (default off AArch64; gen.py includes simd.h itself
// in that mode, so AArch64 hosts can build it too).
#if !defined(__cplusplus) && !defined(__aarch64__)
#include "simd.h"
#endif
