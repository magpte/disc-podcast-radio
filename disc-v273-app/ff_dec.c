#include "ff_dec.h"

#include "app.h"
#include "stream_io.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

#ifdef __mips__
/* Exact offsets verified by disassembling V2.73 firmware /usr/lib/libav*.so */
_Static_assert(sizeof(AVFormatContext) == 1376, "AVFormatContext size mismatch vs V2.73 libavformat.so.58");
_Static_assert(offsetof(AVFormatContext, pb) == 16, "AVFormatContext.pb mismatch");
_Static_assert(offsetof(AVFormatContext, nb_streams) == 24, "AVFormatContext.nb_streams mismatch");
_Static_assert(offsetof(AVFormatContext, streams) == 28, "AVFormatContext.streams mismatch");
_Static_assert(offsetof(AVFormatContext, url) == 1056, "AVFormatContext.url mismatch");
_Static_assert(offsetof(AVFormatContext, start_time) == 1064, "AVFormatContext.start_time mismatch");
_Static_assert(offsetof(AVFormatContext, duration) == 1072, "AVFormatContext.duration mismatch");
_Static_assert(offsetof(AVFormatContext, flags) == 1096, "AVFormatContext.flags mismatch");
_Static_assert(offsetof(AVFormatContext, interrupt_callback) == 1184, "AVFormatContext.interrupt_callback mismatch");
_Static_assert(offsetof(AVFormatContext, skip_initial_bytes) == 1256, "AVFormatContext.skip_initial_bytes mismatch");
_Static_assert(offsetof(AVFormatContext, probe_score) == 1276, "AVFormatContext.probe_score mismatch");
_Static_assert(offsetof(AVFormatContext, internal) == 1292, "AVFormatContext.internal mismatch");
_Static_assert(offsetof(AVFormatContext, opaque) == 1320, "AVFormatContext.opaque mismatch");
_Static_assert(offsetof(AVFormatContext, io_open) == 1352, "AVFormatContext.io_open mismatch");
_Static_assert(offsetof(AVFormatContext, io_close) == 1356, "AVFormatContext.io_close mismatch");
_Static_assert(offsetof(AVStream, codecpar) == 176, "AVStream.codecpar mismatch");
_Static_assert(offsetof(AVCodecParameters, bit_rate) == 24, "AVCodecParameters.bit_rate mismatch");
_Static_assert(offsetof(AVFrame, nb_samples) == 76, "AVFrame.nb_samples mismatch");
_Static_assert(offsetof(AVFrame, format) == 80, "AVFrame.format mismatch");
_Static_assert(offsetof(AVFrame, sample_rate) == 232, "AVFrame.sample_rate mismatch");
_Static_assert(offsetof(AVFrame, channel_layout) == 240, "AVFrame.channel_layout mismatch");
_Static_assert(offsetof(AVFrame, channels) == 352, "AVFrame.channels mismatch");
#endif

#define FFDEC_DST_RATE     48000
#define FFDEC_AVIO_BUFSIZE 32768
#define FFDEC_STAGE_FRAMES 4096U

