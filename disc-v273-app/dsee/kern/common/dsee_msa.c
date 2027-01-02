#include "dsee_msa.h"

#include <stddef.h>
#include <stdint.h>

#if defined(__mips_msa)
#include <msa.h>
#if defined(__linux__) && !defined(DSEE_MSA_SELFTEST)
#include <sys/auxv.h>
#endif
#endif

#define HEQ_RING 1589

int dsee_msa_available(void)
{
#if defined(__mips_msa) && defined(__linux__) && !defined(DSEE_MSA_SELFTEST)
    static int cached = -1;
    if (cached < 0)
        cached = ((getauxval(AT_HWCAP) & (1UL << 1)) != 0UL) ? 1 : 0;
    return cached;
#elif defined(__mips_msa) && defined(DSEE_MSA_SELFTEST)
    return 1;
#else
    return 0;
#endif
}

#if defined(__mips_msa)

/* Register-only L/R float <-> v2f64 helpers (avoid stack st.w -> lwc1 stalls). */
static inline v2f64 msa_load_f32_pair_d(const float *a, const float *b)
{
    uint32_t ua, ub;
    __builtin_memcpy(&ua, a, 4);
    __builtin_memcpy(&ub, b, 4);
    v4i32 vi = __builtin_msa_ldi_w(0);
    vi = __builtin_msa_insert_w(vi, 0, (int32_t)ua);
    vi = __builtin_msa_insert_w(vi, 1, (int32_t)ub);
    return __builtin_msa_fexupr_d((v4f32)vi);
}

static inline void msa_store_f32_lo(v4f32 vf, float *a, float *b)
{
    v4i32 vi = (v4i32)vf;
    uint32_t ua = (uint32_t)__builtin_msa_copy_u_w(vi, 0);
    uint32_t ub = (uint32_t)__builtin_msa_copy_u_w(vi, 1);
    __builtin_memcpy(a, &ua, 4);
    __builtin_memcpy(b, &ub, 4);
}

static inline void msa_store_f32_hi(v4f32 vf, float *a, float *b)
{
    v4i32 vi = (v4i32)vf;
    uint32_t ua = (uint32_t)__builtin_msa_copy_u_w(vi, 2);
    uint32_t ub = (uint32_t)__builtin_msa_copy_u_w(vi, 3);
    __builtin_memcpy(a, &ua, 4);
    __builtin_memcpy(b, &ub, 4);
}

static inline v2f64 msa_flush_v2f64_f32(v2f64 vd, v2f64 veps, v2f64 vzero)
{
    v2u64 av = __builtin_msa_bclri_d((v2u64)vd, 63);
    v2i64 m = __builtin_msa_fclt_d((v2f64)av, veps);
    return (v2f64)__builtin_msa_bsel_v((v16u8)m, (v16u8)vd, (v16u8)vzero);
}

static inline v2f64 msa_bcast_f32_d(const float *p)
{
    double d = (double)(*p);
    return (v2f64){d, d};
}

static inline void msa_heq_ring_write_pair(float *r0, float *r1, int idx,
                                           uint32_t ul, uint32_t ur)
{
    int m = (idx >= HEQ_RING) ? (idx - HEQ_RING) : (idx + HEQ_RING);
    __builtin_memcpy(r0 + idx, &ul, 4);
    __builtin_memcpy(r0 + m, &ul, 4);
    __builtin_memcpy(r1 + idx, &ur, 4);
    __builtin_memcpy(r1 + m, &ur, 4);
}

static inline void msa_heq_clamp_store(v2f64 mix, v2f64 vlo, v2f64 vhi, int32_t *out)
{
    mix = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(mix, mix));
    mix = __builtin_msa_fmin_d(__builtin_msa_fmax_d(mix, vlo), vhi);
    v2i64 qi = __builtin_msa_ftrunc_s_d(mix);
    out[0] = (int32_t)__builtin_msa_copy_u_w((v4i32)qi, 0);
    out[1] = (int32_t)__builtin_msa_copy_u_w((v4i32)qi, 2);
}

/* ---- Stage 2A (strictly 0-LSB bit-exact v2f64) ---- */

