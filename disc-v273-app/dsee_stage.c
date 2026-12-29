#include "dsee_stage.h"

#include "dsee_config.h"
#include "dsee_kern.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DSEE_HEQ_RING      1589
#define DSEE_HEQ_HIST      42
#define DSEE_FLUSH_HOPS    2U
#define DSEE_FADE_FRAMES   128U

struct dsee_stage {
    uint8_t *mem;
    int mem_size;

    DseeSource source;
    DseeCfg dcfg;
    int delay[7];
    double gain;

    float ring0[DSEE_HEQ_RING * 2];
    float ring1[DSEE_HEQ_RING * 2];
    float hist0[DSEE_HEQ_HIST];
    float hist1[DSEE_HEQ_HIST];
    int lag;
    int hidx;

    int32_t carry[DSEE_STAGE_HOP_FRAMES * 2U];
    unsigned int carry_frames;

    bool active;
    bool forced_bypass;
    dsee_mode_t eff_mode;
    int level;
    int level_override;
    int rs_out;
    unsigned int fade_pos;
    bool fade_active;
    char bypass_reason[32];
};

static void set_reason(char *dst, size_t sz, const char *reason, const char **out)
{
    const char *r = (reason && reason[0]) ? reason : "unknown";
    size_t len = strlen(r);
    if (len >= sz)
        len = sz - 1U;
    memcpy(dst, r, len);
    dst[len] = '\0';
    if (out)
        *out = dst;
}

int dsee_stage_clamp_mode(int mode)
{
    if (mode == (int)DSEE_MODE_F76)
        return (int)DSEE_MODE_F76;
    if (mode == (int)DSEE_MODE_HX_2X)
        return (int)DSEE_MODE_HX_2X;
    if (mode == (int)DSEE_MODE_HX_4X)
        return (int)DSEE_MODE_HX_4X;
    return (int)DSEE_MODE_OFF;
}

const char *dsee_stage_mode_name(dsee_mode_t mode)
{
    switch (mode) {
    case DSEE_MODE_F76:   return "f76";
    case DSEE_MODE_HX_2X: return "2x";
    case DSEE_MODE_HX_4X: return "4x";
    default:              return "off";
    }
}

int dsee_stage_clamp_profile(int profile)
{
    if (profile == (int)DSEE_PROFILE_VOICE)
        return (int)DSEE_PROFILE_VOICE;
    if (profile == (int)DSEE_PROFILE_STANDARD)
        return (int)DSEE_PROFILE_STANDARD;
    if (profile == (int)DSEE_PROFILE_STRONG)
        return (int)DSEE_PROFILE_STRONG;
    return (int)DSEE_PROFILE_OFF;
}

const char *dsee_stage_profile_name(dsee_profile_t profile)
{
    switch (profile) {
    case DSEE_PROFILE_VOICE:    return "voice";
    case DSEE_PROFILE_STANDARD: return "std";
    case DSEE_PROFILE_STRONG:   return "strong";
    default:                    return "off";
    }
}

int dsee_stage_clamp_upsample(int upsample)
{
    if (upsample == (int)DSEE_UPSAMPLE_2X)
        return (int)DSEE_UPSAMPLE_2X;
    if (upsample == (int)DSEE_UPSAMPLE_4X)
        return (int)DSEE_UPSAMPLE_4X;
    return (int)DSEE_UPSAMPLE_OFF;
}

const char *dsee_stage_upsample_name(dsee_upsample_t upsample)
{
    switch (upsample) {
    case DSEE_UPSAMPLE_2X: return "2x";
    case DSEE_UPSAMPLE_4X: return "4x";
    default:               return "off";
    }
}

dsee_mode_t dsee_stage_effective_user_mode(dsee_profile_t profile, dsee_upsample_t upsample)
{
    if (dsee_stage_clamp_profile((int)profile) == (int)DSEE_PROFILE_OFF)
        return DSEE_MODE_OFF;
    int up = dsee_stage_clamp_upsample((int)upsample);
    if (up == (int)DSEE_UPSAMPLE_4X)
        return DSEE_MODE_HX_4X;
    if (up == (int)DSEE_UPSAMPLE_2X)
        return DSEE_MODE_HX_2X;
    return DSEE_MODE_F76;
}

