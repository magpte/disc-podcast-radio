#include "biquad_df1.h"
#include "dsee_math.h"

#include <math.h>
#include <string.h>


#define EXPORT

typedef struct {
    int m, u0, u1, pair;
} Item;

typedef struct {
    Item it[96];
    int n;
} Phase;

static Phase g_plan[17][17];
static int g_ready[17][17];

static void build_plan(int S, int N, Phase *ph)
{
    int p, u, m, a, b;
    for (p = 0; p < S; p++) {
        int us[256][4];
        int nu[256];
        memset(nu, 0, sizeof nu);
        for (u = -N; u <= N; u++) {
            int mm = p - S * u;
            if (mm < 0)
                mm = -mm;
            if (mm > S * N || mm >= 256)
                continue;
            if (nu[mm] < 4)
                us[mm][nu[mm]++] = u;
        }
        ph[p].n = 0;
        for (m = 0; m <= S * N; m++) {
            int n = nu[m];
            int tmp[4];
            if (n <= 0)
                continue;
            for (a = 0; a < n; a++)
                tmp[a] = us[m][a];
            for (a = 0; a < n; a++) {
                for (b = a + 1; b < n; b++) {
                    int aa = tmp[a] < 0 ? -tmp[a] : tmp[a];
                    int bb = tmp[b] < 0 ? -tmp[b] : tmp[b];
                    if (bb < aa || (bb == aa && tmp[b] < tmp[a])) {
                        int s = tmp[a];
                        tmp[a] = tmp[b];
                        tmp[b] = s;
                    }
                }
            }
            a = 0;
            while (a + 1 < n && ph[p].n < 96) {
                Item *it = &ph[p].it[ph[p].n++];
                it->m = m;
                it->u0 = tmp[a];
                it->u1 = tmp[a + 1];
                it->pair = 1;
                a += 2;
            }
            if (a < n && ph[p].n < 96) {
                Item *it = &ph[p].it[ph[p].n++];
                it->m = m;
                it->u0 = tmp[a];
                it->pair = 0;
            }
        }
    }
}

static const Phase *plan_for(int S, int N)
{
    /* OpenMP: two slots may enter here together — build must be serialized. */
    if (!g_ready[S][N]) {
        {
            if (!g_ready[S][N]) {
                build_plan(S, N, g_plan[S]);
                g_ready[S][N] = 1;
            }
        }
    }
    return g_plan[S];
}

static void up_low_s2(const float *h, int N, const float *x, float *y,
                      int accumulate, int niter)
{
    double h_even[17];
    double h_odd[16];
    int t, j;

    for (j = 0; j <= N; j++)
        h_even[j] = (double)h[2 * j];
    for (j = 0; j < N; j++)
        h_odd[j] = (double)h[2 * j + 1];

    for (t = 0; t < niter; t++) {
        int k = N + t;
        double xk = (double)x[k];
        double xp = (double)x[k + 1];
        float a0 = h[0] * x[k];
        float a1 = (float)((xk + xp) * h_odd[0]);
        for (j = 1; j < N; j++) {
            double xm = (double)x[k - j];
            double xp1 = (double)x[k + 1 + j];
            a0 = (float)((xm + xp) * h_even[j] + (double)a0);
            a1 = (float)((xm + xp1) * h_odd[j] + (double)a1);
            xp = xp1;
        }
        a0 = (float)(((double)x[k - N] + xp) * h_even[N] + (double)a0);
        {
            float s0 = 2.0f * a0;
            float s1 = 2.0f * a1;
            int i = t * 2;
            if (accumulate) {
                y[i] += s0;
                y[i + 1] += s1;
            } else {
                y[i] = s0;
                y[i + 1] = s1;
            }
        }
    }
}

