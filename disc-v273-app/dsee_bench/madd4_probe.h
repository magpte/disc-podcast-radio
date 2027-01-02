#pragma once

#include <stdbool.h>

typedef struct {
    bool compiled_mips;
    bool ok;
    int max_ulp;
    int iters;
    double nomadd4_ms;
    double madd4_ms;
} madd4_probe_result_t;

/* Implemented in madd4_probe.c (compiled with -march=mips32r2 -mmadd4 on MIPS). */
void madd4_probe_kernel(const float *in_l, const float *in_r,
                        const float *coefs, const float *sig,
                        int n, int iters, float *out_buf, float out4[4]);