static inline __attribute__((always_inline)) void msa_biquad_single_sec(
    const float *c_sec, int n, int read_src, int write_dst, v2f64 vgain,
    const float *src_l, const float *src_r,
    float *dst_l, float *dst_r,
    double *lr_buf, float *st_l, float *st_r,
    v2f64 thr, v2f64 zero)
{
    const v2f64 c0 = msa_bcast_f32_d(c_sec + 0);
    const v2f64 c1 = msa_bcast_f32_d(c_sec + 1);
    const v2f64 c2 = msa_bcast_f32_d(c_sec + 2);
    const v2f64 c3 = msa_bcast_f32_d(c_sec + 3);
    v2f64 x1 = msa_load_f32_pair_d(st_l + 0, st_r + 0);
    v2f64 x2 = msa_load_f32_pair_d(st_l + 1, st_r + 1);

    for (int i = 0; i < n; ++i) {
        v2f64 in;
        if (read_src) {
            in = __builtin_msa_fmul_d(msa_load_f32_pair_d(src_l + i, src_r + i), vgain);
            in = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(in, in));
        } else {
            in = (v2f64)__builtin_msa_ld_d(lr_buf + i * 2, 0);
        }
        v2f64 wf = __builtin_msa_fsub_d(
            __builtin_msa_fsub_d(in, __builtin_msa_fmul_d(c2, x1)),
            __builtin_msa_fmul_d(c3, x2));
        wf = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(wf, wf)),
                                 thr, zero);
        v2f64 y = __builtin_msa_fadd_d(
            __builtin_msa_fadd_d(__builtin_msa_fmul_d(c0, x1), wf),
            __builtin_msa_fmul_d(c1, x2));
        v4f32 yf = __builtin_msa_fexdo_w(y, y);
        if (write_dst)
            msa_store_f32_lo(yf, dst_l + i, dst_r + i);
        else
            __builtin_msa_st_d((v2i64)__builtin_msa_fexupr_d(yf), lr_buf + i * 2, 0);
        x2 = x1;
        x1 = wf;
    }

    v4f32 sf = __builtin_msa_fexdo_w(x1, x2);
    msa_store_f32_lo(sf, st_l + 0, st_r + 0);
    msa_store_f32_hi(sf, st_l + 1, st_r + 1);
}

/* 2-section wave-front fusion: advances sec A at sample i and sec B at sample i-1. */
static inline __attribute__((always_inline)) void msa_biquad_pair_sec(
    const float *c_ab, int n, int read_src, int write_dst, v2f64 vgain,
    const float *src_l, const float *src_r,
    float *dst_l, float *dst_r,
    double *lr_buf, float *st_l, float *st_r,
    v2f64 thr, v2f64 zero)
{
    const v2f64 a0 = msa_bcast_f32_d(c_ab + 0);
    const v2f64 a1 = msa_bcast_f32_d(c_ab + 1);
    const v2f64 a2 = msa_bcast_f32_d(c_ab + 2);
    const v2f64 a3 = msa_bcast_f32_d(c_ab + 3);
    const v2f64 b0 = msa_bcast_f32_d(c_ab + 4);
    const v2f64 b1 = msa_bcast_f32_d(c_ab + 5);
    const v2f64 b2 = msa_bcast_f32_d(c_ab + 6);
    const v2f64 b3 = msa_bcast_f32_d(c_ab + 7);

    v2f64 ax1 = msa_load_f32_pair_d(st_l + 0, st_r + 0);
    v2f64 ax2 = msa_load_f32_pair_d(st_l + 1, st_r + 1);
    v2f64 bx1 = msa_load_f32_pair_d(st_l + 2, st_r + 2);
    v2f64 bx2 = msa_load_f32_pair_d(st_l + 3, st_r + 3);

    /* Prologue: sample 0 through section A only. */
    v2f64 in0;
    if (read_src) {
        in0 = __builtin_msa_fmul_d(msa_load_f32_pair_d(src_l, src_r), vgain);
        in0 = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(in0, in0));
    } else {
        in0 = (v2f64)__builtin_msa_ld_d(lr_buf, 0);
    }
    v2f64 wfa0 = __builtin_msa_fsub_d(
        __builtin_msa_fsub_d(in0, __builtin_msa_fmul_d(a2, ax1)),
        __builtin_msa_fmul_d(a3, ax2));
    wfa0 = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(wfa0, wfa0)),
                               thr, zero);
    v2f64 ya_prev = __builtin_msa_fadd_d(
        __builtin_msa_fadd_d(__builtin_msa_fmul_d(a0, ax1), wfa0),
        __builtin_msa_fmul_d(a1, ax2));
    ya_prev = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(ya_prev, ya_prev));
    ax2 = ax1;
    ax1 = wfa0;

    /* Steady state: sample i in sec A, sample i-1 in sec B (zero cross-dependency). */
    for (int i = 1; i < n; ++i) {
        v2f64 in_a;
        if (read_src) {
            in_a = __builtin_msa_fmul_d(msa_load_f32_pair_d(src_l + i, src_r + i), vgain);
            in_a = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(in_a, in_a));
        } else {
            in_a = (v2f64)__builtin_msa_ld_d(lr_buf + i * 2, 0);
        }

        v2f64 ma2 = __builtin_msa_fmul_d(a2, ax1);
        v2f64 mb2 = __builtin_msa_fmul_d(b2, bx1);
        v2f64 ma3 = __builtin_msa_fmul_d(a3, ax2);
        v2f64 mb3 = __builtin_msa_fmul_d(b3, bx2);
        v2f64 ma0 = __builtin_msa_fmul_d(a0, ax1);
        v2f64 mb0 = __builtin_msa_fmul_d(b0, bx1);
        v2f64 ma1 = __builtin_msa_fmul_d(a1, ax2);
        v2f64 mb1 = __builtin_msa_fmul_d(b1, bx2);

        v2f64 wfa = __builtin_msa_fsub_d(__builtin_msa_fsub_d(in_a, ma2), ma3);
        v2f64 wfb = __builtin_msa_fsub_d(__builtin_msa_fsub_d(ya_prev, mb2), mb3);
        v4f32 wfab = __builtin_msa_fexdo_w(wfa, wfb);
        wfa = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(wfab), thr, zero);
        wfb = msa_flush_v2f64_f32(__builtin_msa_fexupl_d(wfab), thr, zero);

        v2f64 ya_cur = __builtin_msa_fadd_d(__builtin_msa_fadd_d(ma0, wfa), ma1);
        v2f64 yb_prev = __builtin_msa_fadd_d(__builtin_msa_fadd_d(mb0, wfb), mb1);
        v4f32 yab = __builtin_msa_fexdo_w(ya_cur, yb_prev);
        ya_prev = __builtin_msa_fexupr_d(yab);
        if (write_dst)
            msa_store_f32_hi(yab, dst_l + i - 1, dst_r + i - 1);
        else
            __builtin_msa_st_d((v2i64)__builtin_msa_fexupl_d(yab), lr_buf + (i - 1) * 2, 0);

        ax2 = ax1;
        ax1 = wfa;
        bx2 = bx1;
        bx1 = wfb;
    }

    /* Epilogue: sample n-1 through section B only. */
    v2f64 wfbn = __builtin_msa_fsub_d(
        __builtin_msa_fsub_d(ya_prev, __builtin_msa_fmul_d(b2, bx1)),
        __builtin_msa_fmul_d(b3, bx2));
    wfbn = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(wfbn, wfbn)),
                               thr, zero);
    v2f64 ybn = __builtin_msa_fadd_d(
        __builtin_msa_fadd_d(__builtin_msa_fmul_d(b0, bx1), wfbn),
        __builtin_msa_fmul_d(b1, bx2));
    v4f32 ybf = __builtin_msa_fexdo_w(ybn, ybn);
    if (write_dst)
        msa_store_f32_hi(ybf, dst_l + n - 1, dst_r + n - 1);
    else
        __builtin_msa_st_d((v2i64)__builtin_msa_fexupr_d(ybf), lr_buf + (n - 1) * 2, 0);
    bx2 = bx1;
    bx1 = wfbn;

    v4f32 sa = __builtin_msa_fexdo_w(ax1, ax2);
    msa_store_f32_lo(sa, st_l + 0, st_r + 0);
    msa_store_f32_hi(sa, st_l + 1, st_r + 1);
    v4f32 sb = __builtin_msa_fexdo_w(bx1, bx2);
    msa_store_f32_lo(sb, st_l + 2, st_r + 2);
    msa_store_f32_hi(sb, st_l + 3, st_r + 3);
}

