#include "dsee_stage.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void gen_stereo(int32_t *pcm, unsigned int frames, uint32_t seed, int mono_dup)
{
    uint32_t r = seed;
    int32_t lp0 = 0, lp1 = 0;
    for (unsigned int i = 0; i < frames; ++i) {
        r = r * 1103515245u + 12345u;
        int32_t n0 = (int32_t)((r >> 1) & 0x3fffffffu) - 0x20000000;
        r = r * 1103515245u + 12345u;
        int32_t n1 = (int32_t)((r >> 1) & 0x3fffffffu) - 0x20000000;
        lp0 += (n0 - lp0) >> 3;
        lp1 += (n1 - lp1) >> 3;
        pcm[2U * i] = lp0 >> 2;
        pcm[2U * i + 1U] = mono_dup ? (lp0 >> 2) : (lp1 >> 2);
    }
}

static void test_chunked_vs_whole(dsee_mode_t mode, int src_rate, int dec_rate, int out_rate,
                                  const char *codec, int bps)
{
    const unsigned int total_in = 1536U; /* 12 hops */
    const unsigned int mult = (unsigned int)(out_rate / dec_rate);
    const unsigned int total_out = total_in * mult;

    int32_t *in_pcm = malloc(total_in * 2U * sizeof(int32_t));
    int32_t *whole_out = calloc(total_out * 2U, sizeof(int32_t));
    int32_t *chunk_out = calloc(total_out * 2U, sizeof(int32_t));
    assert(in_pcm && whole_out && chunk_out);
    gen_stereo(in_pcm, total_in, 0x13579bdfu + (uint32_t)out_rate, 0);

    dsee_stage_t *a = dsee_stage_create();
    dsee_stage_t *b = dsee_stage_create();
    assert(a && b);

    dsee_stage_cfg_t cfg = {
        .user_mode = mode,
        .profile = DSEE_PROFILE_STANDARD,
        .codec = codec,
        .src_rate = src_rate,
        .src_channels = 2,
        .bit_rate_bps = bps,
        .dec_rate = dec_rate,
        .out_rate = out_rate,
        .is_bluetooth = false,
        .legacy_decoder = false,
    };
    const char *reason = NULL;
    assert(dsee_stage_configure(a, &cfg, &reason));
    assert(dsee_stage_configure(b, &cfg, &reason));
    assert(dsee_stage_effective_mode(a) == mode);

    unsigned int wgot = 0;
    assert(dsee_stage_process(a, in_pcm, total_in, whole_out, total_out, &wgot) == 0);
    assert(wgot == total_out);

    static const unsigned int chunks[] = {1, 7, 37, 127, 128, 129, 512, 63, 200, 332};
    unsigned int in_pos = 0, out_pos = 0, ci = 0;
    while (in_pos < total_in) {
        unsigned int take = chunks[ci % (sizeof(chunks) / sizeof(chunks[0]))];
        ci++;
        if (take > total_in - in_pos)
            take = total_in - in_pos;
        int32_t tmp[DSEE_STAGE_OUT_MAX_FRAMES * 2U];
        unsigned int got = 0;
        assert(dsee_stage_process(b, in_pcm + in_pos * 2U, take, tmp,
                                  DSEE_STAGE_OUT_MAX_FRAMES, &got) == 0);
        assert(out_pos + got <= total_out);
        if (got > 0)
            memcpy(chunk_out + out_pos * 2U, tmp, got * 2U * sizeof(int32_t));
        in_pos += take;
        out_pos += got;
    }
    assert(out_pos == total_out);
    assert(memcmp(whole_out, chunk_out, total_out * 2U * sizeof(int32_t)) == 0);

    dsee_stage_destroy(a);
    dsee_stage_destroy(b);
    free(in_pcm);
    free(whole_out);
    free(chunk_out);
}

