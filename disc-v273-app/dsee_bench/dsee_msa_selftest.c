#include "dsee_msa.h"
#include "fbdev_msa.h"

#include <stddef.h>
#include <stdint.h>

/* Standalone -nostdlib -mnan=2008 harness for qemu-mipsel-static -cpu P5600. */

static float st_bq_cp[24] __attribute__((aligned(16)));
static float st_bq_sl[128] __attribute__((aligned(16)));
static float st_bq_sr[128] __attribute__((aligned(16)));
static float st_bq_ml[128] __attribute__((aligned(16)));
static float st_bq_mr[128] __attribute__((aligned(16)));
static float st_bq_in_l[128] __attribute__((aligned(16)));
static float st_bq_in_r[128] __attribute__((aligned(16)));

static float st_r0_s[1589 * 2] __attribute__((aligned(16)));
static float st_r1_s[1589 * 2] __attribute__((aligned(16)));
static float st_r0_m[1589 * 2] __attribute__((aligned(16)));
static float st_r1_m[1589 * 2] __attribute__((aligned(16)));
static float st_h0_s[42] __attribute__((aligned(16)));
static float st_h1_s[42] __attribute__((aligned(16)));
static float st_h0_m[42] __attribute__((aligned(16)));
static float st_h1_m[42] __attribute__((aligned(16)));
static int32_t st_heq_in[256 * 2] __attribute__((aligned(16)));
static int32_t st_heq_out_s[256 * 2] __attribute__((aligned(16)));
static int32_t st_heq_out_m[256 * 2] __attribute__((aligned(16)));

static uint32_t st_fb_src[360 * 360] __attribute__((aligned(64)));
static uint32_t st_fb_dst[360 * 360] __attribute__((aligned(64)));

static float st_env_in0[128] __attribute__((aligned(16)));
static float st_env_in1[128] __attribute__((aligned(16)));
static float st_env_out0_s[128] __attribute__((aligned(16)));
static float st_env_out1_s[128] __attribute__((aligned(16)));
static float st_env_out0_m[128] __attribute__((aligned(16)));
static float st_env_out1_m[128] __attribute__((aligned(16)));
static float st_env_st_s[32] __attribute__((aligned(16)));
static float st_env_st_m[32] __attribute__((aligned(16)));

static int32_t st_cvt_i32[260] __attribute__((aligned(16)));
static float st_cvt_f_s[260] __attribute__((aligned(16)));
static float st_cvt_f_m[260] __attribute__((aligned(16)));
static int32_t st_q31_s[140] __attribute__((aligned(16)));
static int32_t st_q31_m[140] __attribute__((aligned(16)));

static inline int st_f32_eq(float a, float b)
{
    if (a != a && b != b)
        return 1;
    if (a != a || b != b)
        return 0;
    union { float f; uint32_t u; } ca, cb;
    ca.f = a;
    cb.f = b;
    if (a == 0.0f && b == 0.0f)
        return 1;
    return ca.u == cb.u;
}

static inline float st_next_f(uint32_t *rng, float scale)
{
    *rng = (*rng) * 1664525u + 1013904223u;
    return ((float)(int32_t)(*rng)) * (scale / 2147483648.0f);
}

static void st_scalar_bq_cascade(const float *cp, float gain, int n, int secs,
                                 const float *src, float *dst, float *st)
{
    for (int i = 0; i < n; ++i)
        dst[i] = (float)((double)src[i] * (double)gain);
    for (int s = 0; s < secs; ++s) {
        double ec0 = (double)cp[4 * s + 0];
        double ec1 = (double)cp[4 * s + 1];
        double ec2 = (double)cp[4 * s + 2];
        double ec3 = (double)cp[4 * s + 3];
        float x1 = st[2 * s];
        float x2 = st[2 * s + 1];
        for (int i = 0; i < n; ++i) {
            float wf = (float)((double)dst[i] - ec2 * (double)x1 - ec3 * (double)x2);
            if ((double)wf > -1.0e-40 && (double)wf < 1.0e-40)
                wf = 0.0f;
            dst[i] = (float)(ec0 * (double)x1 + (double)wf + ec1 * (double)x2);
            x2 = x1;
            x1 = wf;
        }
        st[2 * s] = x1;
        st[2 * s + 1] = x2;
    }
}