void dsee_biquad_cascade_stereo_msa(const float *cp, float gain, int n, int secs,
                                    const float *src_l, const float *src_r,
                                    float *dst_l, float *dst_r,
                                    float *st_l, float *st_r)
{
    double lr_buf[256 * 2] __attribute__((aligned(16)));
    const v2f64 vgain = {(double)gain, (double)gain};
    const v2f64 thr = {1.0e-40, 1.0e-40};
    const v2f64 zero = {0.0, 0.0};

    if (n <= 0 || secs <= 0)
        return;

    if (secs == 1) {
        msa_biquad_single_sec(cp, n, 1, 1, vgain, src_l, src_r,
                              dst_l, dst_r, lr_buf, st_l, st_r, thr, zero);
        return;
    }

    int s = 0;
    if (secs == 2) {
        msa_biquad_pair_sec(cp, n, 1, 1, vgain, src_l, src_r,
                            dst_l, dst_r, lr_buf, st_l, st_r, thr, zero);
        return;
    }

    msa_biquad_pair_sec(cp, n, 1, 0, vgain, src_l, src_r,
                        dst_l, dst_r, lr_buf, st_l, st_r, thr, zero);
    s = 2;

    while (s + 2 < secs) {
        msa_biquad_pair_sec(cp + 4 * s, n, 0, 0, vgain, src_l, src_r,
                            dst_l, dst_r, lr_buf, st_l + 2 * s, st_r + 2 * s, thr, zero);
        s += 2;
    }

    if (s + 1 < secs) {
        msa_biquad_pair_sec(cp + 4 * s, n, 0, 1, vgain, src_l, src_r,
                            dst_l, dst_r, lr_buf, st_l + 2 * s, st_r + 2 * s, thr, zero);
    } else {
        msa_biquad_single_sec(cp + 4 * s, n, 0, 1, vgain, src_l, src_r,
                              dst_l, dst_r, lr_buf, st_l + 2 * s, st_r + 2 * s, thr, zero);
    }
}