static void test_mono_bitrate_double(void)
{
    dsee_stage_t *st = dsee_stage_create();
    assert(st);
    dsee_stage_cfg_t cfg = {
        .user_mode = DSEE_MODE_F76,
        .profile = DSEE_PROFILE_STANDARD,
        .codec = "mp3",
        .src_rate = 44100,
        .src_channels = 1,
        .bit_rate_bps = 64000, /* doubled to 128k -> level 10 */
        .dec_rate = 44100,
        .out_rate = 44100,
        .is_bluetooth = false,
        .legacy_decoder = false,
    };
    assert(dsee_stage_configure(st, &cfg, NULL));
    assert(dsee_stage_level(st) == 10);

    int32_t in_pcm[512 * 2], out_pcm[DSEE_STAGE_OUT_MAX_FRAMES * 2];
    gen_stereo(in_pcm, 512, 42u, 1);
    unsigned int got = 0;
    assert(dsee_stage_process(st, in_pcm, 512, out_pcm, DSEE_STAGE_OUT_MAX_FRAMES, &got) == 0);
    assert(got == 512);
    for (unsigned int i = 0; i < got; ++i)
        assert(out_pcm[2U * i] == out_pcm[2U * i + 1U]);

    dsee_stage_destroy(st);
    printf("PASS: mono bitrate doubling & stereo L/R identity\n");
}

static void test_reset_determinism_and_flush(void)
{
    dsee_stage_t *st = dsee_stage_create();
    assert(st);
    dsee_stage_cfg_t cfg = {
        .user_mode = DSEE_MODE_HX_2X,
        .profile = DSEE_PROFILE_STANDARD,
        .codec = "aac",
        .src_rate = 48000,
        .src_channels = 2,
        .bit_rate_bps = 64000,
        .dec_rate = 48000,
        .out_rate = 96000,
        .is_bluetooth = false,
        .legacy_decoder = false,
    };
    assert(dsee_stage_configure(st, &cfg, NULL));

    int32_t in_pcm[512 * 2], out1[DSEE_STAGE_OUT_MAX_FRAMES * 2], out2[DSEE_STAGE_OUT_MAX_FRAMES * 2];
    gen_stereo(in_pcm, 512, 777u, 0);
    unsigned int g1 = 0, g2 = 0, gf = 0;
    assert(dsee_stage_process(st, in_pcm, 512, out1, DSEE_STAGE_OUT_MAX_FRAMES, &g1) == 0);
    assert(g1 == 1024);

    /* Leave 33 residual frames in carry buffer and flush */
    assert(dsee_stage_process(st, in_pcm, 33, out2, DSEE_STAGE_OUT_MAX_FRAMES, &g2) == 0);
    assert(g2 == 0);
    assert(dsee_stage_flush(st, out2, DSEE_STAGE_OUT_MAX_FRAMES, &gf) == 0);
    assert(gf == 3U * 256U); /* 1 padded carry hop + 2 zero flush hops */

    /* Reset and verify identical output to cold start */
    dsee_stage_reset(st);
    assert(dsee_stage_process(st, in_pcm, 512, out2, DSEE_STAGE_OUT_MAX_FRAMES, &g2) == 0);
    assert(g2 == g1);
    assert(memcmp(out1, out2, g1 * 2U * sizeof(int32_t)) == 0);

    dsee_stage_destroy(st);
    printf("PASS: reset determinism & flush (768 frames)\n");
}

