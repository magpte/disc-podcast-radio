#include "band_frame.h"
#include "biquad_df1.h"
#include "dsee_msa.h"
#include "mem_io.h"

void dsx_biquad_cascade(uint8_t *mem, uint32_t block, float *src, float *dst,
                        float *state)
{
    float *cp = dsx_F(mem, *(uint32_t *)(mem + block));
    float gain = *(float *)(mem + block + 4);
    int n = (int)(*(uint32_t *)(mem + block + 12) << 7);
    int secs = (int)(*(uint32_t *)(mem + block + 8) / 4);
    int s;
    dsee_biquad_apply_gain(dst, src, gain, n);
    for (s = 0; s < secs; s++) {
        double ec0 = (double)cp[4 * s + 0];
        double ec1 = (double)cp[4 * s + 1];
        double ec2 = (double)cp[4 * s + 2];
        double ec3 = (double)cp[4 * s + 3];
        dsee_biquad_df1_section(dst, n, ec0, ec1, ec2, ec3, &state[2 * s],
                                &state[2 * s + 1]);
    }
}

void dsx_biquad_cascade_stereo(uint8_t *mem, uint32_t block,
                               float *src0, float *dst0, float *state0,
                               float *src1, float *dst1, float *state1)
{
    float *cp = dsx_F(mem, *(uint32_t *)(mem + block));
    float gain = *(float *)(mem + block + 4);
    int n = (int)(*(uint32_t *)(mem + block + 12) << 7);
    int secs = (int)(*(uint32_t *)(mem + block + 8) / 4);

    if (n > 0 && n <= 256 && secs >= 1 && dsee_msa_available()) {
        dsee_biquad_cascade_stereo_msa(cp, gain, n, secs, src0, src1,
                                       dst0, dst1, state0, state1);
        return;
    }

    dsx_biquad_cascade(mem, block, src0, dst0, state0);
    dsx_biquad_cascade(mem, block, src1, dst1, state1);
}
