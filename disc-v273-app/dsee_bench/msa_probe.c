#include "msa_probe.h"

#include "dsee_math.h"

#include <stddef.h>
#include <stdint.h>

#if defined(__mips_msa)
#include <msa.h>
#endif

#ifndef MSA_P5600_SELFTEST
#include <fcntl.h>
#include <linux/fb.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__mips_msa)
#include <setjmp.h>
#include <signal.h>
#endif
#endif

#define FB_W 360U
#define FB_H 360U
#define FB_PIXELS (FB_W * FB_H)
#define FB_BYTES (FB_PIXELS * 4U)
#define BQ_LEN 128U

#if defined(__mips_msa)

static int msa_float_bits_eq_or_ulp(float a, float b)
{
    if (a != a && b != b)
        return 0;
    if (a != a || b != b)
        return 0x7fffffff;
    if (a == 0.0f && b == 0.0f)
        return 0;
    union { float f; int32_t i; } ua, ub;
    ua.f = a;
    ub.f = b;
    int32_t ia = ua.i;
    int32_t ib = ub.i;
    if (ia < 0)
        ia = (int32_t)(0x80000000u - (uint32_t)ia);
    if (ib < 0)
        ib = (int32_t)(0x80000000u - (uint32_t)ib);
    int64_t d = (int64_t)ia - (int64_t)ib;
    if (d < 0)
        d = -d;
    return (d > 0x7fffffffLL) ? 0x7fffffff : (int)d;
}

static __attribute__((noinline)) void msa_int_check_raw(bool *ok_out)
{
    int32_t a[4] __attribute__((aligned(16))) = {1, -2, 300, -400};
    int32_t b[4] __attribute__((aligned(16))) = {5, 6, -7, 8};
    int32_t r_add[4] __attribute__((aligned(16))) = {0};
    int32_t r_mul[4] __attribute__((aligned(16))) = {0};
    int32_t r_shf[4] __attribute__((aligned(16))) = {0};

    v4i32 va = __builtin_msa_ld_w(a, 0);
    v4i32 vb = __builtin_msa_ld_w(b, 0);
    __builtin_msa_st_w(__builtin_msa_addv_w(va, vb), r_add, 0);
    __builtin_msa_st_w(__builtin_msa_mulv_w(va, vb), r_mul, 0);
    __builtin_msa_st_w(__builtin_msa_shf_w(va, 0x1b), r_shf, 0);

    bool ok = true;
    for (int i = 0; i < 4; ++i) {
        if (r_add[i] != a[i] + b[i])
            ok = false;
        if (r_mul[i] != a[i] * b[i])
            ok = false;
        if (r_shf[i] != a[3 - i])
            ok = false;
    }

    int32_t pcm[4] __attribute__((aligned(16))) = {
        2147483520, -2147483647, 123456789, -987654321
    };
    const uint32_t curs[2] = {32768u, 65535u};
    for (int c = 0; c < 2; ++c) {
        int32_t qout[4] __attribute__((aligned(16))) = {0};
        int32_t g31 = (int32_t)(curs[c] << 15);
        v4i32 vp = __builtin_msa_ld_w(pcm, 0);
        v4i32 vg = __builtin_msa_fill_w(g31);
        __builtin_msa_st_w(__builtin_msa_mul_q_w(vp, vg), qout, 0);
        for (int i = 0; i < 4; ++i) {
            int64_t ref_q31 = ((int64_t)pcm[i] * (int64_t)g31) >> 31;
            int64_t diff = (int64_t)qout[i] - ref_q31;
            if (diff < 0)
                diff = -diff;
            /* Allow <=1 LSB difference for rounding mode vs arithmetic shift. */
            if (diff > 1)
                ok = false;
        }
    }

    *ok_out = ok;
}

static __attribute__((noinline)) void msa_fp_check_raw(bool *f32_ok_out,
                                                       bool *f32_fused_out,
                                                       bool *f32_unfused_out,
                                                       int *f32_ulp_out,
                                                       int *f32_unfused_ulp_out,
                                                       bool *f64_ok_out,
                                                       int *f64_ulp_out)
{
    bool f32_exact_ok = true;
    int max_f32_ulp = 0;
    int max_f32_unfused_ulp = 0;
    int max_f64_ulp = 0;

    float ea[4] __attribute__((aligned(16))) = {1.5f, -2.25f, 0.5f, 3.0f};
    float eb[4] __attribute__((aligned(16))) = {2.0f, 4.0f, -0.25f, 0.125f};
    float ec[4] __attribute__((aligned(16))) = {0.25f, 1.0f, 1.5f, -0.5f};
    float er[4] __attribute__((aligned(16))) = {0};
    v4f32 vef = __builtin_msa_fmadd_w((v4f32)__builtin_msa_ld_w(ec, 0),
                                      (v4f32)__builtin_msa_ld_w(ea, 0),
                                      (v4f32)__builtin_msa_ld_w(eb, 0));
    __builtin_msa_st_w((v4i32)vef, er, 0);
    for (int i = 0; i < 4; ++i) {
        if (er[i] != ea[i] * eb[i] + ec[i])
            f32_exact_ok = false;
    }

    /* 1024 pseudo-random audio-range triples comparing fmadd.w and fmadd.d vs dsee_fmaf and unfused f32. */
    uint32_t rng = 0x13579bdfu;
    for (int b = 0; b < 256; ++b) {
        float va[4] __attribute__((aligned(16)));
        float vb[4] __attribute__((aligned(16)));
        float vc[4] __attribute__((aligned(16)));
        float r32[4] __attribute__((aligned(16)));
        float r64[4] __attribute__((aligned(16)));
        for (int i = 0; i < 4; ++i) {
            rng = rng * 1664525u + 1013904223u;
            va[i] = ((float)(int32_t)rng) * (1.0f / 2147483648.0f);
            rng = rng * 1664525u + 1013904223u;
            vb[i] = ((float)(int32_t)rng) * (1.0f / 2147483648.0f);
            rng = rng * 1664525u + 1013904223u;
            vc[i] = ((float)(int32_t)rng) * (1.0f / 2147483648.0f);
        }
        v4f32 ma = (v4f32)__builtin_msa_ld_w(va, 0);
        v4f32 mb = (v4f32)__builtin_msa_ld_w(vb, 0);
        v4f32 mc = (v4f32)__builtin_msa_ld_w(vc, 0);
        v4f32 o32 = __builtin_msa_fmadd_w(mc, ma, mb);
        __builtin_msa_st_w((v4i32)o32, r32, 0);

        v2f64 dlo = __builtin_msa_fmadd_d(__builtin_msa_fexupr_d(mc),
                                          __builtin_msa_fexupr_d(ma),
                                          __builtin_msa_fexupr_d(mb));
        v2f64 dhi = __builtin_msa_fmadd_d(__builtin_msa_fexupl_d(mc),
                                          __builtin_msa_fexupl_d(ma),
                                          __builtin_msa_fexupl_d(mb));
        /* GCC __builtin_msa_fexdo_w(lo, hi): lanes [0..1]=lo, [2..3]=hi. */
        v4f32 o64 = __builtin_msa_fexdo_w(dlo, dhi);
        __builtin_msa_st_w((v4i32)o64, r64, 0);

        for (int i = 0; i < 4; ++i) {
            float ref = dsee_fmaf(va[i], vb[i], vc[i]);
            /* Compiled with -ffp-contract=off -> strict RN32(RN32(a*b)+c). */
            float prod = va[i] * vb[i];
            float ref_u = prod + vc[i];
            int u32 = msa_float_bits_eq_or_ulp(r32[i], ref);
            int uu = msa_float_bits_eq_or_ulp(r32[i], ref_u);
            int u64 = msa_float_bits_eq_or_ulp(r64[i], ref);
            if (u32 > max_f32_ulp)
                max_f32_ulp = u32;
            if (uu > max_f32_unfused_ulp)
                max_f32_unfused_ulp = uu;
            if (u64 > max_f64_ulp)
                max_f64_ulp = u64;
        }
    }

    bool is_fused = f32_exact_ok && (max_f32_ulp <= 1);
    bool is_unfused = f32_exact_ok && (max_f32_unfused_ulp == 0);
    *f32_ulp_out = max_f32_ulp;
    *f32_unfused_ulp_out = max_f32_unfused_ulp;
    *f32_fused_out = is_fused;
    *f32_unfused_out = is_unfused;
    *f32_ok_out = is_fused || is_unfused;
    *f64_ulp_out = max_f64_ulp;
    *f64_ok_out = (max_f64_ulp == 0);
}

