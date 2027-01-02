#include "biquad_df1.h"

void dsee_biquad_apply_gain(float *dst, const float *src, float gain, int n)
{
    int i;
    for (i = 0; i < n; i++)
        dst[i] = (float)((double)src[i] * (double)gain);
}

__attribute__((noinline)) void dsee_biquad_df1_section(float *buf, int n, double ec0, double ec1,
                                                       double ec2, double ec3, float *w1, float *w2)
{
    float x1 = *w1, x2 = *w2;
    int i;
    for (i = 0; i < n; i++) {
        float wf = (float)((double)buf[i] - ec2 * (double)x1 - ec3 * (double)x2);
        if ((double)wf > -1.0e-40 && (double)wf < 1.0e-40)
            wf = 0.f;
        buf[i] = (float)(ec0 * (double)x1 + (double)wf + ec1 * (double)x2);
        x2 = x1;
        x1 = wf;
    }
    *w1 = x1;
    *w2 = x2;
}