static void test_bypass_matrix_and_bt_fallback(void)
{
    unsigned int dec_r = 0;
    dsee_mode_t eff = DSEE_MODE_OFF;
    const char *why = NULL;

    assert(dsee_stage_plan_rates(DSEE_MODE_OFF, "mp3", 44100, false, false, &dec_r, &eff, &why) == 0);
    assert(strcmp(why, "off") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_F76, "mp3", 44100, false, true, &dec_r, &eff, &why) == 0);
    assert(strcmp(why, "legacy_dec") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_F76, "opus", 48000, false, false, &dec_r, &eff, &why) == 0);
    assert(strcmp(why, "codec_unsup") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_F76, "vorbis", 44100, false, false, &dec_r, &eff, &why) == 0);
    assert(strcmp(why, "codec_unsup") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_F76, "flac", 44100, false, false, &dec_r, &eff, &why) == 0);
    assert(strcmp(why, "codec_unsup") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_F76, "mp3", 16000, false, false, &dec_r, &eff, &why) == 0);
    assert(strcmp(why, "low_src_rate") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_F76, "mp3", 96000, false, false, &dec_r, &eff, &why) == 0);
    assert(strcmp(why, "high_src_rate") == 0);

    /* Wired 2x */
    assert(dsee_stage_plan_rates(DSEE_MODE_HX_2X, "mp3", 44100, false, false, &dec_r, &eff, &why) == 88200);
    assert(dec_r == 44100 && eff == DSEE_MODE_HX_2X);
    assert(dsee_stage_plan_rates(DSEE_MODE_HX_2X, "aac", 48000, false, false, &dec_r, &eff, &why) == 96000);
    assert(dec_r == 48000 && eff == DSEE_MODE_HX_2X);

    /* Bluetooth downgrades 2x and 4x -> F76 same-rate */
    assert(dsee_stage_plan_rates(DSEE_MODE_HX_2X, "mp3", 44100, true, false, &dec_r, &eff, &why) == 44100);
    assert(dec_r == 44100 && eff == DSEE_MODE_F76 && strcmp(why, "bt_no_upsample") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_HX_4X, "aac", 48000, false, false, &dec_r, &eff, &why) == 192000);
    assert(dec_r == 48000 && eff == DSEE_MODE_HX_4X && strcmp(why, "ok_4x") == 0);
    assert(dsee_stage_plan_rates(DSEE_MODE_HX_4X, "mp3", 44100, true, false, &dec_r, &eff, &why) == 44100);
    assert(dec_r == 44100 && eff == DSEE_MODE_F76 && strcmp(why, "bt_no_upsample") == 0);

    dsee_stage_t *st = dsee_stage_create();
    assert(st);

    /* 22050 Hz 32k MP3 -> codebook disables F76 */
    dsee_stage_cfg_t low22 = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_STANDARD, .codec = "mp3", .src_rate = 22050, .src_channels = 2,
        .bit_rate_bps = 32000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(!dsee_stage_configure(st, &low22, &why));
    assert(strcmp(why, "codebook_off") == 0);

    /* Cross-family BT: 44.1k MP3 on 48k BT device must NOT upsample to 88.2k */
    dsee_stage_cfg_t xfam_bt = {
        .user_mode = DSEE_MODE_HX_2X, .profile = DSEE_PROFILE_STANDARD, .codec = "mp3", .src_rate = 44100, .src_channels = 2,
        .bit_rate_bps = 128000, .dec_rate = 48000, .out_rate = 48000, .is_bluetooth = true,
    };
    assert(dsee_stage_configure(st, &xfam_bt, &why));
    assert(dsee_stage_effective_mode(st) == DSEE_MODE_F76);
    assert(strcmp(why, "bt_no_upsample") == 0);

    /* DAC fallback from 88.2k -> 44.1k wired, and 176.4k -> 88.2k / 44.1k wired */
    dsee_stage_cfg_t dac_fb = {
        .user_mode = DSEE_MODE_HX_2X, .profile = DSEE_PROFILE_STANDARD, .codec = "mp3", .src_rate = 44100, .src_channels = 2,
        .bit_rate_bps = 128000, .dec_rate = 44100, .out_rate = 44100, .is_bluetooth = false,
    };
    assert(dsee_stage_configure(st, &dac_fb, &why));
    assert(dsee_stage_effective_mode(st) == DSEE_MODE_F76);
    assert(strcmp(why, "dac_fallback") == 0);

    dsee_stage_cfg_t dac_fb_4x2x = dac_fb;
    dac_fb_4x2x.user_mode = DSEE_MODE_HX_4X;
    dac_fb_4x2x.out_rate = 88200;
    assert(dsee_stage_configure(st, &dac_fb_4x2x, &why));
    assert(dsee_stage_effective_mode(st) == DSEE_MODE_HX_2X);
    assert(strcmp(why, "dac_fallback_2x") == 0);

    dsee_stage_cfg_t dac_fb_4x1x = dac_fb;
    dac_fb_4x1x.user_mode = DSEE_MODE_HX_4X;
    dac_fb_4x1x.out_rate = 44100;
    assert(dsee_stage_configure(st, &dac_fb_4x1x, &why));
    assert(dsee_stage_effective_mode(st) == DSEE_MODE_F76);
    assert(strcmp(why, "dac_fallback") == 0);

    dsee_stage_destroy(st);
    printf("PASS: bypass matrix, BT downgrade, cross-family safety & DAC fallback\n");
}