static __attribute__((noinline)) void msa_mac4_f32_bench(const float *coefs, const float *sig,
                                                         int iters, float out[4])
{
    v4f32 acc = {0.0f, 0.0f, 0.0f, 0.0f};
    v4f32 half = {0.5f, 0.5f, 0.5f, 0.5f};
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            v4f32 c = (v4f32)__builtin_msa_ld_w(coefs + k * 4, 0);
            float s = sig[k];
            v4f32 sv = {s, s, s, s};
            acc = __builtin_msa_fmadd_w(acc, c, sv);
        }
        acc = __builtin_msa_fmul_w(acc, half);
    }
    __builtin_msa_st_w((v4i32)acc, out, 0);
}

static __attribute__((noinline)) void msa_mac4_f64_bench(const float *coefs, const float *sig,
                                                         int iters, float out[4])
{
    v2f64 alo = {0.0, 0.0};
    v2f64 ahi = {0.0, 0.0};
    v2f64 half = {0.5, 0.5};
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            v4f32 c = (v4f32)__builtin_msa_ld_w(coefs + k * 4, 0);
            float s = sig[k];
            v4f32 sv = {s, s, s, s};
            v2f64 sd = __builtin_msa_fexupr_d(sv);
            alo = __builtin_msa_fmadd_d(alo, __builtin_msa_fexupr_d(c), sd);
            ahi = __builtin_msa_fmadd_d(ahi, __builtin_msa_fexupl_d(c), sd);
            /* Match dsee_fmaf per-tap binary32 rounding; GCC fexdo_w(lo, hi). */
            v4f32 rf = __builtin_msa_fexdo_w(alo, ahi);
            alo = __builtin_msa_fexupr_d(rf);
            ahi = __builtin_msa_fexupl_d(rf);
        }
        alo = __builtin_msa_fmul_d(alo, half);
        ahi = __builtin_msa_fmul_d(ahi, half);
    }
    v4f32 final_f = __builtin_msa_fexdo_w(alo, ahi);
    __builtin_msa_st_w((v4i32)final_f, out, 0);
}

static __attribute__((noinline)) void msa_mac8_f32_bench(const float *coefs8, const float *sig,
                                                         int iters, float out[8])
{
    v4f32 acc0 = {0.0f, 0.0f, 0.0f, 0.0f};
    v4f32 acc1 = {0.0f, 0.0f, 0.0f, 0.0f};
    v4f32 half = {0.5f, 0.5f, 0.5f, 0.5f};
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            const float *cp = coefs8 + k * 8;
            v4f32 c0 = (v4f32)__builtin_msa_ld_w(cp, 0);
            v4f32 c1 = (v4f32)__builtin_msa_ld_w(cp, 16);
            float s = sig[k];
            v4f32 sv = {s, s, s, s};
            acc0 = __builtin_msa_fmadd_w(acc0, c0, sv);
            acc1 = __builtin_msa_fmadd_w(acc1, c1, sv);
        }
        acc0 = __builtin_msa_fmul_w(acc0, half);
        acc1 = __builtin_msa_fmul_w(acc1, half);
    }
    __builtin_msa_st_w((v4i32)acc0, out, 0);
    __builtin_msa_st_w((v4i32)acc1, out, 16);
}

static __attribute__((noinline)) void msa_mac8_f64_bench(const double *coefs8_d, const float *sig,
                                                         int iters, float out[8])
{
    v2f64 a0 = {0.0, 0.0};
    v2f64 a1 = {0.0, 0.0};
    v2f64 a2 = {0.0, 0.0};
    v2f64 a3 = {0.0, 0.0};
    v2f64 half = {0.5, 0.5};
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            const double *cp = coefs8_d + k * 8;
            double sd_s = (double)sig[k];
            v2f64 sd = {sd_s, sd_s};
            a0 = __builtin_msa_fmadd_d(a0, (v2f64)__builtin_msa_ld_d(cp, 0), sd);
            a1 = __builtin_msa_fmadd_d(a1, (v2f64)__builtin_msa_ld_d(cp, 16), sd);
            a2 = __builtin_msa_fmadd_d(a2, (v2f64)__builtin_msa_ld_d(cp, 32), sd);
            a3 = __builtin_msa_fmadd_d(a3, (v2f64)__builtin_msa_ld_d(cp, 48), sd);
            /* Match dsee_fmaf per-tap binary32 rounding; GCC fexdo_w(lo, hi). */
            v4f32 r01 = __builtin_msa_fexdo_w(a0, a1);
            v4f32 r23 = __builtin_msa_fexdo_w(a2, a3);
            a0 = __builtin_msa_fexupr_d(r01);
            a1 = __builtin_msa_fexupl_d(r01);
            a2 = __builtin_msa_fexupr_d(r23);
            a3 = __builtin_msa_fexupl_d(r23);
        }
        a0 = __builtin_msa_fmul_d(a0, half);
        a1 = __builtin_msa_fmul_d(a1, half);
        a2 = __builtin_msa_fmul_d(a2, half);
        a3 = __builtin_msa_fmul_d(a3, half);
    }
    v4f32 f01 = __builtin_msa_fexdo_w(a0, a1);
    v4f32 f23 = __builtin_msa_fexdo_w(a2, a3);
    __builtin_msa_st_w((v4i32)f01, out, 0);
    __builtin_msa_st_w((v4i32)f23, out, 16);
}