void dsee_heq_msa(float *ring0, float *ring1, float *hist0, float *hist1,
                  int *lag, int *hidx, const int *delay, double gain,
                  const int32_t *in, int32_t *out, int nframe)
{
    const v2f64 vK0 = {0.6484, 0.6484};
    const v2f64 vK1 = {0.6016, 0.6016};
    const v2f64 vK2 = {0.5391, 0.5391};
    const v2f64 vgain = {gain, gain};
    const v2f64 veps = {(double)0x1p-10f, (double)0x1p-10f};
    const v2f64 vzero = {0.0, 0.0};
    const v2f64 vhi = {2147483647.0, 2147483647.0};
    const v2f64 vlo = {-2147483648.0, -2147483648.0};

    int cur_lag = *lag;
    int cur_hidx = *hidx;
    int d0 = delay[0], d1 = delay[1], d2 = delay[2], d3 = delay[3];
    int d4 = delay[4], d5 = delay[5], d6 = delay[6];
    int64_t dsum = (int64_t)d0 + d1 + d2 + d3 + d4 + d5;
    int distinct = (d0 > 0 && d1 > 0 && d2 > 0 && d3 > 0 && d4 > 0 && d5 > 0 &&
                    dsum < HEQ_RING);

    if (distinct) {
        for (int n = 0; n < nframe; ++n) {
            int s0 = cur_lag + d0;
            int s1 = s0 + d1;
            int s2 = s1 + d2;
            int s3 = s2 + d3;
            int s4 = s3 + d4;
            int s5 = s4 + d5;
            int dry = cur_hidx + d6;

            v4i32 vi = __builtin_msa_ldi_w(0);
            vi = __builtin_msa_insert_w(vi, 0, in[n * 2 + 0]);
            vi = __builtin_msa_insert_w(vi, 1, in[n * 2 + 1]);
            v4i32 sgn = __builtin_msa_srai_w(vi, 31);
            v2i64 v64 = (v2i64)__builtin_msa_ilvr_w(sgn, vi);
            v2f64 xs = __builtin_msa_ffint_s_d(v64);
            v4f32 xsf = __builtin_msa_fexdo_w(xs, xs);
            uint32_t ux_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)xsf, 0);
            uint32_t ux_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)xsf, 1);
            __builtin_memcpy(hist0 + cur_hidx, &ux_l, 4);
            __builtin_memcpy(hist0 + cur_hidx + 21, &ux_l, 4);
            __builtin_memcpy(hist1 + cur_hidx, &ux_r, 4);
            __builtin_memcpy(hist1 + cur_hidx + 21, &ux_r, 4);

            /* Pair (0 || 3): K0. Hold u30 (for ring[s2]) until Pair (2 || 5) reads s2. */
            v2f64 v68_0 = msa_load_f32_pair_d(ring0 + s0, ring1 + s0);
            v2f64 v68_3 = msa_load_f32_pair_d(ring0 + s3, ring1 + s3);
            v2f64 r0 = __builtin_msa_fsub_d(xs, __builtin_msa_fmul_d(v68_0, vK0));
            v2f64 r3 = __builtin_msa_fadd_d(__builtin_msa_fmul_d(v68_3, vK0), xs);
            v4f32 r03 = __builtin_msa_fexdo_w(r0, r3);
            v2f64 v20 = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(r03), veps, vzero);
            v2f64 v30 = msa_flush_v2f64_f32(__builtin_msa_fexupl_d(r03), veps, vzero);
            v4f32 f03 = __builtin_msa_fexdo_w(v20, v30);
            uint32_t u20_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)f03, 0);
            uint32_t u20_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)f03, 1);
            uint32_t u30_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)f03, 2);
            uint32_t u30_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)f03, 3);
            __builtin_memcpy(ring0 + cur_lag, &u20_l, 4);
            __builtin_memcpy(ring0 + cur_lag + HEQ_RING, &u20_l, 4);
            __builtin_memcpy(ring1 + cur_lag, &u20_r, 4);
            __builtin_memcpy(ring1 + cur_lag + HEQ_RING, &u20_r, 4);
            v2f64 stA = __builtin_msa_fadd_d(v68_0, __builtin_msa_fmul_d(v20, vK0));
            v2f64 stB = __builtin_msa_fsub_d(v68_3, __builtin_msa_fmul_d(v30, vK0));
            v4f32 st03 = __builtin_msa_fexdo_w(stA, stB);
            stA = __builtin_msa_fexupr_d(st03);
            stB = __builtin_msa_fexupl_d(st03);

            /* Pair (1 || 4): K1. */
            v2f64 v68_1 = msa_load_f32_pair_d(ring0 + s1, ring1 + s1);
            v2f64 v68_4 = msa_load_f32_pair_d(ring0 + s4, ring1 + s4);
            v2f64 r1 = __builtin_msa_fsub_d(stA, __builtin_msa_fmul_d(v68_1, vK1));
            v2f64 r4 = __builtin_msa_fadd_d(__builtin_msa_fmul_d(v68_4, vK1), stB);
            v4f32 r14 = __builtin_msa_fexdo_w(r1, r4);
            v2f64 v24 = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(r14), veps, vzero);
            v2f64 v33 = msa_flush_v2f64_f32(__builtin_msa_fexupl_d(r14), veps, vzero);
            v4f32 f14 = __builtin_msa_fexdo_w(v24, v33);
            uint32_t u24_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)f14, 0);
            uint32_t u24_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)f14, 1);
            uint32_t u33_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)f14, 2);
            uint32_t u33_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)f14, 3);
            msa_heq_ring_write_pair(ring0, ring1, s0, u24_l, u24_r);
            msa_heq_ring_write_pair(ring0, ring1, s3, u33_l, u33_r);
            stA = __builtin_msa_fadd_d(v68_1, __builtin_msa_fmul_d(v24, vK1));
            stB = __builtin_msa_fsub_d(v68_4, __builtin_msa_fmul_d(v33, vK1));
            v4f32 st14 = __builtin_msa_fexdo_w(stA, stB);
            stA = __builtin_msa_fexupr_d(st14);
            stB = __builtin_msa_fexupl_d(st14);

            /* Pair (2 || 5): K2. Read s2 BEFORE committing held u30 to s2. */
            v2f64 v68_2 = msa_load_f32_pair_d(ring0 + s2, ring1 + s2);
            v2f64 v68_5 = msa_load_f32_pair_d(ring0 + s5, ring1 + s5);
            msa_heq_ring_write_pair(ring0, ring1, s2, u30_l, u30_r);
            v2f64 r2 = __builtin_msa_fsub_d(stA, __builtin_msa_fmul_d(v68_2, vK2));
            v2f64 r5 = __builtin_msa_fadd_d(__builtin_msa_fmul_d(v68_5, vK2), stB);
            v4f32 r25 = __builtin_msa_fexdo_w(r2, r5);
            v2f64 v27 = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(r25), veps, vzero);
            v2f64 v35 = msa_flush_v2f64_f32(__builtin_msa_fexupl_d(r25), veps, vzero);
            v4f32 f25 = __builtin_msa_fexdo_w(v27, v35);
            uint32_t u27_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)f25, 0);
            uint32_t u27_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)f25, 1);
            uint32_t u35_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)f25, 2);
            uint32_t u35_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)f25, 3);
            msa_heq_ring_write_pair(ring0, ring1, s1, u27_l, u27_r);
            msa_heq_ring_write_pair(ring0, ring1, s4, u35_l, u35_r);
            v2f64 v42 = __builtin_msa_fadd_d(v68_2, __builtin_msa_fmul_d(v27, vK2));
            v2f64 v66 = __builtin_msa_fsub_d(v68_5, __builtin_msa_fmul_d(v35, vK2));
            v4f32 out25 = __builtin_msa_fexdo_w(v42, v66);
            v42 = __builtin_msa_fexupr_d(out25);
            v66 = __builtin_msa_fexupl_d(out25);

            v2f64 vdry = msa_load_f32_pair_d(hist0 + dry, hist1 + dry);
            v2f64 mix = __builtin_msa_fadd_d(
                __builtin_msa_fmul_d(__builtin_msa_fadd_d(v66, v42), vgain), vdry);
            msa_heq_clamp_store(mix, vlo, vhi, out + n * 2);

            cur_lag = (cur_lag <= 0) ? (HEQ_RING - 1) : (cur_lag - 1);
            cur_hidx = (cur_hidx <= 0) ? 20 : (cur_hidx - 1);
        }
    } else {
        /* Sequential fallback if arbitrary delays alias. */
        for (int n = 0; n < nframe; ++n) {
            int s0 = cur_lag + d0;
            int s1 = s0 + d1;
            int s2 = s1 + d2;
            int s3 = s2 + d3;
            int s4 = s3 + d4;
            int s5 = s4 + d5;
            int dry = cur_hidx + d6;

            v4i32 vi = __builtin_msa_ldi_w(0);
            vi = __builtin_msa_insert_w(vi, 0, in[n * 2 + 0]);
            vi = __builtin_msa_insert_w(vi, 1, in[n * 2 + 1]);
            v4i32 sgn = __builtin_msa_srai_w(vi, 31);
            v2f64 xs = __builtin_msa_ffint_s_d((v2i64)__builtin_msa_ilvr_w(sgn, vi));
            v4f32 xsf = __builtin_msa_fexdo_w(xs, xs);
            uint32_t ux_l = (uint32_t)__builtin_msa_copy_u_w((v4i32)xsf, 0);
            uint32_t ux_r = (uint32_t)__builtin_msa_copy_u_w((v4i32)xsf, 1);
            __builtin_memcpy(hist0 + cur_hidx, &ux_l, 4);
            __builtin_memcpy(hist0 + cur_hidx + 21, &ux_l, 4);
            __builtin_memcpy(hist1 + cur_hidx, &ux_r, 4);
            __builtin_memcpy(hist1 + cur_hidx + 21, &ux_r, 4);

            v2f64 v68 = msa_load_f32_pair_d(ring0 + s0, ring1 + s0);
            v2f64 v = __builtin_msa_fsub_d(xs, __builtin_msa_fmul_d(v68, vK0));
            v = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v, v)), veps, vzero);
            v4f32 vf = __builtin_msa_fexdo_w(v, v);
            uint32_t ul = (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 0);
            uint32_t ur = (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 1);
            __builtin_memcpy(ring0 + cur_lag, &ul, 4);
            __builtin_memcpy(ring0 + cur_lag + HEQ_RING, &ul, 4);
            __builtin_memcpy(ring1 + cur_lag, &ur, 4);
            __builtin_memcpy(ring1 + cur_lag + HEQ_RING, &ur, 4);
            v2f64 st = __builtin_msa_fadd_d(v68, __builtin_msa_fmul_d(v, vK0));
            st = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(st, st));

            v68 = msa_load_f32_pair_d(ring0 + s1, ring1 + s1);
            v = __builtin_msa_fsub_d(st, __builtin_msa_fmul_d(v68, vK1));
            v = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v, v)), veps, vzero);
            vf = __builtin_msa_fexdo_w(v, v);
            msa_heq_ring_write_pair(ring0, ring1, s0,
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 0),
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 1));
            st = __builtin_msa_fadd_d(v68, __builtin_msa_fmul_d(v, vK1));
            st = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(st, st));

            v68 = msa_load_f32_pair_d(ring0 + s2, ring1 + s2);
            v = __builtin_msa_fsub_d(st, __builtin_msa_fmul_d(v68, vK2));
            v = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v, v)), veps, vzero);
            vf = __builtin_msa_fexdo_w(v, v);
            msa_heq_ring_write_pair(ring0, ring1, s1,
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 0),
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 1));
            v2f64 v42 = __builtin_msa_fadd_d(v68, __builtin_msa_fmul_d(v, vK2));
            v42 = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v42, v42));

            v68 = msa_load_f32_pair_d(ring0 + s3, ring1 + s3);
            v = __builtin_msa_fadd_d(__builtin_msa_fmul_d(v68, vK0), xs);
            v = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v, v)), veps, vzero);
            vf = __builtin_msa_fexdo_w(v, v);
            msa_heq_ring_write_pair(ring0, ring1, s2,
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 0),
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 1));
            st = __builtin_msa_fsub_d(v68, __builtin_msa_fmul_d(v, vK0));
            st = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(st, st));

            v68 = msa_load_f32_pair_d(ring0 + s4, ring1 + s4);
            v = __builtin_msa_fadd_d(__builtin_msa_fmul_d(v68, vK1), st);
            v = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v, v)), veps, vzero);
            vf = __builtin_msa_fexdo_w(v, v);
            msa_heq_ring_write_pair(ring0, ring1, s3,
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 0),
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 1));
            st = __builtin_msa_fsub_d(v68, __builtin_msa_fmul_d(v, vK1));
            st = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(st, st));

            v68 = msa_load_f32_pair_d(ring0 + s5, ring1 + s5);
            v = __builtin_msa_fadd_d(__builtin_msa_fmul_d(v68, vK2), st);
            v = msa_flush_v2f64_f32(__builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v, v)), veps, vzero);
            vf = __builtin_msa_fexdo_w(v, v);
            msa_heq_ring_write_pair(ring0, ring1, s4,
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 0),
                                    (uint32_t)__builtin_msa_copy_u_w((v4i32)vf, 1));
            v2f64 v66 = __builtin_msa_fsub_d(v68, __builtin_msa_fmul_d(v, vK2));
            v66 = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(v66, v66));

            v2f64 vdry = msa_load_f32_pair_d(hist0 + dry, hist1 + dry);
            v2f64 mix = __builtin_msa_fadd_d(
                __builtin_msa_fmul_d(__builtin_msa_fadd_d(v66, v42), vgain), vdry);
            msa_heq_clamp_store(mix, vlo, vhi, out + n * 2);

            cur_lag = (cur_lag <= 0) ? (HEQ_RING - 1) : (cur_lag - 1);
            cur_hidx = (cur_hidx <= 0) ? 20 : (cur_hidx - 1);
        }
    }

    *lag = cur_lag;
    *hidx = cur_hidx;
}

