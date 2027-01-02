#pragma once

#include <stdint.h>

enum dsee_prof_slot {
    DSEE_PROF_HEQ = 0,
    DSEE_PROF_CVT,
    DSEE_PROF_F76_BIQUAD,
    DSEE_PROF_F76_ENERGY,
    DSEE_PROF_F76_ENV,
    DSEE_PROF_F76_GAIN,
    DSEE_PROF_F76_SYNTH,
    DSEE_PROF_F76_MISC,
    DSEE_PROF_F80_UP_LOW,
    DSEE_PROF_F80_UP_HIGH,
    DSEE_PROF_F80_BIQUAD_FIR,
    DSEE_PROF_F80_GAIN_MATH,
    DSEE_PROF_F80_GAIN_CONV,
    DSEE_PROF_F80_INPUT_DEC,
    DSEE_PROF_F80_MISC,
    DSEE_PROF_COUNT
};

typedef struct {
    int enabled;
    uint64_t hops;
    uint64_t ns[DSEE_PROF_COUNT];
} dsee_prof_t;

#ifdef DSEE_PROFILE_STAGES

#include <string.h>
#include <time.h>

extern dsee_prof_t g_dsee_prof;

static inline uint64_t dsee_prof_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static inline void dsee_prof_reset(int enable)
{
    memset(&g_dsee_prof, 0, sizeof(g_dsee_prof));
    g_dsee_prof.enabled = enable ? 1 : 0;
}

#define DSEE_PROF_START(var) \
    uint64_t var = g_dsee_prof.enabled ? dsee_prof_now_ns() : 0ULL

#define DSEE_PROF_END(slot, var) \
    do { if (g_dsee_prof.enabled) g_dsee_prof.ns[(slot)] += dsee_prof_now_ns() - (var); } while (0)

#define DSEE_PROF_HOP() \
    do { if (g_dsee_prof.enabled) g_dsee_prof.hops++; } while (0)

#else

#define DSEE_PROF_START(var) ((void)0)
#define DSEE_PROF_END(slot, var) ((void)0)
#define DSEE_PROF_HOP() ((void)0)

#endif