static __attribute__((noinline)) void msa_mac8_f64_endrnd_bench(const double *coefs8_d,
                                                                const float *sig,
                                                                int iters, float out[8])
{
    v2f64 a0 = {0.0, 0.0};
    v2f64 a1 = {0.0, 0.0};
    v2f64 a2 = {0.0, 0.0};
    v2f64 a3 = {0.0, 0.0};
    v2f64 half = {0.5, 0.5};
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            const double *cp = coefs8_d + k * 8;
            double sd_s = (double)sig[k];
            v2f64 sd = {sd_s, sd_s};
            a0 = __builtin_msa_fmadd_d(a0, (v2f64)__builtin_msa_ld_d(cp, 0), sd);
            a1 = __builtin_msa_fmadd_d(a1, (v2f64)__builtin_msa_ld_d(cp, 16), sd);
            a2 = __builtin_msa_fmadd_d(a2, (v2f64)__builtin_msa_ld_d(cp, 32), sd);
            a3 = __builtin_msa_fmadd_d(a3, (v2f64)__builtin_msa_ld_d(cp, 48), sd);
        }
        a0 = __builtin_msa_fmul_d(a0, half);
        a1 = __builtin_msa_fmul_d(a1, half);
        a2 = __builtin_msa_fmul_d(a2, half);
        a3 = __builtin_msa_fmul_d(a3, half);
    }
    v4f32 f01 = __builtin_msa_fexdo_w(a0, a1);
    v4f32 f23 = __builtin_msa_fexdo_w(a2, a3);
    __builtin_msa_st_w((v4i32)f01, out, 0);
    __builtin_msa_st_w((v4i32)f23, out, 16);
}

/* 0-ULP v2f64 using fmul.d + fadd.d (avoids slow XBurst2 fmadd.d). */
static __attribute__((noinline)) void msa_mac8_f64_muladd_bench(const double *coefs8_d,
                                                                const double *sig_d,
                                                                int iters, float out[8])
{
    v2f64 a0 = {0.0, 0.0};
    v2f64 a1 = {0.0, 0.0};
    v2f64 a2 = {0.0, 0.0};
    v2f64 a3 = {0.0, 0.0};
    v2f64 half = {0.5, 0.5};
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            const double *cp = coefs8_d + k * 8;
            double sd_s = sig_d[k];
            v2f64 sd = {sd_s, sd_s};
            a0 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 0), sd), a0);
            a1 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 16), sd), a1);
            a2 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 32), sd), a2);
            a3 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 48), sd), a3);
            v4f32 r01 = __builtin_msa_fexdo_w(a0, a1);
            v4f32 r23 = __builtin_msa_fexdo_w(a2, a3);
            a0 = __builtin_msa_fexupr_d(r01);
            a1 = __builtin_msa_fexupl_d(r01);
            a2 = __builtin_msa_fexupr_d(r23);
            a3 = __builtin_msa_fexupl_d(r23);
        }
        a0 = __builtin_msa_fmul_d(a0, half);
        a1 = __builtin_msa_fmul_d(a1, half);
        a2 = __builtin_msa_fmul_d(a2, half);
        a3 = __builtin_msa_fmul_d(a3, half);
    }
    v4f32 f01 = __builtin_msa_fexdo_w(a0, a1);
    v4f32 f23 = __builtin_msa_fexdo_w(a2, a3);
    __builtin_msa_st_w((v4i32)f01, out, 0);
    __builtin_msa_st_w((v4i32)f23, out, 16);
}

static __attribute__((noinline)) void msa_mac8_f64_ma_endrnd_bench(const double *coefs8_d,
                                                                   const double *sig_d,
                                                                   int iters, float out[8])
{
    v2f64 a0 = {0.0, 0.0};
    v2f64 a1 = {0.0, 0.0};
    v2f64 a2 = {0.0, 0.0};
    v2f64 a3 = {0.0, 0.0};
    v2f64 half = {0.5, 0.5};
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            const double *cp = coefs8_d + k * 8;
            double sd_s = sig_d[k];
            v2f64 sd = {sd_s, sd_s};
            a0 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 0), sd), a0);
            a1 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 16), sd), a1);
            a2 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 32), sd), a2);
            a3 = __builtin_msa_fadd_d(__builtin_msa_fmul_d((v2f64)__builtin_msa_ld_d(cp, 48), sd), a3);
        }
        a0 = __builtin_msa_fmul_d(a0, half);
        a1 = __builtin_msa_fmul_d(a1, half);
        a2 = __builtin_msa_fmul_d(a2, half);
        a3 = __builtin_msa_fmul_d(a3, half);
    }
    v4f32 f01 = __builtin_msa_fexdo_w(a0, a1);
    v4f32 f23 = __builtin_msa_fexdo_w(a2, a3);
    __builtin_msa_st_w((v4i32)f01, out, 0);
    __builtin_msa_st_w((v4i32)f23, out, 16);
}

static __attribute__((noinline)) void msa_biquad_stereo_v2f64(double *buf_lr, int n,
                                                              double ec0, double ec1,
                                                              double ec2, double ec3,
                                                              double *w1_lr, double *w2_lr)
{
    const v2f64 c0 = {ec0, ec0};
    const v2f64 c1 = {ec1, ec1};
    const v2f64 c2 = {ec2, ec2};
    const v2f64 c3 = {ec3, ec3};
    const v2f64 thr = {1.0e-40, 1.0e-40};
    const v2f64 zero = {0.0, 0.0};

    v2f64 x1 = (v2f64)__builtin_msa_ld_d(w1_lr, 0);
    v2f64 x2 = (v2f64)__builtin_msa_ld_d(w2_lr, 0);
    for (int i = 0; i < n; ++i) {
        v2f64 in = (v2f64)__builtin_msa_ld_d(buf_lr + i * 2, 0);
        v2f64 t1 = __builtin_msa_fmul_d(c2, x1);
        v2f64 t2 = __builtin_msa_fmul_d(c3, x2);
        v2f64 wf = __builtin_msa_fsub_d(__builtin_msa_fsub_d(in, t1), t2);
        /* Match float rounding of wf before denormal flush check. */
        v4f32 wff = __builtin_msa_fexdo_w(wf, wf);
        wf = __builtin_msa_fexupr_d(wff);
        /* Branchless |wf| < 1e-40 -> 0.0 (preserves NaN). */
        v2u64 abs_wf = __builtin_msa_bclri_d((v2u64)wf, 63);
        v2i64 flush_mask = __builtin_msa_fclt_d((v2f64)abs_wf, thr);
        wf = (v2f64)__builtin_msa_bsel_v((v16u8)flush_mask, (v16u8)wf, (v16u8)zero);
        v2f64 y = __builtin_msa_fadd_d(__builtin_msa_fadd_d(__builtin_msa_fmul_d(c0, x1), wf),
                                       __builtin_msa_fmul_d(c1, x2));
        v4f32 yf = __builtin_msa_fexdo_w(y, y);
        y = __builtin_msa_fexupr_d(yf);
        __builtin_msa_st_d((v2i64)y, buf_lr + i * 2, 0);
        x2 = x1;
        x1 = wf;
    }
    __builtin_msa_st_d((v2i64)x1, w1_lr, 0);
    __builtin_msa_st_d((v2i64)x2, w2_lr, 0);
}

