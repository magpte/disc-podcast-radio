#ifndef DISC_PR_DSEE_STAGE_H
#define DISC_PR_DSEE_STAGE_H

#include <stdbool.h>
#include <stdint.h>

#define DSEE_STAGE_HOP_FRAMES      128U
#define DSEE_STAGE_OUT_MAX_FRAMES  2560U /* covers 512*4 + 128*4 carry output */
#define DSEE_STAGE_VOICE_MIN_LEVEL 11    /* >=15.2kHz @ 44.1k / 16.5kHz @ 48k */
#define DSEE_STAGE_STRONG_LEVEL    8     /* stock Sony strongest F76 level */

typedef enum {
    DSEE_MODE_OFF   = 0,
    DSEE_MODE_F76   = 1, /* Stage 1: HEQ + F76 same-rate (wired + BT) */
    DSEE_MODE_HX_2X = 2, /* Stage 2: HEQ + F76 + F80 2x (wired only) */
    DSEE_MODE_HX_4X = 3, /* Stage 2+: HEQ + F76 + F80 4x (wired only) */
} dsee_mode_t;

typedef enum {
    DSEE_PROFILE_OFF      = 0, /* off */
    DSEE_PROFILE_VOICE    = 1, /* auto F76 clamped to >= DSEE_STAGE_VOICE_MIN_LEVEL */
    DSEE_PROFILE_STANDARD = 2, /* stock Sony codebook auto level */
    DSEE_PROFILE_STRONG   = 3, /* stock Sony strongest level (lv=8) */
} dsee_profile_t;

typedef enum {
    DSEE_UPSAMPLE_OFF = 0,
    DSEE_UPSAMPLE_2X  = 1,
    DSEE_UPSAMPLE_4X  = 2,
} dsee_upsample_t;

typedef struct {
    dsee_mode_t user_mode;
    dsee_profile_t profile;
    const char *codec;
    int src_rate;
    int src_channels;
    int bit_rate_bps;
    int dec_rate;
    int out_rate;
    bool is_bluetooth;
    bool legacy_decoder;
} dsee_stage_cfg_t;

typedef struct dsee_stage dsee_stage_t;

bool dsee_stage_codec_supported(const char *codec);
int dsee_stage_clamp_mode(int mode);
const char *dsee_stage_mode_name(dsee_mode_t mode);
int dsee_stage_clamp_profile(int profile);
const char *dsee_stage_profile_name(dsee_profile_t profile);
int dsee_stage_clamp_upsample(int upsample);
const char *dsee_stage_upsample_name(dsee_upsample_t upsample);
dsee_mode_t dsee_stage_effective_user_mode(dsee_profile_t profile, dsee_upsample_t upsample);

/*
 * Plan decoder & output sample rates for a stream before opening audio_out.
 * Returns desired output rate (Hz), or 0 if DSEE will be bypassed.
 */
unsigned int dsee_stage_plan_rates(dsee_mode_t mode, const char *codec,
                                   int src_rate, bool is_bluetooth,
                                   bool legacy_decoder,
                                   unsigned int *dec_rate_out,
                                   dsee_mode_t *eff_mode_out,
                                   const char **reason_out);

dsee_stage_t *dsee_stage_create(void);
void dsee_stage_destroy(dsee_stage_t *st);

bool dsee_stage_configure(dsee_stage_t *st, const dsee_stage_cfg_t *cfg,
                          const char **reason_out);

bool dsee_stage_is_active(const dsee_stage_t *st);
dsee_mode_t dsee_stage_effective_mode(const dsee_stage_t *st);
int dsee_stage_level(const dsee_stage_t *st);
const char *dsee_stage_bypass_reason(const dsee_stage_t *st);

int dsee_stage_process(dsee_stage_t *st, const int32_t *in_pcm,
                       unsigned int in_frames, int32_t *out_pcm,
                       unsigned int out_cap_frames,
                       unsigned int *out_frames_out);

void dsee_stage_reset(dsee_stage_t *st);

int dsee_stage_flush(dsee_stage_t *st, int32_t *out_pcm,
                     unsigned int out_cap_frames,
                     unsigned int *out_frames_out);

void dsee_stage_force_bypass(dsee_stage_t *st, const char *reason);

#endif /* DISC_PR_DSEE_STAGE_H */
