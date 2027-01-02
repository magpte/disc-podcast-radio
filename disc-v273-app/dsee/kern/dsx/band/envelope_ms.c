#include "band_frame.h"
#include "dsee_msa.h"
#include <math.h>
#include "mem_io.h"

/* State float layout (relative to state_off as float*):
 *   [1+ch]     — smoothed energies used for gain
 *   [3+ch]     — env pair (diff / mid)
 *   [8+ch*5]   — 5-tap delay for analysis
 *   [18+ch*5]  — 5-tap delay for mid/side reshape
 *   [27]       — shared mid/side gain (min across ch, then linear)
 *   [28..31]   — env time constants
 * Header u32 at state_off: frame counter; +132: warm-up limit.
 */
void dsx_envelope_ms(uint8_t *mem, int nslots, int nframe, uint32_t coef_off,
                     uint32_t state_off, float loudness_bias,
                     const uint32_t *src_offs, const uint32_t *dst_offs)
{
    float *st = dsx_F(mem, state_off);
    float *cf = dsx_F(mem, coef_off);
    int ch, i;

    /* Pass 1: per-channel envelope trackers (v2f64 stereo MSA or registerized 5-tap delay). */
    {
        double a29 = (double)st[29], a29_1m = 1.0 - a29;
        double a31 = (double)st[31], a31_1m = 1.0 - a31;
        if (nslots == 2 && nframe > 0 && dsee_msa_available()) {
            dsee_envelope_ms_pass1_msa(dsx_F(mem, src_offs[0]), dsx_F(mem, src_offs[1]),
                                       nframe, st + 8, st + 13, st + 3, st + 4, a29, a31);
        } else {
            for (ch = 0; ch < nslots; ch++) {
                float *in = dsx_F(mem, src_offs[ch]);
                float *env = st + 3 + ch;
                float *delay = st + 8 + ch * 5;
                float dm1 = delay[-1], d0 = delay[0], d1 = delay[1];
                float d2 = delay[2], d3 = delay[3];
                float e_diff = env[-2], e_mid = env[0];
                for (i = 0; i < nframe; i++) {
                    float neu = in[i];
                    float dev;
                    d3 = d2;
                    d2 = d1;
                    d1 = d0;
                    d0 = dm1;
                    dm1 = neu;

                    dev = x87_diff25(d1, neu, d3);
                    e_diff = (float)(a29_1m * (double)dev * (double)dev +
                                     (double)e_diff * a29);
                    e_mid = (float)(a31_1m * (double)d1 * (double)d1 +
                                    (double)e_mid * a31);
                }
                delay[-1] = dm1;
                delay[0] = d0;
                delay[1] = d1;
                delay[2] = d2;
                delay[3] = d3;
                env[-2] = e_diff;
                env[0] = e_mid;
            }
        }
    }

    /* Pass 2: pick the tightest mid/side gain across channels (dB domain). */
    st[27] = 100000.0f;
    for (ch = 0; ch < nslots; ch++) {
        float *ener = st + 1 + ch;
        float mid_db =
            x87_add(x87_mul((float)log10((double)ener[2]), 10.f), loudness_bias);
        float headroom = x87_sub(0.f, x87_add(mid_db, cf[20]));
        float side_db, low_db, cand;
        if (headroom < 0.f)
            headroom = 0.f;
        side_db = x87_add(x87_mul(mid_db, cf[7]), cf[8]);
        low_db =
            x87_add(x87_mul((float)log10((double)ener[0]), 10.f), loudness_bias);
        if (cf[9] > low_db)
            low_db = cf[9];
        cand = x87_sub(side_db, low_db);
        if (cf[10] < cand)
            cand = cf[10];
        if (headroom < cand)
            cand = headroom;
        if (st[27] > cand)
            st[27] = cand;
    }
    {
        float g = st[27];
        if (g < 0.f)
            g = 0.f;
        st[27] = (float)pow(10.0, (double)g / 20.0);
    }

    /* Pass 3: apply mid/side reshape into dst buffers (v2f64 stereo MSA or registerized 5-tap delay). */
    {
        float g27 = st[27];
        if (nslots == 2 && nframe > 0 && dsee_msa_available()) {
            dsee_envelope_ms_pass3_msa(dsx_F(mem, src_offs[0]), dsx_F(mem, src_offs[1]),
                                       dsx_F(mem, dst_offs[0]), dsx_F(mem, dst_offs[1]),
                                       nframe, st + 18, st + 23, g27);
        } else {
            for (ch = 0; ch < nslots; ch++) {
                float *src = dsx_F(mem, src_offs[ch]);
                float *dst = dsx_F(mem, dst_offs[ch]);
                float *delay = st + 18 + ch * 5;
                float dm1 = delay[-1], d0 = delay[0], d1 = delay[1];
                float d2 = delay[2], d3 = delay[3];
                for (i = 0; i < nframe; i++) {
                    float neu = src[i];
                    float h1, h3;
                    d3 = d2;
                    d2 = d1;
                    d1 = d0;
                    d0 = dm1;
                    dm1 = neu;

                    h1 = x87_mul(d1, 0.5f);
                    h3 = x87_addmul(neu, d3, 0.25f);
                    dst[i] = x87_midside(h1, h3, g27);
                }
                delay[-1] = dm1;
                delay[0] = d0;
                delay[1] = d1;
                delay[2] = d2;
                delay[3] = d3;
            }
        }
    }

    /* Warm-up: after lim frames, freeze env time constants. */
    {
        uint32_t cnt = *(uint32_t *)(mem + state_off);
        uint32_t lim = *(uint32_t *)(mem + state_off + 132);
        if (cnt > lim) {
            st[29] = st[28];
            st[31] = st[30];
        } else {
            *(uint32_t *)(mem + state_off) = cnt + (uint32_t)nframe;
        }
    }
}