typedef struct {
    void *lib_util;
    void *lib_swr;
    void *lib_codec;
    void *lib_format;

    /* libavutil.so.56 */
    void *(*av_malloc)(size_t size);
    void (*av_freep)(void *ptr);
    AVFrame *(*av_frame_alloc)(void);
    void (*av_frame_free)(AVFrame **frame);
    void (*av_frame_unref)(AVFrame *frame);
    int (*av_frame_get_channels)(const AVFrame *frame);
    int (*av_frame_get_sample_rate)(const AVFrame *frame);
    int64_t (*av_frame_get_channel_layout)(const AVFrame *frame);
    int64_t (*av_get_default_channel_layout)(int nb_channels);
    int (*av_dict_set)(AVDictionary **pm, const char *key, const char *value, int flags);
    void (*av_dict_free)(AVDictionary **m);
    int64_t (*av_rescale_q)(int64_t a, AVRational bq, AVRational cq);
    int (*av_strerror)(int errnum, char *errbuf, size_t errbuf_size);

    /* libswresample.so.3 */
    SwrContext *(*swr_alloc_set_opts)(SwrContext *s, int64_t out_ch_layout,
                                      enum AVSampleFormat out_sample_fmt, int out_sample_rate,
                                      int64_t in_ch_layout, enum AVSampleFormat in_sample_fmt,
                                      int in_sample_rate, int log_offset, void *log_ctx);
    int (*swr_init)(SwrContext *s);
    int (*swr_convert)(SwrContext *s, uint8_t **out, int out_count,
                       const uint8_t **in, int in_count);
    int (*swr_get_out_samples)(SwrContext *s, int in_samples);
    int64_t (*swr_get_delay)(SwrContext *s, int64_t base);
    void (*swr_free)(SwrContext **s);

    /* libavcodec.so.58 */
    AVCodec *(*avcodec_find_decoder)(enum AVCodecID id);
    AVCodecContext *(*avcodec_alloc_context3)(const AVCodec *codec);
    int (*avcodec_parameters_to_context)(AVCodecContext *codec, const AVCodecParameters *par);
    int (*avcodec_open2)(AVCodecContext *avctx, const AVCodec *codec, AVDictionary **options);
    int (*avcodec_send_packet)(AVCodecContext *avctx, const AVPacket *avpkt);
    int (*avcodec_receive_frame)(AVCodecContext *avctx, AVFrame *frame);
    void (*avcodec_flush_buffers)(AVCodecContext *avctx);
    void (*avcodec_free_context)(AVCodecContext **avctx);
    const char *(*avcodec_get_name)(enum AVCodecID id);
    AVPacket *(*av_packet_alloc)(void);
    void (*av_packet_free)(AVPacket **pkt);
    void (*av_packet_unref)(AVPacket *pkt);

    /* libavformat.so.58 */
    int (*avformat_network_init)(void);
    AVFormatContext *(*avformat_alloc_context)(void);
    int (*avformat_open_input)(AVFormatContext **ps, const char *url,
                               AVInputFormat *fmt, AVDictionary **options);
    int (*avformat_find_stream_info)(AVFormatContext *ic, AVDictionary **options);
    int (*av_find_best_stream)(AVFormatContext *ic, enum AVMediaType type,
                               int wanted_stream_nb, int related_stream,
                               AVCodec **decoder_ret, int flags);
    int (*av_read_frame)(AVFormatContext *s, AVPacket *pkt);
    int (*av_seek_frame)(AVFormatContext *s, int stream_index, int64_t timestamp, int flags);
    int (*avformat_seek_file)(AVFormatContext *s, int stream_index,
                              int64_t min_ts, int64_t ts, int64_t max_ts, int flags);
    void (*avformat_close_input)(AVFormatContext **s);
    AVIOContext *(*avio_alloc_context)(unsigned char *buffer, int buffer_size, int write_flag,
                                       void *opaque,
                                       int (*read_packet)(void *opaque, uint8_t *buf, int buf_size),
                                       int (*write_packet)(void *opaque, uint8_t *buf, int buf_size),
                                       int64_t (*seek)(void *opaque, int64_t offset, int whence));
    void (*avio_context_free)(AVIOContext **s);
} ff_api_t;

static ff_api_t ff;
static pthread_mutex_t ff_load_lock = PTHREAD_MUTEX_INITIALIZER;
static int ff_load_state; /* 0=untried, 1=ok, -1=failed */

struct ff_dec {
    char codec_name[32];
    char url[1024];
    bool is_live;
    bool seekable;
    bool custom_avio;
    bool eof_flushing;
    bool swr_flushed;
    bool aborted;

    ff_dec_abort_fn abort_cb;
    void *abort_ctx;

    stream_io_t *io;
    AVIOContext *pb;
    AVFormatContext *fmt_ctx;
    AVCodecContext *dec_ctx;
    SwrContext *swr;
    AVPacket *pkt;
    AVFrame *frame;
    int stream_idx;

    int src_rate;
    int dst_rate;
    int src_channels;
    int64_t src_layout;
    int src_fmt;
    int bit_rate;
    int duration_sec;
    int64_t total_bytes;

    int32_t *stage;
    unsigned int stage_cap;
    unsigned int stage_pos;
    unsigned int stage_len;
    unsigned int discard_ms;
    unsigned int discard_frames;

    uint64_t open_connect_ms;
    uint64_t open_first_byte_ms;
    uint64_t open_probe_ms;
    uint64_t demux_time_us;
    uint64_t decode_time_us;
    uint64_t swr_time_us;
    uint64_t packets_read;
    uint64_t frames_decoded;
    uint64_t pcm_frames_out;
    uint64_t decode_errors;
    uint64_t warn_dec_count;
};

static uint64_t ff_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static uint64_t ff_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void ff_err_str(int err, char *buf, size_t sz)
{
    if (!buf || sz == 0)
        return;
    if (ff.av_strerror && ff.av_strerror(err, buf, sz) == 0)
        return;
    snprintf(buf, sz, "err=%d", err);
}

static bool ff_load_sym(void *lib, void **dst, const char *name)
{
    *dst = dlsym(lib, name);
    if (!*dst) {
        app_logf("ffdec", "Missing symbol: %s", name);
        return false;
    }
    return true;
}

