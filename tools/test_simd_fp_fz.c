// Bit-exact verification of simd_fp.h FPCR.FZ=1, RMode=0 fast path vs slow/vslow reference.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"
#include "simd.h"

static float f32_from_u(uint32_t u) { float x; memcpy(&x, &u, 4); return x; }
static uint32_t f32_to_u(float x) { uint32_t u; memcpy(&u, &x, 4); return u; }
static double f64_from_u(uint64_t u) { double x; memcpy(&x, &u, 8); return x; }
static uint64_t f64_to_u(double x) { uint64_t u; memcpy(&u, &x, 8); return u; }

int main(void) {
    static const uint32_t s_vals[] = {
        0x00000000u, 0x80000000u,  // +0, -0
        0x00000001u, 0x80000001u,  // min subnormal
        0x007fffffu, 0x807fffffu,  // max subnormal
        0x00800000u, 0x80800000u,  // MINN (smallest normal)
        0x00800001u,               // MINN + 1 ulp
        0x3f000000u, 0xbf000000u,  // +0.5, -0.5
        0x3f800000u, 0xbf800000u,  // +1.0, -1.0
        0x40400000u,               // +3.0
        0x7f7fffffu,               // FLT_MAX
        0x7f800000u, 0xff800000u,  // +inf, -inf
        0x7fc00123u, 0x7f800456u,  // QNaN, SNaN
    };
    static const uint64_t d_vals[] = {
        0x0000000000000000ull, 0x8000000000000000ull,
        0x0000000000000001ull, 0x000fffffffffffffull,
        0x0010000000000000ull, 0x8010000000000000ull,
        0x3fe0000000000000ull, 0x3ff0000000000000ull,
        0xbff0000000000000ull, 0x7ff0000000000000ull,
        0x7ff8000000000123ull, 0x7ff0000000000456ull,
    };
    static const int ops[] = {
        FOP_ADD, FOP_SUB, FOP_MUL, FOP_DIV, FOP_SQRT, FOP_MADD,
        FOP_MULX, FOP_NMUL, FOP_ABD, FOP_RECPS, FOP_RSQRTS,
        FOP_MAX, FOP_MIN, FOP_MAXNM, FOP_MINNM,
    };

    Cpu c = {0};
    const uint32_t fpcrs[] = { FPCR_FZ, FPCR_FZ | FPCR_DN };
    const size_t ns = sizeof s_vals / sizeof *s_vals;
    const size_t nd = sizeof d_vals / sizeof *d_vals;

    for (size_t fi = 0; fi < 2; fi++) {
        c.fpcr = fpcrs[fi];
        for (size_t oi = 0; oi < sizeof ops / sizeof *ops; oi++) {
            int op = ops[oi];
            // Scalar float: op_s vs slow_s
            for (size_t i = 0; i < ns; i++) {
                for (size_t j = 0; j < ns; j++) {
                    float a = f32_from_u(s_vals[i]);
                    float b = f32_from_u(s_vals[j]);
                    float d = f32_from_u(s_vals[(i + j) % ns]);
                    float got = op_s(&c, op, a, b, d);
                    float ref = slow_s((uint32_t)c.fpcr, op, a, b, d);
                    if (f32_to_u(got) != f32_to_u(ref)) {
                        fprintf(stderr, "FAIL scalar f32 fpcr=%x op=%d a=%08x b=%08x d=%08x got=%08x ref=%08x\n",
                                c.fpcr, op, s_vals[i], s_vals[j], s_vals[(i + j) % ns], f32_to_u(got), f32_to_u(ref));
                        return 1;
                    }
                }
            }
            // Vector 4-wide float: vop_s vs lane-wise slow_s
            for (size_t i = 0; i < ns; i++) {
                vf32 va = { f32_from_u(s_vals[i]), f32_from_u(s_vals[(i + 1) % ns]),
                           f32_from_u(s_vals[(i + 2) % ns]), f32_from_u(s_vals[(i + 3) % ns]) };
                vf32 vb = { f32_from_u(s_vals[(i * 3 + 1) % ns]), f32_from_u(s_vals[(i * 3 + 4) % ns]),
                           f32_from_u(s_vals[(i * 3 + 7) % ns]), f32_from_u(s_vals[(i * 3 + 11) % ns]) };
                vf32 vd = { f32_from_u(s_vals[(i * 5 + 2) % ns]), f32_from_u(s_vals[(i * 5 + 5) % ns]),
                           f32_from_u(s_vals[(i * 5 + 8) % ns]), f32_from_u(s_vals[(i * 5 + 13) % ns]) };
                vf32 vgot = vop_s(&c, op, va, vb, vd);
                for (int k = 0; k < 4; k++) {
                    float ref = slow_s((uint32_t)c.fpcr, op, va[k], vb[k], vd[k]);
                    if (f32_to_u(vgot[k]) != f32_to_u(ref)) {
                        fprintf(stderr, "FAIL vec f32 fpcr=%x op=%d lane=%d got=%08x ref=%08x\n",
                                c.fpcr, op, k, f32_to_u(vgot[k]), f32_to_u(ref));
                        return 1;
                    }
                }
            }
            // Scalar + 2-wide vector double: op_d / vop_d vs slow_d
            for (size_t i = 0; i < nd; i++) {
                for (size_t j = 0; j < nd; j++) {
                    double a = f64_from_u(d_vals[i]);
                    double b = f64_from_u(d_vals[j]);
                    double d = f64_from_u(d_vals[(i + j) % nd]);
                    double got = op_d(&c, op, a, b, d);
                    double ref = slow_d((uint32_t)c.fpcr, op, a, b, d);
                    if (f64_to_u(got) != f64_to_u(ref)) {
                        fprintf(stderr, "FAIL scalar f64 fpcr=%x op=%d got=%016llx ref=%016llx\n",
                                c.fpcr, op, (unsigned long long)f64_to_u(got), (unsigned long long)f64_to_u(ref));
                        return 1;
                    }
                }
                vf64 va = { f64_from_u(d_vals[i]), f64_from_u(d_vals[(i + 1) % nd]) };
                vf64 vb = { f64_from_u(d_vals[(i * 3 + 2) % nd]), f64_from_u(d_vals[(i * 3 + 5) % nd]) };
                vf64 vd = { f64_from_u(d_vals[(i * 5 + 1) % nd]), f64_from_u(d_vals[(i * 5 + 4) % nd]) };
                vf64 vgot = vop_d(&c, op, va, vb, vd);
                for (int k = 0; k < 2; k++) {
                    double ref = slow_d((uint32_t)c.fpcr, op, va[k], vb[k], vd[k]);
                    if (f64_to_u(vgot[k]) != f64_to_u(ref)) {
                        fprintf(stderr, "FAIL vec f64 fpcr=%x op=%d lane=%d\n", c.fpcr, op, k);
                        return 1;
                    }
                }
            }
        }
    }

    // Explicit tininess-before-rounding test (0x00800000 - tiny ulp rounds up to MINN in RN, must flush to 0 under FZ)
    c.fpcr = FPCR_FZ;
    {
        float a = f32_from_u(0x00800000u);  // MINN = 2^-126
        float b = f32_from_u(0x3f7fffffu);  // 1 - 2^-24 (product = 2^-126 * (1 - 2^-24) -> rounds to MINN in RN, < MINN in TZ!)
        float got = op_s(&c, FOP_MUL, a, b, 0.0f);
        float ref = slow_s((uint32_t)c.fpcr, FOP_MUL, a, b, 0.0f);
        assert(f32_to_u(got) == 0u && f32_to_u(ref) == 0u);
        vf32 va = {a, 2.0f, a, -a}, vb = {b, 3.0f, b, b}, vd = {0, 0, 0, 0};
        vf32 vg = vop_s(&c, FOP_MUL, va, vb, vd);
        assert(f32_to_u(vg[0]) == 0u && vg[1] == 6.0f && f32_to_u(vg[2]) == 0u && f32_to_u(vg[3]) == 0x80000000u);
        // Mixed strictly-subnormal + unused-lane QNaN under FZ=1 (must flush subnormal AND propagate QNaN via vnan)
        vf32 ma = {f32_from_u(0x00800000u), f32_from_u(0x7fc00123u), -f32_from_u(0x00800000u), 1.5f};
        vf32 mb = {0.25f, 2.0f, 0.25f, 4.0f};
        vf32 mg = vop_s(&c, FOP_MUL, ma, mb, vd);
        assert(f32_to_u(mg[0]) == 0u && f32_to_u(mg[1]) == 0x7fc00123u && f32_to_u(mg[2]) == 0x80000000u && mg[3] == 6.0f);
        // simd_d2s under FZ=1, RMode=0: normal + subnormal boundary
        assert(f32_to_u(simd_d2s(&c, 0x1p-127)) == 0u);
        assert(f32_to_u(simd_d2s(&c, -0x1p-127)) == 0x80000000u);
        assert(f32_to_u(simd_d2s(&c, 0x1p-126)) == 0x00800000u);
        assert(f32_to_u(simd_d2s(&c, 1.5)) == f32_to_u(1.5f));
    }

    printf("PASS test_simd_fp_fz\n");
    return 0;
}