static __attribute__((noinline)) void msa_fb_copy(uint8_t *dst, const uint8_t *src, size_t bytes)
{
    size_t i = 0;
    for (; i + 64U <= bytes; i += 64U) {
        v16i8 v0 = __builtin_msa_ld_b(src + i, 0);
        v16i8 v1 = __builtin_msa_ld_b(src + i, 16);
        v16i8 v2 = __builtin_msa_ld_b(src + i, 32);
        v16i8 v3 = __builtin_msa_ld_b(src + i, 48);
        __builtin_msa_st_b(v0, dst + i, 0);
        __builtin_msa_st_b(v1, dst + i, 16);
        __builtin_msa_st_b(v2, dst + i, 32);
        __builtin_msa_st_b(v3, dst + i, 48);
    }
    for (; i + 16U <= bytes; i += 16U) {
        v16i8 v = __builtin_msa_ld_b(src + i, 0);
        __builtin_msa_st_b(v, dst + i, 0);
    }
}

static __attribute__((noinline)) void msa_fb_rot180(uint32_t *dst, const uint32_t *src)
{
    const uint32_t *sp = src;
    uint32_t *dp = dst + FB_PIXELS;
    for (size_t i = 0; i < FB_PIXELS; i += 4U) {
        v4i32 v = __builtin_msa_ld_w(sp + i, 0);
        v = __builtin_msa_shf_w(v, 0x1b);
        dp -= 4U;
        __builtin_msa_st_w(v, dp, 0);
    }
}

#endif /* __mips_msa */

#ifdef MSA_P5600_SELFTEST

/* Standalone -nostdlib -mnan=2008 harness for qemu-mipsel-static -cpu P5600. */
static float st_coefs[80] __attribute__((aligned(16)));
static float st_coefs8[160] __attribute__((aligned(16)));
static double st_coefs8_d[160] __attribute__((aligned(16)));
static float st_sig[20] __attribute__((aligned(16)));
static double st_sig_d[20] __attribute__((aligned(16)));
static float st_bq_l[BQ_LEN] __attribute__((aligned(16)));
static float st_bq_r[BQ_LEN] __attribute__((aligned(16)));
static double st_bq_lr[BQ_LEN * 2U] __attribute__((aligned(16)));
static uint8_t st_fb_src[FB_BYTES] __attribute__((aligned(16)));
static uint8_t st_fb_dst[FB_BYTES] __attribute__((aligned(16)));

static void st_scalar_bq_ref(float *buf, int n, double ec0, double ec1,
                             double ec2, double ec3, float *w1, float *w2)
{
    float x1 = *w1, x2 = *w2;
    for (int i = 0; i < n; ++i) {
        float wf = (float)((double)buf[i] - ec2 * (double)x1 - ec3 * (double)x2);
        if ((double)wf > -1.0e-40 && (double)wf < 1.0e-40)
            wf = 0.0f;
        buf[i] = (float)(ec0 * (double)x1 + (double)wf + ec1 * (double)x2);
        x2 = x1;
        x1 = wf;
    }
    *w1 = x1;
    *w2 = x2;
}

static void st_scalar_mac4_ref(const float *coefs, const float *sig, int iters, float out[4])
{
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs + k * 4;
            a0 = dsee_fmaf(c[0], s, a0);
            a1 = dsee_fmaf(c[1], s, a1);
            a2 = dsee_fmaf(c[2], s, a2);
            a3 = dsee_fmaf(c[3], s, a3);
        }
        a0 *= 0.5f; a1 *= 0.5f; a2 *= 0.5f; a3 *= 0.5f;
    }
    out[0] = a0; out[1] = a1; out[2] = a2; out[3] = a3;
}

static void st_scalar_mac8_ref(const float *coefs8, const float *sig, int iters, float out[8])
{
    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    float a4 = 0.0f, a5 = 0.0f, a6 = 0.0f, a7 = 0.0f;
    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs8 + k * 8;
            a0 = dsee_fmaf(c[0], s, a0);
            a1 = dsee_fmaf(c[1], s, a1);
            a2 = dsee_fmaf(c[2], s, a2);
            a3 = dsee_fmaf(c[3], s, a3);
            a4 = dsee_fmaf(c[4], s, a4);
            a5 = dsee_fmaf(c[5], s, a5);
            a6 = dsee_fmaf(c[6], s, a6);
            a7 = dsee_fmaf(c[7], s, a7);
        }
        a0 *= 0.5f; a1 *= 0.5f; a2 *= 0.5f; a3 *= 0.5f;
        a4 *= 0.5f; a5 *= 0.5f; a6 *= 0.5f; a7 *= 0.5f;
    }
    out[0] = a0; out[1] = a1; out[2] = a2; out[3] = a3;
    out[4] = a4; out[5] = a5; out[6] = a6; out[7] = a7;
}

