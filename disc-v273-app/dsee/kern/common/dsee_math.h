#pragma once

static inline float dsee_fmaf(float a, float b, float c)
{
    return (float)((double)a * (double)b + (double)c);
}
