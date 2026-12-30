#ifndef DISC_PR_AUDIO_OUT_H
#define DISC_PR_AUDIO_OUT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct audio_out audio_out;
typedef bool (*audio_out_abort_fn)(void *ctx);

void audio_out_set_local(unsigned int card, unsigned int device);
void audio_out_set_bluetooth(const char *address);
bool audio_out_bluetooth_active(void);
unsigned int audio_out_route_version(void);

unsigned int audio_out_supported_wired_rate(unsigned int src_rate);
audio_out *audio_out_open(unsigned int rate);
audio_out *audio_out_open_ex(unsigned int rate, audio_out_abort_fn abort_cb, void *abort_ctx);
bool audio_out_is_bluetooth(const audio_out *out);
bool audio_out_local_unmute_pending(const audio_out *out);
void audio_out_trigger_fade_in(audio_out *out);
/* Smoothly ramp BT audio down to zero and append trailing digital silence without dropping the A2DP stream. */
void audio_out_soft_silence(audio_out *out, unsigned int silence_ms);
unsigned int audio_out_get_rate(const audio_out *out);
unsigned int audio_out_get_version(const audio_out *out);
void audio_out_sync_version(audio_out *out);
int audio_out_write(audio_out *out, const int32_t *frames, unsigned int count);
int audio_out_write_ex(audio_out *out, const int32_t *frames, unsigned int count,
                       audio_out_abort_fn abort_cb, void *abort_ctx);
int audio_out_reset(audio_out *out);
int audio_out_drain(audio_out *out);
typedef struct {
    unsigned int write_calls;
    unsigned int zero_returns;
    unsigned int pos_returns;
    unsigned int xrun_recoveries;
    int alsa_state;
    long alsa_avail;
    long alsa_delay;
    unsigned long alsa_appl;
    unsigned long alsa_hw;
} audio_out_stats_t;

void audio_out_get_and_reset_stats(audio_out *out, audio_out_stats_t *st);
int audio_out_query_alsa_state(audio_out *out);
void audio_out_close(audio_out *out);

#endif