static void up_low_s4(const float *h, int N, const float *x, float *y,
                      int accumulate, int niter)
{
    double h0[17], h1[16], h2[16], h3[16];
    int t, j;

    for (j = 0; j <= N; j++)
        h0[j] = (double)h[4 * j];
    for (j = 0; j < N; j++) {
        h1[j] = (double)h[4 * j + 1];
        h2[j] = (double)h[4 * j + 2];
        h3[j] = (double)h[4 * j + 3];
    }

    for (t = 0; t < niter; t++) {
        int k = N + t;
        double xk = (double)x[k];
        double xp = (double)x[k + 1];
        float a0 = h[0] * x[k];
        float a1 = (float)(h1[0] * xk + h3[0] * xp);
        float a2 = (float)((xk + xp) * h2[0]);
        float a3 = (float)(h1[0] * xp + h3[0] * xk);
        for (j = 1; j < N; j++) {
            double xm = (double)x[k - j];
            double xp1 = (double)x[k + 1 + j];
            a0 = (float)((xm + xp) * h0[j] + (double)a0);
            a1 = (float)(h1[j] * xm + h3[j] * xp1 + (double)a1);
            a2 = (float)((xm + xp1) * h2[j] + (double)a2);
            a3 = (float)(h1[j] * xp1 + h3[j] * xm + (double)a3);
            xp = xp1;
        }
        a0 = (float)(((double)x[k - N] + xp) * h0[N] + (double)a0);
        {
            float s0 = 4.0f * a0;
            float s1 = 4.0f * a1;
            float s2 = 4.0f * a2;
            float s3 = 4.0f * a3;
            int i = t * 4;
            if (accumulate) {
                y[i] += s0;
                y[i + 1] += s1;
                y[i + 2] += s2;
                y[i + 3] += s3;
            } else {
                y[i] = s0;
                y[i + 1] = s1;
                y[i + 2] = s2;
                y[i + 3] = s3;
            }
        }
    }
}

/*
 * up_low: Ext80 MAC ≡ double fold for binary32 audio/FIR (probed + golden).
 * Pair: RN((x0+x1)*h [+acc]); fuse: RN(h0*x0+h1*x1 [+acc]); lone: fmaf.
 */
static void up_low(const float *h, int N, int S, const float *x, float *y,
                   int accumulate, int niter)
{
    if (S == 2 && N >= 1 && N <= 16) {
        up_low_s2(h, N, x, y, accumulate, niter);
        return;
    }
    if (S == 4 && N >= 1 && N <= 16) {
        up_low_s4(h, N, x, y, accumulate, niter);
        return;
    }
    const Phase *ph = plan_for(S, N);
    float Sf = (float)S;
    int t, p, q;
    for (t = 0; t < niter; t++) {
        int k = N + t;
        for (p = 0; p < S; p++) {
            float acc = 0.f;
            int first = 1;
            q = 0;
            while (q < ph[p].n) {
                const Item *it = &ph[p].it[q];
                int step = 1;
                if (it->pair) {
                    double term = ((double)x[k + it->u0] + (double)x[k + it->u1]) *
                                  (double)h[it->m];
                    if (!first)
                        term += (double)acc;
                    acc = (float)term;
                    first = 0;
                } else if (q + 1 < ph[p].n && !ph[p].it[q + 1].pair) {
                    const Item *it2 = &ph[p].it[q + 1];
                    double term = (double)h[it->m] * (double)x[k + it->u0] +
                                  (double)h[it2->m] * (double)x[k + it2->u0];
                    if (!first)
                        term += (double)acc;
                    acc = (float)term;
                    first = 0;
                    step = 2;
                } else {
                    float hm = h[it->m];
                    float xv = x[k + it->u0];
                    if (first) {
                        acc = hm * xv;
                        first = 0;
                    } else {
                        acc = dsee_fmaf(hm, xv, acc);
                    }
                }
                q += step;
            }
            {
                int i = t * S + p;
                float scaled = Sf * acc;
                y[i] = accumulate ? (y[i] + scaled) : scaled;
            }
        }
    }
}