void dsee_envelope_ms_pass1_msa(const float *in0, const float *in1, int nframe,
                                float *delay0, float *delay1,
                                float *env0, float *env1,
                                double a29, double a31)
{
    const v2f64 va29 = {a29, a29};
    const v2f64 va29_1m = {1.0 - a29, 1.0 - a29};
    const v2f64 va31 = {a31, a31};
    const v2f64 va31_1m = {1.0 - a31, 1.0 - a31};
    const v2f64 v05 = {0.5, 0.5};
    const v2f64 v025 = {0.25, 0.25};

    v2f64 dm1 = msa_load_f32_pair_d(delay0 - 1, delay1 - 1);
    v2f64 d0 = msa_load_f32_pair_d(delay0 + 0, delay1 + 0);
    v2f64 d1 = msa_load_f32_pair_d(delay0 + 1, delay1 + 1);
    v2f64 d2 = msa_load_f32_pair_d(delay0 + 2, delay1 + 2);
    v2f64 d3 = msa_load_f32_pair_d(delay0 + 3, delay1 + 3);
    v2f64 e_diff = msa_load_f32_pair_d(env0 - 2, env1 - 2);
    v2f64 e_mid = msa_load_f32_pair_d(env0 + 0, env1 + 0);

    for (int i = 0; i < nframe; ++i) {
        v2f64 neu = msa_load_f32_pair_d(in0 + i, in1 + i);
        d3 = d2;
        d2 = d1;
        d1 = d0;
        d0 = dm1;
        dm1 = neu;

        v2f64 dev = __builtin_msa_fsub_d(
            __builtin_msa_fmul_d(d1, v05),
            __builtin_msa_fmul_d(__builtin_msa_fadd_d(neu, d3), v025));
        dev = __builtin_msa_fexupr_d(__builtin_msa_fexdo_w(dev, dev));

        v2f64 td = __builtin_msa_fmul_d(__builtin_msa_fmul_d(va29_1m, dev), dev);
        e_diff = __builtin_msa_fadd_d(td, __builtin_msa_fmul_d(e_diff, va29));
        v2f64 tm = __builtin_msa_fmul_d(__builtin_msa_fmul_d(va31_1m, d1), d1);
        e_mid = __builtin_msa_fadd_d(tm, __builtin_msa_fmul_d(e_mid, va31));

        v4f32 ef = __builtin_msa_fexdo_w(e_diff, e_mid);
        e_diff = __builtin_msa_fexupr_d(ef);
        e_mid = __builtin_msa_fexupl_d(ef);
    }

    v4f32 df0 = __builtin_msa_fexdo_w(dm1, d0);
    msa_store_f32_lo(df0, delay0 - 1, delay1 - 1);
    msa_store_f32_hi(df0, delay0 + 0, delay1 + 0);
    v4f32 df1 = __builtin_msa_fexdo_w(d1, d2);
    msa_store_f32_lo(df1, delay0 + 1, delay1 + 1);
    msa_store_f32_hi(df1, delay0 + 2, delay1 + 2);
    msa_store_f32_lo(__builtin_msa_fexdo_w(d3, d3), delay0 + 3, delay1 + 3);
    v4f32 ef_out = __builtin_msa_fexdo_w(e_diff, e_mid);
    msa_store_f32_lo(ef_out, env0 - 2, env1 - 2);
    msa_store_f32_hi(ef_out, env0 + 0, env1 + 0);
}