static void test_force_bypass_ramp(void)
{
    dsee_stage_t *st = dsee_stage_create();
    assert(st);
    dsee_stage_cfg_t cfg = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_STANDARD, .codec = "mp3", .src_rate = 44100, .src_channels = 2,
        .bit_rate_bps = 128000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(dsee_stage_configure(st, &cfg, NULL));
    assert(dsee_stage_is_active(st));

    dsee_stage_force_bypass(st, "cpu_overload");
    assert(!dsee_stage_is_active(st));
    assert(strcmp(dsee_stage_bypass_reason(st), "cpu_overload") == 0);

    int32_t in_pcm[256 * 2], out_pcm[256 * 2];
    for (unsigned int i = 0; i < 256U * 2U; ++i)
        in_pcm[i] = 100000000;

    unsigned int got = 0;
    assert(dsee_stage_process(st, in_pcm, 256, out_pcm, 256, &got) == 0);
    assert(got == 256);
    assert(out_pcm[0] < in_pcm[0] / 32);           /* ramped from ~0 */
    assert(out_pcm[127 * 2] == in_pcm[127 * 2]);   /* full level at end of ramp */
    assert(out_pcm[200 * 2] == in_pcm[200 * 2]);   /* bit-exact passthrough after ramp */

    /* reset keeps forced_bypass sticky until next configure() */
    dsee_stage_reset(st);
    assert(!dsee_stage_is_active(st));

    dsee_stage_destroy(st);
    printf("PASS: force_bypass ramp & sticky reset\n");
}