static bool ff_dec_load_once(void)
{
    pthread_mutex_lock(&ff_load_lock);
    if (ff_load_state != 0) {
        bool ok = (ff_load_state == 1);
        pthread_mutex_unlock(&ff_load_lock);
        return ok;
    }

    memset(&ff, 0, sizeof(ff));
    ff.lib_util = dlopen("libavutil.so.56", RTLD_NOW | RTLD_LOCAL);
    if (!ff.lib_util) {
        app_logf("ffdec", "dlopen libavutil.so.56 failed: %s", dlerror());
        goto fail;
    }
    ff.lib_swr = dlopen("libswresample.so.3", RTLD_NOW | RTLD_LOCAL);
    if (!ff.lib_swr) {
        app_logf("ffdec", "dlopen libswresample.so.3 failed: %s", dlerror());
        goto fail;
    }
    ff.lib_codec = dlopen("libavcodec.so.58", RTLD_NOW | RTLD_LOCAL);
    if (!ff.lib_codec) {
        app_logf("ffdec", "dlopen libavcodec.so.58 failed: %s", dlerror());
        goto fail;
    }
    ff.lib_format = dlopen("libavformat.so.58", RTLD_NOW | RTLD_LOCAL);
    if (!ff.lib_format) {
        app_logf("ffdec", "dlopen libavformat.so.58 failed: %s", dlerror());
        goto fail;
    }

    bool ok = true;
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_malloc, "av_malloc");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_freep, "av_freep");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_frame_alloc, "av_frame_alloc");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_frame_free, "av_frame_free");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_frame_unref, "av_frame_unref");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_frame_get_channels, "av_frame_get_channels");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_frame_get_sample_rate, "av_frame_get_sample_rate");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_frame_get_channel_layout, "av_frame_get_channel_layout");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_get_default_channel_layout, "av_get_default_channel_layout");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_dict_set, "av_dict_set");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_dict_free, "av_dict_free");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_rescale_q, "av_rescale_q");
    ok = ok && ff_load_sym(ff.lib_util, (void **)&ff.av_strerror, "av_strerror");

    ok = ok && ff_load_sym(ff.lib_swr, (void **)&ff.swr_alloc_set_opts, "swr_alloc_set_opts");
    ok = ok && ff_load_sym(ff.lib_swr, (void **)&ff.swr_init, "swr_init");
    ok = ok && ff_load_sym(ff.lib_swr, (void **)&ff.swr_convert, "swr_convert");
    ok = ok && ff_load_sym(ff.lib_swr, (void **)&ff.swr_get_out_samples, "swr_get_out_samples");
    ok = ok && ff_load_sym(ff.lib_swr, (void **)&ff.swr_get_delay, "swr_get_delay");
    ok = ok && ff_load_sym(ff.lib_swr, (void **)&ff.swr_free, "swr_free");

    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_find_decoder, "avcodec_find_decoder");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_alloc_context3, "avcodec_alloc_context3");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_parameters_to_context, "avcodec_parameters_to_context");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_open2, "avcodec_open2");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_send_packet, "avcodec_send_packet");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_receive_frame, "avcodec_receive_frame");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_flush_buffers, "avcodec_flush_buffers");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_free_context, "avcodec_free_context");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.avcodec_get_name, "avcodec_get_name");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.av_packet_alloc, "av_packet_alloc");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.av_packet_free, "av_packet_free");
    ok = ok && ff_load_sym(ff.lib_codec, (void **)&ff.av_packet_unref, "av_packet_unref");

    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avformat_network_init, "avformat_network_init");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avformat_alloc_context, "avformat_alloc_context");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avformat_open_input, "avformat_open_input");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avformat_find_stream_info, "avformat_find_stream_info");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.av_find_best_stream, "av_find_best_stream");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.av_read_frame, "av_read_frame");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.av_seek_frame, "av_seek_frame");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avformat_seek_file, "avformat_seek_file");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avformat_close_input, "avformat_close_input");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avio_alloc_context, "avio_alloc_context");
    ok = ok && ff_load_sym(ff.lib_format, (void **)&ff.avio_context_free, "avio_context_free");
    if (!ok)
        goto fail;

    (void)ff.avformat_network_init();
    ff_load_state = 1;
    pthread_mutex_unlock(&ff_load_lock);
    return true;

fail:
    if (ff.lib_format) dlclose(ff.lib_format);
    if (ff.lib_codec) dlclose(ff.lib_codec);
    if (ff.lib_swr) dlclose(ff.lib_swr);
    if (ff.lib_util) dlclose(ff.lib_util);
    memset(&ff, 0, sizeof(ff));
    ff_load_state = -1;
    pthread_mutex_unlock(&ff_load_lock);
    return false;
}

static inline bool ff_aborted(ff_dec_t *dec)
{
    if (!dec)
        return true;
    if (dec->aborted)
        return true;
    if (dec->abort_cb && dec->abort_cb(dec->abort_ctx)) {
        dec->aborted = true;
        return true;
    }
    return false;
}

static int ff_interrupt_cb(void *opaque)
{
    return ff_aborted((ff_dec_t *)opaque) ? 1 : 0;
}

static int ff_avio_read(void *opaque, uint8_t *buf, int buf_size)
{
    ff_dec_t *dec = opaque;
    if (buf_size <= 0)
        return 0;
    if (ff_aborted(dec))
        return AVERROR_EXIT;

    size_t got = 0;
    int rc = stream_io_read(dec->io, buf, (size_t)buf_size, &got);
    if (rc == STREAM_OK) {
        if (got > 0)
            return (int)got;
        return AVERROR_EOF;
    }
    if (rc == STREAM_EOF)
        return AVERROR_EOF;
    if (rc == STREAM_ABORTED) {
        dec->aborted = true;
        return AVERROR_EXIT;
    }
    return AVERROR(EIO);
}