void dsee_envelope_ms_pass3_msa(const float *src0, const float *src1,
                                float *dst0, float *dst1, int nframe,
                                float *delay0, float *delay1, float g27)
{
    const v2f64 v05 = {0.5, 0.5};
    const v2f64 v025 = {0.25, 0.25};
    const v4f32 vg27_f = {g27, g27, g27, g27};

    v2f64 dm1 = msa_load_f32_pair_d(delay0 - 1, delay1 - 1);
    v2f64 d0 = msa_load_f32_pair_d(delay0 + 0, delay1 + 0);
    v2f64 d1 = msa_load_f32_pair_d(delay0 + 1, delay1 + 1);
    v2f64 d2 = msa_load_f32_pair_d(delay0 + 2, delay1 + 2);
    v2f64 d3 = msa_load_f32_pair_d(delay0 + 3, delay1 + 3);

    for (int i = 0; i < nframe; ++i) {
        v2f64 neu = msa_load_f32_pair_d(src0 + i, src1 + i);
        d3 = d2;
        d2 = d1;
        d1 = d0;
        d0 = dm1;
        dm1 = neu;

        v2f64 h1 = __builtin_msa_fmul_d(d1, v05);
        v2f64 h3 = __builtin_msa_fmul_d(__builtin_msa_fadd_d(neu, d3), v025);
        v4f32 h13 = __builtin_msa_fexdo_w(h1, h3);
        h1 = __builtin_msa_fexupr_d(h13);
        h3 = __builtin_msa_fexupl_d(h13);

        v4f32 h3_lo = (v4f32)__builtin_msa_shf_w((v4i32)h13, 0xee);
        v4f32 side_f = __builtin_msa_fmul_w(__builtin_msa_fsub_w(h13, h3_lo), vg27_f);
        v2f64 vside = __builtin_msa_fexupr_d(side_f);

        v2f64 out_v = __builtin_msa_fadd_d(__builtin_msa_fadd_d(h1, h3), vside);
        msa_store_f32_lo(__builtin_msa_fexdo_w(out_v, out_v), dst0 + i, dst1 + i);
    }

    v4f32 df0 = __builtin_msa_fexdo_w(dm1, d0);
    msa_store_f32_lo(df0, delay0 - 1, delay1 - 1);
    msa_store_f32_hi(df0, delay0 + 0, delay1 + 0);
    v4f32 df1 = __builtin_msa_fexdo_w(d1, d2);
    msa_store_f32_lo(df1, delay0 + 1, delay1 + 1);
    msa_store_f32_hi(df1, delay0 + 2, delay1 + 2);
    msa_store_f32_lo(__builtin_msa_fexdo_w(d3, d3), delay0 + 3, delay1 + 3);
}