static void up_high_s8(const float *h, int N, const float *x, float *y,
                       int accumulate, int niter)
{
    int t, q;
    for (t = 0; t < niter; t++) {
        int k = N + t;
        float xa = x[k];
        double dxb = (double)x[k + 1];
        float a0 = h[0] * xa;
        float a1 = h[1] * xa;
        float a2 = h[2] * xa;
        float a3 = h[3] * xa;
        float a4 = h[4] * xa;
        float a5 = h[5] * xa;
        float a6 = h[6] * xa;
        float a7 = h[7] * xa;
        double h_edge = (double)h[8];
        {
            double h1 = (double)h[1], h7 = (double)h[7];
            double h2 = (double)h[2], h6 = (double)h[6];
            double h3 = (double)h[3], h5 = (double)h[5];
            double h4 = (double)h[4];
            a0 = (float)(h_edge * dxb + (double)a0);
            a1 = (float)(h7 * dxb + (double)a1);
            a7 = (float)(h1 * dxb + (double)a7);
            a2 = (float)(h6 * dxb + (double)a2);
            a6 = (float)(h2 * dxb + (double)a6);
            a3 = (float)(h5 * dxb + (double)a3);
            a5 = (float)(h3 * dxb + (double)a5);
            a4 = (float)(h4 * dxb + (double)a4);
        }
        for (q = 1; q < N; q++) {
            const float *hp = h + 8 * q;
            double daq = (double)x[k - q];
            double dbq = (double)x[k + 1 + q];
            double h0 = h_edge;
            double h1 = (double)hp[1], h7 = (double)hp[7];
            double h2 = (double)hp[2], h6 = (double)hp[6];
            double h3 = (double)hp[3], h5 = (double)hp[5];
            double h4 = (double)hp[4];
            h_edge = (double)hp[8];

            a0 = (float)(h0 * daq + (double)a0);
            a0 = (float)(h_edge * dbq + (double)a0);

            a1 = (float)(h1 * daq + (double)a1);
            a7 = (float)(h7 * daq + (double)a7);
            a1 = (float)(h7 * dbq + (double)a1);
            a7 = (float)(h1 * dbq + (double)a7);

            a2 = (float)(h2 * daq + (double)a2);
            a6 = (float)(h6 * daq + (double)a6);
            a2 = (float)(h6 * dbq + (double)a2);
            a6 = (float)(h2 * dbq + (double)a6);

            a3 = (float)(h3 * daq + (double)a3);
            a5 = (float)(h5 * daq + (double)a5);
            a3 = (float)(h5 * dbq + (double)a3);
            a5 = (float)(h3 * dbq + (double)a5);

            a4 = (float)(h4 * daq + (double)a4);
            a4 = (float)(h4 * dbq + (double)a4);
        }
        a0 = (float)(h_edge * (double)x[k - N] + (double)a0);
        {
            float *yp = y + t * 8;
            if (accumulate) {
                yp[0] += 8.0f * a0;
                yp[1] += 8.0f * a1;
                yp[2] += 8.0f * a2;
                yp[3] += 8.0f * a3;
                yp[4] += 8.0f * a4;
                yp[5] += 8.0f * a5;
                yp[6] += 8.0f * a6;
                yp[7] += 8.0f * a7;
            } else {
                yp[0] = 8.0f * a0;
                yp[1] = 8.0f * a1;
                yp[2] = 8.0f * a2;
                yp[3] = 8.0f * a3;
                yp[4] = 8.0f * a4;
                yp[5] = 8.0f * a5;
                yp[6] = 8.0f * a6;
                yp[7] = 8.0f * a7;
            }
        }
    }
}