int main(void)
{
    bool int_ok = false, f32_ok = false, f32_fused = false, f32_unfused = false, f64_ok = false;
    int f32_ulp = 0, f32_uulp = 0, f64_ulp = 0;
    msa_int_check_raw(&int_ok);
    if (!int_ok)
        return 10;
    msa_fp_check_raw(&f32_ok, &f32_fused, &f32_unfused, &f32_ulp, &f32_uulp, &f64_ok, &f64_ulp);
    if (!f32_ok || !f32_fused)
        return 11;
    if (!f64_ok || f64_ulp != 0)
        return 12;

    uint32_t rng = 0x2468ace0u;
    for (int i = 0; i < 80; ++i) {
        rng = rng * 1664525u + 1013904223u;
        st_coefs[i] = ((float)(int32_t)rng) * (0.25f / 2147483648.0f);
    }
    for (int i = 0; i < 160; ++i) {
        rng = rng * 1664525u + 1013904223u;
        st_coefs8[i] = ((float)(int32_t)rng) * (0.25f / 2147483648.0f);
        st_coefs8_d[i] = (double)st_coefs8[i];
    }
    for (int i = 0; i < 20; ++i) {
        rng = rng * 1664525u + 1013904223u;
        st_sig[i] = ((float)(int32_t)rng) * (0.75f / 2147483648.0f);
        st_sig_d[i] = (double)st_sig[i];
    }
    float s_out[4] __attribute__((aligned(16))) = {0};
    float m32_out[4] __attribute__((aligned(16))) = {0};
    float m_out[4] __attribute__((aligned(16))) = {0};
    st_scalar_mac4_ref(st_coefs, st_sig, 200, s_out);
    msa_mac4_f32_bench(st_coefs, st_sig, 200, m32_out);
    if (m32_out[0] != m32_out[0] || m32_out[1] != m32_out[1] ||
        m32_out[2] != m32_out[2] || m32_out[3] != m32_out[3])
        return 20;
    msa_mac4_f64_bench(st_coefs, st_sig, 200, m_out);
    for (int i = 0; i < 4; ++i) {
        if (msa_float_bits_eq_or_ulp(m_out[i], s_out[i]) != 0)
            return 13;
    }

    float s8_out[8] __attribute__((aligned(16)));
    float m8_f32[8] __attribute__((aligned(16)));
    float m8_f64[8] __attribute__((aligned(16)));
    float m8_f64_ma[8] __attribute__((aligned(16)));
    float m8_end[8] __attribute__((aligned(16)));
    float m8_ma_end[8] __attribute__((aligned(16)));
    st_scalar_mac8_ref(st_coefs8, st_sig, 200, s8_out);
    msa_mac8_f32_bench(st_coefs8, st_sig, 200, m8_f32);
    msa_mac8_f64_bench(st_coefs8_d, st_sig, 200, m8_f64);
    msa_mac8_f64_muladd_bench(st_coefs8_d, st_sig_d, 200, m8_f64_ma);
    msa_mac8_f64_endrnd_bench(st_coefs8_d, st_sig, 200, m8_end);
    msa_mac8_f64_ma_endrnd_bench(st_coefs8_d, st_sig_d, 200, m8_ma_end);
    for (int i = 0; i < 8; ++i) {
        if (m8_f32[i] != m8_f32[i] || m8_end[i] != m8_end[i] || m8_ma_end[i] != m8_ma_end[i])
            return 21;
        if (msa_float_bits_eq_or_ulp(m8_f64[i], s8_out[i]) != 0)
            return 22;
        if (msa_float_bits_eq_or_ulp(m8_f64_ma[i], s8_out[i]) != 0)
            return 23;
    }

    const double ec0 = (double)(-1.73472576f);
    const double ec1 = (double)(0.76600660f);
    const double ec2 = (double)(-1.73472576f);
    const double ec3 = (double)(0.76600660f);
    float sl1 = 0.0f, sl2 = 0.0f, sr1 = 0.0f, sr2 = 0.0f;
    double mlr1[2] __attribute__((aligned(16))) = {0.0, 0.0};
    double mlr2[2] __attribute__((aligned(16))) = {0.0, 0.0};
    for (unsigned int i = 0; i < BQ_LEN; ++i) {
        rng = rng * 1664525u + 1013904223u;
        st_bq_l[i] = ((float)(int32_t)rng) * (0.5f / 2147483648.0f);
        rng = rng * 1664525u + 1013904223u;
        st_bq_r[i] = ((float)(int32_t)rng) * (0.5f / 2147483648.0f);
        if (i >= 96U && i < 112U) {
            st_bq_l[i] = (i & 1U) ? 1.0e-42f : -1.0e-41f;
            st_bq_r[i] = 0.0f;
        }
        st_bq_lr[2U * i] = (double)st_bq_l[i];
        st_bq_lr[2U * i + 1U] = (double)st_bq_r[i];
    }
    st_scalar_bq_ref(st_bq_l, (int)BQ_LEN, ec0, ec1, ec2, ec3, &sl1, &sl2);
    st_scalar_bq_ref(st_bq_r, (int)BQ_LEN, ec0, ec1, ec2, ec3, &sr1, &sr2);
    msa_biquad_stereo_v2f64(st_bq_lr, (int)BQ_LEN, ec0, ec1, ec2, ec3, mlr1, mlr2);
    for (unsigned int i = 0; i < BQ_LEN; ++i) {
        if (msa_float_bits_eq_or_ulp((float)st_bq_lr[2U * i], st_bq_l[i]) != 0)
            return 14;
        if (msa_float_bits_eq_or_ulp((float)st_bq_lr[2U * i + 1U], st_bq_r[i]) != 0)
            return 15;
    }

    /* NaN preservation & flush check in biquad_v2f64. */
    double nan_lr[2] __attribute__((aligned(16))) = {__builtin_nan(""), -1.0e-41};
    double nz1[2] __attribute__((aligned(16))) = {0.0, 0.0};
    double nz2[2] __attribute__((aligned(16))) = {0.0, 0.0};
    msa_biquad_stereo_v2f64(nan_lr, 1, ec0, ec1, ec2, ec3, nz1, nz2);
    if (nan_lr[0] == nan_lr[0])
        return 16;
    if (nan_lr[1] != 0.0)
        return 17;

    /* Framebuffer copy + 180-deg rotate exact check. */
    for (size_t i = 0; i < FB_BYTES; ++i)
        st_fb_src[i] = (uint8_t)((i * 37U + 11U) & 0xffU);
    msa_fb_copy(st_fb_dst, st_fb_src, FB_BYTES);
    for (size_t i = 0; i < FB_BYTES; ++i) {
        if (st_fb_dst[i] != st_fb_src[i])
            return 18;
    }
    msa_fb_rot180((uint32_t *)st_fb_dst, (const uint32_t *)st_fb_src);
    const uint32_t *s32 = (const uint32_t *)st_fb_src;
    const uint32_t *d32 = (const uint32_t *)st_fb_dst;
    for (size_t i = 0; i < FB_PIXELS; ++i) {
        if (d32[FB_PIXELS - 1U - i] != s32[i])
            return 19;
    }
    return 0;
}

__asm__(".text\n.set noreorder\n.globl _start\n_start:\naddiu $sp,$sp,-32\njal main\nnop\nmove $a0,$v0\nli $v0,4001\nsyscall\n");

#else /* !MSA_P5600_SELFTEST */

static volatile uint32_t g_sink_u32;
static volatile float g_sink_f32;

static double probe_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static void *alloc_aligned64(size_t bytes)
{
    void *p = NULL;
    if (posix_memalign(&p, 64, bytes) != 0)
        return NULL;
    return p;
}

#if defined(__mips_msa)

static sigjmp_buf g_ill_jmp;
static volatile sig_atomic_t g_ill_hit;

static void on_sigill(int sig)
{
    (void)sig;
    g_ill_hit = 1;
    siglongjmp(g_ill_jmp, 1);
}