bool dsee_stage_codec_supported(const char *codec)
{
    if (!codec || !codec[0])
        return false;
    return strcasecmp(codec, "mp3") == 0 ||
           strcasecmp(codec, "mp2") == 0 ||
           strcasecmp(codec, "aac") == 0 ||
           strcasecmp(codec, "libfdk_aac") == 0 ||
           strcasecmp(codec, "wmav1") == 0 ||
           strcasecmp(codec, "wmav2") == 0 ||
           strcasecmp(codec, "wmapro") == 0;
}

unsigned int dsee_stage_plan_rates(dsee_mode_t mode, const char *codec,
                                   int src_rate, bool is_bluetooth,
                                   bool legacy_decoder,
                                   unsigned int *dec_rate_out,
                                   dsee_mode_t *eff_mode_out,
                                   const char **reason_out)
{
    mode = (dsee_mode_t)dsee_stage_clamp_mode((int)mode);
    if (dec_rate_out)
        *dec_rate_out = 0;
    if (eff_mode_out)
        *eff_mode_out = DSEE_MODE_OFF;

    if (mode == DSEE_MODE_OFF) {
        if (reason_out) *reason_out = "off";
        return 0;
    }
    if (legacy_decoder) {
        if (reason_out) *reason_out = "legacy_dec";
        return 0;
    }
    if (!dsee_stage_codec_supported(codec)) {
        if (reason_out) *reason_out = "codec_unsup";
        return 0;
    }
    if (src_rate < 22050) {
        if (reason_out) *reason_out = "low_src_rate";
        return 0;
    }
    if (src_rate > 48000) {
        if (reason_out) *reason_out = "high_src_rate";
        return 0;
    }

    unsigned int base_rate = (src_rate % 4000 != 0) ? 44100U : 48000U;
    if (dec_rate_out)
        *dec_rate_out = base_rate;

    if (mode == DSEE_MODE_HX_4X) {
        if (!is_bluetooth) {
            if (eff_mode_out) *eff_mode_out = DSEE_MODE_HX_4X;
            if (reason_out) *reason_out = "ok_4x";
            return base_rate * 4U;
        }
        if (eff_mode_out) *eff_mode_out = DSEE_MODE_F76;
        if (reason_out) *reason_out = "bt_no_upsample";
        return base_rate;
    }

    if (mode == DSEE_MODE_HX_2X) {
        if (!is_bluetooth) {
            if (eff_mode_out) *eff_mode_out = DSEE_MODE_HX_2X;
            if (reason_out) *reason_out = "ok_2x";
            return base_rate * 2U;
        }
        if (eff_mode_out) *eff_mode_out = DSEE_MODE_F76;
        if (reason_out) *reason_out = "bt_no_upsample";
        return base_rate;
    }

    if (eff_mode_out) *eff_mode_out = DSEE_MODE_F76;
    if (reason_out) *reason_out = "ok_f76";
    return base_rate;
}

static void reset_dsp_state(dsee_stage_t *st)
{
    memset(st->ring0, 0, sizeof(st->ring0));
    memset(st->ring1, 0, sizeof(st->ring1));
    memset(st->hist0, 0, sizeof(st->hist0));
    memset(st->hist1, 0, sizeof(st->hist1));
    st->lag = 0;
    st->hidx = 0;
    st->carry_frames = 0;
    st->fade_pos = 0;
    st->fade_active = true;
}

