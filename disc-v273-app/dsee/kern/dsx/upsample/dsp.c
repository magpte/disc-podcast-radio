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
    if (!g_ready[S][N]) {
        build_plan(S, N, g_plan[S]);
        g_ready[S][N] = 1;
    }
    return g_plan[S];
}

static void up_low_s2(const float *h, int N, const float *x, float *y,
                      int accumulate, int niter)
{
    double h_even[17];
    double h_odd[16];
    double xd_buf[164];
    int n_tot = niter + 2 * N;
    int t = 0, j;

    for (j = 0; j <= N; j++)
        h_even[j] = (double)h[2 * j];
    for (j = 0; j < N; j++)
        h_odd[j] = (double)h[2 * j + 1];

    if (n_tot <= 164) {
        for (j = 0; j < n_tot; j++)
            xd_buf[j] = (double)x[j];

        for (; t + 4 <= niter; t += 4) {
            int k = N + t;
            double xk0 = xd_buf[k + 0], xk1 = xd_buf[k + 1];
            double xk2 = xd_buf[k + 2], xk3 = xd_buf[k + 3];
            double xp0 = xd_buf[k + 1], xp1 = xd_buf[k + 2];
            double xp2 = xd_buf[k + 3], xp3 = xd_buf[k + 4];
            float a0_0 = h[0] * x[k + 0];
            float a0_1 = h[0] * x[k + 1];
            float a0_2 = h[0] * x[k + 2];
            float a0_3 = h[0] * x[k + 3];
            double ho0 = h_odd[0];
            float a1_0 = (float)((xk0 + xp0) * ho0);
            float a1_1 = (float)((xk1 + xp1) * ho0);
            float a1_2 = (float)((xk2 + xp2) * ho0);
            float a1_3 = (float)((xk3 + xp3) * ho0);

            for (j = 1; j < N; j++) {
                double he = h_even[j];
                double ho = h_odd[j];
                double xm0 = xd_buf[k + 0 - j], xm1 = xd_buf[k + 1 - j];
                double xm2 = xd_buf[k + 2 - j], xm3 = xd_buf[k + 3 - j];
                double xn0 = xd_buf[k + 1 + j], xn1 = xd_buf[k + 2 + j];
                double xn2 = xd_buf[k + 3 + j], xn3 = xd_buf[k + 4 + j];
                a0_0 = (float)((xm0 + xp0) * he + (double)a0_0);
                a0_1 = (float)((xm1 + xp1) * he + (double)a0_1);
                a0_2 = (float)((xm2 + xp2) * he + (double)a0_2);
                a0_3 = (float)((xm3 + xp3) * he + (double)a0_3);
                a1_0 = (float)((xm0 + xn0) * ho + (double)a1_0);
                a1_1 = (float)((xm1 + xn1) * ho + (double)a1_1);
                a1_2 = (float)((xm2 + xn2) * ho + (double)a1_2);
                a1_3 = (float)((xm3 + xn3) * ho + (double)a1_3);
                xp0 = xn0; xp1 = xn1; xp2 = xn2; xp3 = xn3;
            }
            {
                double heN = h_even[N];
                a0_0 = (float)((xd_buf[k + 0 - N] + xp0) * heN + (double)a0_0);
                a0_1 = (float)((xd_buf[k + 1 - N] + xp1) * heN + (double)a0_1);
                a0_2 = (float)((xd_buf[k + 2 - N] + xp2) * heN + (double)a0_2);
                a0_3 = (float)((xd_buf[k + 3 - N] + xp3) * heN + (double)a0_3);
            }
            float *yp = y + t * 2;
            if (accumulate) {
                yp[0] += 2.0f * a0_0; yp[1] += 2.0f * a1_0;
                yp[2] += 2.0f * a0_1; yp[3] += 2.0f * a1_1;
                yp[4] += 2.0f * a0_2; yp[5] += 2.0f * a1_2;
                yp[6] += 2.0f * a0_3; yp[7] += 2.0f * a1_3;
            } else {
                yp[0] = 2.0f * a0_0; yp[1] = 2.0f * a1_0;
                yp[2] = 2.0f * a0_1; yp[3] = 2.0f * a1_1;
                yp[4] = 2.0f * a0_2; yp[5] = 2.0f * a1_2;
                yp[6] = 2.0f * a0_3; yp[7] = 2.0f * a1_3;
            }
        }
        for (; t < niter; t++) {
            int k = N + t;
            double xk = xd_buf[k];
            double xp = xd_buf[k + 1];
            float a0 = h[0] * x[k];
            float a1 = (float)((xk + xp) * h_odd[0]);
            for (j = 1; j < N; j++) {
                double xm = xd_buf[k - j];
                double xp1 = xd_buf[k + 1 + j];
                a0 = (float)((xm + xp) * h_even[j] + (double)a0);
                a1 = (float)((xm + xp1) * h_odd[j] + (double)a1);
                xp = xp1;
            }
            a0 = (float)((xd_buf[k - N] + xp) * h_even[N] + (double)a0);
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
        return;
    }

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

static void up_low_s4(const float *h, int N, const float *x, float *y,
                      int accumulate, int niter)
{
    double h0[17], h1[16], h2[16], h3[16];
    double xd_buf[164];
    int n_tot = niter + 2 * N;
    int t = 0, j;

    for (j = 0; j <= N; j++)
        h0[j] = (double)h[4 * j];
    for (j = 0; j < N; j++) {
        h1[j] = (double)h[4 * j + 1];
        h2[j] = (double)h[4 * j + 2];
        h3[j] = (double)h[4 * j + 3];
    }

    if (n_tot <= 164) {
        for (j = 0; j < n_tot; j++)
            xd_buf[j] = (double)x[j];

        for (; t + 2 <= niter; t += 2) {
            int k = N + t;
            double xk0 = xd_buf[k + 0], xk1 = xd_buf[k + 1];
            double xp0 = xd_buf[k + 1], xp1 = xd_buf[k + 2];
            double c1 = h1[0], c2 = h2[0], c3 = h3[0];
            float a0_0 = h[0] * x[k + 0];
            float a0_1 = h[0] * x[k + 1];
            float a1_0 = (float)(c1 * xk0 + c3 * xp0);
            float a1_1 = (float)(c1 * xk1 + c3 * xp1);
            float a2_0 = (float)((xk0 + xp0) * c2);
            float a2_1 = (float)((xk1 + xp1) * c2);
            float a3_0 = (float)(c1 * xp0 + c3 * xk0);
            float a3_1 = (float)(c1 * xp1 + c3 * xk1);

            for (j = 1; j < N; j++) {
                double d0 = h0[j], d1 = h1[j], d2 = h2[j], d3 = h3[j];
                double xm0 = xd_buf[k + 0 - j], xm1 = xd_buf[k + 1 - j];
                double xn0 = xd_buf[k + 1 + j], xn1 = xd_buf[k + 2 + j];
                a0_0 = (float)((xm0 + xp0) * d0 + (double)a0_0);
                a0_1 = (float)((xm1 + xp1) * d0 + (double)a0_1);
                a1_0 = (float)(d1 * xm0 + d3 * xn0 + (double)a1_0);
                a1_1 = (float)(d1 * xm1 + d3 * xn1 + (double)a1_1);
                a2_0 = (float)((xm0 + xn0) * d2 + (double)a2_0);
                a2_1 = (float)((xm1 + xn1) * d2 + (double)a2_1);
                a3_0 = (float)(d1 * xn0 + d3 * xm0 + (double)a3_0);
                a3_1 = (float)(d1 * xn1 + d3 * xm1 + (double)a3_1);
                xp0 = xn0;
                xp1 = xn1;
            }
            {
                double d0N = h0[N];
                a0_0 = (float)((xd_buf[k + 0 - N] + xp0) * d0N + (double)a0_0);
                a0_1 = (float)((xd_buf[k + 1 - N] + xp1) * d0N + (double)a0_1);
            }
            float *yp = y + t * 4;
            if (accumulate) {
                yp[0] += 4.0f * a0_0; yp[1] += 4.0f * a1_0;
                yp[2] += 4.0f * a2_0; yp[3] += 4.0f * a3_0;
                yp[4] += 4.0f * a0_1; yp[5] += 4.0f * a1_1;
                yp[6] += 4.0f * a2_1; yp[7] += 4.0f * a3_1;
            } else {
                yp[0] = 4.0f * a0_0; yp[1] = 4.0f * a1_0;
                yp[2] = 4.0f * a2_0; yp[3] = 4.0f * a3_0;
                yp[4] = 4.0f * a0_1; yp[5] = 4.0f * a1_1;
                yp[6] = 4.0f * a2_1; yp[7] = 4.0f * a3_1;
            }
        }
        for (; t < niter; t++) {
            int k = N + t;
            double xk = xd_buf[k];
            double xp = xd_buf[k + 1];
            float a0 = h[0] * x[k];
            float a1 = (float)(h1[0] * xk + h3[0] * xp);
            float a2 = (float)((xk + xp) * h2[0]);
            float a3 = (float)(h1[0] * xp + h3[0] * xk);
            for (j = 1; j < N; j++) {
                double xm = xd_buf[k - j];
                double xp1 = xd_buf[k + 1 + j];
                a0 = (float)((xm + xp) * h0[j] + (double)a0);
                a1 = (float)(h1[j] * xm + h3[j] * xp1 + (double)a1);
                a2 = (float)((xm + xp1) * h2[j] + (double)a2);
                a3 = (float)(h1[j] * xp1 + h3[j] * xm + (double)a3);
                xp = xp1;
            }
            a0 = (float)((xd_buf[k - N] + xp) * h0[N] + (double)a0);
            int i = t * 4;
            if (accumulate) {
                y[i + 0] += 4.0f * a0;
                y[i + 1] += 4.0f * a1;
                y[i + 2] += 4.0f * a2;
                y[i + 3] += 4.0f * a3;
            } else {
                y[i + 0] = 4.0f * a0;
                y[i + 1] = 4.0f * a1;
                y[i + 2] = 4.0f * a2;
                y[i + 3] = 4.0f * a3;
            }
        }
        return;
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
        int i = t * 4;
        if (accumulate) {
            y[i + 0] += 4.0f * a0;
            y[i + 1] += 4.0f * a1;
            y[i + 2] += 4.0f * a2;
            y[i + 3] += 4.0f * a3;
        } else {
            y[i + 0] = 4.0f * a0;
            y[i + 1] = 4.0f * a1;
            y[i + 2] = 4.0f * a2;
            y[i + 3] = 4.0f * a3;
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
                                  (double)h[it2->m] * (double)x[k + it->u0];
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
    double hd[132];
    double xd[68];
    int n_h = 8 * N + 1;
    int n_x = niter + 2 * N;
    int t, q;

    if (N <= 16 && n_x <= 68) {
        for (q = 0; q < n_h; q++)
            hd[q] = (double)h[q];
        for (q = 0; q < n_x; q++)
            xd[q] = (double)x[q];

        for (t = 0; t < niter; t++) {
            int k = N + t;
            float xa = x[k];
            double dxb = xd[k + 1];
            float a0 = h[0] * xa, a1 = h[1] * xa, a2 = h[2] * xa, a3 = h[3] * xa;
            float a4 = h[4] * xa, a5 = h[5] * xa, a6 = h[6] * xa, a7 = h[7] * xa;
            double h_edge = hd[8];
            {
                double h1 = hd[1], h7 = hd[7];
                double h2 = hd[2], h6 = hd[6];
                double h3 = hd[3], h5 = hd[5];
                double h4 = hd[4];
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
                const double *hp = hd + 8 * q;
                double daq = xd[k - q];
                double dbq = xd[k + 1 + q];
                double h0 = h_edge;
                double h1 = hp[1], h7 = hp[7];
                double h2 = hp[2], h6 = hp[6];
                double h3 = hp[3], h5 = hp[5];
                double h4 = hp[4];
                h_edge = hp[8];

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
            a0 = (float)(h_edge * xd[k - N] + (double)a0);
            float *yp = y + t * 8;
            if (accumulate) {
                yp[0] += 8.0f * a0; yp[1] += 8.0f * a1;
                yp[2] += 8.0f * a2; yp[3] += 8.0f * a3;
                yp[4] += 8.0f * a4; yp[5] += 8.0f * a5;
                yp[6] += 8.0f * a6; yp[7] += 8.0f * a7;
            } else {
                yp[0] = 8.0f * a0; yp[1] = 8.0f * a1;
                yp[2] = 8.0f * a2; yp[3] = 8.0f * a3;
                yp[4] = 8.0f * a4; yp[5] = 8.0f * a5;
                yp[6] = 8.0f * a6; yp[7] = 8.0f * a7;
            }
        }
        return;
    }

    for (t = 0; t < niter; t++) {
        int k = N + t;
        float xa = x[k];
        double dxb = (double)x[k + 1];
        float a0 = h[0] * xa, a1 = h[1] * xa, a2 = h[2] * xa, a3 = h[3] * xa;
        float a4 = h[4] * xa, a5 = h[5] * xa, a6 = h[6] * xa, a7 = h[7] * xa;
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
        float *yp = y + t * 8;
        if (accumulate) {
            yp[0] += 8.0f * a0; yp[1] += 8.0f * a1;
            yp[2] += 8.0f * a2; yp[3] += 8.0f * a3;
            yp[4] += 8.0f * a4; yp[5] += 8.0f * a5;
            yp[6] += 8.0f * a6; yp[7] += 8.0f * a7;
        } else {
            yp[0] = 8.0f * a0; yp[1] = 8.0f * a1;
            yp[2] = 8.0f * a2; yp[3] = 8.0f * a3;
            yp[4] = 8.0f * a4; yp[5] = 8.0f * a5;
            yp[6] = 8.0f * a6; yp[7] = 8.0f * a7;
        }
    }
}

static void up_high_s16(const float *h, int N, const float *x, float *y,
                        int accumulate, int niter)
{
    double hd[260];
    double xd[68];
    int n_h = 16 * N + 1;
    int n_x = niter + 2 * N;
    int t, q;

    if (N <= 16 && n_x <= 68) {
        for (q = 0; q < n_h; q++)
            hd[q] = (double)h[q];
        for (q = 0; q < n_x; q++)
            xd[q] = (double)x[q];

        /* Split into two 8-accumulator passes to avoid MIPS32 FP register spills. */
        for (t = 0; t < niter; t++) {
            int k = N + t;
            float xa = x[k];
            double dxb = xd[k + 1];
            float *yp = y + t * 16;

            {
                float a0 = h[0] * xa, a1 = h[1] * xa, a15 = h[15] * xa;
                float a2 = h[2] * xa, a14 = h[14] * xa;
                float a3 = h[3] * xa, a13 = h[13] * xa, a8 = h[8] * xa;
                double h_edge = hd[16];
                {
                    double h1 = hd[1], h15 = hd[15];
                    double h2 = hd[2], h14 = hd[14];
                    double h3 = hd[3], h13 = hd[13];
                    double h8 = hd[8];
                    a0 = (float)(h_edge * dxb + (double)a0);
                    a1 = (float)(h15 * dxb + (double)a1);
                    a15 = (float)(h1 * dxb + (double)a15);
                    a2 = (float)(h14 * dxb + (double)a2);
                    a14 = (float)(h2 * dxb + (double)a14);
                    a3 = (float)(h13 * dxb + (double)a3);
                    a13 = (float)(h3 * dxb + (double)a13);
                    a8 = (float)(h8 * dxb + (double)a8);
                }
                for (q = 1; q < N; q++) {
                    const double *hp = hd + 16 * q;
                    double daq = xd[k - q];
                    double dbq = xd[k + 1 + q];
                    double h0 = h_edge;
                    double hv, hw;
                    h_edge = hp[16];

                    a0 = (float)(h0 * daq + (double)a0);
                    a0 = (float)(h_edge * dbq + (double)a0);

                    hv = hp[1]; hw = hp[15];
                    a1 = (float)(hv * daq + (double)a1); a15 = (float)(hw * daq + (double)a15);
                    a1 = (float)(hw * dbq + (double)a1); a15 = (float)(hv * dbq + (double)a15);

                    hv = hp[2]; hw = hp[14];
                    a2 = (float)(hv * daq + (double)a2); a14 = (float)(hw * daq + (double)a14);
                    a2 = (float)(hw * dbq + (double)a2); a14 = (float)(hv * dbq + (double)a14);

                    hv = hp[3]; hw = hp[13];
                    a3 = (float)(hv * daq + (double)a3); a13 = (float)(hw * daq + (double)a13);
                    a3 = (float)(hw * dbq + (double)a3); a13 = (float)(hv * dbq + (double)a13);

                    hv = hp[8];
                    a8 = (float)(hv * daq + (double)a8);
                    a8 = (float)(hv * dbq + (double)a8);
                }
                a0 = (float)(h_edge * xd[k - N] + (double)a0);
                if (accumulate) {
                    yp[0] += 16.0f * a0;   yp[1] += 16.0f * a1;   yp[15] += 16.0f * a15;
                    yp[2] += 16.0f * a2;   yp[14] += 16.0f * a14;
                    yp[3] += 16.0f * a3;   yp[13] += 16.0f * a13; yp[8] += 16.0f * a8;
                } else {
                    yp[0] = 16.0f * a0;    yp[1] = 16.0f * a1;    yp[15] = 16.0f * a15;
                    yp[2] = 16.0f * a2;    yp[14] = 16.0f * a14;
                    yp[3] = 16.0f * a3;    yp[13] = 16.0f * a13;  yp[8] = 16.0f * a8;
                }
            }

            {
                float a4 = h[4] * xa, a12 = h[12] * xa;
                float a5 = h[5] * xa, a11 = h[11] * xa;
                float a6 = h[6] * xa, a10 = h[10] * xa;
                float a7 = h[7] * xa, a9 = h[9] * xa;
                {
                    double h4 = hd[4], h12 = hd[12];
                    double h5 = hd[5], h11 = hd[11];
                    double h6 = hd[6], h10 = hd[10];
                    double h7 = hd[7], h9 = hd[9];
                    a4 = (float)(h12 * dxb + (double)a4);
                    a12 = (float)(h4 * dxb + (double)a12);
                    a5 = (float)(h11 * dxb + (double)a5);
                    a11 = (float)(h5 * dxb + (double)a11);
                    a6 = (float)(h10 * dxb + (double)a6);
                    a10 = (float)(h6 * dxb + (double)a10);
                    a7 = (float)(h9 * dxb + (double)a7);
                    a9 = (float)(h7 * dxb + (double)a9);
                }
                for (q = 1; q < N; q++) {
                    const double *hp = hd + 16 * q;
                    double daq = xd[k - q];
                    double dbq = xd[k + 1 + q];
                    double hv, hw;

                    hv = hp[4]; hw = hp[12];
                    a4 = (float)(hv * daq + (double)a4); a12 = (float)(hw * daq + (double)a12);
                    a4 = (float)(hw * dbq + (double)a4); a12 = (float)(hv * dbq + (double)a12);

                    hv = hp[5]; hw = hp[11];
                    a5 = (float)(hv * daq + (double)a5); a11 = (float)(hw * daq + (double)a11);
                    a5 = (float)(hw * dbq + (double)a5); a11 = (float)(hv * dbq + (double)a11);

                    hv = hp[6]; hw = hp[10];
                    a6 = (float)(hv * daq + (double)a6); a10 = (float)(hw * daq + (double)a10);
                    a6 = (float)(hw * dbq + (double)a6); a10 = (float)(hv * dbq + (double)a10);

                    hv = hp[7]; hw = hp[9];
                    a7 = (float)(hv * daq + (double)a7); a9 = (float)(hw * daq + (double)a9);
                    a7 = (float)(hw * dbq + (double)a7); a9 = (float)(hv * dbq + (double)a9);
                }
                if (accumulate) {
                    yp[4] += 16.0f * a4;   yp[12] += 16.0f * a12;
                    yp[5] += 16.0f * a5;   yp[11] += 16.0f * a11;
                    yp[6] += 16.0f * a6;   yp[10] += 16.0f * a10;
                    yp[7] += 16.0f * a7;   yp[9] += 16.0f * a9;
                } else {
                    yp[4] = 16.0f * a4;    yp[12] = 16.0f * a12;
                    yp[5] = 16.0f * a5;    yp[11] = 16.0f * a11;
                    yp[6] = 16.0f * a6;    yp[10] = 16.0f * a10;
                    yp[7] = 16.0f * a7;    yp[9] = 16.0f * a9;
                }
            }
        }
        return;
    }

    for (t = 0; t < niter; t++) {
        int k = N + t;
        float acc[16];
        float xa = x[k];
        float xb = x[k + 1];
        for (q = 0; q < 16; q++)
            acc[q] = h[q] * xa;
        for (q = 15; q >= 0; q--)
            acc[q] = dsee_fmaf(h[16 - q], xb, acc[q]);
        for (q = 1; q < N; q++) {
            float aq = x[k - q];
            float bq = x[k + 1 + q];
            for (int r = 0; r < 16; r++)
                acc[r] = dsee_fmaf(h[16 * q + r], aq, acc[r]);
            for (int r = 15; r >= 0; r--)
                acc[r] = dsee_fmaf(h[16 * q + 16 - r], bq, acc[r]);
        }
        acc[0] = dsee_fmaf(h[16 * N], x[k - N], acc[0]);
        for (q = 0; q < 16; q++) {
            int i = t * 16 + q;
            float scaled = 16.0f * acc[q];
            y[i] = accumulate ? (y[i] + scaled) : scaled;
        }
    }
}

/*
 * up_high math (bit-exact with soft Ext80 for normal-range audio/FIR):
 *   Each term is RN_f32(h*x) or RN_f32(h*x + acc).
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
    double dc[11];
    int n, k = 0, t, r = 10;
    if (stride <= 0)
        stride = 1;
    n = 128 / stride;
    for (t = 0; t < 11; t++)
        dc[t] = (double)c[t];

    for (; k + 4 <= n; k += 4) {
        int r0 = r;
        int r1 = r + stride;
        int r2 = r1 + stride;
        int r3 = r2 + stride;
        float a0 = c[0] * in[r0];
        float a1 = c[0] * in[r1];
        float a2 = c[0] * in[r2];
        float a3 = c[0] * in[r3];
        for (t = 1; t < 11; t++) {
            double ct = dc[t];
            a0 = (float)(((double)in[r0 - t] + (double)in[r0 + t]) * ct + (double)a0);
            a1 = (float)(((double)in[r1 - t] + (double)in[r1 + t]) * ct + (double)a1);
            a2 = (float)(((double)in[r2 - t] + (double)in[r2 + t]) * ct + (double)a2);
            a3 = (float)(((double)in[r3 - t] + (double)in[r3 + t]) * ct + (double)a3);
        }
        out[k + 0] = a0;
        out[k + 1] = a1;
        out[k + 2] = a2;
        out[k + 3] = a3;
        r = r3 + stride;
    }
    for (; k < n; k++) {
        float acc = c[0] * in[r];
        for (t = 1; t < 11; t++) {
            double term = ((double)in[r - t] + (double)in[r + t]) * dc[t] +
                          (double)acc;
            acc = (float)term;
        }
        out[k] = acc;
        r += stride;
    }
}
