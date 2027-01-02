#include "dsee_msa.h"
#include <math.h>
#include <stdint.h>
#include <string.h>

#define EXPORT

#define RING 1589

static const double K0 = 0.6484;
static const double K1 = 0.6016;
static const double K2 = 0.5391;

static inline __attribute__((always_inline)) float heq_flush(double x)
{
    float v = (float)x;
    return (fabsf(v) < 0x1p-10f) ? 0.f : v;
}

static inline __attribute__((always_inline)) void heq_ring_write(float *ring,
                                                                 int idx,
                                                                 float value)
{
    int mirror = idx >= RING ? idx - RING : idx + RING;
    ring[idx] = value;
    ring[mirror] = value;
}

static inline __attribute__((always_inline)) void heq_ring_write_lag(
    float *ring, int lag_idx, float value)
{
    ring[lag_idx] = value;
    ring[lag_idx + RING] = value;
}

static inline __attribute__((always_inline)) int32_t heq_clamp_i32(float mixed)
{
    double d = mixed;
    if (d > 2147483647.0)
        return 2147483647;
    if (d < -2147483648.0)
        return (int32_t)(-2147483647 - 1);
    return (int32_t)d;
}

/* One channel through the lattice; kept inlined for single-channel callers. */
static inline __attribute__((always_inline)) int32_t heq_channel(
    float *ring, float *hist, int lag, int hidx, int s0, int s1, int s2, int s3,
    int s4, int s5, int dry_at, int32_t sample, double gain)
{
    double xs = (double)sample;
    float x32 = (float)xs;
    double v68, v57, v59, v42, v62, v64, v66;
    float v20, v24, v27, v30, v33, v35;
    float mixed;

    hist[hidx] = x32;
    hist[hidx + 21] = x32;

    v68 = ring[s0];
    v20 = heq_flush(xs - v68 * K0);
    heq_ring_write_lag(ring, lag, v20);
    v57 = (float)(v68 + (double)v20 * K0);

    v68 = ring[s1];
    v24 = heq_flush((double)v57 - v68 * K1);
    heq_ring_write(ring, s0, v24);
    v59 = (float)(v68 + (double)v24 * K1);

    v68 = ring[s2];
    v27 = heq_flush((double)v59 - v68 * K2);
    heq_ring_write(ring, s1, v27);
    v42 = (float)(v68 + (double)v27 * K2);

    v68 = ring[s3];
    v30 = heq_flush(v68 * K0 + xs);
    heq_ring_write(ring, s2, v30);
    v62 = (float)(v68 - (double)v30 * K0);

    v68 = ring[s4];
    v33 = heq_flush(v68 * K1 + (double)v62);
    heq_ring_write(ring, s3, v33);
    v64 = (float)(v68 - (double)v33 * K1);

    v68 = ring[s5];
    v35 = heq_flush(v68 * K2 + (double)v64);
    heq_ring_write(ring, s4, v35);
    v66 = (float)(v68 - (double)v35 * K2);

    mixed = (float)(((double)v66 + (double)v42) * gain + (double)hist[dry_at]);
    return heq_clamp_i32(mixed);
}