static int st_test_biquad_case(uint32_t *rng, int secs, int n, int in_place, int base_err)
{
    for (int s = 0; s < secs; ++s) {
        st_bq_cp[4 * s + 0] = -1.2f + 0.08f * (float)s;
        st_bq_cp[4 * s + 1] = 0.5f - 0.04f * (float)s;
        st_bq_cp[4 * s + 2] = -0.7f + 0.06f * (float)s;
        st_bq_cp[4 * s + 3] = 0.25f + 0.015f * (float)s;
    }
    for (int i = 0; i < n; ++i) {
        float vl = st_next_f(rng, 0.5f);
        float vr = st_next_f(rng, 0.5f);
        if (n >= 112 && i >= 96 && i < 112) {
            vl = (i & 1) ? 1.0e-42f : -1.0e-41f;
            vr = 0.0f;
        }
        st_bq_in_l[i] = vl;
        st_bq_in_r[i] = vr;
        st_bq_sl[i] = st_bq_ml[i] = vl;
        st_bq_sr[i] = st_bq_mr[i] = vr;
    }
    float st_sl[12], st_sr[12], st_ml[12], st_mr[12];
    for (int i = 0; i < 12; ++i)
        st_sl[i] = st_sr[i] = st_ml[i] = st_mr[i] = 0.0f;

    const float *in_l = in_place ? st_bq_ml : st_bq_in_l;
    const float *in_r = in_place ? st_bq_mr : st_bq_in_r;
    st_scalar_bq_cascade(st_bq_cp, 0.75f, n, secs, st_bq_in_l, st_bq_sl, st_sl);
    st_scalar_bq_cascade(st_bq_cp, 0.75f, n, secs, st_bq_in_r, st_bq_sr, st_sr);
    dsee_biquad_cascade_stereo_msa(st_bq_cp, 0.75f, n, secs,
                                   in_l, in_r, st_bq_ml, st_bq_mr,
                                   st_ml, st_mr);
    for (int i = 0; i < n; ++i) {
        if (!st_f32_eq(st_bq_ml[i], st_bq_sl[i]) || !st_f32_eq(st_bq_mr[i], st_bq_sr[i]))
            return base_err;
    }
    for (int i = 0; i < secs * 2; ++i) {
        if (!st_f32_eq(st_ml[i], st_sl[i]) || !st_f32_eq(st_mr[i], st_sr[i]))
            return base_err + 1;
    }
    if (!in_place) {
        for (int i = 0; i < n; ++i) {
            if (!st_f32_eq(st_bq_in_l[i], st_bq_in_l[i]))
                return base_err + 2;
        }
    }
    return 0;
}

static float st_heq_flush(double x)
{
    float v = (float)x;
    const float eps = 0x1p-10f;
    if ((double)v > -(double)eps && (double)v < (double)eps)
        return 0.0f;
    return v;
}

static void st_heq_w(float *r, int idx, float v)
{
    int m = idx >= 1589 ? idx - 1589 : idx + 1589;
    r[idx] = v;
    r[m] = v;
}

