#include <stdint.h>
#include <string.h>

#include "dsee_msa.h"
#include "dsee_prof.h"
#include "dsx.h"
#include "mem_io.h"

#ifdef DSEE_PROFILE_STAGES
dsee_prof_t g_dsee_prof;
#endif

#define DSEE_MAX_HOP_SAMPLES 1024

void dsee_heq(float *ring0, float *ring1, float *hist0, float *hist1, int *lag,
              int *hidx, const int *delay, double gain, const int32_t *in,
              int32_t *out, int nframe);
void dsee_frame(uint8_t *mem, const int32_t *in, int n_in, int n_out,
                int n_in_ch, int n_out_ch, float *pcm);

static inline int32_t dsee_f32_to_q31(float v)
{
    float hi;
    uint32_t hib = 0x3f7fffffu;
    memcpy(&hi, &hib, 4);
    if (v >= hi)
        return 2147483520;
    if (v <= -1.f)
        return -2147483647 - 1;
    return (int32_t)((double)v * 2147483648.0);
}

/* Soft clamp to Q31 then back to f32 — shared by hop loop and dsee_frame. */
static void dsee_quant_frame(float *frame, int n)
{
    int i;
    for (i = 0; i < n; i++)
        frame[i] = (float)((double)dsee_f32_to_q31(frame[i]) / 2147483648.0);
}

static void heq_i32_to_f32(const int32_t *heq, float *frame, int n_in, int n_out)
{
    int i;
    if (dsee_msa_available()) {
        dsee_heq_i32_to_f32_msa(heq, frame, n_in, n_out);
        return;
    }
    for (i = 0; i < n_in; i++)
        frame[i] = (float)((double)heq[i] * 0x1p-31);
    for (i = n_in; i < n_out; i++)
        frame[i] = 0.f;
}

/* 1 = HEQ on (default); 0 = dry pass-through (advanced bypass). */
static int g_heq_enabled = 1;

void dsee_set_heq_enabled(int enabled)
{
    g_heq_enabled = enabled ? 1 : 0;
}

int dsee_process_i32(uint8_t *mem, float *ring0, float *ring1,
                     float *hist0, float *hist1, int *lag, int *hidx,
                     const int *delay, double gain, const int32_t *pcm,
                     int hops, int n_in, int n_out, int n_in_ch,
                     int n_out_ch, float *out)
{
    int h;
    int32_t heq[DSEE_MAX_HOP_SAMPLES] __attribute__((aligned(16)));
    float frame[DSEE_MAX_HOP_SAMPLES] __attribute__((aligned(16)));
    int f76_on, f80_on;

    if (hops < 0 || n_in < 2 || (n_in & 1) || n_out < 1 ||
        n_in > DSEE_MAX_HOP_SAMPLES || n_out > DSEE_MAX_HOP_SAMPLES)
        return 1;

    f76_on = (int)dsx_ru32(mem, 76);
    f80_on = (int)dsx_ru32(mem, 80);
    for (h = 0; h < hops; h++) {
        const int32_t *hop_pcm = pcm + (size_t)h * (size_t)n_in;
        if (g_heq_enabled) {
            dsee_heq(ring0, ring1, hist0, hist1, lag, hidx, delay, gain,
                     hop_pcm, heq, n_in / 2);
        } else {
            memcpy(heq, hop_pcm, (size_t)n_in * sizeof(int32_t));
        }

        heq_i32_to_f32(heq, frame, n_in, n_out);

        if (f76_on)
            dsee_f76_frame(mem, frame, n_in_ch, n_in_ch, 0);
        if (f80_on)
            dsee_f80_pipeline(mem, frame, n_in_ch, n_out_ch);

        dsee_quant_frame(frame, n_out);
        memcpy(out + (size_t)h * (size_t)n_out, frame,
               (size_t)n_out * sizeof(float));
    }
    return 0;
}

int dsee_process_i32_s32(uint8_t *mem, float *ring0, float *ring1,
                         float *hist0, float *hist1, int *lag, int *hidx,
                         const int *delay, double gain, const int32_t *pcm,
                         int hops, int n_in, int n_out, int n_in_ch,
                         int n_out_ch, int32_t *out_s32)
{
    int h, i;
    int32_t heq[DSEE_MAX_HOP_SAMPLES] __attribute__((aligned(16)));
    float frame[DSEE_MAX_HOP_SAMPLES] __attribute__((aligned(16)));
    int f76_on, f80_on;

    if (hops < 0 || n_in < 2 || (n_in & 1) || n_out < 1 ||
        n_in > DSEE_MAX_HOP_SAMPLES || n_out > DSEE_MAX_HOP_SAMPLES)
        return 1;

    f76_on = (int)dsx_ru32(mem, 76);
    f80_on = (int)dsx_ru32(mem, 80);

    if (!f76_on && !f80_on && n_in == n_out) {
        for (h = 0; h < hops; h++) {
            const int32_t *hop_pcm = pcm + (size_t)h * (size_t)n_in;
            int32_t *hop_out = out_s32 + (size_t)h * (size_t)n_out;
            if (g_heq_enabled) {
                dsee_heq(ring0, ring1, hist0, hist1, lag, hidx, delay, gain,
                         hop_pcm, hop_out, n_in / 2);
            } else {
                memcpy(hop_out, hop_pcm, (size_t)n_in * sizeof(int32_t));
            }
        }
        return 0;
    }

    for (h = 0; h < hops; h++) {
        const int32_t *hop_pcm = pcm + (size_t)h * (size_t)n_in;
        int32_t *hop_out = out_s32 + (size_t)h * (size_t)n_out;
        DSEE_PROF_HOP();
        {
            DSEE_PROF_START(tp_heq);
            if (g_heq_enabled) {
                dsee_heq(ring0, ring1, hist0, hist1, lag, hidx, delay, gain,
                         hop_pcm, heq, n_in / 2);
            } else {
                memcpy(heq, hop_pcm, (size_t)n_in * sizeof(int32_t));
            }
            DSEE_PROF_END(DSEE_PROF_HEQ, tp_heq);
        }

        {
            DSEE_PROF_START(tp_cvt_in);
            heq_i32_to_f32(heq, frame, n_in, n_out);
            DSEE_PROF_END(DSEE_PROF_CVT, tp_cvt_in);
        }

        if (f76_on)
            dsee_f76_frame(mem, frame, n_in_ch, n_in_ch, 0);
        if (f80_on)
            dsee_f80_pipeline(mem, frame, n_in_ch, n_out_ch);

        {
            DSEE_PROF_START(tp_cvt_out);
            if (dsee_msa_available()) {
                dsee_f32_to_q31_msa(frame, hop_out, n_out);
            } else {
                for (i = 0; i < n_out; i++)
                    hop_out[i] = dsee_f32_to_q31(frame[i]);
            }
            DSEE_PROF_END(DSEE_PROF_CVT, tp_cvt_out);
        }
    }
    return 0;
}

void dsee_frame(uint8_t *mem, const int32_t *in, int n_in, int n_out,
                int n_in_ch, int n_out_ch, float *pcm)
{
    heq_i32_to_f32(in, pcm, n_in, n_out);
    dsee_dsp(mem, pcm, n_in_ch, n_out_ch);
    dsee_quant_frame(pcm, n_out);
}
