#include "madd4_probe.h"

#include "dsee_math.h"

void madd4_probe_kernel(const float *in_l, const float *in_r,
                        const float *coefs, const float *sig,
                        int n, int iters, float *out_buf, float out4[4])
{
    const double ec0 = (double)(-1.73472576f);
    const double ec1 = (double)(0.76600660f);
    const double ec2 = (double)(-1.73472576f);
    const double ec3 = (double)(0.76600660f);

    float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
    float wl1 = 0.0f, wl2 = 0.0f, wr1 = 0.0f, wr2 = 0.0f;

    for (int it = 0; it < iters; ++it) {
        for (int k = 0; k < 20; ++k) {
            float s = sig[k];
            const float *c = coefs + k * 4;
            a0 = dsee_fmaf(c[0], s, a0);
            a1 = dsee_fmaf(c[1], s, a1);
            a2 = dsee_fmaf(c[2], s, a2);
            a3 = dsee_fmaf(c[3], s, a3);
        }
        a0 *= 0.5f;
        a1 *= 0.5f;
        a2 *= 0.5f;
        a3 *= 0.5f;

        for (int i = 0; i < n; ++i) {
            float wfl = (float)((double)in_l[i] - ec2 * (double)wl1 - ec3 * (double)wl2);
            out_buf[i] = (float)(ec0 * (double)wl1 + (double)wfl + ec1 * (double)wl2);
            wl2 = wl1;
            wl1 = wfl;

            float wfr = (float)((double)in_r[i] - ec2 * (double)wr1 - ec3 * (double)wr2);
            out_buf[n + i] = (float)(ec0 * (double)wr1 + (double)wfr + ec1 * (double)wr2);
            wr2 = wr1;
            wr1 = wfr;
        }
    }

    out4[0] = a0;
    out4[1] = a1;
    out4[2] = a2;
    out4[3] = a3;
}