static void test_voice_profile_level_clamp(void)
{
    dsee_stage_t *st = dsee_stage_create();
    assert(st);
    const char *why = NULL;

    /* 0. Helper mapping */
    assert(dsee_stage_effective_user_mode(DSEE_PROFILE_OFF, DSEE_UPSAMPLE_2X) == DSEE_MODE_OFF);
    assert(dsee_stage_effective_user_mode(DSEE_PROFILE_OFF, DSEE_UPSAMPLE_4X) == DSEE_MODE_OFF);
    assert(dsee_stage_effective_user_mode(DSEE_PROFILE_VOICE, DSEE_UPSAMPLE_OFF) == DSEE_MODE_F76);
    assert(dsee_stage_effective_user_mode(DSEE_PROFILE_VOICE, DSEE_UPSAMPLE_2X) == DSEE_MODE_HX_2X);
    assert(dsee_stage_effective_user_mode(DSEE_PROFILE_STANDARD, DSEE_UPSAMPLE_2X) == DSEE_MODE_HX_2X);
    assert(dsee_stage_effective_user_mode(DSEE_PROFILE_STRONG, DSEE_UPSAMPLE_4X) == DSEE_MODE_HX_4X);

    /* 1. AAC 64k 44.1k: standard -> lv=8, voice -> lv=11 */
    dsee_stage_cfg_t aac44_std = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_STANDARD,
        .codec = "aac", .src_rate = 44100, .src_channels = 2,
        .bit_rate_bps = 64000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(dsee_stage_configure(st, &aac44_std, &why));
    assert(dsee_stage_level(st) == 8);

    dsee_stage_cfg_t aac44_voice = aac44_std;
    aac44_voice.profile = DSEE_PROFILE_VOICE;
    assert(dsee_stage_configure(st, &aac44_voice, &why));
    assert(dsee_stage_level(st) == DSEE_STAGE_VOICE_MIN_LEVEL);

    /* 2. AAC 64k 48.0k + 2x: voice -> lv=11 AND eff_mode == 2x */
    dsee_stage_cfg_t aac48_v2x = {
        .user_mode = DSEE_MODE_HX_2X, .profile = DSEE_PROFILE_VOICE,
        .codec = "aac", .src_rate = 48000, .src_channels = 2,
        .bit_rate_bps = 64000, .dec_rate = 48000, .out_rate = 96000,
    };
    assert(dsee_stage_configure(st, &aac48_v2x, &why));
    assert(dsee_stage_level(st) == DSEE_STAGE_VOICE_MIN_LEVEL);
    assert(dsee_stage_effective_mode(st) == DSEE_MODE_HX_2X);

    /* 3. reset() preserves voice level=11 and produces bit-identical output */
    int32_t in_pcm[512 * 2], out1[DSEE_STAGE_OUT_MAX_FRAMES * 2], out2[DSEE_STAGE_OUT_MAX_FRAMES * 2];
    gen_stereo(in_pcm, 512, 99u, 0);
    unsigned int g1 = 0, g2 = 0;
    assert(dsee_stage_process(st, in_pcm, 512, out1, DSEE_STAGE_OUT_MAX_FRAMES, &g1) == 0);
    assert(g1 == 1024);
    dsee_stage_reset(st);
    assert(dsee_stage_level(st) == DSEE_STAGE_VOICE_MIN_LEVEL);
    assert(dsee_stage_process(st, in_pcm, 512, out2, DSEE_STAGE_OUT_MAX_FRAMES, &g2) == 0);
    assert(g2 == g1 && memcmp(out1, out2, g1 * 2U * sizeof(int32_t)) == 0);

    /* 4. MP3 320k 44.1k: standard -> lv=13, voice stays lv=13 */
    dsee_stage_cfg_t mp3_320 = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_STANDARD,
        .codec = "mp3", .src_rate = 44100, .src_channels = 2,
        .bit_rate_bps = 320000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(dsee_stage_configure(st, &mp3_320, &why));
    int std_lv = dsee_stage_level(st);
    assert(std_lv == 13);
    mp3_320.profile = DSEE_PROFILE_VOICE;
    assert(dsee_stage_configure(st, &mp3_320, &why));
    assert(dsee_stage_level(st) == 13);

    /* 5. MP3 22.05k 32k with voice still bypasses (codebook_off) */
    dsee_stage_cfg_t low22_v = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_VOICE,
        .codec = "mp3", .src_rate = 22050, .src_channels = 2,
        .bit_rate_bps = 32000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(!dsee_stage_configure(st, &low22_v, &why));
    assert(strcmp(why, "codebook_off") == 0);

    /* 6. Next standard AAC 64k returns lv=8 (no leaked global override) */
    assert(dsee_stage_configure(st, &aac44_std, &why));
    assert(dsee_stage_level(st) == 8);

    dsee_stage_destroy(st);
    printf("PASS: voice profile level clamp (>=11), 2x combo, reset & no override leak\n");
}