static int64_t ff_avio_seek(void *opaque, int64_t offset, int whence)
{
    ff_dec_t *dec = opaque;
    if (whence == AVSEEK_SIZE)
        return stream_io_size(dec->io);
    if (ff_aborted(dec))
        return AVERROR_EXIT;

    int mode = whence & ~AVSEEK_FORCE;
    int64_t target = 0;
    if (mode == SEEK_SET) {
        target = offset;
    } else if (mode == SEEK_CUR) {
        target = (int64_t)stream_io_tell(dec->io) + offset;
    } else if (mode == SEEK_END) {
        int64_t sz = stream_io_size(dec->io);
        if (sz < 0)
            return AVERROR(EINVAL);
        target = sz + offset;
    } else {
        return AVERROR(EINVAL);
    }

    if (target < 0)
        return AVERROR(EINVAL);

    int rc = stream_io_seek(dec->io, (uint64_t)target);
    if (rc == STREAM_ABORTED) {
        dec->aborted = true;
        return AVERROR_EXIT;
    }
    if (rc != STREAM_OK)
        return AVERROR(EIO);
    return (int64_t)stream_io_tell(dec->io);
}

ff_dec_status_t ff_dec_open_io(ff_dec_t **out, stream_io_t *io, const char *hint_url,
                               bool is_live, ff_dec_abort_fn abort_cb, void *abort_ctx,
                               ff_dec_info_t *info)
{
    if (!out || !io) {
        if (io) stream_io_close(io);
        return FFDEC_ERR_IO;
    }
    *out = NULL;
    if (info)
        memset(info, 0, sizeof(*info));

    if (!ff_dec_load_once()) {
        stream_io_close(io);
        return FFDEC_UNAVAILABLE;
    }

    uint64_t t0 = ff_mono_ms();
    ff_dec_t *dec = calloc(1, sizeof(*dec));
    if (!dec) {
        stream_io_close(io);
        return FFDEC_ERR_IO;
    }

    dec->is_live = is_live;
    dec->dst_rate = FFDEC_DST_RATE;
    dec->abort_cb = abort_cb;
    dec->abort_ctx = abort_ctx;
    dec->stream_idx = -1;
    dec->total_bytes = -1;
    dec->stage_cap = FFDEC_STAGE_FRAMES;
    dec->stage = malloc((size_t)dec->stage_cap * 2U * sizeof(int32_t));
    if (!dec->stage) {
        stream_io_close(io);
        free(dec);
        return FFDEC_ERR_IO;
    }
    const char *url = (hint_url && hint_url[0]) ? hint_url : "stream.mp3";
    snprintf(dec->url, sizeof(dec->url), "%s", url);

    dec->fmt_ctx = ff.avformat_alloc_context();
    if (!dec->fmt_ctx) {
        stream_io_close(io);
        ff_dec_close(dec);
        return FFDEC_ERR_IO;
    }
    dec->fmt_ctx->interrupt_callback.callback = ff_interrupt_cb;
    dec->fmt_ctx->interrupt_callback.opaque = dec;

    dec->io = io;
    uint8_t *avio_buf = ff.av_malloc(FFDEC_AVIO_BUFSIZE);
    if (!avio_buf) {
        ff_dec_close(dec);
        return FFDEC_ERR_IO;
    }
    bool can_seek = stream_io_is_seekable(dec->io);
    dec->pb = ff.avio_alloc_context(avio_buf, FFDEC_AVIO_BUFSIZE, 0, dec,
                                    ff_avio_read, NULL, can_seek ? ff_avio_seek : NULL);
    if (!dec->pb) {
        ff.av_freep(&avio_buf);
        ff_dec_close(dec);
        return FFDEC_ERR_IO;
    }
    dec->fmt_ctx->pb = dec->pb;
    dec->fmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
    dec->custom_avio = true;
    dec->seekable = can_seek;
    dec->total_bytes = stream_io_size(dec->io);

    AVDictionary *opts = NULL;
    if (is_live) {
        (void)ff.av_dict_set(&opts, "probesize", "32768", 0);
        (void)ff.av_dict_set(&opts, "analyzeduration", "500000", 0);
        (void)ff.av_dict_set(&opts, "max_index_size", "0", 0);
    } else {
        (void)ff.av_dict_set(&opts, "probesize", "262144", 0);
        (void)ff.av_dict_set(&opts, "analyzeduration", "2000000", 0);
    }

    int ar = ff.avformat_open_input(&dec->fmt_ctx, url, NULL, &opts);
    ff.av_dict_free(&opts);
    if (ar < 0) {
        char ebuf[128];
        ff_err_str(ar, ebuf, sizeof(ebuf));
        ff_dec_status_t st = (ff_aborted(dec) || ar == AVERROR_EXIT) ? FFDEC_ABORTED : FFDEC_ERR_IO;
        if (st != FFDEC_ABORTED)
            app_logf("ffdec", "avformat_open_input failed: %s url=%s", ebuf, url);
        ff_dec_close(dec);
        return st;
    }

    if (ff_aborted(dec)) {
        ff_dec_close(dec);
        return FFDEC_ABORTED;
    }

    ar = ff.avformat_find_stream_info(dec->fmt_ctx, NULL);
    if (ar < 0 || ff_aborted(dec)) {
        ff_dec_status_t st = (ff_aborted(dec) || ar == AVERROR_EXIT) ? FFDEC_ABORTED : FFDEC_ERR_IO;
        if (st != FFDEC_ABORTED) {
            char ebuf[128];
            ff_err_str(ar, ebuf, sizeof(ebuf));
            app_logf("ffdec", "avformat_find_stream_info failed: %s", ebuf);
        }
        ff_dec_close(dec);
        return st;
    }

    AVCodec *codec = NULL;
    int sidx = ff.av_find_best_stream(dec->fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (sidx < 0 || !codec) {
        app_logf("ffdec", "No playable audio stream found (ret=%d)", sidx);
        ff_dec_close(dec);
        return FFDEC_ERR_DECODE;
    }
    dec->stream_idx = sidx;
    AVStream *st = dec->fmt_ctx->streams[sidx];

    dec->dec_ctx = ff.avcodec_alloc_context3(codec);
    if (!dec->dec_ctx) {
        ff_dec_close(dec);
        return FFDEC_ERR_DECODE;
    }
    if (ff.avcodec_parameters_to_context(dec->dec_ctx, st->codecpar) < 0) {
        ff_dec_close(dec);
        return FFDEC_ERR_DECODE;
    }
    ar = ff.avcodec_open2(dec->dec_ctx, codec, NULL);
    if (ar < 0) {
        char ebuf[128];
        ff_err_str(ar, ebuf, sizeof(ebuf));
        app_logf("ffdec", "avcodec_open2 failed: %s", ebuf);
        ff_dec_close(dec);
        return FFDEC_ERR_DECODE;
    }

    dec->pkt = ff.av_packet_alloc();
    dec->frame = ff.av_frame_alloc();
    if (!dec->pkt || !dec->frame) {
        ff_dec_close(dec);
        return FFDEC_ERR_IO;
    }

    const char *cname = ff.avcodec_get_name(st->codecpar->codec_id);
    snprintf(dec->codec_name, sizeof(dec->codec_name), "%s", cname ? cname : "unknown");
    dec->src_rate = dec->dec_ctx->sample_rate;
    dec->src_channels = dec->dec_ctx->channels;
    dec->src_fmt = dec->dec_ctx->sample_fmt;
    dec->bit_rate = 0;
    if (st->codecpar && st->codecpar->bit_rate > 0 && st->codecpar->bit_rate <= 10000000LL)
        dec->bit_rate = (int)st->codecpar->bit_rate;

    if (dec->fmt_ctx->duration > 0) {
        dec->duration_sec = (int)(dec->fmt_ctx->duration / AV_TIME_BASE);
    } else if (st->duration > 0 && st->time_base.den > 0) {
        int64_t ms = ff.av_rescale_q(st->duration, st->time_base, (AVRational){1, 1000});
        if (ms > 0)
            dec->duration_sec = (int)(ms / 1000);
    }

    uint64_t total_ms = ff_mono_ms() - t0;
    if (dec->io) {
        stream_io_stats_t iost;
        stream_io_get_stats(dec->io, &iost);
        dec->open_connect_ms = iost.connect_ms;
        dec->open_first_byte_ms = iost.first_byte_ms;
        dec->open_probe_ms = total_ms >= iost.connect_ms ? (total_ms - iost.connect_ms) : 0;
    } else {
        dec->open_probe_ms = total_ms;
    }

    if (info) {
        snprintf(info->codec, sizeof(info->codec), "%s", dec->codec_name);
        info->src_rate = dec->src_rate;
        info->src_channels = dec->src_channels;
        info->src_fmt = dec->src_fmt;
        info->bit_rate = dec->bit_rate;
        info->dst_rate = dec->dst_rate;
        info->duration_sec = dec->duration_sec;
        info->seekable = dec->seekable;
        info->custom_avio = dec->custom_avio;
        info->total_bytes = dec->total_bytes;
    }

    (void)total_ms;
    *out = dec;
    return FFDEC_OK;
}

ff_dec_status_t ff_dec_open(ff_dec_t **out, const char *url, bool is_live,
                            ff_dec_abort_fn abort_cb, void *abort_ctx,
                            ff_dec_info_t *info)
{
    if (!out || !url || !url[0])
        return FFDEC_ERR_IO;
    *out = NULL;
    if (info)
        memset(info, 0, sizeof(*info));

    if (!ff_dec_load_once())
        return FFDEC_UNAVAILABLE;

    stream_io_t *io = NULL;
    int sr = stream_io_open(&io, url, is_live, abort_cb, abort_ctx);
    if (sr != STREAM_OK)
        return (sr == STREAM_ABORTED) ? FFDEC_ABORTED : FFDEC_ERR_IO;

    return ff_dec_open_io(out, io, url, is_live, abort_cb, abort_ctx, info);
}

void ff_dec_set_output_rate(ff_dec_t *dec, int dst_rate)
{
    if (!dec || dst_rate < 8000 || dst_rate > 384000)
        return;
    if (dec->dst_rate == dst_rate)
        return;
    dec->dst_rate = dst_rate;
    if (dec->swr)
        ff.swr_free(&dec->swr);
    dec->stage_pos = 0;
    dec->stage_len = 0;
}

static bool ensure_swr(ff_dec_t *dec, int sr, int ch, int64_t layout, int fmt)
{
    int dst_rate = (dec->dst_rate >= 8000) ? dec->dst_rate : FFDEC_DST_RATE;
    if (sr <= 0) sr = dec->dec_ctx->sample_rate > 0 ? dec->dec_ctx->sample_rate : dst_rate;
    if (ch <= 0) ch = dec->dec_ctx->channels > 0 ? dec->dec_ctx->channels : 2;
    if (layout <= 0) layout = ff.av_get_default_channel_layout(ch);
    if (fmt < 0) fmt = dec->dec_ctx->sample_fmt;

    if (dec->swr && dec->src_rate == sr && dec->src_channels == ch &&
        dec->src_layout == layout && dec->src_fmt == fmt)
        return true;

    if (dec->swr)
        ff.swr_free(&dec->swr);

    dec->swr = ff.swr_alloc_set_opts(NULL,
                                     AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_S32, dst_rate,
                                     layout, (enum AVSampleFormat)fmt, sr,
                                     0, NULL);
    if (!dec->swr || ff.swr_init(dec->swr) < 0) {
        app_logf("ffdec", "swr_init failed for %dHz/%dch/layout=%lld/fmt=%d -> %dHz",
                 sr, ch, (long long)layout, fmt, dst_rate);
        if (dec->swr)
            ff.swr_free(&dec->swr);
        return false;
    }

    dec->src_rate = sr;
    dec->src_channels = ch;
    dec->src_layout = layout;
    dec->src_fmt = fmt;
    return true;
}

static bool ensure_stage_cap(ff_dec_t *dec, unsigned int need_frames)
{
    if (need_frames <= dec->stage_cap)
        return true;
    unsigned int next_cap = dec->stage_cap ? dec->stage_cap : FFDEC_STAGE_FRAMES;
    while (next_cap < need_frames)
        next_cap *= 2U;
    if (next_cap > 32768U)
        next_cap = 32768U;
    int32_t *nb = realloc(dec->stage, (size_t)next_cap * 2U * sizeof(int32_t));
    if (!nb)
        return false;
    dec->stage = nb;
    dec->stage_cap = next_cap;
    return true;
}

static ff_dec_status_t convert_frame_to_stage(ff_dec_t *dec, const AVFrame *frame)
{
    int sr = ff.av_frame_get_sample_rate(frame);
    int ch = ff.av_frame_get_channels(frame);
    int64_t layout = ff.av_frame_get_channel_layout(frame);
    int fmt = frame->format;
    if (!ensure_swr(dec, sr, ch, layout, fmt))
        return FFDEC_ERR_DECODE;

    int in_samples = frame ? frame->nb_samples : 0;
    int out_est = ff.swr_get_out_samples(dec->swr, in_samples);
    if (out_est < 0)
        out_est = in_samples + 256;
    if (out_est == 0)
        return FFDEC_OK;

    dec->stage_pos = 0;
    dec->stage_len = 0;
    if (!ensure_stage_cap(dec, (unsigned int)out_est))
        return FFDEC_ERR_IO;

    uint8_t *out_planes[1] = {(uint8_t *)dec->stage};
    uint64_t t0 = ff_mono_us();
    int conv = ff.swr_convert(dec->swr, out_planes, (int)dec->stage_cap,
                              frame ? (const uint8_t **)frame->extended_data : NULL,
                              in_samples);
    dec->swr_time_us += ff_mono_us() - t0;
    if (conv < 0) {
        dec->decode_errors++;
        return FFDEC_ERR_DECODE;
    }
    dec->stage_len = (unsigned int)conv;
    dec->pcm_frames_out += (unsigned int)conv;
    return FFDEC_OK;
}

void ff_dec_set_discard_ms(ff_dec_t *dec, unsigned int ms)
{
    if (!dec)
        return;
    dec->discard_ms = ms;
    dec->discard_frames = 0;
}

ff_dec_status_t ff_dec_read(ff_dec_t *dec, int32_t *pcm_out,
                            unsigned int max_frames, unsigned int *frames_out)
{
    if (frames_out)
        *frames_out = 0;
    if (!dec || !pcm_out || max_frames == 0)
        return FFDEC_ERR_IO;

    if (dec->discard_ms > 0) {
        unsigned int rate = (dec->dst_rate > 0) ? (unsigned int)dec->dst_rate : (unsigned int)FFDEC_DST_RATE;
        dec->discard_frames = (unsigned int)(((uint64_t)dec->discard_ms * (uint64_t)rate) / 1000ULL);
        dec->discard_ms = 0;
    }

    unsigned int written = 0;
    while (written < max_frames) {
        if (ff_aborted(dec))
            return FFDEC_ABORTED;

        if (dec->stage_pos < dec->stage_len) {
            unsigned int avail = dec->stage_len - dec->stage_pos;
            if (dec->discard_frames > 0) {
                unsigned int drop = (avail < dec->discard_frames) ? avail : dec->discard_frames;
                dec->stage_pos += drop;
                dec->discard_frames -= drop;
                continue;
            }
            unsigned int take = max_frames - written;
            if (take > avail)
                take = avail;
            memcpy(pcm_out + written * 2U, dec->stage + dec->stage_pos * 2U,
                   (size_t)take * 2U * sizeof(int32_t));
            dec->stage_pos += take;
            written += take;
            continue;
        }

        /* Try receiving a decoded frame */
        uint64_t td0 = ff_mono_us();
        int rr = ff.avcodec_receive_frame(dec->dec_ctx, dec->frame);
        dec->decode_time_us += ff_mono_us() - td0;
        if (rr == 0) {
            dec->frames_decoded++;
            ff_dec_status_t cr = convert_frame_to_stage(dec, dec->frame);
            ff.av_frame_unref(dec->frame);
            if (cr != FFDEC_OK) {
                if (written > 0)
                    break;
                return cr;
            }
            continue;
        }
        if (rr == AVERROR_EOF) {
            if (dec->swr && !dec->swr_flushed) {
                dec->swr_flushed = true;
                int64_t delay = ff.swr_get_delay(dec->swr, dec->dst_rate > 0 ? dec->dst_rate : FFDEC_DST_RATE);
                if (delay > 0) {
                    dec->stage_pos = 0;
                    dec->stage_len = 0;
                    if (ensure_stage_cap(dec, (unsigned int)delay + 64U)) {
                        uint8_t *out_planes[1] = {(uint8_t *)dec->stage};
                        uint64_t ts0 = ff_mono_us();
                        int conv = ff.swr_convert(dec->swr, out_planes, (int)dec->stage_cap, NULL, 0);
                        dec->swr_time_us += ff_mono_us() - ts0;
                        if (conv > 0) {
                            dec->stage_len = (unsigned int)conv;
                            dec->pcm_frames_out += (unsigned int)conv;
                            continue;
                        }
                    }
                }
            }
            if (written > 0)
                break;
            return FFDEC_EOF;
        }
        if (rr != AVERROR(EAGAIN)) {
            dec->decode_errors++;
            dec->warn_dec_count++;
            if (dec->warn_dec_count <= 3 || (dec->warn_dec_count % 50ULL) == 0) {
                char ebuf[128];
                ff_err_str(rr, ebuf, sizeof(ebuf));
                app_logf("ffdec", "avcodec_receive_frame warn: %s (#%llu)",
                         ebuf, (unsigned long long)dec->warn_dec_count);
            }
            if (dec->eof_flushing)
                break;
            continue;
        }

        if (dec->eof_flushing) {
            if (written > 0)
                break;
            return FFDEC_EOF;
        }

        /* Read next packet for audio stream */
        uint64_t tdm0 = ff_mono_us();
        int pr = ff.av_read_frame(dec->fmt_ctx, dec->pkt);
        dec->demux_time_us += ff_mono_us() - tdm0;
        if (pr == AVERROR_EXIT || ff_aborted(dec)) {
            ff.av_packet_unref(dec->pkt);
            return FFDEC_ABORTED;
        }
        if (pr == AVERROR_EOF) {
            dec->eof_flushing = true;
            uint64_t tfl0 = ff_mono_us();
            (void)ff.avcodec_send_packet(dec->dec_ctx, NULL);
            dec->decode_time_us += ff_mono_us() - tfl0;
            continue;
        }
        if (pr < 0) {
            char ebuf[128];
            ff_err_str(pr, ebuf, sizeof(ebuf));
            app_logf("ffdec", "av_read_frame error: %s", ebuf);
            if (written > 0)
                break;
            return FFDEC_ERR_IO;
        }

        if (dec->pkt->stream_index != dec->stream_idx) {
            ff.av_packet_unref(dec->pkt);
            continue;
        }
        dec->packets_read++;
        uint64_t ts0 = ff_mono_us();
        int sr = ff.avcodec_send_packet(dec->dec_ctx, dec->pkt);
        dec->decode_time_us += ff_mono_us() - ts0;
        ff.av_packet_unref(dec->pkt);
        if (sr < 0 && sr != AVERROR(EAGAIN)) {
            dec->decode_errors++;
            dec->warn_dec_count++;
            if (dec->warn_dec_count <= 3 || (dec->warn_dec_count % 50ULL) == 0) {
                char ebuf[128];
                ff_err_str(sr, ebuf, sizeof(ebuf));
                app_logf("ffdec", "avcodec_send_packet warn: %s (#%llu)",
                         ebuf, (unsigned long long)dec->warn_dec_count);
            }
        }
    }

    if (frames_out)
        *frames_out = written;
    return written > 0 ? FFDEC_OK : FFDEC_EOF;
}

ff_dec_status_t ff_dec_seek(ff_dec_t *dec, int64_t target_ms, int64_t *actual_ms)
{
    if (!dec || !dec->fmt_ctx || dec->stream_idx < 0)
        return FFDEC_ERR_IO;
    if (target_ms < 0)
        target_ms = 0;
    if (ff_aborted(dec))
        return FFDEC_ABORTED;

    uint64_t t0 = ff_mono_ms();
    AVStream *st = dec->fmt_ctx->streams[dec->stream_idx];
    int64_t ts = ff.av_rescale_q(target_ms, (AVRational){1, 1000}, st->time_base);
    if (ts < 0)
        ts = 0;

    int ret = ff.av_seek_frame(dec->fmt_ctx, dec->stream_idx, ts, AVSEEK_FLAG_BACKWARD);
    if (ret < 0 && !ff_aborted(dec))
        ret = ff.avformat_seek_file(dec->fmt_ctx, dec->stream_idx, 0, ts, ts, AVSEEK_FLAG_BACKWARD);

    if (ret < 0 && !ff_aborted(dec)) {
        app_logf("ffdec", "SEEK failed target=%lldms ts=%lld ret=%d elapsed=%llums",
                 (long long)target_ms, (long long)ts, ret,
                 (unsigned long long)(ff_mono_ms() - t0));
    }

    if (ff_aborted(dec) || ret == AVERROR_EXIT)
        return FFDEC_ABORTED;
    if (ret < 0)
        return FFDEC_ERR_IO;

    ff.avcodec_flush_buffers(dec->dec_ctx);
    dec->eof_flushing = false;
    dec->swr_flushed = false;
    dec->stage_pos = 0;
    dec->stage_len = 0;
    dec->discard_ms = 120U;
    dec->discard_frames = 0;
    if (dec->swr)
        ff.swr_free(&dec->swr);

    if (actual_ms)
        *actual_ms = target_ms;
    return FFDEC_OK;
}

void ff_dec_get_stats(const ff_dec_t *dec, ff_dec_stats_t *stats)
{
    if (!stats)
        return;
    memset(stats, 0, sizeof(*stats));
    if (!dec)
        return;
    snprintf(stats->codec, sizeof(stats->codec), "%s", dec->codec_name);
    stats->connect_ms = dec->open_connect_ms;
    stats->first_byte_ms = dec->open_first_byte_ms;
    stats->probe_ms = dec->open_probe_ms;
    stats->demux_time_us = dec->demux_time_us;
    stats->decode_time_us = dec->decode_time_us;
    stats->swr_time_us = dec->swr_time_us;
    stats->packets_read = dec->packets_read;
    stats->frames_decoded = dec->frames_decoded;
    stats->pcm_frames_out = dec->pcm_frames_out;
    stats->decode_errors = dec->decode_errors;
    if (dec->io) {
        stream_io_stats_t iost;
        stream_io_get_stats(dec->io, &iost);
        stats->bytes_read = iost.bytes_read;
        stats->io_time_us = iost.io_time_us;
        stats->io_stalls = iost.io_stalls;
        stats->http_reopens = iost.reopens;
    }
}

const char *ff_dec_codec_name(const ff_dec_t *dec)
{
    return dec ? dec->codec_name : "none";
}

void ff_dec_close(ff_dec_t *dec)
{
    if (!dec)
        return;
    if (dec->fmt_ctx && dec->dec_ctx) {
        ff_dec_stats_t st;
        ff_dec_get_stats(dec, &st);
        if (st.decode_errors > 0 || st.io_stalls > 0 || st.http_reopens > 0) {
            app_logf("ffdec", "CLOSE codec=%s errs=%llu stalls=%u reopens=%u pkts=%llu frames=%llu",
                     st.codec,
                     (unsigned long long)st.decode_errors,
                     st.io_stalls, st.http_reopens,
                     (unsigned long long)st.packets_read,
                     (unsigned long long)st.frames_decoded);
        }
    }
    if (dec->frame)
        ff.av_frame_free(&dec->frame);
    if (dec->pkt)
        ff.av_packet_free(&dec->pkt);
    if (dec->swr)
        ff.swr_free(&dec->swr);
    if (dec->dec_ctx)
        ff.avcodec_free_context(&dec->dec_ctx);
    if (dec->fmt_ctx)
        ff.avformat_close_input(&dec->fmt_ctx);
    if (dec->pb) {
        ff.av_freep(&dec->pb->buffer);
        ff.avio_context_free(&dec->pb);
    }
    if (dec->io) {
        stream_io_close(dec->io);
        dec->io = NULL;
    }
    free(dec->stage);
    free(dec);
}