static int32_t st_heq_ch(float *r, float *h, int lag, int hidx,
                         int s0, int s1, int s2, int s3, int s4, int s5,
                         int dry, int32_t smp, double gain)
{
    const double K0 = 0.6484, K1 = 0.6016, K2 = 0.5391;
    double xs = (double)smp;
    float x32 = (float)xs;
    h[hidx] = x32;
    h[hidx + 21] = x32;
    double v68 = r[s0];
    float v20 = st_heq_flush(xs - v68 * K0);
    st_heq_w(r, lag, v20);
    float v57 = (float)(v68 + (double)v20 * K0);
    v68 = r[s1];
    float v24 = st_heq_flush((double)v57 - v68 * K1);
    st_heq_w(r, s0, v24);
    float v59 = (float)(v68 + (double)v24 * K1);
    v68 = r[s2];
    float v27 = st_heq_flush((double)v59 - v68 * K2);
    st_heq_w(r, s1, v27);
    float v42 = (float)(v68 + (double)v27 * K2);
    v68 = r[s3];
    float v30 = st_heq_flush(v68 * K0 + xs);
    st_heq_w(r, s2, v30);
    float v62 = (float)(v68 - (double)v30 * K0);
    v68 = r[s4];
    float v33 = st_heq_flush(v68 * K1 + (double)v62);
    st_heq_w(r, s3, v33);
    float v64 = (float)(v68 - (double)v33 * K1);
    v68 = r[s5];
    float v35 = st_heq_flush(v68 * K2 + (double)v64);
    st_heq_w(r, s4, v35);
    float v66 = (float)(v68 - (double)v35 * K2);
    float mixed = (float)(((double)v66 + (double)v42) * gain + (double)h[dry]);
    double d = mixed;
    if (d > 2147483647.0)
        return 2147483647;
    if (d < -2147483648.0)
        return (int32_t)(-2147483647 - 1);
    return (int32_t)d;
}

static void st_scalar_heq(float *r0, float *r1, float *h0, float *h1,
                          int *lag, int *hidx, const int *delay, double gain,
                          const int32_t *in, int32_t *out, int nframe)
{
    for (int n = 0; n < nframe; ++n) {
        int s0 = *lag + delay[0];
        int s1 = s0 + delay[1];
        int s2 = s1 + delay[2];
        int s3 = s2 + delay[3];
        int s4 = s3 + delay[4];
        int s5 = s4 + delay[5];
        int dry = *hidx + delay[6];
        out[n * 2 + 0] = st_heq_ch(r0, h0, *lag, *hidx, s0, s1, s2, s3, s4, s5, dry, in[n * 2 + 0], gain);
        out[n * 2 + 1] = st_heq_ch(r1, h1, *lag, *hidx, s0, s1, s2, s3, s4, s5, dry, in[n * 2 + 1], gain);
        *lag = (*lag <= 0) ? 1588 : (*lag - 1);
        *hidx = (*hidx <= 0) ? 20 : (*hidx - 1);
    }
}

static int st_test_heq_case(uint32_t *rng, const int delay[7], int lag0, int hidx0,
                            double gain, int nframe, int base_err)
{
    for (int i = 0; i < 1589 * 2; ++i)
        st_r0_s[i] = st_r1_s[i] = st_r0_m[i] = st_r1_m[i] = 0.0f;
    for (int i = 0; i < 42; ++i)
        st_h0_s[i] = st_h1_s[i] = st_h0_m[i] = st_h1_m[i] = 0.0f;
    for (int i = 0; i < nframe * 2; ++i) {
        *rng = (*rng) * 1664525u + 1013904223u;
        st_heq_in[i] = (int32_t)(*rng);
    }
    st_heq_in[0] = 2147483647;
    st_heq_in[1] = -2147483647 - 1;
    st_heq_in[2] = 0;
    st_heq_in[3] = 1;
    st_heq_in[4] = -1;
    st_heq_in[5] = 2147483647;
    st_heq_in[6] = -2147483647 - 1;
    st_heq_in[7] = 1;

    int lag_s = lag0, hidx_s = hidx0, lag_m = lag0, hidx_m = hidx0;
    st_scalar_heq(st_r0_s, st_r1_s, st_h0_s, st_h1_s, &lag_s, &hidx_s, delay, gain, st_heq_in, st_heq_out_s, nframe);
    dsee_heq_msa(st_r0_m, st_r1_m, st_h0_m, st_h1_m, &lag_m, &hidx_m, delay, gain, st_heq_in, st_heq_out_m, nframe);
    if (lag_s != lag_m || hidx_s != hidx_m)
        return base_err;
    for (int i = 0; i < nframe * 2; ++i) {
        if (st_heq_out_s[i] != st_heq_out_m[i])
            return base_err + 1;
    }
    for (int i = 0; i < 1589 * 2; ++i) {
        if (!st_f32_eq(st_r0_s[i], st_r0_m[i]) || !st_f32_eq(st_r1_s[i], st_r1_m[i]))
            return base_err + 2;
    }
    for (int i = 0; i < 42; ++i) {
        if (!st_f32_eq(st_h0_s[i], st_h0_m[i]) || !st_f32_eq(st_h1_s[i], st_h1_m[i]))
            return base_err + 3;
    }
    return 0;
}

