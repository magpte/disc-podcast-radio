#include "dsee_prof.h"
#include "upsample.h"
#include <math.h>
#include <string.h>
#include "mem_io.h"

void dsx_band_gain_f80(uint8_t *mem, int c)
{
    float *mid = dsx_pf(mem, c + 19100);
    float *taps = dsx_pf(mem, c + 19036);
    float v55[8];
    int ref = (int)dsx_ru32(mem, c + 19300);
    int path = (int)dsx_ru32(mem, c + DSX_OFF_PATH_MODE);
    const float *src = dsx_pf(mem, (int)dsx_ru32(mem, c + 18924));
    const float *win = dsx_pf(mem, (int)dsx_ru32(mem, c + 18928));
    int klen = (int)dsx_ru32(mem, c + 18932);
    int result = klen + 49;
    int frame, i, k;

    {
        DSEE_PROF_START(tp_gm);
        memset(mid, 0, 50 * sizeof(float));
        for (frame = 0; frame < 2; frame++) {
            int base = c + 4 * (ref + 241) + frame * DSX_SLOT;
            float db[3];
            int p = 0;
            for (i = 0; i < 3; i++) {
                float e = dsx_rf32(mem, base + 4 * i);
                double lg = e > 0.f ? log10((double)e) : -30.0;
                float lgf = (float)lg;

                db[i] = lgf * 10.f + 120.f;
            }
            for (k = 0; k < 4; k++) {
                float v = taps[p];
                v = (float)((double)v + (double)taps[p + 1] * (double)db[0]);
                v = (float)((double)v + (double)taps[p + 2] * (double)db[1]);
                v = (float)((double)v + (double)taps[p + 3] * (double)db[2]);
                v55[frame + 2 * k] =
                    (float)pow(10.0, ((double)v - (double)db[2]) / 20.0);
                p += 4;
            }
        }
        if (path == DSX_PATH_BYPASS) {
            for (frame = 0; frame < 2; frame++) {
                int sp = 0;
                int d = frame * 25;
                int m, t;
                for (m = 0; m < 5; m++) {
                    for (t = 0; t < 5; t++) {
                        mid[d + t] =
                            (float)((double)mid[d + t] + (double)src[sp]);
                        sp++;
                    }
                    d += 5;
                }
            }
        } else {
            for (frame = 0; frame < 2; frame++) {
                int sp = 0;
                int d_base = frame * 25;
                for (k = 0; k < 4; k++) {
                    double gd = (double)v55[frame + 2 * k];
                    int d = d_base;
                    int m, t;
                    for (m = 0; m < 5; m++) {
                        for (t = 0; t < 5; t++) {
                            mid[d + t] =
                                (float)(gd * (double)src[sp] + (double)mid[d + t]);
                            sp++;
                        }
                        d += 5;
                    }
                }
            }
        }
        DSEE_PROF_END(DSEE_PROF_F80_GAIN_MATH, tp_gm);
    }

    {
        DSEE_PROF_START(tp_gc);
        float *out0 = dsx_pf(mem, (int)dsx_ru32(mem, c + 18960));
        float *out1 = dsx_pf(mem, (int)dsx_ru32(mem, c + 18968));
        double cv0[25], cv1[25];
        int n_out = result - 24;
        int oi, j;
        for (j = 0; j < 25; j++) {
            cv0[j] = (double)mid[j];
            cv1[j] = (double)mid[25 + j];
        }
        for (oi = 0; oi < n_out; oi++) {
            int cen = oi + 24;
            double w0 = (double)win[cen];
            float acc0 = (float)(w0 * cv0[0]);
            float acc1 = (float)(w0 * cv1[0]);
            for (j = 1; j < 25; j++) {
                double dt = (double)(win[cen - j] + win[cen + j]);
                acc0 = (float)(dt * cv0[j] + (double)acc0);
                acc1 = (float)(dt * cv1[j] + (double)acc1);
            }
            out0[oi] = acc0;
            out1[oi] = acc1;
        }
        DSEE_PROF_END(DSEE_PROF_F80_GAIN_CONV, tp_gc);
    }
}