static void up_high_s16(const float *h, int N, const float *x, float *y,
                        int accumulate, int niter)
{
    int t, q;
    for (t = 0; t < niter; t++) {
        int k = N + t;
        float xa = x[k];
        double dxb = (double)x[k + 1];
        float a0 = h[0] * xa, a1 = h[1] * xa, a2 = h[2] * xa, a3 = h[3] * xa;
        float a4 = h[4] * xa, a5 = h[5] * xa, a6 = h[6] * xa, a7 = h[7] * xa;
        float a8 = h[8] * xa, a9 = h[9] * xa, a10 = h[10] * xa, a11 = h[11] * xa;
        float a12 = h[12] * xa, a13 = h[13] * xa, a14 = h[14] * xa, a15 = h[15] * xa;
        double h_edge = (double)h[16];
        {
            double h1 = (double)h[1], h15 = (double)h[15];
            double h2 = (double)h[2], h14 = (double)h[14];
            double h3 = (double)h[3], h13 = (double)h[13];
            double h4 = (double)h[4], h12 = (double)h[12];
            double h5 = (double)h[5], h11 = (double)h[11];
            double h6 = (double)h[6], h10 = (double)h[10];
            double h7 = (double)h[7], h9 = (double)h[9];
            double h8 = (double)h[8];
            a0 = (float)(h_edge * dxb + (double)a0);
            a1 = (float)(h15 * dxb + (double)a1);
            a15 = (float)(h1 * dxb + (double)a15);
            a2 = (float)(h14 * dxb + (double)a2);
            a14 = (float)(h2 * dxb + (double)a14);
            a3 = (float)(h13 * dxb + (double)a3);
            a13 = (float)(h3 * dxb + (double)a13);
            a4 = (float)(h12 * dxb + (double)a4);
            a12 = (float)(h4 * dxb + (double)a12);
            a5 = (float)(h11 * dxb + (double)a5);
            a11 = (float)(h5 * dxb + (double)a11);
            a6 = (float)(h10 * dxb + (double)a6);
            a10 = (float)(h6 * dxb + (double)a10);
            a7 = (float)(h9 * dxb + (double)a7);
            a9 = (float)(h7 * dxb + (double)a9);
            a8 = (float)(h8 * dxb + (double)a8);
        }
        for (q = 1; q < N; q++) {
            const float *hp = h + 16 * q;
            double daq = (double)x[k - q];
            double dbq = (double)x[k + 1 + q];
            double h0 = h_edge;
            double hv, hw;
            h_edge = (double)hp[16];

            a0 = (float)(h0 * daq + (double)a0);
            a0 = (float)(h_edge * dbq + (double)a0);

            hv = (double)hp[1]; hw = (double)hp[15];
            a1 = (float)(hv * daq + (double)a1); a15 = (float)(hw * daq + (double)a15);
            a1 = (float)(hw * dbq + (double)a1); a15 = (float)(hv * dbq + (double)a15);

            hv = (double)hp[2]; hw = (double)hp[14];
            a2 = (float)(hv * daq + (double)a2); a14 = (float)(hw * daq + (double)a14);
            a2 = (float)(hw * dbq + (double)a2); a14 = (float)(hv * dbq + (double)a14);

            hv = (double)hp[3]; hw = (double)hp[13];
            a3 = (float)(hv * daq + (double)a3); a13 = (float)(hw * daq + (double)a13);
            a3 = (float)(hw * dbq + (double)a3); a13 = (float)(hv * dbq + (double)a13);

            hv = (double)hp[4]; hw = (double)hp[12];
            a4 = (float)(hv * daq + (double)a4); a12 = (float)(hw * daq + (double)a12);
            a4 = (float)(hw * dbq + (double)a4); a12 = (float)(hv * dbq + (double)a12);

            hv = (double)hp[5]; hw = (double)hp[11];
            a5 = (float)(hv * daq + (double)a5); a11 = (float)(hw * daq + (double)a11);
            a5 = (float)(hw * dbq + (double)a5); a11 = (float)(hv * dbq + (double)a11);

            hv = (double)hp[6]; hw = (double)hp[10];
            a6 = (float)(hv * daq + (double)a6); a10 = (float)(hw * daq + (double)a10);
            a6 = (float)(hw * dbq + (double)a6); a10 = (float)(hv * dbq + (double)a10);

            hv = (double)hp[7]; hw = (double)hp[9];
            a7 = (float)(hv * daq + (double)a7); a9 = (float)(hw * daq + (double)a9);
            a7 = (float)(hw * dbq + (double)a7); a9 = (float)(hv * dbq + (double)a9);

            hv = (double)hp[8];
            a8 = (float)(hv * daq + (double)a8);
            a8 = (float)(hv * dbq + (double)a8);
        }
        a0 = (float)(h_edge * (double)x[k - N] + (double)a0);
        {
            float *yp = y + t * 16;
            if (accumulate) {
                yp[0] += 16.0f * a0;  yp[1] += 16.0f * a1;
                yp[2] += 16.0f * a2;  yp[3] += 16.0f * a3;
                yp[4] += 16.0f * a4;  yp[5] += 16.0f * a5;
                yp[6] += 16.0f * a6;  yp[7] += 16.0f * a7;
                yp[8] += 16.0f * a8;  yp[9] += 16.0f * a9;
                yp[10] += 16.0f * a10; yp[11] += 16.0f * a11;
                yp[12] += 16.0f * a12; yp[13] += 16.0f * a13;
                yp[14] += 16.0f * a14; yp[15] += 16.0f * a15;
            } else {
                yp[0] = 16.0f * a0;  yp[1] = 16.0f * a1;
                yp[2] = 16.0f * a2;  yp[3] = 16.0f * a3;
                yp[4] = 16.0f * a4;  yp[5] = 16.0f * a5;
                yp[6] = 16.0f * a6;  yp[7] = 16.0f * a7;
                yp[8] = 16.0f * a8;  yp[9] = 16.0f * a9;
                yp[10] = 16.0f * a10; yp[11] = 16.0f * a11;
                yp[12] = 16.0f * a12; yp[13] = 16.0f * a13;
                yp[14] = 16.0f * a14; yp[15] = 16.0f * a15;
            }
        }
    }
}

