#pragma once

/*
 * Native IEEE-754 double direct-form I biquad — shared by F76 cascade and F80.
 * Replaces software 80-bit extended-precision emulation for 32-bit MIPS.
 */
void dsee_biquad_apply_gain(float *dst, const float *src, float gain, int n);
void dsee_biquad_df1_section(float *buf, int n, double ec0, double ec1,
                             double ec2, double ec3, float *w1, float *w2);