static void apply_fade_in(dsee_stage_t *st, int32_t *pcm, unsigned int frames)
{
    if (!st->fade_active || frames == 0)
        return;
    for (unsigned int i = 0; i < frames; ++i) {
        if (st->fade_pos >= DSEE_FADE_FRAMES) {
            st->fade_active = false;
            return;
        }
        uint32_t gain_q16 = ((st->fade_pos + 1U) * 65536U) / DSEE_FADE_FRAMES;
        pcm[2U * i] = (int32_t)(((int64_t)pcm[2U * i] * (int64_t)gain_q16) >> 16);
        pcm[2U * i + 1U] = (int32_t)(((int64_t)pcm[2U * i + 1U] * (int64_t)gain_q16) >> 16);
        st->fade_pos++;
    }
    if (st->fade_pos >= DSEE_FADE_FRAMES)
        st->fade_active = false;
}

dsee_stage_t *dsee_stage_create(void)
{
    dsee_stage_t *st = calloc(1, sizeof(*st));
    if (!st)
        return NULL;
    st->mem_size = dsee_mem_size();
    if (st->mem_size <= 0) {
        free(st);
        return NULL;
    }
    st->mem = calloc(1, (size_t)st->mem_size);
    if (!st->mem) {
        free(st);
        return NULL;
    }
    st->level = 16;
    set_reason(st->bypass_reason, sizeof(st->bypass_reason), "off", NULL);
    return st;
}

void dsee_stage_destroy(dsee_stage_t *st)
{
    if (!st)
        return;
    free(st->mem);
    free(st);
}