static void test_strong_profile_and_4x_flush(void)
{
    dsee_stage_t *st = dsee_stage_create();
    assert(st);
    const char *why = NULL;

    /* MP3 128k 44.1k: std -> lv=10, strong -> lv=8 */
    dsee_stage_cfg_t mp3_128 = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_STANDARD,
        .codec = "mp3", .src_rate = 44100, .src_channels = 2,
        .bit_rate_bps = 128000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(dsee_stage_configure(st, &mp3_128, &why));
    assert(dsee_stage_level(st) == 10);

    dsee_stage_cfg_t mp3_128_strong = mp3_128;
    mp3_128_strong.profile = DSEE_PROFILE_STRONG;
    assert(dsee_stage_configure(st, &mp3_128_strong, &why));
    assert(dsee_stage_level(st) == DSEE_STAGE_STRONG_LEVEL);

    /* MP3 320k 48k + 4x: std -> lv=12, strong -> lv=8 & HX_4X */
    dsee_stage_cfg_t mp3_320_4x = {
        .user_mode = DSEE_MODE_HX_4X, .profile = DSEE_PROFILE_STANDARD,
        .codec = "mp3", .src_rate = 48000, .src_channels = 2,
        .bit_rate_bps = 320000, .dec_rate = 48000, .out_rate = 192000,
    };
    assert(dsee_stage_configure(st, &mp3_320_4x, &why));
    assert(dsee_stage_level(st) == 12);
    assert(dsee_stage_effective_mode(st) == DSEE_MODE_HX_4X);

    mp3_320_4x.profile = DSEE_PROFILE_STRONG;
    assert(dsee_stage_configure(st, &mp3_320_4x, &why));
    assert(dsee_stage_level(st) == DSEE_STAGE_STRONG_LEVEL);
    assert(dsee_stage_effective_mode(st) == DSEE_MODE_HX_4X);

    /* 4x flush (3 * 512 = 1536 frames) and reset determinism preserving lv=8 */
    int32_t *in_pcm = malloc(512U * 2U * sizeof(int32_t));
    int32_t *out1 = calloc(DSEE_STAGE_OUT_MAX_FRAMES * 2U, sizeof(int32_t));
    int32_t *out2 = calloc(DSEE_STAGE_OUT_MAX_FRAMES * 2U, sizeof(int32_t));
    assert(in_pcm && out1 && out2);
    gen_stereo(in_pcm, 512U, 2026u, 0);
    unsigned int g1 = 0, g2 = 0, gf = 0;
    assert(dsee_stage_process(st, in_pcm, 512U, out1, DSEE_STAGE_OUT_MAX_FRAMES, &g1) == 0);
    assert(g1 == 2048U);
    assert(dsee_stage_process(st, in_pcm, 17U, out2, DSEE_STAGE_OUT_MAX_FRAMES, &g2) == 0);
    assert(g2 == 0);
    assert(dsee_stage_flush(st, out2, DSEE_STAGE_OUT_MAX_FRAMES, &gf) == 0);
    assert(gf == 3U * 512U);
    dsee_stage_reset(st);
    assert(dsee_stage_level(st) == DSEE_STAGE_STRONG_LEVEL);
    assert(dsee_stage_process(st, in_pcm, 512U, out2, DSEE_STAGE_OUT_MAX_FRAMES, &g2) == 0);
    assert(g2 == g1 && memcmp(out1, out2, g1 * 2U * sizeof(int32_t)) == 0);
    free(in_pcm);
    free(out1);
    free(out2);

    /* AAC 64k 44.1k stays lv=8 under strong */
    dsee_stage_cfg_t aac64_s = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_STRONG,
        .codec = "aac", .src_rate = 44100, .src_channels = 2,
        .bit_rate_bps = 64000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(dsee_stage_configure(st, &aac64_s, &why));
    assert(dsee_stage_level(st) == 8);

    /* 22.05k 32k still codebook_off under strong */
    dsee_stage_cfg_t low22_s = {
        .user_mode = DSEE_MODE_F76, .profile = DSEE_PROFILE_STRONG,
        .codec = "mp3", .src_rate = 22050, .src_channels = 2,
        .bit_rate_bps = 32000, .dec_rate = 44100, .out_rate = 44100,
    };
    assert(!dsee_stage_configure(st, &low22_s, &why));
    assert(strcmp(why, "codebook_off") == 0);

    /* Next std MP3 128k returns lv=10 (no leaked global override) */
    assert(dsee_stage_configure(st, &mp3_128, &why));
    assert(dsee_stage_level(st) == 10);

    dsee_stage_destroy(st);
    printf("PASS: strong profile (lv=8), 4x flush (1536 frames), reset & no override leak\n");
}

int main(void)
{
    test_chunked_vs_whole(DSEE_MODE_F76, 44100, 44100, 44100, "mp3", 128000);
    test_chunked_vs_whole(DSEE_MODE_HX_2X, 44100, 44100, 88200, "mp3", 128000);
    test_chunked_vs_whole(DSEE_MODE_HX_2X, 48000, 48000, 96000, "aac", 64000);
    test_chunked_vs_whole(DSEE_MODE_HX_4X, 44100, 44100, 176400, "mp3", 128000);
    test_chunked_vs_whole(DSEE_MODE_HX_4X, 48000, 48000, 192000, "aac", 64000);
    printf("PASS: chunked vs whole 0-LSB (F76 + 2x 88.2k/96k + 4x 176.4k/192k)\n");

    test_mono_bitrate_double();
    test_reset_determinism_and_flush();
    test_bypass_matrix_and_bt_fallback();
    test_force_bypass_ramp();
    test_voice_profile_level_clamp();
    test_strong_profile_and_4x_flush();

    printf("ALL dsee_stage tests PASSED!\n");
    return 0;
}