void dsee_heq_i32_to_f32_msa(const int32_t *heq, float *frame, int n_in, int n_out)
{
    const v2f64 vscale = {0x1p-31, 0x1p-31};
    int i = 0;

    for (; i + 4 <= n_in; i += 4) {
        v4i32 v = __builtin_msa_ld_w(heq + i, 0);
        v4i32 sgn = __builtin_msa_srai_w(v, 31);
        v2f64 d0 = __builtin_msa_fmul_d(
            __builtin_msa_ffint_s_d((v2i64)__builtin_msa_ilvr_w(sgn, v)), vscale);
        v2f64 d1 = __builtin_msa_fmul_d(
            __builtin_msa_ffint_s_d((v2i64)__builtin_msa_ilvl_w(sgn, v)), vscale);
        __builtin_msa_st_w((v4i32)__builtin_msa_fexdo_w(d0, d1), frame + i, 0);
    }
    for (; i < n_in; ++i)
        frame[i] = (float)((double)heq[i] * 0x1p-31);

    if (i < n_out) {
        const v4i32 vz = __builtin_msa_ldi_w(0);
        for (; i + 4 <= n_out; i += 4)
            __builtin_msa_st_w(vz, frame + i, 0);
        for (; i < n_out; ++i)
            frame[i] = 0.0f;
    }
}

