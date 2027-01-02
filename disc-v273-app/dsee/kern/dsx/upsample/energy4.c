#include "upsample.h"

void dsx_energy4(const float *c, const float *buf, float *out)
{
    int v3 = 12;
    int round, j;
    float e0 = 0.f, e1 = 0.f, e2 = 0.f, e3 = 0.f, es = 0.f;
    double dc[44];

    for (j = 0; j < 44; j++)
        dc[j] = (double)c[j];

    for (round = 0; round < 16; round += 2) {
        const float *pA = buf + v3 - 2;
        const float *pB = pA + 8;
        double sA = (double)pA[0];
        double sB = (double)pB[0];
        float a0 = (float)(dc[0] * sA);
        float a1 = (float)(dc[1] * sA);
        float a2 = (float)(dc[2] * sA);
        float a3 = (float)(dc[3] * sA);
        float b0 = (float)(dc[0] * sB);
        float b1 = (float)(dc[1] * sB);
        float b2 = (float)(dc[2] * sB);
        float b3 = (float)(dc[3] * sB);
        for (j = 1; j < 11; j++) {
            sA = (double)(float)((double)pA[-j] + (double)pA[j]);
            sB = (double)(float)((double)pB[-j] + (double)pB[j]);
            double d0 = dc[4 * j + 0];
            double d1 = dc[4 * j + 1];
            double d2 = dc[4 * j + 2];
            double d3 = dc[4 * j + 3];
            a0 = (float)(d0 * sA + (double)a0);
            a1 = (float)(d1 * sA + (double)a1);
            a2 = (float)(d2 * sA + (double)a2);
            a3 = (float)(d3 * sA + (double)a3);
            b0 = (float)(d0 * sB + (double)b0);
            b1 = (float)(d1 * sB + (double)b1);
            b2 = (float)(d2 * sB + (double)b2);
            b3 = (float)(d3 * sB + (double)b3);
        }
        e0 = (float)((double)a0 * (double)a0 + (double)e0);
        e1 = (float)((double)a1 * (double)a1 + (double)e1);
        e2 = (float)((double)a2 * (double)a2 + (double)e2);
        e3 = (float)((double)a3 * (double)a3 + (double)e3);
        {
            float tf = (float)((double)a0 + (double)a1 + (double)a2 + (double)a3);
            es = (float)((double)tf * (double)tf + (double)es);
        }
        e0 = (float)((double)b0 * (double)b0 + (double)e0);
        e1 = (float)((double)b1 * (double)b1 + (double)e1);
        e2 = (float)((double)b2 * (double)b2 + (double)e2);
        e3 = (float)((double)b3 * (double)b3 + (double)e3);
        {
            float tf = (float)((double)b0 + (double)b1 + (double)b2 + (double)b3);
            es = (float)((double)tf * (double)tf + (double)es);
        }
        v3 += 16;
    }
    out[0] = e0;
    out[1] = e1;
    out[2] = e2;
    out[3] = e3;
    out[4] = es;
}
