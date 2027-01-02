#include "band_frame.h"
#include "mem_io.h"

void dsx_synth_fir22(uint8_t *mem, uint32_t coef, uint32_t meta_off, uint32_t src,
                     uint32_t dst)
{
    const float *taps = dsx_F(mem, coef);
    /* meta: +0 -> mix matrix (shared), +4 -> channel count in matrix. */
    const float *mix = dsx_F(mem, *(uint32_t *)(mem + meta_off));
    int nch = (int)*(uint32_t *)(mem + meta_off + 4);
    int step = 2 * nch;
    int pos = 20;
    double dtap[42];

    for (int i = 0; i < 42; i++)
        dtap[i] = (double)taps[i];

    for (;;) {
        const float *x = dsx_F(mem, src + 4 * pos);
        float *out = dsx_F(mem, dst + 4 * pos - 80);
        int lane = 0;

        for (; lane + 3 < step; lane += 4) {
            float lo0 = x87_mul(x[0], taps[0]);
            float hi0 = x87_mul(x[0], taps[1]);
            float lo1 = x87_mul(x[1], taps[0]);
            float hi1 = x87_mul(x[1], taps[1]);
            float lo2 = x87_mul(x[2], taps[0]);
            float hi2 = x87_mul(x[2], taps[1]);
            float lo3 = x87_mul(x[3], taps[0]);
            float hi3 = x87_mul(x[3], taps[1]);

            for (int d = 1; d <= 20; d++) {
                double s0 = (double)x87_add(x[0 - d], x[0 + d]);
                double s1 = (double)x87_add(x[1 - d], x[1 + d]);
                double s2 = (double)x87_add(x[2 - d], x[2 + d]);
                double s3 = (double)x87_add(x[3 - d], x[3 + d]);
                double tlo = dtap[2 * d];
                double thi = dtap[2 * d + 1];
                lo0 = (float)(tlo * s0 + (double)lo0);
                hi0 = (float)(thi * s0 + (double)hi0);
                lo1 = (float)(tlo * s1 + (double)lo1);
                hi1 = (float)(thi * s1 + (double)hi1);
                lo2 = (float)(tlo * s2 + (double)lo2);
                hi2 = (float)(thi * s2 + (double)hi2);
                lo3 = (float)(tlo * s3 + (double)lo3);
                hi3 = (float)(thi * s3 + (double)hi3);
            }

            out[lane + 0] = x87_add(x87_mul(mix[lane + 0 + step], hi0),
                                    x87_mul(mix[lane + 0], lo0));
            out[lane + 1] = x87_add(x87_mul(mix[lane + 1 + step], hi1),
                                    x87_mul(mix[lane + 1], lo1));
            out[lane + 2] = x87_add(x87_mul(mix[lane + 2 + step], hi2),
                                    x87_mul(mix[lane + 2], lo2));
            out[lane + 3] = x87_add(x87_mul(mix[lane + 3 + step], hi3),
                                    x87_mul(mix[lane + 3], lo3));
            x += 4;
        }
        for (; lane < step; lane++) {
            float acc_lo = x87_mul(x[0], taps[0]);
            float acc_hi = x87_mul(x[0], taps[1]);
            for (int d = 1; d <= 20; d++) {
                double s = (double)x87_add(x[-d], x[d]);
                acc_lo = (float)(dtap[2 * d] * s + (double)acc_lo);
                acc_hi = (float)(dtap[2 * d + 1] * s + (double)acc_hi);
            }
            out[lane] = x87_add(x87_mul(mix[lane + step], acc_hi),
                                x87_mul(mix[lane], acc_lo));
            x += 1;
        }
        if (pos + step >= 148)
            break;
        pos += step;
    }
}