void dsee_f32_to_q31_msa(const float *frame, int32_t *out_s32, int n_out)
{
    const v2f64 vscale = {2147483648.0, 2147483648.0};
    const v2f64 vhi = {2147483520.0, 2147483520.0};
    const v2f64 vlo = {-2147483648.0, -2147483648.0};
    int i = 0;

    for (; i + 4 <= n_out; i += 4) {
        v4f32 vf = (v4f32)__builtin_msa_ld_w(frame + i, 0);
        v2f64 d0 = __builtin_msa_fmul_d(__builtin_msa_fexupr_d(vf), vscale);
        v2f64 d1 = __builtin_msa_fmul_d(__builtin_msa_fexupl_d(vf), vscale);
        d0 = __builtin_msa_fmin_d(__builtin_msa_fmax_d(d0, vlo), vhi);
        d1 = __builtin_msa_fmin_d(__builtin_msa_fmax_d(d1, vlo), vhi);
        v2i64 q0 = __builtin_msa_ftrunc_s_d(d0);
        v2i64 q1 = __builtin_msa_ftrunc_s_d(d1);
        v4i32 q = __builtin_msa_pckev_w((v4i32)q1, (v4i32)q0);
        __builtin_msa_st_w(q, out_s32 + i, 0);
    }

    float hi;
    uint32_t hib = 0x3f7fffffu;
    __builtin_memcpy(&hi, &hib, 4);
    for (; i < n_out; ++i) {
        float v = frame[i];
        if (v >= hi)
            out_s32[i] = 2147483520;
        else if (v <= -1.0f)
            out_s32[i] = -2147483647 - 1;
        else
            out_s32[i] = (int32_t)((double)v * 2147483648.0);
    }
}

#else /* !__mips_msa: unreachable link stubs (guarded by dsee_msa_available() == 0). */

void dsee_biquad_cascade_stereo_msa(const float *cp, float gain, int n, int secs,
                                    const float *src_l, const float *src_r,
                                    float *dst_l, float *dst_r,
                                    float *st_l, float *st_r)
{
    (void)cp; (void)gain; (void)n; (void)secs;
    (void)src_l; (void)src_r; (void)dst_l; (void)dst_r; (void)st_l; (void)st_r;
}

void dsee_heq_msa(float *ring0, float *ring1, float *hist0, float *hist1,
                  int *lag, int *hidx, const int *delay, double gain,
                  const int32_t *in, int32_t *out, int nframe)
{
    (void)ring0; (void)ring1; (void)hist0; (void)hist1;
    (void)lag; (void)hidx; (void)delay; (void)gain;
    (void)in; (void)out; (void)nframe;
}

void dsee_envelope_ms_pass1_msa(const float *in0, const float *in1, int nframe,
                                float *delay0, float *delay1,
                                float *env0, float *env1,
                                double a29, double a31)
{
    (void)in0; (void)in1; (void)nframe;
    (void)delay0; (void)delay1; (void)env0; (void)env1;
    (void)a29; (void)a31;
}

void dsee_envelope_ms_pass3_msa(const float *src0, const float *src1,
                                float *dst0, float *dst1, int nframe,
                                float *delay0, float *delay1, float g27)
{
    (void)src0; (void)src1; (void)dst0; (void)dst1;
    (void)nframe; (void)delay0; (void)delay1; (void)g27;
}

void dsee_heq_i32_to_f32_msa(const int32_t *heq, float *frame, int n_in, int n_out)
{
    (void)heq; (void)frame; (void)n_in; (void)n_out;
}

void dsee_f32_to_q31_msa(const float *frame, int32_t *out_s32, int n_out)
{
    (void)frame; (void)out_s32; (void)n_out;
}

#endif /* __mips_msa */