bool dsee_stage_configure(dsee_stage_t *st, const dsee_stage_cfg_t *cfg,
                          const char **reason_out)
{
    if (!st) {
        if (reason_out) *reason_out = "no_stage";
        return false;
    }

    st->active = false;
    st->forced_bypass = false;
    st->eff_mode = DSEE_MODE_OFF;
    st->level = 16;
    st->level_override = 0;
    st->rs_out = 0;
    reset_dsp_state(st);
    st->fade_active = false;

    if (!cfg || dsee_stage_clamp_profile((int)cfg->profile) == (int)DSEE_PROFILE_OFF) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "off", reason_out);
        return false;
    }

    unsigned int planned_dec = 0;
    dsee_mode_t planned_eff = DSEE_MODE_OFF;
    const char *reason = "off";
    unsigned int planned_out = dsee_stage_plan_rates(
        cfg->user_mode, cfg->codec, cfg->src_rate,
        cfg->is_bluetooth, cfg->legacy_decoder,
        &planned_dec, &planned_eff, &reason);
    if (planned_out == 0) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), reason, reason_out);
        return false;
    }

    /* Validate actual audio_out & decoder rates (handle DAC fallback cleanly). */
    bool valid_base = (cfg->dec_rate == 44100 || cfg->dec_rate == 48000);
    if (planned_eff == DSEE_MODE_HX_4X) {
        if (valid_base && cfg->out_rate == cfg->dec_rate * 4) {
            reason = "ok_4x";
        } else if (valid_base && cfg->out_rate == cfg->dec_rate * 2) {
            planned_eff = DSEE_MODE_HX_2X;
            reason = "dac_fallback_2x";
        } else if (valid_base && cfg->out_rate == cfg->dec_rate) {
            planned_eff = DSEE_MODE_F76;
            reason = cfg->is_bluetooth ? "bt_no_upsample" : "dac_fallback";
        } else {
            set_reason(st->bypass_reason, sizeof(st->bypass_reason), "rate_mismatch", reason_out);
            return false;
        }
    } else if (planned_eff == DSEE_MODE_HX_2X) {
        if (valid_base && cfg->out_rate == cfg->dec_rate * 2) {
            reason = "ok_2x";
        } else if (valid_base && cfg->out_rate == cfg->dec_rate) {
            planned_eff = DSEE_MODE_F76;
            reason = cfg->is_bluetooth ? "bt_no_upsample" : "dac_fallback";
        } else {
            set_reason(st->bypass_reason, sizeof(st->bypass_reason), "rate_mismatch", reason_out);
            return false;
        }
    } else {
        if (!valid_base || cfg->out_rate != cfg->dec_rate) {
            set_reason(st->bypass_reason, sizeof(st->bypass_reason), "rate_mismatch", reason_out);
            return false;
        }
    }

    /*
     * Avoid cross-family accidental upsampling in open_source.c work_rates():
     * e.g. 44.1k MP3 playing on 48k BT device must pass facts.rate = 48000.
     * Same-family (e.g. 24k/32k -> 48k) keeps true src_rate for codebook choice.
     */
    int src_family = (cfg->src_rate % 4000 != 0) ? 44100 : 48000;
    int facts_rate = (src_family == cfg->dec_rate) ? cfg->src_rate : cfg->out_rate;

    int kbps = (cfg->bit_rate_bps > 0) ? (cfg->bit_rate_bps / 1000) : 128;
    if (kbps < 32) kbps = 32;
    if (kbps > 320) kbps = 320;
    if (cfg->src_channels == 1) {
        kbps *= 2;
        if (kbps > 320) kbps = 320;
    }

    DseeMediaFacts facts;
    memset(&facts, 0, sizeof(facts));
    facts.rate = facts_rate;
    facts.channels = 2; /* ff_dec always outputs stereo interleaved S32_LE */
    facts.bits = 16;    /* reference depth so dsee_heq_gain() stays active */
    facts.bit_rate = kbps * 1000;
    facts.path_has_cbr = 1;
    if (cfg->codec) {
        size_t clen = strlen(cfg->codec);
        if (clen >= sizeof(facts.codec_name))
            clen = sizeof(facts.codec_name) - 1U;
        memcpy(facts.codec_name, cfg->codec, clen);
    }

    dsee_set_heq_enabled(1);
    dsee_set_f80_override(0);
    dsee_set_level_override(0);

    DseeSource src;
    if (dsee_fill_source(&facts, cfg->out_rate, 24, 1, &src) != 0) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "codec_unsup", reason_out);
        return false;
    }

    DseeCfg dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    if (dsee_open_source(st->mem, st->mem_size, &src, &dcfg) != 0) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "open_fail", reason_out);
        return false;
    }

    if (dcfg.src != cfg->dec_rate || dcfg.dst != cfg->out_rate ||
        dcfg.rs_in != (int)DSEE_STAGE_HOP_FRAMES || dcfg.rs_out <= 0 ||
        (dcfg.rs_out != (int)DSEE_STAGE_HOP_FRAMES &&
         dcfg.rs_out != (int)(DSEE_STAGE_HOP_FRAMES * 2U) &&
         dcfg.rs_out != (int)(DSEE_STAGE_HOP_FRAMES * 4U))) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "cfg_mismatch", reason_out);
        return false;
    }

    if (dcfg.f76 == 0) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "codebook_off", reason_out);
        return false;
    }

    uint32_t lv = 16;
    memcpy(&lv, st->mem + 64, 4);
    int want_override = 0;
    if (cfg->profile == DSEE_PROFILE_VOICE && lv < (uint32_t)DSEE_STAGE_VOICE_MIN_LEVEL)
        want_override = DSEE_STAGE_VOICE_MIN_LEVEL;
    else if (cfg->profile == DSEE_PROFILE_STRONG && lv > (uint32_t)DSEE_STAGE_STRONG_LEVEL)
        want_override = DSEE_STAGE_STRONG_LEVEL;

    int applied_override = 0;
    if (want_override != 0) {
        dsee_set_heq_enabled(1);
        dsee_set_f80_override(0);
        dsee_set_level_override(want_override);
        memset(&dcfg, 0, sizeof(dcfg));
        int rc = dsee_open_source(st->mem, st->mem_size, &src, &dcfg);
        dsee_set_level_override(0);
        if (rc != 0) {
            set_reason(st->bypass_reason, sizeof(st->bypass_reason), "open_fail", reason_out);
            return false;
        }
        if (dcfg.src != cfg->dec_rate || dcfg.dst != cfg->out_rate ||
            dcfg.rs_in != (int)DSEE_STAGE_HOP_FRAMES || dcfg.rs_out <= 0 ||
            (dcfg.rs_out != (int)DSEE_STAGE_HOP_FRAMES &&
             dcfg.rs_out != (int)(DSEE_STAGE_HOP_FRAMES * 2U) &&
             dcfg.rs_out != (int)(DSEE_STAGE_HOP_FRAMES * 4U))) {
            set_reason(st->bypass_reason, sizeof(st->bypass_reason), "cfg_mismatch", reason_out);
            return false;
        }
        if (dcfg.f76 == 0) {
            set_reason(st->bypass_reason, sizeof(st->bypass_reason), "codebook_off", reason_out);
            return false;
        }
        memcpy(&lv, st->mem + 64, 4);
        applied_override = want_override;
    }

    if (dsee_heq_delays(dcfg.src, st->delay) != 0) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "heq_fail", reason_out);
        return false;
    }
    float gf = 0.f;
    if (dsee_heq_gain(16, &gf) != 0) {
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "heq_fail", reason_out);
        return false;
    }

    st->source = src;
    st->dcfg = dcfg;
    st->gain = (double)gf;
    st->rs_out = dcfg.rs_out;
    st->level = (int)lv;
    st->level_override = applied_override;
    if (dcfg.f80 != 0 && dcfg.rs_out == (int)(DSEE_STAGE_HOP_FRAMES * 4U))
        st->eff_mode = DSEE_MODE_HX_4X;
    else if (dcfg.f80 != 0 && dcfg.rs_out == (int)(DSEE_STAGE_HOP_FRAMES * 2U))
        st->eff_mode = DSEE_MODE_HX_2X;
    else
        st->eff_mode = DSEE_MODE_F76;
    st->active = true;
    reset_dsp_state(st);
    set_reason(st->bypass_reason, sizeof(st->bypass_reason), reason, reason_out);
    return true;
}

