#include "band_frame.h"
#include "mem_io.h"

void dsx_energy_tap22(uint8_t *mem, uint32_t coef, uint32_t buf, uint32_t out,
                      int nout)
{
    const float *c = dsx_F(mem, coef);
    const float *b = (const float *)(mem + buf + 68);
    float e0 = 0.f, e1 = 0.f, e2 = 0.f, e3 = 0.f, es = 0.f;
    double dc[84];

    for (int i = 0; i < 84; i++)
        dc[i] = (double)c[i];

    for (int r = 0; r < 16; r += 2) {
        const float *bA = b + r * 8;
        const float *bB = bA + 8;
        float vA = bA[3];
        float vB = bB[3];
        float a0 = x87_mul(c[0], vA);
        float a1 = x87_mul(c[1], vA);
        float a2 = x87_mul(c[2], vA);
        float a3 = x87_mul(c[3], vA);
        float q0 = x87_mul(c[0], vB);
        float q1 = x87_mul(c[1], vB);
        float q2 = x87_mul(c[2], vB);
        float q3 = x87_mul(c[3], vB);

        for (int d = 1; d <= 20; d++) {
            double sA = (double)x87_add(bA[3 - d], bA[3 + d]);
            double sB = (double)x87_add(bB[3 - d], bB[3 + d]);
            double d0 = dc[4 * d + 0];
            double d1 = dc[4 * d + 1];
            double d2 = dc[4 * d + 2];
            double d3 = dc[4 * d + 3];
            a0 = (float)(d0 * sA + (double)a0);
            a1 = (float)(d1 * sA + (double)a1);
            a2 = (float)(d2 * sA + (double)a2);
            a3 = (float)(d3 * sA + (double)a3);
            q0 = (float)(d0 * sB + (double)q0);
            q1 = (float)(d1 * sB + (double)q1);
            q2 = (float)(d2 * sB + (double)q2);
            q3 = (float)(d3 * sB + (double)q3);
        }

        e0 = x87_sqadd(e0, a0);
        e1 = x87_sqadd(e1, a1);
        e2 = x87_sqadd(e2, a2);
        e3 = x87_sqadd(e3, a3);
        if (nout > 4) {
            float sumA = x87_add(x87_add(x87_add(a0, a1), a2), a3);
            es = x87_sqadd(es, sumA);
        }
        e0 = x87_sqadd(e0, q0);
        e1 = x87_sqadd(e1, q1);
        e2 = x87_sqadd(e2, q2);
        e3 = x87_sqadd(e3, q3);
        if (nout > 4) {
            float sumB = x87_add(x87_add(x87_add(q0, q1), q2), q3);
            es = x87_sqadd(es, sumB);
        }
    }

    dsx_F(mem, out)[0] = x87_mul(e0, 0.5f);
    dsx_F(mem, out)[1] = x87_mul(e1, 0.5f);
    dsx_F(mem, out)[2] = x87_mul(e2, 0.5f);
    dsx_F(mem, out)[3] = x87_mul(e3, 0.5f);
    if (nout > 4)
        dsx_F(mem, out)[4] = x87_mul(es, 0.5f);
}
