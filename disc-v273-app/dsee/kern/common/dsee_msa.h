#pragma once

#include <stdint.h>

/* Runtime MSA availability probe (AT_HWCAP bit 1 on MIPS Linux). */
int dsee_msa_available(void);

/* Stage 2A (strictly 0-LSB bit-exact v2f64). */
void dsee_biquad_cascade_stereo_msa(const float *cp, float gain, int n, int secs,
                                    const float *src_l, const float *src_r,
                                    float *dst_l, float *dst_r,
                                    float *st_l, float *st_r);

void dsee_heq_msa(float *ring0, float *ring1, float *hist0, float *hist1,
                  int *lag, int *hidx, const int *delay, double gain,
                  const int32_t *in, int32_t *out, int nframe);

void dsee_envelope_ms_pass1_msa(const float *in0, const float *in1, int nframe,
                                float *delay0, float *delay1,
                                float *env0, float *env1,
                                double a29, double a31);

void dsee_envelope_ms_pass3_msa(const float *src0, const float *src1,
                                float *dst0, float *dst1, int nframe,
                                float *delay0, float *delay1, float g27);

void dsee_heq_i32_to_f32_msa(const int32_t *heq, float *frame, int n_in, int n_out);

void dsee_f32_to_q31_msa(const float *frame, int32_t *out_s32, int n_out);