bool dsee_stage_is_active(const dsee_stage_t *st)
{
    return st && st->active && !st->forced_bypass;
}

dsee_mode_t dsee_stage_effective_mode(const dsee_stage_t *st)
{
    return (st && st->active && !st->forced_bypass) ? st->eff_mode : DSEE_MODE_OFF;
}

int dsee_stage_level(const dsee_stage_t *st)
{
    return st ? st->level : 16;
}

const char *dsee_stage_bypass_reason(const dsee_stage_t *st)
{
    return st ? st->bypass_reason : "no_stage";
}

static int run_one_hop(dsee_stage_t *st, const int32_t *in_hop, int32_t *out_hop)
{
    int rc = dsee_process_i32_s32(st->mem, st->ring0, st->ring1, st->hist0, st->hist1,
                                  &st->lag, &st->hidx, st->delay, st->gain, in_hop,
                                  1, (int)(DSEE_STAGE_HOP_FRAMES * 2U),
                                  st->rs_out * 2, (int)DSEE_STAGE_HOP_FRAMES,
                                  st->rs_out, out_hop);
    if (rc != 0)
        return rc;
    apply_fade_in(st, out_hop, (unsigned int)st->rs_out);
    return 0;
}

int dsee_stage_process(dsee_stage_t *st, const int32_t *in_pcm,
                       unsigned int in_frames, int32_t *out_pcm,
                       unsigned int out_cap_frames,
                       unsigned int *out_frames_out)
{
    if (out_frames_out)
        *out_frames_out = 0;
    if (!st || !out_pcm || (in_frames > 0 && !in_pcm))
        return -1;

    if (!st->active || st->forced_bypass) {
        if (in_frames > out_cap_frames)
            return -1;
        if (in_frames > 0) {
            memcpy(out_pcm, in_pcm, (size_t)in_frames * 2U * sizeof(int32_t));
            apply_fade_in(st, out_pcm, in_frames);
        }
        if (out_frames_out)
            *out_frames_out = in_frames;
        return 0;
    }

    unsigned int pos = 0;
    unsigned int written = 0;
    const unsigned int hop_out = (unsigned int)st->rs_out;

    while (pos < in_frames) {
        if (st->carry_frames > 0) {
            unsigned int need = DSEE_STAGE_HOP_FRAMES - st->carry_frames;
            unsigned int avail = in_frames - pos;
            unsigned int take = (avail < need) ? avail : need;
            memcpy(st->carry + (size_t)st->carry_frames * 2U,
                   in_pcm + (size_t)pos * 2U,
                   (size_t)take * 2U * sizeof(int32_t));
            st->carry_frames += take;
            pos += take;
            if (st->carry_frames < DSEE_STAGE_HOP_FRAMES)
                break;
            if (written + hop_out > out_cap_frames)
                return -1;
            if (run_one_hop(st, st->carry, out_pcm + (size_t)written * 2U) != 0)
                return -1;
            written += hop_out;
            st->carry_frames = 0;
        } else if (in_frames - pos >= DSEE_STAGE_HOP_FRAMES) {
            if (written + hop_out > out_cap_frames)
                return -1;
            if (run_one_hop(st, in_pcm + (size_t)pos * 2U,
                            out_pcm + (size_t)written * 2U) != 0)
                return -1;
            written += hop_out;
            pos += DSEE_STAGE_HOP_FRAMES;
        } else {
            unsigned int rem = in_frames - pos;
            memcpy(st->carry, in_pcm + (size_t)pos * 2U,
                   (size_t)rem * 2U * sizeof(int32_t));
            st->carry_frames = rem;
            pos += rem;
        }
    }

    if (out_frames_out)
        *out_frames_out = written;
    return 0;
}