int main(void)
{
    uint32_t rng = 0x13572468u;
    int rc;

    /* 1. Stereo v2f64 biquad cascade: secs 1,2,3,4,5; n 1,2,3,128; in-place & out-of-place. */
    static const int k_secs[] = {1, 2, 3, 4, 5};
    static const int k_ns[] = {1, 2, 3, 128};
    for (int si = 0; si < 5; ++si) {
        for (int ni = 0; ni < 4; ++ni) {
            rc = st_test_biquad_case(&rng, k_secs[si], k_ns[ni], 1, 10);
            if (rc != 0)
                return rc;
            rc = st_test_biquad_case(&rng, k_secs[si], k_ns[ni], 0, 14);
            if (rc != 0)
                return rc;
        }
    }
    /* NaN preservation & subnormal flush for secs=1 and secs=4. */
    for (int s_case = 0; s_case < 2; ++s_case) {
        int secs = (s_case == 0) ? 1 : 4;
        float st_ml[8], st_mr[8];
        for (int i = 0; i < 8; ++i)
            st_ml[i] = st_mr[i] = 0.0f;
        for (int s = 0; s < secs; ++s) {
            st_bq_cp[4 * s + 0] = -1.2f;
            st_bq_cp[4 * s + 1] = 0.5f;
            st_bq_cp[4 * s + 2] = -0.7f;
            st_bq_cp[4 * s + 3] = 0.25f;
        }
        st_bq_ml[0] = __builtin_nanf("");
        st_bq_mr[0] = -1.0e-41f;
        dsee_biquad_cascade_stereo_msa(st_bq_cp, 1.0f, 1, secs,
                                       st_bq_ml, st_bq_mr, st_bq_ml, st_bq_mr,
                                       st_ml, st_mr);
        if (st_bq_ml[0] == st_bq_ml[0] || st_bq_mr[0] != 0.0f)
            return 18 + s_case;
    }

    /* 2. Stereo v2f64 HEQ: 44.1k & 192k delays, wrap-around lag/hidx, full-scale clip + exact ring/hist. */
    static const int delay_44k[7] = {89, 53, 41, 83, 61, 37, 5};
    static const int delay_192k[7] = {389, 241, 173, 353, 269, 163, 20};
    rc = st_test_heq_case(&rng, delay_44k, 0, 0, 0.0001, 256, 20);
    if (rc != 0)
        return rc;
    rc = st_test_heq_case(&rng, delay_44k, 5, 2, 0.25, 256, 24);
    if (rc != 0)
        return rc;
    rc = st_test_heq_case(&rng, delay_192k, 3, 1, 0.0001, 256, 28);
    if (rc != 0)
        return rc;
    /* Aliasing fallback test (d0 == 0 forces sequential fallback while staying in-bounds). */
    static const int delay_alias[7] = {0, 100, 100, 100, 100, 100, 4};
    rc = st_test_heq_case(&rng, delay_alias, 0, 0, 0.0001, 64, 32);
    if (rc != 0)
        return rc;

    /* 3. Stage 2A envelope_ms pass1 & pass3 (out-of-place and in-place). */
    for (int i = 0; i < 128; ++i) {
        st_env_in0[i] = st_next_f(&rng, 0.75f);
        st_env_in1[i] = st_next_f(&rng, 0.75f);
        st_env_out0_s[i] = st_env_out0_m[i] = st_env_in0[i];
        st_env_out1_s[i] = st_env_out1_m[i] = st_env_in1[i];
    }
    for (int i = 0; i < 32; ++i)
        st_env_st_s[i] = st_env_st_m[i] = st_next_f(&rng, 0.25f);
    double a29 = (double)0.995f, a29_1m = 1.0 - a29;
    double a31 = (double)0.985f, a31_1m = 1.0 - a31;
    for (int ch = 0; ch < 2; ++ch) {
        const float *in = (ch == 0) ? st_env_in0 : st_env_in1;
        float *env = st_env_st_s + 3 + ch;
        float *delay = st_env_st_s + 8 + ch * 5;
        float dm1 = delay[-1], d0 = delay[0], d1 = delay[1], d2 = delay[2], d3 = delay[3];
        float e_diff = env[-2], e_mid = env[0];
        for (int i = 0; i < 128; ++i) {
            float neu = in[i];
            d3 = d2; d2 = d1; d1 = d0; d0 = dm1; dm1 = neu;
            float dev = (float)((double)d1 * 0.5 - ((double)neu + (double)d3) * 0.25);
            e_diff = (float)(a29_1m * (double)dev * (double)dev + (double)e_diff * a29);
            e_mid = (float)(a31_1m * (double)d1 * (double)d1 + (double)e_mid * a31);
        }
        delay[-1] = dm1; delay[0] = d0; delay[1] = d1; delay[2] = d2; delay[3] = d3;
        env[-2] = e_diff; env[0] = e_mid;
    }
    dsee_envelope_ms_pass1_msa(st_env_in0, st_env_in1, 128,
                               st_env_st_m + 8, st_env_st_m + 13,
                               st_env_st_m + 3, st_env_st_m + 4, a29, a31);
    for (int i = 0; i < 32; ++i) {
        if (!st_f32_eq(st_env_st_s[i], st_env_st_m[i]))
            return 34;
    }
    float g27 = 1.375f;
    for (int p3_mode = 0; p3_mode < 2; ++p3_mode) {
        for (int i = 0; i < 32; ++i)
            st_env_st_s[i] = st_env_st_m[i] = st_next_f(&rng, 0.25f);
        for (int i = 0; i < 128; ++i) {
            st_env_out0_s[i] = st_env_out0_m[i] = st_env_in0[i];
            st_env_out1_s[i] = st_env_out1_m[i] = st_env_in1[i];
        }
        const float *src0_s = (p3_mode == 0) ? st_env_in0 : st_env_out0_s;
        const float *src1_s = (p3_mode == 0) ? st_env_in1 : st_env_out1_s;
        const float *src0_m = (p3_mode == 0) ? st_env_in0 : st_env_out0_m;
        const float *src1_m = (p3_mode == 0) ? st_env_in1 : st_env_out1_m;
        for (int ch = 0; ch < 2; ++ch) {
            const float *src = (ch == 0) ? src0_s : src1_s;
            float *dst = (ch == 0) ? st_env_out0_s : st_env_out1_s;
            float *delay = st_env_st_s + 18 + ch * 5;
            float dm1 = delay[-1], d0 = delay[0], d1 = delay[1], d2 = delay[2], d3 = delay[3];
            for (int i = 0; i < 128; ++i) {
                float neu = src[i];
                d3 = d2; d2 = d1; d1 = d0; d0 = dm1; dm1 = neu;
                float h1 = d1 * 0.5f;
                float h3 = (float)(((double)neu + (double)d3) * 0.25);
                float side = (h1 - h3) * g27;
                dst[i] = (float)((double)h1 + (double)h3 + (double)side);
            }
            delay[-1] = dm1; delay[0] = d0; delay[1] = d1; delay[2] = d2; delay[3] = d3;
        }
        dsee_envelope_ms_pass3_msa(src0_m, src1_m, st_env_out0_m, st_env_out1_m,
                                   128, st_env_st_m + 18, st_env_st_m + 23, g27);
        for (int i = 0; i < 128; ++i) {
            if (!st_f32_eq(st_env_out0_s[i], st_env_out0_m[i]) ||
                !st_f32_eq(st_env_out1_s[i], st_env_out1_m[i]))
                return 35 + p3_mode;
        }
        for (int i = 0; i < 32; ++i) {
            if (!st_f32_eq(st_env_st_s[i], st_env_st_m[i]))
                return 37;
        }
    }

    /* 4. Stage 2A PCM conversions: heq_i32_to_f32 and f32_to_q31 (incl. tail + extremes). */
    for (int i = 0; i < 131; ++i) {
        rng = rng * 1664525u + 1013904223u;
        st_cvt_i32[i] = (int32_t)rng;
    }
    st_cvt_i32[0] = 2147483647;
    st_cvt_i32[1] = -2147483647 - 1;
    st_cvt_i32[2] = 0;
    st_cvt_i32[3] = 1;
    st_cvt_i32[4] = -1;
    for (int i = 0; i < 260; ++i)
        st_cvt_f_s[i] = st_cvt_f_m[i] = 123.0f;
    for (int i = 0; i < 131; ++i)
        st_cvt_f_s[i] = (float)((double)st_cvt_i32[i] * 0x1p-31);
    for (int i = 131; i < 260; ++i)
        st_cvt_f_s[i] = 0.0f;
    dsee_heq_i32_to_f32_msa(st_cvt_i32, st_cvt_f_m, 131, 260);
    for (int i = 0; i < 260; ++i) {
        if (!st_f32_eq(st_cvt_f_s[i], st_cvt_f_m[i]))
            return 38;
    }

    for (int i = 0; i < 131; ++i)
        st_cvt_f_m[i] = st_next_f(&rng, 1.25f);
    {
        union { uint32_t u; float f; } hi_u;
        hi_u.u = 0x3f7fffffu;
        st_cvt_f_m[0] = hi_u.f;
        st_cvt_f_m[1] = 1.0f;
        st_cvt_f_m[2] = 1.5f;
        st_cvt_f_m[3] = -1.0f;
        st_cvt_f_m[4] = -1.5f;
        st_cvt_f_m[5] = -0.0f;
        st_cvt_f_m[6] = __builtin_inff();
        st_cvt_f_m[7] = -__builtin_inff();
        for (int i = 0; i < 131; ++i) {
            float v = st_cvt_f_m[i];
            if (v >= hi_u.f)
                st_q31_s[i] = 2147483520;
            else if (v <= -1.0f)
                st_q31_s[i] = -2147483647 - 1;
            else
                st_q31_s[i] = (int32_t)((double)v * 2147483648.0);
        }
    }
    dsee_f32_to_q31_msa(st_cvt_f_m, st_q31_m, 131);
    for (int i = 0; i < 131; ++i) {
        if (st_q31_s[i] != st_q31_m[i])
            return 39;
    }

    /* 5. Stage 3 fbdev_msa copy + rot180 (partial 37 rows AND full 360x360 frame). */
    for (size_t i = 0; i < 360U * 360U; ++i)
        st_fb_src[i] = (uint32_t)(i * 2654435761u + 0x12345678u);
    size_t part = 37U * 360U;
    fbdev_msa_copy_bytes(st_fb_dst, st_fb_src, part * 4U);
    for (size_t i = 0; i < part; ++i) {
        if (st_fb_dst[i] != st_fb_src[i])
            return 40;
    }
    fbdev_msa_rot180_pixels(st_fb_dst, st_fb_src, part);
    for (size_t i = 0; i < part; ++i) {
        if (st_fb_dst[part - 1U - i] != st_fb_src[i])
            return 41;
    }
    fbdev_msa_rot180_pixels(st_fb_dst, st_fb_src, 360U * 360U);
    for (size_t i = 0; i < 360U * 360U; ++i) {
        if (st_fb_dst[360U * 360U - 1U - i] != st_fb_src[i])
            return 42;
    }

    return 0;
}

__asm__(".text\n.set noreorder\n.globl _start\n_start:\naddiu $sp,$sp,-32\njal main\nnop\nmove $a0,$v0\nli $v0,4001\nsyscall\n");