EXPORT void dsee_heq(float *ring0, float *ring1, float *hist0, float *hist1,
                     int *lag, int *hidx, const int *delay, double gain,
                     const int32_t *in, int32_t *out, int nframe)
{
    int n;
    int cur_lag;
    int cur_hidx;
    int d0, d1, d2, d3, d4, d5, d6;

    if (nframe > 0 && dsee_msa_available()) {
        dsee_heq_msa(ring0, ring1, hist0, hist1, lag, hidx, delay, gain,
                     in, out, nframe);
        return;
    }

    cur_lag = *lag;
    cur_hidx = *hidx;
    d0 = delay[0]; d1 = delay[1]; d2 = delay[2]; d3 = delay[3];
    d4 = delay[4]; d5 = delay[5]; d6 = delay[6];

    (void)heq_channel;

    for (n = 0; n < nframe; n++) {
        int s0 = cur_lag + d0;
        int s1 = s0 + d1;
        int s2 = s1 + d2;
        int s3 = s2 + d3;
        int s4 = s3 + d4;
        int s5 = s4 + d5;
        int dry = cur_hidx + d6;

        double xs_l = (double)in[n * 2 + 0];
        double xs_r = (double)in[n * 2 + 1];
        float x32_l = (float)xs_l;
        float x32_r = (float)xs_r;
        double v68_l, v68_r, v57_l, v57_r, v59_l, v59_r;
        double v42_l, v42_r, v62_l, v62_r, v64_l, v64_r, v66_l, v66_r;
        float v20_l, v20_r, v24_l, v24_r, v27_l, v27_r;
        float v30_l, v30_r, v33_l, v33_r, v35_l, v35_r;
        float mixed_l, mixed_r;

        hist0[cur_hidx] = x32_l;
        hist0[cur_hidx + 21] = x32_l;
        hist1[cur_hidx] = x32_r;
        hist1[cur_hidx + 21] = x32_r;

        /* Stage 0: L/R interleaved to hide MIPS FPU latency. */
        v68_l = ring0[s0];
        v68_r = ring1[s0];
        v20_l = heq_flush(xs_l - v68_l * K0);
        v20_r = heq_flush(xs_r - v68_r * K0);
        heq_ring_write_lag(ring0, cur_lag, v20_l);
        heq_ring_write_lag(ring1, cur_lag, v20_r);
        v57_l = (float)(v68_l + (double)v20_l * K0);
        v57_r = (float)(v68_r + (double)v20_r * K0);

        /* Stage 1 */
        v68_l = ring0[s1];
        v68_r = ring1[s1];
        v24_l = heq_flush((double)v57_l - v68_l * K1);
        v24_r = heq_flush((double)v57_r - v68_r * K1);
        heq_ring_write(ring0, s0, v24_l);
        heq_ring_write(ring1, s0, v24_r);
        v59_l = (float)(v68_l + (double)v24_l * K1);
        v59_r = (float)(v68_r + (double)v24_r * K1);

        /* Stage 2 */
        v68_l = ring0[s2];
        v68_r = ring1[s2];
        v27_l = heq_flush((double)v59_l - v68_l * K2);
        v27_r = heq_flush((double)v59_r - v68_r * K2);
        heq_ring_write(ring0, s1, v27_l);
        heq_ring_write(ring1, s1, v27_r);
        v42_l = (float)(v68_l + (double)v27_l * K2);
        v42_r = (float)(v68_r + (double)v27_r * K2);

        /* Stage 3 */
        v68_l = ring0[s3];
        v68_r = ring1[s3];
        v30_l = heq_flush(v68_l * K0 + xs_l);
        v30_r = heq_flush(v68_r * K0 + xs_r);
        heq_ring_write(ring0, s2, v30_l);
        heq_ring_write(ring1, s2, v30_r);
        v62_l = (float)(v68_l - (double)v30_l * K0);
        v62_r = (float)(v68_r - (double)v30_r * K0);

        /* Stage 4 */
        v68_l = ring0[s4];
        v68_r = ring1[s4];
        v33_l = heq_flush(v68_l * K1 + (double)v62_l);
        v33_r = heq_flush(v68_r * K1 + (double)v62_r);
        heq_ring_write(ring0, s3, v33_l);
        heq_ring_write(ring1, s3, v33_r);
        v64_l = (float)(v68_l - (double)v33_l * K1);
        v64_r = (float)(v68_r - (double)v33_r * K1);

        /* Stage 5 */
        v68_l = ring0[s5];
        v68_r = ring1[s5];
        v35_l = heq_flush(v68_l * K2 + (double)v64_l);
        v35_r = heq_flush(v68_r * K2 + (double)v64_r);
        heq_ring_write(ring0, s4, v35_l);
        heq_ring_write(ring1, s4, v35_r);
        v66_l = (float)(v68_l - (double)v35_l * K2);
        v66_r = (float)(v68_r - (double)v35_r * K2);

        mixed_l = (float)(((double)v66_l + (double)v42_l) * gain +
                          (double)hist0[dry]);
        mixed_r = (float)(((double)v66_r + (double)v42_r) * gain +
                          (double)hist1[dry]);
        out[n * 2 + 0] = heq_clamp_i32(mixed_l);
        out[n * 2 + 1] = heq_clamp_i32(mixed_r);

        cur_lag = (cur_lag <= 0) ? (RING - 1) : (cur_lag - 1);
        cur_hidx = (cur_hidx <= 0) ? 20 : (cur_hidx - 1);
    }

    *lag = cur_lag;
    *hidx = cur_hidx;
}
