#pragma once

#include <stdbool.h>

typedef struct {
    bool compiled_with_msa;
    bool executed;
    bool sigill;
    bool int_ok;
    bool f32_ok;
    bool f64_ok;
    bool bq_ok;
    bool fb_ok;
    int f32_max_ulp;
    int f64_max_ulp;
    int bq_max_ulp;
    int mac_iters;
    int bq_hops;
    int fb_iters;
    double scalar_mac4_ms;
    double msa_f32_mac4_ms;
    double msa_f64_mac4_ms;
    double scalar_bq_ms;
    double msa_bq_v2f64_ms;
    double fb_memcpy_ms;
    double fb_msa_copy_ms;
    double fb_scalar_rot180_ms;
    double fb_msa_rot180_ms;
} msa_probe_result_t;

void msa_probe_run(bool quick, msa_probe_result_t *out);

/* Scalar baselines live in dsee_bench.c (compiled without -mmsa) to prevent auto-vectorization. */
void msa_scalar_mac4_ref(const float *coefs, const float *sig, int iters, float out[4]);
void msa_scalar_biquad_df1_ref(float *buf, int n, double ec0, double ec1,
                               double ec2, double ec3, float *w1, float *w2);
void msa_scalar_rot180_ref(unsigned int *dst, const unsigned int *src);