/*
 * up_high math (bit-exact with soft Ext80 for normal-range audio/FIR):
 *   Each term is RN_f32(h*x) or RN_f32(h*x + acc).
 *   For binary32 h,x: h*x is exact in ≤48 significand bits, so
 *   Ext80 mul+to_f32 ≡ IEEE f32 mul, and Ext80 mul+add+to_f32 ≡ fmaf,
 *   except subnormal edge cases (not hit by DSEE PCM/coeff paths; gated by
 *   golden WAV). Final mix: accumulate∈{0,1}, S∈{8,16} power-of-two ⇒
 *   RN(acc_flag*y + S*acc) ≡ (accumulate ? y : 0) + (S * acc) in f32.
 */
static void up_high(const float *h, int N, int S, const float *x, float *y,
                    int accumulate, int niter)
{
    if (S == 8 && N >= 1) {
        up_high_s8(h, N, x, y, accumulate, niter);
        return;
    }
    if (S == 16 && N >= 1) {
        up_high_s16(h, N, x, y, accumulate, niter);
        return;
    }
    float Sf = (float)S;
    int t, r, q;
    for (t = 0; t < niter; t++) {
        int k = N + t;
        float acc[16];
        float xa = x[k];
        float xb = x[k + 1];
        for (r = 0; r < S; r++)
            acc[r] = h[r] * xa;
        for (r = S - 1; r >= 0; r--)
            acc[r] = dsee_fmaf(h[S - r], xb, acc[r]);
        for (q = 1; q < N; q++) {
            float aq = x[k - q];
            float bq = x[k + 1 + q];
            for (r = 0; r < S; r++)
                acc[r] = dsee_fmaf(h[S * q + r], aq, acc[r]);
            for (r = S - 1; r >= 0; r--)
                acc[r] = dsee_fmaf(h[S * q + S - r], bq, acc[r]);
        }
        acc[0] = dsee_fmaf(h[S * N], x[k - N], acc[0]);
        for (r = 0; r < S; r++) {
            int i = t * S + r;
            float scaled = Sf * acc[r];
            y[i] = accumulate ? (y[i] + scaled) : scaled;
        }
    }
}

EXPORT void dsee_upsample(const float *h, int N, int S, const float *x,
                          float *y, int accumulate, int niter)
{
    if (S != 2 && S != 4 && S != 8 && S != 16)
        return;
    if (niter <= 0)
        niter = (S <= 4) ? 128 : 32;
    if (S > 4)
        up_high(h, N, S, x, y, accumulate, niter);
    else
        up_low(h, N, S, x, y, accumulate, niter);
}

EXPORT void dsee_biquad(const float *coef, float gain, float *buf,
                        const float *src, float *st, int n)
{
    double ec0, ec1, ec2, ec3;
    dsee_biquad_apply_gain(buf, src, gain, n);
    /* coef[] are f32; from_f32 ≡ from_f64((double)coef). */
    ec0 = (double)coef[0];
    ec1 = (double)coef[1];
    ec2 = (double)coef[2];
    ec3 = (double)coef[3];
    dsee_biquad_df1_section(buf, n, ec0, ec1, ec2, ec3, &st[0], &st[1]);
}

EXPORT void dsee_fir21(const float *c, int stride, const float *in, float *out)
{
    int n, k, t;
    if (stride <= 0)
        stride = 1;
    n = 128 / stride;
    for (k = 0; k < n; k++) {
        int r = k * stride + 10;
        float acc = c[0] * in[r];
        for (t = 1; t < 11; t++) {
            double term = ((double)in[r - t] + (double)in[r + t]) * (double)c[t] +
                          (double)acc;
            acc = (float)term;
        }
        out[k] = acc;
    }
}
