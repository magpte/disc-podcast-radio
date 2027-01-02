#include "upsample.h"
#include "band_frame.h"
#include "dsee_msa.h"
#include "dsee_prof.h"
#include "dsx.h"
#include "mem_io.h"

void dsee_upsample(const float *h, int N, int S, const float *x, float *y,
                   int accumulate, int niter);
void dsee_biquad(const float *coef, float gain, float *buf, const float *src,
                 float *st, int n);
void dsee_fir21(const float *c, int stride, const float *in, float *out);

void dsee_f80_pipeline(uint8_t *mem, float *pcm,
                                             int n_in_ch, int n_out_ch)
{
    int c = DSX_CTX;
    int nslots = (int)dsx_ru32(mem, DSX_OFF_NSLOTS);
    int up = (int)dsx_ru32(mem, c + F80_OFF_UP_FACTOR);
    int n8 = (int)dsx_ru32(mem, c + F80_OFF_N8);
    int n12 = (int)dsx_ru32(mem, c + F80_OFF_N12);
    int path = (int)dsx_ru32(mem, c + DSX_OFF_PATH_MODE);
    int off_up = (int)dsx_ru32(mem, c + F80_OFF_OFF_UP);
    int off_low = (int)dsx_ru32(mem, c + F80_OFF_OFF_LOW);
    int gate = (int)dsx_ru32(mem, DSX_OFF_GATE);
    int bq_n = (int)dsx_ru32(mem, c + F80_OFF_BQ_NSEC) << 7;
    int use_stereo_bq = (nslots == 2 && bq_n > 0 && bq_n <= 256 && dsee_msa_available());
    int stride = nslots;
    int k, i;

    /* Per-slot state is disjoint; band_gain/input_decode stay serial.
     * Skip OpenMP while detailing so timers are accurate. */
    for (k = 0; k < nslots; k++) {
        int u = c + F80_SLOT_STAGE1 + k * DSX_SLOT;
        int src = (int)dsx_ru32(mem, u);
        int dst = (int)dsx_ru32(mem, u - 4);
        int buf = src + 8 * n8;
        float *gathered = dsx_pf(mem, buf);
        {
            DSEE_PROF_START(tp_g);
            for (i = 0; i < n_in_ch; i++)
                gathered[i] = pcm[i * nslots + k];
            DSEE_PROF_END(DSEE_PROF_F80_MISC, tp_g);
        }
        if (path != DSX_PATH_BYPASS && dsx_ru32(mem, c + F80_OFF_SKIP_UP1) == 0) {
            int n = (int)dsx_ru32(mem, c + F80_OFF_N8);
            DSEE_PROF_START(tp_ul);
            dsee_upsample(dsx_pf(mem, (int)dsx_ru32(mem, c + F80_OFF_UP1_COEF)), n,
                          up, dsx_pf(mem, src), dsx_pf(mem, dst + 4 * off_up), 0,
                          0);
            DSEE_PROF_END(DSEE_PROF_F80_UP_LOW, tp_ul);
        }
        if (!use_stereo_bq) {
            DSEE_PROF_START(tp_bf);
            dsee_biquad(dsx_pf(mem, (int)dsx_ru32(mem, c + F80_OFF_BQ_COEF)),
                        dsx_rf32(mem, c + F80_OFF_BQ_GAIN), dsx_pf(mem, buf + 592),
                        dsx_pf(mem, buf), dsx_pf(mem, u + 8), bq_n);
            dsx_energy4(dsx_pf(mem, (int)dsx_ru32(mem, c + F80_OFF_ENERGY4_COEF)),
                        dsx_pf(mem, buf + 512), dsx_pf(mem, u + 16));
            dsx_energy16(dsx_pf(mem, buf + 592), dsx_pf(mem, u + 32));
            dsx_agc_f80(mem, c, dsx_pf(mem, u + 16),
                        dsx_pf(mem, (int)dsx_ru32(mem, u + 4)));
            dsee_fir21(dsx_pf(mem, (int)dsx_ru32(mem, u + 4)), 4,
                       dsx_pf(mem, buf + 512),
                       dsx_pf(mem, u + 4 * (2 * n12 + 9)));
            DSEE_PROF_END(DSEE_PROF_F80_BIQUAD_FIR, tp_bf);
        }
    }
    if (use_stereo_bq) {
        int u0 = c + F80_SLOT_STAGE1;
        int u1 = u0 + DSX_SLOT;
        int buf0 = (int)dsx_ru32(mem, u0) + 8 * n8;
        int buf1 = (int)dsx_ru32(mem, u1) + 8 * n8;
        DSEE_PROF_START(tp_bf2);
        dsee_biquad_cascade_stereo_msa(
            dsx_pf(mem, (int)dsx_ru32(mem, c + F80_OFF_BQ_COEF)),
            dsx_rf32(mem, c + F80_OFF_BQ_GAIN), bq_n, 1,
            dsx_pf(mem, buf0), dsx_pf(mem, buf1),
            dsx_pf(mem, buf0 + 592), dsx_pf(mem, buf1 + 592),
            dsx_pf(mem, u0 + 8), dsx_pf(mem, u1 + 8));
        for (k = 0; k < 2; k++) {
            int u = c + F80_SLOT_STAGE1 + k * DSX_SLOT;
            int buf = (int)dsx_ru32(mem, u) + 8 * n8;
            dsx_energy4(dsx_pf(mem, (int)dsx_ru32(mem, c + F80_OFF_ENERGY4_COEF)),
                        dsx_pf(mem, buf + 512), dsx_pf(mem, u + 16));
            dsx_energy16(dsx_pf(mem, buf + 592), dsx_pf(mem, u + 32));
            dsx_agc_f80(mem, c, dsx_pf(mem, u + 16),
                        dsx_pf(mem, (int)dsx_ru32(mem, u + 4)));
            dsee_fir21(dsx_pf(mem, (int)dsx_ru32(mem, u + 4)), 4,
                       dsx_pf(mem, buf + 512),
                       dsx_pf(mem, u + 4 * (2 * n12 + 9)));
        }
        DSEE_PROF_END(DSEE_PROF_F80_BIQUAD_FIR, tp_bf2);
    }
    dsx_band_gain_f80(mem, c);
    {
        DSEE_PROF_START(tp_id);
        dsx_input_decode(mem, c);
        DSEE_PROF_END(DSEE_PROF_F80_INPUT_DEC, tp_id);
    }
    for (k = 0; k < nslots; k++) {
        int base = c + F80_SLOT_STAGE2 + k * DSX_SLOT;
        int src = (int)dsx_ru32(mem, base);
        if (path != DSX_PATH_COPY) {
            int s = 4 * up;
            int hdr = c + F80_OFF_UP2_HDR0 + 8 * k;
            float *y = dsx_pf(mem, src + 4 * off_low);
            int n = (int)dsx_ru32(mem, hdr + 4);
            int n2 = (int)dsx_ru32(mem, hdr + 20);
            DSEE_PROF_START(tp_uh);
            dsee_upsample(dsx_pf(mem, (int)dsx_ru32(mem, hdr)), n, s,
                          dsx_pf(mem, base + 40), y, 1, 0);
            dsee_upsample(dsx_pf(mem, (int)dsx_ru32(mem, hdr + 16)), n2, s,
                          dsx_pf(mem, base + 280), y, 1, 0);
            DSEE_PROF_END(DSEE_PROF_F80_UP_HIGH, tp_uh);
        }
        {
            DSEE_PROF_START(tp_m2);
            for (i = 0; i < n_out_ch; i++)
                pcm[i * stride + k] = dsx_rf32(mem, src + 4 * i);
            if (gate == 2 || gate == 4) {
                int p1 = (int)dsx_ru32(mem, base + 4);
                int hs = src + (up << 9);
                int ncopy =
                    (dsx_ru32(mem, c + F80_OFF_SKIP_UP1) &&
                     dsx_ru32(mem, c + F80_OFF_HIST_FLAG))
                        ? off_up + 256
                        : off_up;
                dsx_copy_f(dsx_pf(mem, p1), dsx_pf(mem, p1 + 512), 2 * n8);
                dsx_copy_f(dsx_pf(mem, p1 + 8 * n8 + 512),
                           dsx_pf(mem, p1 + 8 * n8 + 1024), 20);
                dsx_copy_f(dsx_pf(mem, base + 40), dsx_pf(mem, base + 168),
                           2 * n12);
                dsx_copy_f(dsx_pf(mem, src), dsx_pf(mem, hs), ncopy);
            }
            DSEE_PROF_END(DSEE_PROF_F80_MISC, tp_m2);
        }
    }
}