static __attribute__((noinline)) void msa_run_inner(
    msa_probe_result_t *out,
    const float *coefs, const float *coefs8, const double *coefs8_d,
    const float *sig, const double *sig_d,
    const float *bq_init_l, const float *bq_init_r,
    float *bq_l, float *bq_r, double *bq_lr,
    const uint8_t *fb_src, uint8_t *fb_ref, uint8_t *fb_msa,
    const float s_out[4], const float s8_out[8], const float s8_f32_out[8],
    int mac_iters, int mac8_iters, int bq_hops, int fb_iters,
    double ec0, double ec1, double ec2, double ec3)
{
    double t0;
    msa_int_check_raw(&out->int_ok);
    msa_fp_check_raw(&out->f32_ok, &out->f32_is_fused, &out->f32_is_unfused,
                     &out->f32_max_ulp, &out->f32_unfused_max_ulp,
                     &out->f64_ok, &out->f64_max_ulp);

    /* MSA FP32 mac4 */
    float m32_out[4] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_mac4_f32_bench(coefs, sig, mac_iters, m32_out);
    out->msa_f32_mac4_ms = probe_now_ms() - t0;
    g_sink_f32 += m32_out[0] + m32_out[1] + m32_out[2] + m32_out[3];

    /* MSA FP64 mac4 (0-ULP vs dsee_fmaf) */
    float m64_out[4] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_mac4_f64_bench(coefs, sig, mac_iters, m64_out);
    out->msa_f64_mac4_ms = probe_now_ms() - t0;
    g_sink_f32 += m64_out[0] + m64_out[1] + m64_out[2] + m64_out[3];
    for (int i = 0; i < 4; ++i) {
        int u = msa_float_bits_eq_or_ulp(m64_out[i], s_out[i]);
        if (u > out->f64_max_ulp)
            out->f64_max_ulp = u;
    }
    out->f64_ok = out->f64_ok && (out->f64_max_ulp == 0);

    /* MSA multi-acc 8-lane mac8 probes */
    float m8_f32[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_mac8_f32_bench(coefs8, sig, mac8_iters, m8_f32);
    out->msa_f32_mac8_ms = probe_now_ms() - t0;
    bool m8_f32_finite = true;
    int max_m8_fused = 0, max_m8_unfused = 0;
    for (int i = 0; i < 8; ++i) {
        if (!isfinite(m8_f32[i]))
            m8_f32_finite = false;
        int uf = msa_float_bits_eq_or_ulp(m8_f32[i], s8_out[i]);
        int uu = msa_float_bits_eq_or_ulp(m8_f32[i], s8_f32_out[i]);
        if (uf > max_m8_fused) max_m8_fused = uf;
        if (uu > max_m8_unfused) max_m8_unfused = uu;
        g_sink_f32 += m8_f32[i];
    }
    out->mac8_f32_fused_ulp = max_m8_fused;
    out->mac8_f32_unfused_ulp = max_m8_unfused;
    out->mac8_f32_ok = m8_f32_finite && (!out->f32_is_unfused || max_m8_unfused == 0);

    float m8_f64[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_mac8_f64_bench(coefs8_d, sig, mac8_iters, m8_f64);
    out->msa_f64_mac8_ms = probe_now_ms() - t0;
    int max_m8_f64 = 0;
    for (int i = 0; i < 8; ++i) {
        int u = msa_float_bits_eq_or_ulp(m8_f64[i], s8_out[i]);
        if (u > max_m8_f64) max_m8_f64 = u;
        g_sink_f32 += m8_f64[i];
    }
    out->mac8_f64_max_ulp = max_m8_f64;
    out->mac8_f64_ok = (max_m8_f64 == 0);

    float m8_f64_ma[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_mac8_f64_muladd_bench(coefs8_d, sig_d, mac8_iters, m8_f64_ma);
    out->msa_f64_ma_mac8_ms = probe_now_ms() - t0;
    int max_m8_f64_ma = 0;
    for (int i = 0; i < 8; ++i) {
        int u = msa_float_bits_eq_or_ulp(m8_f64_ma[i], s8_out[i]);
        if (u > max_m8_f64_ma) max_m8_f64_ma = u;
        g_sink_f32 += m8_f64_ma[i];
    }
    out->mac8_f64_ma_max_ulp = max_m8_f64_ma;
    out->mac8_f64_ma_ok = (max_m8_f64_ma == 0);

    float m8_end[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_mac8_f64_endrnd_bench(coefs8_d, sig, mac8_iters, m8_end);
    out->msa_f64_endrnd_mac8_ms = probe_now_ms() - t0;
    for (int i = 0; i < 8; ++i)
        g_sink_f32 += m8_end[i];

    float m8_ma_end[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_mac8_f64_ma_endrnd_bench(coefs8_d, sig_d, mac8_iters, m8_ma_end);
    out->msa_f64_ma_endrnd_mac8_ms = probe_now_ms() - t0;
    for (int i = 0; i < 8; ++i)
        g_sink_f32 += m8_ma_end[i];

    /* Stereo v2f64 biquad check (must be 0-ULP vs scalar on normal + subnormal input). */
    float sl1 = 0.0f, sl2 = 0.0f, sr1 = 0.0f, sr2 = 0.0f;
    double mlr1[2] __attribute__((aligned(16))) = {0.0, 0.0};
    double mlr2[2] __attribute__((aligned(16))) = {0.0, 0.0};
    int max_bq_ulp = 0;
    for (int h = 0; h < 4; ++h) {
        for (unsigned int i = 0; i < BQ_LEN; ++i) {
            bq_l[i] = bq_init_l[i];
            bq_r[i] = bq_init_r[i];
            bq_lr[2U * i] = (double)bq_init_l[i];
            bq_lr[2U * i + 1U] = (double)bq_init_r[i];
        }
        if (h == 1) {
            for (unsigned int i = 0; i < BQ_LEN; ++i) {
                bq_l[i] = 0.0f;
                bq_r[i] = 0.0f;
                bq_lr[2U * i] = 0.0;
                bq_lr[2U * i + 1U] = 0.0;
            }
        }
        msa_scalar_biquad_df1_ref(bq_l, (int)BQ_LEN, ec0, ec1, ec2, ec3, &sl1, &sl2);
        msa_scalar_biquad_df1_ref(bq_r, (int)BQ_LEN, ec0, ec1, ec2, ec3, &sr1, &sr2);
        msa_biquad_stereo_v2f64(bq_lr, (int)BQ_LEN, ec0, ec1, ec2, ec3, mlr1, mlr2);
        for (unsigned int i = 0; i < BQ_LEN; ++i) {
            int ul = msa_float_bits_eq_or_ulp((float)bq_lr[2U * i], bq_l[i]);
            int ur = msa_float_bits_eq_or_ulp((float)bq_lr[2U * i + 1U], bq_r[i]);
            if (ul > max_bq_ulp) max_bq_ulp = ul;
            if (ur > max_bq_ulp) max_bq_ulp = ur;
        }
    }
    out->bq_max_ulp = max_bq_ulp;
    out->bq_ok = (max_bq_ulp == 0);

    mlr1[0] = mlr1[1] = mlr2[0] = mlr2[1] = 0.0;
    t0 = probe_now_ms();
    for (int h = 0; h < bq_hops; ++h) {
        for (unsigned int i = 0; i < BQ_LEN; ++i) {
            bq_lr[2U * i] = (double)bq_init_l[i];
            bq_lr[2U * i + 1U] = (double)bq_init_r[i];
        }
        msa_biquad_stereo_v2f64(bq_lr, (int)BQ_LEN, ec0, ec1, ec2, ec3, mlr1, mlr2);
    }
    out->msa_bq_v2f64_ms = probe_now_ms() - t0;
    g_sink_f32 += (float)(bq_lr[0] + bq_lr[1]);

    /* Framebuffer copy + fused 180-deg rotate correctness & throughput. */
    bool fb_ok = true;
    memset(fb_ref, 0, FB_BYTES);
    memset(fb_msa, 0, FB_BYTES);
    memcpy(fb_ref, fb_src, FB_BYTES);
    msa_fb_copy(fb_msa, fb_src, FB_BYTES);
    if (memcmp(fb_ref, fb_msa, FB_BYTES) != 0)
        fb_ok = false;

    t0 = probe_now_ms();
    for (int i = 0; i < fb_iters; ++i)
        msa_fb_copy(fb_msa, fb_src, FB_BYTES);
    out->fb_msa_copy_ms = probe_now_ms() - t0;
    g_sink_u32 ^= fb_msa[0] + fb_msa[FB_BYTES - 1U];

    memset(fb_ref, 0, FB_BYTES);
    memset(fb_msa, 0, FB_BYTES);
    msa_scalar_rot180_ref((unsigned int *)fb_ref, (const unsigned int *)fb_src);
    msa_fb_rot180((uint32_t *)fb_msa, (const uint32_t *)fb_src);
    if (memcmp(fb_ref, fb_msa, FB_BYTES) != 0)
        fb_ok = false;

    t0 = probe_now_ms();
    for (int i = 0; i < fb_iters; ++i)
        msa_fb_rot180((uint32_t *)fb_msa, (const uint32_t *)fb_src);
    out->fb_msa_rot180_ms = probe_now_ms() - t0;
    g_sink_u32 ^= fb_msa[0] + fb_msa[FB_BYTES - 4U];

    out->fb_ok = fb_ok;
    out->executed = true;
}

static __attribute__((noinline)) void msa_run_guarded(
    msa_probe_result_t *out,
    const float *coefs, const float *coefs8, const double *coefs8_d,
    const float *sig, const double *sig_d,
    const float *bq_init_l, const float *bq_init_r,
    float *bq_l, float *bq_r, double *bq_lr,
    const uint8_t *fb_src, uint8_t *fb_ref, uint8_t *fb_msa,
    const float s_out[4], const float s8_out[8], const float s8_f32_out[8],
    int mac_iters, int mac8_iters, int bq_hops, int fb_iters,
    double ec0, double ec1, double ec2, double ec3)
{
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = on_sigill;
    sigemptyset(&sa_new.sa_mask);
    g_ill_hit = 0;
    int sa_ok = (sigaction(SIGILL, &sa_new, &sa_old) == 0);

    if (sigsetjmp(g_ill_jmp, 1) == 0) {
        msa_run_inner(out, coefs, coefs8, coefs8_d, sig, sig_d, bq_init_l, bq_init_r,
                      bq_l, bq_r, bq_lr, fb_src, fb_ref, fb_msa,
                      s_out, s8_out, s8_f32_out, mac_iters, mac8_iters,
                      bq_hops, fb_iters, ec0, ec1, ec2, ec3);
    } else {
        out->sigill = true;
        out->executed = false;
    }

    if (sa_ok)
        (void)sigaction(SIGILL, &sa_old, NULL);
}

static __attribute__((noinline)) void msa_fbdev_run_inner(
    fbdev_probe_result_t *out, uint8_t *fb_back, const uint8_t *fb_front,
    const uint8_t *ram_src, uint8_t *ram_ref, int iters)
{
    bool ok = true;
    double t0 = probe_now_ms();
    for (int i = 0; i < iters; ++i)
        msa_fb_copy(fb_back, ram_src, FB_BYTES);
    out->ram_msa_copy_ms = probe_now_ms() - t0;
    if (memcmp(fb_back, ram_src, FB_BYTES) != 0)
        ok = false;

    t0 = probe_now_ms();
    for (int i = 0; i < iters; ++i)
        msa_fb_rot180((uint32_t *)fb_back, (const uint32_t *)ram_src);
    out->ram_msa_rot180_ms = probe_now_ms() - t0;
    msa_scalar_rot180_ref((unsigned int *)ram_ref, (const unsigned int *)ram_src);
    if (memcmp(fb_back, ram_ref, FB_BYTES) != 0)
        ok = false;

    t0 = probe_now_ms();
    for (int i = 0; i < iters; ++i)
        msa_fb_copy(fb_back, fb_front, FB_BYTES);
    out->fb2fb_msa_copy_ms = probe_now_ms() - t0;
    if (memcmp(fb_back, fb_front, FB_BYTES) != 0)
        ok = false;

    out->ok = ok;
    out->executed_msa = true;
}

static __attribute__((noinline)) void msa_fbdev_run_guarded(
    fbdev_probe_result_t *out, uint8_t *fb_back, const uint8_t *fb_front,
    const uint8_t *ram_src, uint8_t *ram_ref, int iters)
{
    struct sigaction sa_new, sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = on_sigill;
    sigemptyset(&sa_new.sa_mask);
    g_ill_hit = 0;
    int sa_ok = (sigaction(SIGILL, &sa_new, &sa_old) == 0);

    if (sigsetjmp(g_ill_jmp, 1) == 0) {
        msa_fbdev_run_inner(out, fb_back, fb_front, ram_src, ram_ref, iters);
    } else {
        out->sigill = true;
        out->executed_msa = false;
    }

    if (sa_ok)
        (void)sigaction(SIGILL, &sa_old, NULL);
}

#endif /* __mips_msa */

void msa_probe_run(bool quick, msa_probe_result_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));

    int mac_iters = quick ? 50000 : 400000;
    int mac8_iters = quick ? 40000 : 300000;
    int bq_hops = quick ? 2000 : 20000;
    int fb_iters = quick ? 16 : 200;
    out->mac_iters = mac_iters;
    out->mac8_iters = mac8_iters;
    out->bq_hops = bq_hops;
    out->fb_iters = fb_iters;

    float *coefs = alloc_aligned64(20U * 4U * sizeof(float));
    float *coefs8 = alloc_aligned64(20U * 8U * sizeof(float));
    double *coefs8_d = alloc_aligned64(20U * 8U * sizeof(double));
    float *sig = alloc_aligned64(20U * sizeof(float));
    double *sig_d = alloc_aligned64(20U * sizeof(double));
    float *bq_init_l = alloc_aligned64(BQ_LEN * sizeof(float));
    float *bq_init_r = alloc_aligned64(BQ_LEN * sizeof(float));
    float *bq_l = alloc_aligned64(BQ_LEN * sizeof(float));
    float *bq_r = alloc_aligned64(BQ_LEN * sizeof(float));
    double *bq_lr = alloc_aligned64(BQ_LEN * 2U * sizeof(double));
    uint8_t *fb_src = alloc_aligned64(FB_BYTES);
    uint8_t *fb_ref = alloc_aligned64(FB_BYTES);
    uint8_t *fb_msa = alloc_aligned64(FB_BYTES);
    if (!coefs || !coefs8 || !coefs8_d || !sig || !sig_d || !bq_init_l || !bq_init_r ||
        !bq_l || !bq_r || !bq_lr || !fb_src || !fb_ref || !fb_msa) {
        free(coefs); free(coefs8); free(coefs8_d); free(sig); free(sig_d);
        free(bq_init_l); free(bq_init_r); free(bq_l); free(bq_r);
        free(bq_lr); free(fb_src); free(fb_ref); free(fb_msa);
        return;
    }

    uint32_t rng = 0x2468ace0u;
    for (int i = 0; i < 80; ++i) {
        rng = rng * 1664525u + 1013904223u;
        coefs[i] = ((float)(int32_t)rng) * (0.25f / 2147483648.0f);
    }
    for (int i = 0; i < 160; ++i) {
        rng = rng * 1664525u + 1013904223u;
        coefs8[i] = ((float)(int32_t)rng) * (0.25f / 2147483648.0f);
        coefs8_d[i] = (double)coefs8[i];
    }
    for (int i = 0; i < 20; ++i) {
        rng = rng * 1664525u + 1013904223u;
        sig[i] = ((float)(int32_t)rng) * (0.75f / 2147483648.0f);
        sig_d[i] = (double)sig[i];
    }
    for (unsigned int i = 0; i < BQ_LEN; ++i) {
        rng = rng * 1664525u + 1013904223u;
        bq_init_l[i] = ((float)(int32_t)rng) * (0.5f / 2147483648.0f);
        rng = rng * 1664525u + 1013904223u;
        bq_init_r[i] = ((float)(int32_t)rng) * (0.5f / 2147483648.0f);
        if (i >= 96U && i < 112U) {
            bq_init_l[i] = (i & 1U) ? 1.0e-42f : -1.0e-41f;
            bq_init_r[i] = 0.0f;
        }
    }
    for (size_t i = 0; i < FB_BYTES; ++i)
        fb_src[i] = (uint8_t)((i * 37U + 11U) & 0xffU);

    const double ec0 = (double)(-1.73472576f);
    const double ec1 = (double)(0.76600660f);
    const double ec2 = (double)(-1.73472576f);
    const double ec3 = (double)(0.76600660f);

    /* Always run pure non-MSA scalar baselines (defined in dsee_bench.c). */
    float s_out[4] __attribute__((aligned(16))) = {0};
    double t0 = probe_now_ms();
    msa_scalar_mac4_ref(coefs, sig, mac_iters, s_out);
    out->scalar_mac4_ms = probe_now_ms() - t0;
    g_sink_f32 = s_out[0] + s_out[1] + s_out[2] + s_out[3];

    float sf32_out[4] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_scalar_f32_mac4_ref(coefs, sig, mac_iters, sf32_out);
    out->scalar_f32_mac4_ms = probe_now_ms() - t0;
    g_sink_f32 += sf32_out[0] + sf32_out[1] + sf32_out[2] + sf32_out[3];

    float s8_out[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_scalar_mac8_ref(coefs8, sig, mac8_iters, s8_out);
    out->scalar_mac8_ms = probe_now_ms() - t0;
    for (int i = 0; i < 8; ++i)
        g_sink_f32 += s8_out[i];

    float s8_pre_out[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_scalar_mac8_pre_ref(coefs8_d, sig_d, mac8_iters, s8_pre_out);
    out->scalar_pre_mac8_ms = probe_now_ms() - t0;
    for (int i = 0; i < 8; ++i)
        g_sink_f32 += s8_pre_out[i];

    float s8_f32_out[8] __attribute__((aligned(16))) = {0};
    t0 = probe_now_ms();
    msa_scalar_f32_mac8_ref(coefs8, sig, mac8_iters, s8_f32_out);
    out->scalar_f32_mac8_ms = probe_now_ms() - t0;
    for (int i = 0; i < 8; ++i)
        g_sink_f32 += s8_f32_out[i];

    float wl1 = 0.0f, wl2 = 0.0f, wr1 = 0.0f, wr2 = 0.0f;
    t0 = probe_now_ms();
    for (int h = 0; h < bq_hops; ++h) {
        memcpy(bq_l, bq_init_l, BQ_LEN * sizeof(float));
        memcpy(bq_r, bq_init_r, BQ_LEN * sizeof(float));
        msa_scalar_biquad_df1_ref(bq_l, (int)BQ_LEN, ec0, ec1, ec2, ec3, &wl1, &wl2);
        msa_scalar_biquad_df1_ref(bq_r, (int)BQ_LEN, ec0, ec1, ec2, ec3, &wr1, &wr2);
    }
    out->scalar_bq_ms = probe_now_ms() - t0;
    g_sink_f32 += bq_l[0] + bq_r[0];

    t0 = probe_now_ms();
    for (int i = 0; i < fb_iters; ++i)
        memcpy(fb_ref, fb_src, FB_BYTES);
    out->fb_memcpy_ms = probe_now_ms() - t0;
    g_sink_u32 = fb_ref[0] + fb_ref[FB_BYTES - 1U];

    t0 = probe_now_ms();
    for (int i = 0; i < fb_iters; ++i)
        msa_scalar_rot180_ref((unsigned int *)fb_ref, (const unsigned int *)fb_src);
    out->fb_scalar_rot180_ms = probe_now_ms() - t0;
    g_sink_u32 ^= fb_ref[0] + fb_ref[FB_BYTES - 4U];

#if defined(__mips_msa)
    out->compiled_with_msa = true;
    msa_run_guarded(out, coefs, coefs8, coefs8_d, sig, sig_d, bq_init_l, bq_init_r,
                    bq_l, bq_r, bq_lr, fb_src, fb_ref, fb_msa,
                    s_out, s8_out, s8_f32_out, mac_iters, mac8_iters,
                    bq_hops, fb_iters, ec0, ec1, ec2, ec3);
#else
    out->compiled_with_msa = false;
    out->executed = false;
#endif

    free(coefs);
    free(coefs8);
    free(coefs8_d);
    free(sig);
    free(sig_d);
    free(bq_init_l);
    free(bq_init_r);
    free(bq_l);
    free(bq_r);
    free(bq_lr);
    free(fb_src);
    free(fb_ref);
    free(fb_msa);
}

void msa_fbdev_probe_run(bool quick, fbdev_probe_result_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));

    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return;

    struct fb_fix_screeninfo finfo;
    struct fb_var_screeninfo vinfo;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &finfo) < 0 ||
        ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) < 0 ||
        vinfo.xres != FB_W || vinfo.yres != FB_H ||
        vinfo.bits_per_pixel != 32 ||
        finfo.line_length != FB_W * 4U ||
        finfo.smem_len < 2U * FB_BYTES ||
        vinfo.yres_virtual < 2U * FB_H) {
        close(fd);
        return;
    }

    uint8_t *map = mmap(NULL, 2U * FB_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return;
    }

    uint8_t *ram_src = alloc_aligned64(FB_BYTES);
    uint8_t *ram_ref = alloc_aligned64(FB_BYTES);
    if (!ram_src || !ram_ref) {
        free(ram_src);
        free(ram_ref);
        munmap(map, 2U * FB_BYTES);
        close(fd);
        return;
    }

    for (size_t i = 0; i < FB_BYTES; ++i)
        ram_src[i] = (uint8_t)((i * 37U + 11U) & 0xffU);

    int disp_idx = (vinfo.yoffset >= FB_H) ? 1 : 0;
    int back_idx = 1 - disp_idx;
    const uint8_t *fb_front = map + (size_t)disp_idx * FB_BYTES;
    uint8_t *fb_back = map + (size_t)back_idx * FB_BYTES;
    int iters = quick ? 8 : 60;

    out->available = true;
    out->iters = iters;

    double t0 = probe_now_ms();
    for (int i = 0; i < iters; ++i)
        memcpy(fb_back, ram_src, FB_BYTES);
    out->ram_memcpy_ms = probe_now_ms() - t0;

    t0 = probe_now_ms();
    for (int i = 0; i < iters; ++i)
        msa_scalar_rot180_ref((unsigned int *)fb_back, (const unsigned int *)ram_src);
    out->ram_scalar_rot180_ms = probe_now_ms() - t0;

    t0 = probe_now_ms();
    for (int i = 0; i < iters; ++i)
        memcpy(fb_back, fb_front, FB_BYTES);
    out->fb2fb_memcpy_ms = probe_now_ms() - t0;

#if defined(__mips_msa)
    msa_fbdev_run_guarded(out, fb_back, fb_front, ram_src, ram_ref, iters);
#else
    out->ok = true;
#endif

    /* Keep offscreen page synchronized with currently displayed front page. */
    memcpy(fb_back, fb_front, FB_BYTES);
    g_sink_u32 ^= fb_back[0] + fb_back[FB_BYTES - 1U];

    free(ram_src);
    free(ram_ref);
    munmap(map, 2U * FB_BYTES);
    close(fd);
}

#endif /* !MSA_P5600_SELFTEST */
