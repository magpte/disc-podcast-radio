#ifndef DISC_PR_FF_DEC_H
#define DISC_PR_FF_DEC_H

#include "stream_io.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    FFDEC_OK = 0,
    FFDEC_EOF = 1,
    FFDEC_ABORTED = 2,
    FFDEC_UNAVAILABLE = 3,
    FFDEC_ERR_IO = -1,
    FFDEC_ERR_DECODE = -2,
} ff_dec_status_t;

typedef bool (*ff_dec_abort_fn)(void *ctx);

typedef struct {
    char codec[32];
    int src_rate;
    int src_channels;
    int src_fmt;
    int bit_rate;       /* bps, 0 if unknown */
    int dst_rate;       /* 48000 */
    int duration_sec;   /* 0 if unknown/live */
    bool seekable;
    bool custom_avio;
    int64_t total_bytes;
} ff_dec_info_t;

typedef struct {
    char codec[32];
    uint64_t connect_ms;
    uint64_t first_byte_ms;
    uint64_t probe_ms;
    uint64_t bytes_read;
    uint64_t io_time_us;
    uint64_t demux_time_us;
    uint64_t decode_time_us;
    uint64_t swr_time_us;
    uint64_t packets_read;
    uint64_t frames_decoded;
    uint64_t pcm_frames_out;
    uint64_t decode_errors;
    uint32_t io_stalls;
    uint32_t http_reopens;
} ff_dec_stats_t;

typedef struct ff_dec ff_dec_t;

/*
 * Direct runtime dlopen wrapper for V2.73 firmware FFmpeg 4.2.2 libraries
 * (libavformat.so.58, libavcodec.so.58, libswresample.so.3, libavutil.so.56)
 * paired with our 50ms-interruptible stream_io AVIOContext.
 * Returns FFDEC_UNAVAILABLE if firmware libs/symbols are missing so caller
 * can fall back to libfiio_decoder.so.
 */
ff_dec_status_t ff_dec_open(ff_dec_t **out, const char *url, bool is_live,
                            ff_dec_abort_fn abort_cb, void *abort_ctx,
                            ff_dec_info_t *info);

/* Open from an already-opened stream_io_t (takes ownership of io even on error). */
ff_dec_status_t ff_dec_open_io(ff_dec_t **out, stream_io_t *io, const char *hint_url,
                               bool is_live, ff_dec_abort_fn abort_cb, void *abort_ctx,
                               ff_dec_info_t *info);

/* Configure target output sample rate (Hz); defaults to 48000. */
void ff_dec_set_output_rate(ff_dec_t *dec, int dst_rate);

/* Discard leading decoded audio after seek/byte-range jump to suppress priming glitches. */
void ff_dec_set_discard_ms(ff_dec_t *dec, unsigned int ms);

/* Decode interleaved stereo dst_rate S32_LE PCM into pcm_out (up to max_frames). */
ff_dec_status_t ff_dec_read(ff_dec_t *dec, int32_t *pcm_out,
                            unsigned int max_frames, unsigned int *frames_out);

/* Seek to target_ms using AVSEEK_FLAG_BACKWARD and flush codec/swr buffers. */
ff_dec_status_t ff_dec_seek(ff_dec_t *dec, int64_t target_ms, int64_t *actual_ms);

void ff_dec_get_stats(const ff_dec_t *dec, ff_dec_stats_t *stats);
const char *ff_dec_codec_name(const ff_dec_t *dec);
void ff_dec_close(ff_dec_t *dec);

#endif /* DISC_PR_FF_DEC_H */
