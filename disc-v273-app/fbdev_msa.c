#include "fbdev_msa.h"

#include <stddef.h>
#include <stdint.h>

#if defined(__mips_msa)
#include <msa.h>
#if defined(__linux__) && !defined(DSEE_MSA_SELFTEST)
#include <sys/auxv.h>
#endif
#endif

#if !defined(DSEE_MSA_SELFTEST)
#include <string.h>
#endif

int fbdev_msa_available(void)
{
#if defined(__mips_msa) && defined(__linux__) && !defined(DSEE_MSA_SELFTEST)
    static int cached = -1;
    if (cached < 0)
        cached = ((getauxval(AT_HWCAP) & (1UL << 1)) != 0UL) ? 1 : 0;
    return cached;
#elif defined(__mips_msa) && defined(DSEE_MSA_SELFTEST)
    return 1;
#else
    return 0;
#endif
}

void fbdev_msa_copy_bytes(void *dst, const void *src, size_t bytes)
{
#if defined(__mips_msa)
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i = 0;
    for (; i + 64U <= bytes; i += 64U) {
        v16i8 v0 = __builtin_msa_ld_b(s + i, 0);
        v16i8 v1 = __builtin_msa_ld_b(s + i, 16);
        v16i8 v2 = __builtin_msa_ld_b(s + i, 32);
        v16i8 v3 = __builtin_msa_ld_b(s + i, 48);
        __builtin_msa_st_b(v0, d + i, 0);
        __builtin_msa_st_b(v1, d + i, 16);
        __builtin_msa_st_b(v2, d + i, 32);
        __builtin_msa_st_b(v3, d + i, 48);
    }
    for (; i + 16U <= bytes; i += 16U) {
        v16i8 v = __builtin_msa_ld_b(s + i, 0);
        __builtin_msa_st_b(v, d + i, 0);
    }
    for (; i < bytes; ++i)
        d[i] = s[i];
#elif !defined(DSEE_MSA_SELFTEST)
    memcpy(dst, src, bytes);
#else
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < bytes; ++i)
        d[i] = s[i];
#endif
}

void fbdev_msa_rot180_pixels(uint32_t *dst, const uint32_t *src, size_t npixels)
{
#if defined(__mips_msa)
    const uint32_t *sp = src;
    uint32_t *dp = dst + npixels;
    size_t i = 0;
    for (; i + 16U <= npixels; i += 16U) {
        v4i32 v0 = __builtin_msa_ld_w(sp + i, 0);
        v4i32 v1 = __builtin_msa_ld_w(sp + i, 16);
        v4i32 v2 = __builtin_msa_ld_w(sp + i, 32);
        v4i32 v3 = __builtin_msa_ld_w(sp + i, 48);
        v0 = __builtin_msa_shf_w(v0, 0x1b);
        v1 = __builtin_msa_shf_w(v1, 0x1b);
        v2 = __builtin_msa_shf_w(v2, 0x1b);
        v3 = __builtin_msa_shf_w(v3, 0x1b);
        dp -= 16U;
        __builtin_msa_st_w(v0, dp, 48);
        __builtin_msa_st_w(v1, dp, 32);
        __builtin_msa_st_w(v2, dp, 16);
        __builtin_msa_st_w(v3, dp, 0);
    }
    for (; i + 4U <= npixels; i += 4U) {
        v4i32 v = __builtin_msa_ld_w(sp + i, 0);
        v = __builtin_msa_shf_w(v, 0x1b);
        dp -= 4U;
        __builtin_msa_st_w(v, dp, 0);
    }
    for (; i < npixels; ++i) {
        dp--;
        *dp = sp[i];
    }
#else
    for (size_t i = 0; i < npixels; ++i)
        dst[npixels - 1U - i] = src[i];
#endif
}