void dsee_stage_reset(dsee_stage_t *st)
{
    if (!st)
        return;
    st->carry_frames = 0;
    if (!st->active || st->forced_bypass) {
        st->fade_pos = 0;
        st->fade_active = st->forced_bypass;
        return;
    }

    dsee_set_heq_enabled(1);
    dsee_set_f80_override(0);
    dsee_set_level_override(st->level_override);
    DseeCfg dcfg;
    memset(&dcfg, 0, sizeof(dcfg));
    int rc = dsee_open_source(st->mem, st->mem_size, &st->source, &dcfg);
    dsee_set_level_override(0);
    if (rc != 0) {
        st->active = false;
        st->eff_mode = DSEE_MODE_OFF;
        set_reason(st->bypass_reason, sizeof(st->bypass_reason), "reset_fail", NULL);
        return;
    }
    st->dcfg = dcfg;
    reset_dsp_state(st);
}

int dsee_stage_flush(dsee_stage_t *st, int32_t *out_pcm,
                     unsigned int out_cap_frames,
                     unsigned int *out_frames_out)
{
    if (out_frames_out)
        *out_frames_out = 0;
    if (!st || !out_pcm)
        return -1;
    if (!st->active || st->forced_bypass)
        return 0;

    unsigned int written = 0;
    const unsigned int hop_out = (unsigned int)st->rs_out;
    int32_t zeros[DSEE_STAGE_HOP_FRAMES * 2U];
    memset(zeros, 0, sizeof(zeros));

    if (st->carry_frames > 0) {
        memset(st->carry + (size_t)st->carry_frames * 2U, 0,
               (size_t)(DSEE_STAGE_HOP_FRAMES - st->carry_frames) * 2U * sizeof(int32_t));
        if (written + hop_out > out_cap_frames)
            return -1;
        if (run_one_hop(st, st->carry, out_pcm + (size_t)written * 2U) != 0)
            return -1;
        written += hop_out;
        st->carry_frames = 0;
    }

    for (unsigned int h = 0; h < DSEE_FLUSH_HOPS; ++h) {
        if (written + hop_out > out_cap_frames)
            return -1;
        if (run_one_hop(st, zeros, out_pcm + (size_t)written * 2U) != 0)
            return -1;
        written += hop_out;
    }

    if (out_frames_out)
        *out_frames_out = written;
    return 0;
}

void dsee_stage_force_bypass(dsee_stage_t *st, const char *reason)
{
    if (!st)
        return;
    st->forced_bypass = true;
    st->carry_frames = 0;
    st->fade_pos = 0;
    st->fade_active = true;
    set_reason(st->bypass_reason, sizeof(st->bypass_reason),
               reason ? reason : "forced_bypass", NULL);
}
