#define MAKE_NEW_FIIO_DECODER
#include "fiio_decoder.h"
#include "downloader.h"
#include "dsee_stage.h"
#include "ff_dec.h"
#include "mp3_seek.h"
#include "player.h"
#include "radio_relay.h"
#include "store.h"
#include "util.h"

#include "app.h"
#include "audio_out.h"
#include "disc_hw.h"
#include "wireless.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef FIIO_DECODER_PATH
#define FIIO_DECODER_PATH "/usr/lib/libfiio_decoder.so"
#endif

#define PCM_CHANNELS 2U
#define BLOCK_FRAMES 512U
#define DECODE_EOF (-1)
#define MAX_RADIO_REOPENS 8U
#define PACE_MIN_ELAPSED_MS 700ULL  /* <0.7s for 2.0s PCM (>2.85x) = silent runaway */

typedef struct {
    void *library;
    void (*init)(void);
    void (*shutdown)(void);
    void (*net_init_once)(void);
    int (*info_simple)(char *file_name, struct MediaInfo **media_info);
    void (*free_info)(struct MediaInfo *media_info);
    int (*open)(char *file_name, char *open_mode, char *suffix, int target_sample);
    int (*read)(int handle, char *buf, int len);
    int (*seek)(int handle, double position_ms);
    int (*close)(int handle);
} decoder_api_t;

typedef struct {
    unsigned int gen;
    char url[1024];
    char orig_url[1024];
    char media_type[16];
    char title[192];
    char subtitle[128];
    int resume_sec;
    int dur_sec;
} play_job_t;

static decoder_api_t dec;
static bool dec_loaded;
static pthread_mutex_t dec_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static player_state_t cur_state = PLAYER_STOPPED;
static char cur_url[1024];
static char cur_orig_url[1024];
static char cur_type[16];
static char cur_title[192];
static char cur_subtitle[128];
static char cur_error[192];
static int cur_dur_sec;
static int64_t cur_pos_ms;
static bool cur_bt_active;
static bool cur_dsee_active;
static int cur_dsee_eff_mode;
static unsigned int cur_out_rate;

static atomic_uint active_gen;
static atomic_bool stop_flag;
static atomic_bool pause_flag;
static atomic_bool seek_flag;
static atomic_int seek_target_sec;
static atomic_bool shutdown_flag;
static atomic_bool worker_exited;
static atomic_int dsee_req_mode;
static atomic_bool dsee_req_upsample;
static bool quick_exit_needed;

static pthread_t worker_thread;
static bool worker_running;
static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_cond = PTHREAD_COND_INITIALIZER;
static bool job_cond_inited;
static bool job_cond_monotonic;
static play_job_t *pending_job;

static void save_current_breakpoint_sync(void)
{
    char orig[1024] = {0}, title[192] = {0}, sub[128] = {0}, mtype[16] = {0};
    int pos = 0, dur = 0;
    pthread_mutex_lock(&state_lock);
    if (strcmp(cur_type, "podcast") == 0 && cur_pos_ms >= 5000 &&
        (cur_state == PLAYER_PLAYING || cur_state == PLAYER_PAUSED || cur_state == PLAYER_STOPPED)) {
        util_copy_str(orig, sizeof(orig), cur_orig_url[0] ? cur_orig_url : cur_url);
        util_copy_str(title, sizeof(title), cur_title);
        util_copy_str(sub, sizeof(sub), cur_subtitle);
        util_copy_str(mtype, sizeof(mtype), cur_type);
        pos = (int)(cur_pos_ms / 1000);
        dur = cur_dur_sec;
    }
    pthread_mutex_unlock(&state_lock);
    if (mtype[0] && pos >= 5)
        store_save_breakpoint(orig, title, sub, pos, dur);
}

void player_save_breakpoint_now(void)
{
    save_current_breakpoint_sync();
}

void player_notify_dac_ready(void)
{
    pthread_mutex_lock(&job_lock);
    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_lock);
}

static bool load_decoder_once(void)
{
    pthread_mutex_lock(&dec_lock);
    if (dec_loaded) {
        pthread_mutex_unlock(&dec_lock);
        return true;
    }

    void *lib = dlopen(FIIO_DECODER_PATH, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        app_logf("player", "dlopen %s failed: %s", FIIO_DECODER_PATH, dlerror());
        pthread_mutex_unlock(&dec_lock);
        return false;
    }

    dec.library = lib;
    dec.init = dlsym(lib, "wzInitAllFileHandle");
    dec.shutdown = dlsym(lib, "WzCloseAllFileHandle");
    dec.net_init_once = dlsym(lib, "AudioCodecNetInitOnce");
    dec.info_simple = dlsym(lib, "GetAudioMediaInfoSimple");
    dec.free_info = dlsym(lib, "FreeAudioMediaInfo");
    dec.open = dlsym(lib, "AudioCodecOpen");
    dec.read = dlsym(lib, "AudioCodecRead");
    dec.seek = dlsym(lib, "AudioCodecSeek");
    dec.close = dlsym(lib, "AudioCodecClose");

    if (!dec.init || !dec.shutdown || !dec.open || !dec.read || !dec.seek || !dec.close) {
        app_logf("player", "Missing required libfiio_decoder symbols");
        dlclose(lib);
        memset(&dec, 0, sizeof(dec));
        pthread_mutex_unlock(&dec_lock);
        return false;
    }

    dec.init();
    if (dec.net_init_once)
        dec.net_init_once();
    dec_loaded = true;
    pthread_mutex_unlock(&dec_lock);
    return true;
}

static void unload_decoder(void)
{
    pthread_mutex_lock(&dec_lock);
    if (dec_loaded) {
        dec.shutdown();
        dlclose(dec.library);
        memset(&dec, 0, sizeof(dec));
        dec_loaded = false;
    }
    pthread_mutex_unlock(&dec_lock);
}

static void set_state(unsigned int gen, player_state_t st, const char *err)
{
    bool log_err = false;
    pthread_mutex_lock(&state_lock);
    if (gen == 0 || gen == atomic_load(&active_gen)) {
        cur_state = st;
        if (err)
            snprintf(cur_error, sizeof(cur_error), "%s", err);
        else if (st == PLAYER_PLAYING || st == PLAYER_CONNECTING)
            cur_error[0] = '\0';
        if (st == PLAYER_ERROR)
            log_err = true;
    }
    pthread_mutex_unlock(&state_lock);
    if (log_err)
        app_logf("player", "State -> ERROR: %s", err ? err : "");
}

static bool job_cancelled(unsigned int gen)
{
    return atomic_load(&stop_flag) || atomic_load(&shutdown_flag) ||
           atomic_load(&active_gen) != gen;
}

static void sleep_ms_interruptible(unsigned int gen, int ms)
{
    int elapsed = 0;
    while (elapsed < ms && !job_cancelled(gen)) {
        usleep(10000);
        elapsed += 10;
    }
}

static int probe_local_duration(const char *path)
{
    if (!dec.info_simple || path[0] != '/')
        return 0;
    struct MediaInfo *info = NULL;
    int ret = dec.info_simple((char *)path, &info);
    int dur = 0;
    if (ret > 0 && info && info->duration > 0)
        dur = info->duration;
    if (info) {
        if (dec.free_info) {
            dec.free_info(info);
        } else {
            free(info->title);
            free(info->artist);
            free(info->album);
            free(info->style);
            free(info->album_artist);
            free(info->data);
            free(info->disc);
            free(info->track);
            free(info->lrc);
            free(info->cue_sheet);
            free(info);
        }
    }
    return dur;
}

static uint64_t player_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static unsigned int player_read_rss_kb(void)
{
    FILE *fp = fopen("/proc/self/statm", "r");
    if (!fp)
        return 0;
    unsigned long size_pages = 0, rss_pages = 0;
    int got = fscanf(fp, "%lu %lu", &size_pages, &rss_pages);
    fclose(fp);
    if (got != 2)
        return 0;
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0)
        page_sz = 4096;
    return (unsigned int)((rss_pages * (unsigned long)page_sz) / 1024UL);
}

static bool player_ffdec_abort_cb(void *ctx)
{
    unsigned int gen = *(const unsigned int *)ctx;
    return job_cancelled(gen);
}

static ff_dec_status_t open_ffdec_with_retry(play_job_t *job, const char *open_url,
                                             bool is_radio, ff_dec_t **out_dec, ff_dec_info_t *out_info)
{
    bool is_net = strncmp(open_url, "http://", 7) == 0 || strncmp(open_url, "https://", 8) == 0;
    int attempts = is_net ? 2 : 1;
    ff_dec_status_t last_rc = FFDEC_ERR_IO;
    for (int i = 0; i < attempts; ++i) {
        if (job_cancelled(job->gen))
            return FFDEC_ABORTED;
        last_rc = ff_dec_open(out_dec, open_url, is_radio, player_ffdec_abort_cb, &job->gen, out_info);
        if (last_rc == FFDEC_OK || last_rc == FFDEC_ABORTED || last_rc == FFDEC_UNAVAILABLE)
            return last_rc;
        app_logf("player", "ff_dec_open failed (%d/%d) rc=%d url=%s",
                 i + 1, attempts, (int)last_rc, open_url);
        if (i + 1 < attempts)
            sleep_ms_interruptible(job->gen, 400);
    }
    return last_rc;
}

static bool is_mp3_path_or_url(const char *url)
{
    if (!url || !url[0])
        return false;
    if (util_url_is_http(url)) {
        char ext[16];
        util_url_ext(url, ext, sizeof(ext));
        return strcmp(ext, "mp3") == 0;
    }
    if (url[0] == '/') {
        const char *dot = strrchr(url, '.');
        return dot && strcasecmp(dot, ".mp3") == 0;
    }
    return false;
}

static bool probe_mp3_seek_meta(const char *url, unsigned int gen, mp3_seek_meta_t *meta_out)
{
    if (!url || !url[0] || !meta_out)
        return false;
    if (mp3_meta_cache_get(url, meta_out))
        return true;

    mp3_seek_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    uint8_t head[16384];
    int64_t id3_end = 0;
    bool ok = false;

    if (url[0] == '/') {
        int fd = open(url, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return false;
        struct stat st;
        int64_t total_len = -1;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
            total_len = (int64_t)st.st_size;
        ssize_t n = pread(fd, head, sizeof(head), 0);
        if (n > 0) {
            ok = mp3_parse_head_meta(head, (size_t)n, total_len, &meta, &id3_end);
            if (!ok && id3_end >= (int64_t)n && total_len > id3_end) {
                ssize_t n2 = pread(fd, head, sizeof(head), (off_t)id3_end);
                if (n2 > 0) {
                    ok = mp3_parse_head_meta(head, (size_t)n2, total_len - id3_end, &meta, NULL);
                    if (ok) {
                        meta.data_start += id3_end;
                        meta.content_length = total_len;
                        if (meta.duration_sec <= 0.0 && total_len > meta.data_start && meta.bitrate_bps > 0)
                            meta.duration_sec = (double)(total_len - meta.data_start) * 8.0 / (double)meta.bitrate_bps;
                    }
                }
            }
        }
        close(fd);
    } else {
        size_t hgot = 0;
        int64_t total_len = -1;
        int prc = stream_io_probe_head(url, head, sizeof(head), &hgot, &total_len,
                                       NULL, 0, NULL, 0,
                                       player_ffdec_abort_cb, &gen);
        if (prc == STREAM_ABORTED || job_cancelled(gen))
            return false;
        if (prc == STREAM_OK && hgot > 0) {
            ok = mp3_parse_head_meta(head, hgot, total_len, &meta, &id3_end);
            if (!ok && id3_end >= (int64_t)hgot && (total_len < 0 || id3_end < total_len)) {
                stream_io_t *io2 = NULL;
                int orc = stream_io_open_at(&io2, url, false, (uint64_t)id3_end, false,
                                            player_ffdec_abort_cb, &gen);
                if (orc == STREAM_OK && io2) {
                    size_t got2 = 0;
                    (void)stream_io_read_exact(io2, head, sizeof(head), &got2);
                    stream_io_close(io2);
                    if (!job_cancelled(gen) && got2 > 0) {
                        int64_t rem_len = (total_len > id3_end) ? (total_len - id3_end) : -1;
                        ok = mp3_parse_head_meta(head, got2, rem_len, &meta, NULL);
                        if (ok) {
                            meta.data_start += id3_end;
                            meta.content_length = total_len;
                            if (meta.duration_sec <= 0.0 && total_len > meta.data_start && meta.bitrate_bps > 0)
                                meta.duration_sec = (double)(total_len - meta.data_start) * 8.0 / (double)meta.bitrate_bps;
                        }
                    }
                } else if (io2) {
                    stream_io_close(io2);
                }
            }
        }
    }

    if (ok) {
        mp3_meta_cache_put(url, &meta);
        *meta_out = meta;
        return true;
    }
    return false;
}

static ff_dec_status_t open_stream_direct(play_job_t *job, bool is_radio, bool use_mp3_byte_seek,
                                          int start_sec, bool *did_byte_seek_out,
                                          ff_dec_t **out_dec, ff_dec_info_t *out_info)
{
    if (did_byte_seek_out)
        *did_byte_seek_out = false;
    int attempts = util_url_is_http(job->url) ? 2 : 1;
    ff_dec_status_t last_rc = FFDEC_ERR_IO;

    for (int i = 0; i < attempts; ++i) {
        if (job_cancelled(job->gen))
            return FFDEC_ABORTED;

        if (is_radio) {
            radio_relay_t *relay = NULL;
            int rrc = radio_relay_start(job->url, player_ffdec_abort_cb, &job->gen, &relay);
            if (rrc == STREAM_ABORTED || job_cancelled(job->gen)) {
                radio_relay_destroy(relay);
                return FFDEC_ABORTED;
            }
            if (rrc != STREAM_OK || !relay) {
                last_rc = FFDEC_ERR_IO;
                app_logf("player", "radio_relay_start failed (%d/%d) rc=%d url=%s",
                         i + 1, attempts, rrc, job->url);
                if (i + 1 < attempts)
                    sleep_ms_interruptible(job->gen, 400);
                continue;
            }
            char hint[32];
            util_copy_str(hint, sizeof(hint), radio_relay_hint_filename(relay));
            stream_io_t *rio = NULL;
            if (radio_relay_open_stream(relay, player_ffdec_abort_cb, &job->gen, &rio) != STREAM_OK || !rio) {
                last_rc = FFDEC_ERR_IO;
                continue;
            }
            last_rc = ff_dec_open_io(out_dec, rio, hint, true,
                                     player_ffdec_abort_cb, &job->gen, out_info);
            if (last_rc == FFDEC_OK || last_rc == FFDEC_ABORTED || last_rc == FFDEC_UNAVAILABLE)
                return last_rc;
        } else if (use_mp3_byte_seek && start_sec > 0) {
            mp3_seek_meta_t meta;
            bool got_meta = probe_mp3_seek_meta(job->url, job->gen, &meta);
            if (job_cancelled(job->gen))
                return FFDEC_ABORTED;
            if (got_meta && (meta.bitrate_bps > 0 || meta.content_length > 0)) {
                const char *method = "fallback";
                int64_t byte_off = mp3_calc_seek_offset(&meta, start_sec, job->dur_sec, &method);
                if (byte_off > 0) {
                    (void)method;
                    stream_io_t *mio = NULL;
                    int orc = stream_io_open_at(&mio, job->url, false, (uint64_t)byte_off, true,
                                                player_ffdec_abort_cb, &job->gen);
                    if (orc == STREAM_ABORTED || job_cancelled(job->gen)) {
                        stream_io_close(mio);
                        return FFDEC_ABORTED;
                    }
                    if (orc == STREAM_OK && mio) {
                        last_rc = ff_dec_open_io(out_dec, mio, job->url, false,
                                                 player_ffdec_abort_cb, &job->gen, out_info);
                        if (last_rc == FFDEC_OK) {
                            if (did_byte_seek_out)
                                *did_byte_seek_out = true;
                            return FFDEC_OK;
                        }
                        if (last_rc == FFDEC_ABORTED || last_rc == FFDEC_UNAVAILABLE)
                            return last_rc;
                    }
                }
            }
            /* Fallback: normal open + ff_dec_seek */
            last_rc = open_ffdec_with_retry(job, job->url, false, out_dec, out_info);
            return last_rc;
        } else if (use_mp3_byte_seek) {
            stream_io_t *mio = NULL;
            int orc = stream_io_open(&mio, job->url, false, player_ffdec_abort_cb, &job->gen);
            if (orc == STREAM_ABORTED || job_cancelled(job->gen)) {
                stream_io_close(mio);
                return FFDEC_ABORTED;
            }
            if (orc == STREAM_OK && mio) {
                const uint8_t *pk = NULL;
                size_t avail = 0;
                if (stream_io_peek(mio, &pk, 16384, &avail) == STREAM_OK && avail >= 4) {
                    mp3_seek_meta_t meta;
                    if (mp3_parse_head_meta(pk, avail, stream_io_size(mio), &meta, NULL))
                        mp3_meta_cache_put(job->url, &meta);
                }
                last_rc = ff_dec_open_io(out_dec, mio, job->url, false,
                                         player_ffdec_abort_cb, &job->gen, out_info);
                if (last_rc == FFDEC_OK || last_rc == FFDEC_ABORTED || last_rc == FFDEC_UNAVAILABLE)
                    return last_rc;
            }
        } else {
            return open_ffdec_with_retry(job, job->url, false, out_dec, out_info);
        }

        if (i + 1 < attempts)
            sleep_ms_interruptible(job->gen, 400);
    }
    return last_rc;
}

static int open_stream_url_with_retry(play_job_t *job, const char *open_url)
{
    bool is_net = strncmp(open_url, "http://", 7) == 0 || strncmp(open_url, "https://", 8) == 0;
    int attempts = is_net ? 2 : 1;
    for (int i = 0; i < attempts; ++i) {
        if (job_cancelled(job->gen))
            return -1;
        /* Always decode resampled to 48kHz stereo S32_LE to match CS43131 DAC. */
        uint64_t t0 = player_monotonic_ms();
        int handle = dec.open((char *)open_url, (char *)"RESAMPLE48000", NULL, 0);
        uint64_t elapsed = player_monotonic_ms() - t0;
        if (handle >= 0)
            return handle;
        app_logf("player", "AudioCodecOpen failed (%d/%d) ret=%d elapsed=%llums url=%s",
                 i + 1, attempts, handle, (unsigned long long)elapsed, open_url);
        if (i + 1 < attempts)
            sleep_ms_interruptible(job->gen, 400);
    }
    return -1;
}

static void reset_or_reopen_audio_out(audio_out **out_ptr)
{
    if (!*out_ptr)
        return;
    if (!audio_out_is_bluetooth(*out_ptr)) {
        audio_out_close(*out_ptr);
        *out_ptr = NULL;
        return;
    }
    audio_out_soft_silence(*out_ptr, 50U);
}

typedef struct {
    unsigned int gen;
    unsigned int route_ver;
} player_abort_ctx_t;

static bool player_job_abort_cb(void *ctx)
{
    const player_abort_ctx_t *c = ctx;
    return job_cancelled(c->gen) || (c->route_ver != 0 && audio_out_route_version() != c->route_ver);
}

static bool ensure_audio_out(audio_out **out_ptr, unsigned int gen, unsigned int preferred_rate)
{
    if (*out_ptr) {
        bool route_changed = (audio_out_get_version(*out_ptr) != audio_out_route_version());
        bool rate_changed = (!audio_out_is_bluetooth(*out_ptr) &&
                             audio_out_get_rate(*out_ptr) != audio_out_supported_wired_rate(preferred_rate));
        if (route_changed || rate_changed) {
            audio_out_close(*out_ptr);
            *out_ptr = NULL;
        }
    }
    if (!*out_ptr) {
        player_abort_ctx_t octx = {.gen = gen, .route_ver = 0};
        *out_ptr = audio_out_open_ex(preferred_rate, player_job_abort_cb, &octx);
        if (!*out_ptr)
            return false;
    }
    bool is_bt = audio_out_is_bluetooth(*out_ptr);
    if (app.audio) {
        if (is_bt) {
            (void)app_dac_set_power(false);
        } else {
            (void)app_dac_set_power(true);
            (void)app_dac_set_rate(audio_out_get_rate(*out_ptr));
            (void)app_apply_volume(app.audio, app_get_local_volume());
            if (!audio_out_local_unmute_pending(*out_ptr))
                (void)app_dac_set_mute(false);
        }
    }
    pthread_mutex_lock(&state_lock);
    if (atomic_load(&active_gen) == gen)
        cur_bt_active = is_bt;
    pthread_mutex_unlock(&state_lock);
    return true;
}

typedef struct {
    unsigned int dec_rate;
    unsigned int out_rate;
    int applied_profile;
    bool applied_upsample;
    bool dsee_active;
    dsee_mode_t eff_mode;
} player_pipeline_t;

static void publish_dsee_state(unsigned int gen, bool active, dsee_mode_t eff_mode,
                               unsigned int out_rate)
{
    pthread_mutex_lock(&state_lock);
    if (gen == 0 || atomic_load(&active_gen) == gen) {
        cur_dsee_active = active;
        cur_dsee_eff_mode = (int)eff_mode;
        cur_out_rate = out_rate;
    }
    pthread_mutex_unlock(&state_lock);
}

static void reset_pace_window(unsigned int *warmup_frames, unsigned int *window_frames,
                              uint64_t *window_start_ms, uint64_t *safe_frames,
                              uint64_t played_frames,
                              uint64_t *win_dec_ms, uint64_t *win_max_dec_ms,
                              uint64_t *win_wr_ms, uint64_t *win_max_wr_ms,
                              uint64_t *win_dsp_ms, uint64_t *win_max_dsp_ms,
                              const ff_dec_t *fdec, ff_dec_stats_t *pace_ff_prev)
{
    *warmup_frames = 0;
    *window_frames = 0;
    *window_start_ms = 0;
    *safe_frames = played_frames;
    *win_dec_ms = *win_max_dec_ms = 0;
    *win_wr_ms = *win_max_wr_ms = 0;
    *win_dsp_ms = *win_max_dsp_ms = 0;
    if (fdec && pace_ff_prev)
        ff_dec_get_stats(fdec, pace_ff_prev);
}

static bool player_sync_output_pipeline(audio_out **out_ptr, unsigned int gen,
                                        ff_dec_t *fdec, const ff_dec_info_t *finfo,
                                        bool use_legacy_so, unsigned int preferred_rate,
                                        dsee_stage_t *dsee, int max_mode,
                                        player_pipeline_t *pipe)
{
    int req_prof = dsee_stage_clamp_profile(atomic_load(&dsee_req_mode));
    bool req_up = atomic_load(&dsee_req_upsample);
    dsee_mode_t req_mode = dsee_stage_effective_user_mode((dsee_profile_t)req_prof, req_up);
    int cap = dsee_stage_clamp_mode(max_mode);
    int user_mode = ((int)req_mode < cap) ? (int)req_mode : cap;
    bool plan_bt = audio_out_bluetooth_active();
    const char *codec = (!use_legacy_so && finfo) ? finfo->codec : "";
    int src_rate = (!use_legacy_so && finfo) ? finfo->src_rate : 0;
    int src_ch = (!use_legacy_so && finfo) ? finfo->src_channels : 0;
    int br = (!use_legacy_so && finfo) ? finfo->bit_rate : 0;

    unsigned int planned_dec = 0;
    dsee_mode_t planned_eff = DSEE_MODE_OFF;
    const char *plan_reason = "off";
    unsigned int planned_out = dsee_stage_plan_rates(
        (dsee_mode_t)user_mode, codec, src_rate, plan_bt,
        (use_legacy_so || !fdec), &planned_dec, &planned_eff, &plan_reason);

    unsigned int target_out_rate = (planned_out > 0) ? planned_out : preferred_rate;
    if (!ensure_audio_out(out_ptr, gen, target_out_rate))
        return false;

    /* Re-check actual route in case BT connected/disconnected during open */
    bool actual_bt = audio_out_is_bluetooth(*out_ptr);
    if (actual_bt != plan_bt && dsee) {
        planned_out = dsee_stage_plan_rates(
            (dsee_mode_t)user_mode, codec, src_rate, actual_bt,
            (use_legacy_so || !fdec), &planned_dec, &planned_eff, &plan_reason);
        unsigned int retry_rate = (planned_out > 0) ? planned_out : preferred_rate;
        if (!ensure_audio_out(out_ptr, gen, retry_rate))
            return false;
        actual_bt = audio_out_is_bluetooth(*out_ptr);
    }

    unsigned int out_rate = audio_out_get_rate(*out_ptr);
    if (out_rate == 0)
        out_rate = APP_AUDIO_RATE;

    unsigned int dec_rate = out_rate;
    bool active = false;
    dsee_mode_t eff = DSEE_MODE_OFF;
    const char *reason = plan_reason;

    if (dsee && planned_out > 0 && planned_dec > 0) {
        /* If BT negotiated 44.1k/48k different from planned_dec, let ff_dec match BT for F76. */
        unsigned int cfg_dec_rate = planned_dec;
        if (actual_bt && (out_rate == 44100U || out_rate == 48000U) && out_rate != cfg_dec_rate)
            cfg_dec_rate = out_rate;

        dsee_stage_cfg_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.user_mode = (dsee_mode_t)user_mode;
        cfg.profile = (dsee_profile_t)req_prof;
        cfg.codec = codec;
        cfg.src_rate = src_rate;
        cfg.src_channels = src_ch;
        cfg.bit_rate_bps = br;
        cfg.dec_rate = (int)cfg_dec_rate;
        cfg.out_rate = (int)out_rate;
        cfg.is_bluetooth = actual_bt;
        cfg.legacy_decoder = (use_legacy_so || !fdec);
        active = dsee_stage_configure(dsee, &cfg, &reason);
        if (active) {
            dec_rate = cfg_dec_rate;
            eff = dsee_stage_effective_mode(dsee);
        }
    } else if (dsee) {
        (void)dsee_stage_configure(dsee, NULL, NULL);
    }

    if (fdec)
        ff_dec_set_output_rate(fdec, (int)dec_rate);
    if (*out_ptr)
        audio_out_trigger_fade_in(*out_ptr);

    if (pipe) {
        pipe->dec_rate = dec_rate;
        pipe->out_rate = out_rate;
        pipe->applied_profile = req_prof;
        pipe->applied_upsample = req_up;
        pipe->dsee_active = active;
        pipe->eff_mode = eff;
    }
    publish_dsee_state(gen, active, eff, out_rate);

    if (req_prof != DSEE_PROFILE_OFF) {
        app_logf("player", "DSEE cfg: prof=%s up=%d req=%s eff=%s active=%d codec=%s src=%dHz/%dch/%dkbps dec=%uHz out=%uHz bt=%d lv=%d reason=%s",
                 dsee_stage_profile_name((dsee_profile_t)req_prof),
                 req_up ? 1 : 0,
                 dsee_stage_mode_name(req_mode),
                 dsee_stage_mode_name(eff),
                 active ? 1 : 0,
                 codec[0] ? codec : "legacy",
                 src_rate, src_ch, br / 1000,
                 dec_rate, out_rate,
                 actual_bt ? 1 : 0,
                 dsee ? dsee_stage_level(dsee) : 16,
                 reason ? reason : "?");
    }
    return true;
}

static void run_play_job(play_job_t *job, audio_out **out_ptr,
                         dsee_stage_t *dsee, int32_t *dsee_out_buf)
{
    bool is_podcast = strcmp(job->media_type, "podcast") == 0;
    bool is_radio = !is_podcast;

    /* Immediately mute & release previous output before network open to avoid underrun/pop. */
    reset_or_reopen_audio_out(out_ptr);

    if (!app.audio_enabled) {
        set_state(job->gen, PLAYER_ERROR, "Audio disabled");
        return;
    }

    /* Wait briefly for background DAC init at boot if needed */
    for (int wait = 0; wait < 40 && !app.audio && !job_cancelled(job->gen); ++wait)
        usleep(50000);

    if (!app.audio && !audio_out_bluetooth_active()) {
        set_state(job->gen, PLAYER_ERROR, "音频硬件未就绪");
        return;
    }

    int start_sec = is_podcast && job->resume_sec > 0 ? job->resume_sec : 0;
    bool use_mp3_byte_seek = is_podcast && is_mp3_path_or_url(job->url);
    bool fast_reopen = false;
    unsigned int radio_reopens = 0;
    unsigned int podcast_reopens = 0;
    bool pause_reopen_used = false;
    unsigned int runaway_reopens = 0;
    bool use_legacy_so = false;
    int runtime_cap_mode = DSEE_MODE_HX_2X;
    int32_t samples[BLOCK_FRAMES * PCM_CHANNELS];
    uint64_t last_bp_save_ms = player_monotonic_ms();

    downloader_set_playback_active(true);

    while (!job_cancelled(job->gen)) {
        uint64_t job_open_ms = player_monotonic_ms();
        const char *open_url = job->url;

        ff_dec_t *fdec = NULL;
        ff_dec_info_t finfo;
        memset(&finfo, 0, sizeof(finfo));
        int handle = -1;
        bool did_byte_seek = false;

        if (!use_legacy_so) {
            ff_dec_status_t frc = open_stream_direct(job, is_radio, use_mp3_byte_seek, start_sec,
                                                     &did_byte_seek, &fdec, &finfo);
            if (frc == FFDEC_ABORTED || job_cancelled(job->gen)) {
                ff_dec_close(fdec);
                downloader_set_playback_active(false);
                return;
            }
            if (frc == FFDEC_UNAVAILABLE && open_url[0] == '/') {
                app_logf("player", "Direct FFmpeg 4.2.2 unavailable, falling back to libfiio_decoder.so for local file");
                use_legacy_so = true;
            } else if (frc != FFDEC_OK) {
                set_state(job->gen, PLAYER_ERROR, "无法打开音频流");
                downloader_set_playback_active(false);
                return;
            } else if (fdec && did_byte_seek) {
                ff_dec_set_discard_ms(fdec, 120U);
            }
        }

        if (use_legacy_so) {
            if (!load_decoder_once()) {
                set_state(job->gen, PLAYER_ERROR, "解码库不可用");
                return;
            }
            if (job->url[0] == '/' && job->dur_sec <= 0) {
                int d = probe_local_duration(job->url);
                if (d > 0) {
                    job->dur_sec = d;
                    pthread_mutex_lock(&state_lock);
                    if (atomic_load(&active_gen) == job->gen)
                        cur_dur_sec = d;
                    pthread_mutex_unlock(&state_lock);
                }
            }
            handle = open_stream_url_with_retry(job, open_url);
            if (handle < 0) {
                if (!job_cancelled(job->gen))
                    set_state(job->gen, PLAYER_ERROR, "无法打开音频流");
                return;
            }
            /* Immediately abort if job was cancelled while blocked inside AudioCodecOpen */
            if (job_cancelled(job->gen)) {
                dec.close(handle);
                return;
            }
        } else if (finfo.duration_sec > 0 && job->dur_sec <= 0) {
            job->dur_sec = finfo.duration_sec;
            pthread_mutex_lock(&state_lock);
            if (atomic_load(&active_gen) == job->gen)
                cur_dur_sec = finfo.duration_sec;
            pthread_mutex_unlock(&state_lock);
        }

        uint64_t t_after_open = player_monotonic_ms();
        int64_t base_ms = 0;
        uint64_t played_frames = 0;
        if (is_podcast && start_sec > 0) {
            if (did_byte_seek) {
                base_ms = (int64_t)start_sec * 1000;
            } else if (fdec) {
                int64_t actual_ms = 0;
                ff_dec_status_t src = ff_dec_seek(fdec, (int64_t)start_sec * 1000, &actual_ms);
                if (src == FFDEC_ABORTED || job_cancelled(job->gen)) {
                    ff_dec_close(fdec);
                    return;
                }
                if (src == FFDEC_OK)
                    base_ms = actual_ms;
            } else {
                uint64_t st0 = player_monotonic_ms();
                int sr = dec.seek(handle, (double)start_sec * 1000.0);
                uint64_t sel = player_monotonic_ms() - st0;
                if (sr != 0)
                    app_logf("player", "Seek target=%ds ret=%d elapsed=%llums", start_sec, sr, (unsigned long long)sel);
                if (job_cancelled(job->gen)) {
                    dec.close(handle);
                    return;
                }
                if (sr >= 0)
                    base_ms = (int64_t)start_sec * 1000;
            }
            pthread_mutex_lock(&state_lock);
            if (atomic_load(&active_gen) == job->gen)
                cur_pos_ms = base_ms;
            pthread_mutex_unlock(&state_lock);
        } else if (is_podcast) {
            pthread_mutex_lock(&state_lock);
            if (atomic_load(&active_gen) == job->gen)
                cur_pos_ms = 0;
            pthread_mutex_unlock(&state_lock);
        }

        uint64_t t_after_seek = player_monotonic_ms();
        unsigned int preferred_rate = (!use_legacy_so && finfo.src_rate > 0)
                                          ? (unsigned int)finfo.src_rate
                                          : APP_AUDIO_RATE;
        reset_or_reopen_audio_out(out_ptr);
        player_pipeline_t pipe;
        memset(&pipe, 0, sizeof(pipe));
        if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                         preferred_rate, dsee, runtime_cap_mode, &pipe)) {
            if (fdec) ff_dec_close(fdec);
            else dec.close(handle);
            if (!job_cancelled(job->gen))
                set_state(job->gen, PLAYER_ERROR, "打开音频输出失败");
            return;
        }
        uint64_t t_after_out = player_monotonic_ms();
        unsigned int out_rate = pipe.out_rate;

        unsigned int empty_reads = 0;
        unsigned int bad_reads = 0;
        unsigned int pace_warmup_frames = 0;
        unsigned int pace_window_frames = 0;
        uint64_t pace_window_start_ms = 0;
        uint64_t pace_safe_frames = 0;
        unsigned int pace_recoveries = 0;
        unsigned int overload_windows = 0;
        uint64_t win_dec_ms = 0;
        uint64_t win_max_dec_ms = 0;
        uint64_t win_wr_ms = 0;
        uint64_t win_max_wr_ms = 0;
        uint64_t win_dsp_ms = 0;
        uint64_t win_max_dsp_ms = 0;
        uint64_t health_start_ms = player_monotonic_ms();
        uint64_t health_dec_ms = 0;
        uint64_t health_max_dec_ms = 0;
        uint64_t health_wr_ms = 0;
        uint64_t health_max_wr_ms = 0;
        uint64_t health_dsp_ms = 0;
        uint64_t health_max_dsp_ms = 0;
        unsigned int health_xruns = 0;
        uint64_t health_frames = 0;
        uint64_t last_slow_read_log_ms = 0;
        ff_dec_stats_t health_ff_prev;
        ff_dec_stats_t pace_ff_prev;
        memset(&health_ff_prev, 0, sizeof(health_ff_prev));
        memset(&pace_ff_prev, 0, sizeof(pace_ff_prev));
        if (fdec) {
            ff_dec_get_stats(fdec, &health_ff_prev);
            pace_ff_prev = health_ff_prev;
        }
        bool wrote_audio = false;
        bool need_reopen = false;
        bool finished = false;
        bool was_paused = false;
        bool pause_seek_reopen = false;
        uint64_t pause_start_ms = 0;

        while (!job_cancelled(job->gen)) {
            if (atomic_load(&pause_flag)) {
                if (!was_paused) {
                    was_paused = true;
                    pause_start_ms = player_monotonic_ms();
                    set_state(job->gen, PLAYER_PAUSED, NULL);
                    downloader_set_playback_active(false);
                    if (is_podcast && wrote_audio) {
                        int64_t pms = base_ms + (int64_t)((played_frames * 1000ULL) / out_rate);
                        store_save_breakpoint(job->orig_url, job->title, job->subtitle, (int)(pms / 1000), job->dur_sec);
                    }
                    if (*out_ptr) {
                        if (audio_out_is_bluetooth(*out_ptr)) {
                            audio_out_soft_silence(*out_ptr, 50U);
                        } else {
                            (void)app_dac_set_mute(true);
                            audio_out_close(*out_ptr);
                            *out_ptr = NULL;
                        }
                    } else {
                        (void)app_dac_set_mute(true);
                    }
                }
                if (*out_ptr && audio_out_is_bluetooth(*out_ptr) &&
                    (audio_out_get_version(*out_ptr) != audio_out_route_version() ||
                     (player_monotonic_ms() - pause_start_ms) >= 15000ULL)) {
                    audio_out_close(*out_ptr);
                    *out_ptr = NULL;
                }
                if (!audio_out_bluetooth_active() && app_dac_is_powered() &&
                    (player_monotonic_ms() - pause_start_ms) >= 5000ULL) {
                    (void)app_dac_set_power(false);
                }
                if (atomic_exchange(&seek_flag, false) && is_podcast) {
                    int target = atomic_load(&seek_target_sec);
                    if (target < 0)
                        target = 0;
                    if (job->dur_sec > 0 && target > job->dur_sec)
                        target = job->dur_sec;
                    if (use_mp3_byte_seek) {
                        start_sec = target;
                        base_ms = (int64_t)target * 1000;
                        played_frames = 0;
                        pause_seek_reopen = true;
                        pthread_mutex_lock(&state_lock);
                        if (atomic_load(&active_gen) == job->gen)
                            cur_pos_ms = base_ms;
                        pthread_mutex_unlock(&state_lock);
                        store_save_breakpoint(job->orig_url, job->title, job->subtitle, target, job->dur_sec);
                    } else if (fdec) {
                        int64_t actual_ms = 0;
                        ff_dec_status_t src = ff_dec_seek(fdec, (int64_t)target * 1000, &actual_ms);
                        if (src == FFDEC_ABORTED || job_cancelled(job->gen))
                            break;
                        if (src == FFDEC_OK) {
                            base_ms = actual_ms;
                            played_frames = 0;
                            empty_reads = 0;
                            if (dsee)
                                dsee_stage_reset(dsee);
                            pthread_mutex_lock(&state_lock);
                            if (atomic_load(&active_gen) == job->gen)
                                cur_pos_ms = base_ms;
                            pthread_mutex_unlock(&state_lock);
                            store_save_breakpoint(job->orig_url, job->title, job->subtitle,
                                                  (int)(base_ms / 1000), job->dur_sec);
                        } else {
                            start_sec = target;
                            base_ms = (int64_t)target * 1000;
                            played_frames = 0;
                            pause_seek_reopen = true;
                            pthread_mutex_lock(&state_lock);
                            if (atomic_load(&active_gen) == job->gen)
                                cur_pos_ms = base_ms;
                            pthread_mutex_unlock(&state_lock);
                        }
                    } else {
                        int sr = dec.seek(handle, (double)target * 1000.0);
                        if (job_cancelled(job->gen))
                            break;
                        if (sr >= 0) {
                            base_ms = (int64_t)target * 1000;
                            played_frames = 0;
                            empty_reads = 0;
                            pthread_mutex_lock(&state_lock);
                            if (atomic_load(&active_gen) == job->gen)
                                cur_pos_ms = base_ms;
                            pthread_mutex_unlock(&state_lock);
                            store_save_breakpoint(job->orig_url, job->title, job->subtitle, target, job->dur_sec);
                        } else {
                            start_sec = target;
                            base_ms = (int64_t)target * 1000;
                            played_frames = 0;
                            pause_seek_reopen = true;
                            pthread_mutex_lock(&state_lock);
                            if (atomic_load(&active_gen) == job->gen)
                                cur_pos_ms = base_ms;
                            pthread_mutex_unlock(&state_lock);
                        }
                    }
                }
                usleep(30000);
                continue;
            }
            if (was_paused) {
                was_paused = false;
                if (pause_seek_reopen) {
                    pause_seek_reopen = false;
                    need_reopen = true;
                    fast_reopen = true;
                    pause_reopen_used = false;
                    break;
                }
                downloader_set_playback_active(true);
                base_ms += (int64_t)((played_frames * 1000ULL) / out_rate);
                played_frames = 0;
                if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                 preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                    if (fdec) ff_dec_close(fdec);
                    else dec.close(handle);
                    if (!job_cancelled(job->gen))
                        set_state(job->gen, PLAYER_ERROR, "恢复音频输出失败");
                    downloader_set_playback_active(false);
                    return;
                }
                out_rate = pipe.out_rate;
                overload_windows = 0;
                reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                  &pace_safe_frames, played_frames,
                                  &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                  &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
                if (wrote_audio)
                    set_state(job->gen, PLAYER_PLAYING, NULL);
            }

            /* Live output route switch (BT connected/disconnected) */
            if (*out_ptr && audio_out_get_version(*out_ptr) != audio_out_route_version()) {
                base_ms += (int64_t)((played_frames * 1000ULL) / out_rate);
                played_frames = 0;
                if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                 preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                    if (fdec) ff_dec_close(fdec);
                    else dec.close(handle);
                    if (!job_cancelled(job->gen))
                        set_state(job->gen, PLAYER_ERROR, "切换音频输出失败");
                    return;
                }
                out_rate = pipe.out_rate;
                overload_windows = 0;
                reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                  &pace_safe_frames, played_frames,
                                  &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                  &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
            }

            /* Live DSEE mode or upsample toggle */
            if (dsee && (atomic_load(&dsee_req_mode) != pipe.applied_profile ||
                         atomic_load(&dsee_req_upsample) != pipe.applied_upsample)) {
                base_ms += (int64_t)((played_frames * 1000ULL) / out_rate);
                played_frames = 0;
                runtime_cap_mode = DSEE_MODE_HX_2X;
                overload_windows = 0;
                if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                 preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                    if (fdec) ff_dec_close(fdec);
                    else dec.close(handle);
                    if (!job_cancelled(job->gen))
                        set_state(job->gen, PLAYER_ERROR, "切换音频输出失败");
                    return;
                }
                out_rate = pipe.out_rate;
                reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                  &pace_safe_frames, played_frames,
                                  &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                  &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
            }

            if (atomic_exchange(&seek_flag, false) && is_podcast) {
                int target = atomic_load(&seek_target_sec);
                if (target < 0)
                    target = 0;
                if (job->dur_sec > 0 && target > job->dur_sec)
                    target = job->dur_sec;
                reset_or_reopen_audio_out(out_ptr);
                if (use_mp3_byte_seek) {
                    start_sec = target;
                    need_reopen = true;
                    fast_reopen = true;
                    pause_reopen_used = false;
                    break;
                }
                int sr = -1;
                int64_t new_base_ms = (int64_t)target * 1000;
                if (fdec) {
                    int64_t actual_ms = 0;
                    ff_dec_status_t src = ff_dec_seek(fdec, (int64_t)target * 1000, &actual_ms);
                    if (src == FFDEC_ABORTED || job_cancelled(job->gen))
                        break;
                    if (src == FFDEC_OK) {
                        sr = 0;
                        new_base_ms = actual_ms;
                    }
                } else {
                    uint64_t st0 = player_monotonic_ms();
                    sr = dec.seek(handle, (double)target * 1000.0);
                    uint64_t sel = player_monotonic_ms() - st0;
                    if (sr != 0)
                        app_logf("player", "Seek target=%ds ret=%d elapsed=%llums", target, sr, (unsigned long long)sel);
                    if (job_cancelled(job->gen))
                        break;
                }
                if (sr < 0) {
                    start_sec = target;
                    need_reopen = true;
                    break;
                }
                base_ms = new_base_ms;
                played_frames = 0;
                empty_reads = 0;
                overload_windows = 0;
                if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                 preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                    if (fdec) ff_dec_close(fdec);
                    else dec.close(handle);
                    if (!job_cancelled(job->gen))
                        set_state(job->gen, PLAYER_ERROR, "恢复音频输出失败");
                    return;
                }
                out_rate = pipe.out_rate;
                reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                  &pace_safe_frames, 0,
                                  &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                  &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
                pthread_mutex_lock(&state_lock);
                if (atomic_load(&active_gen) == job->gen)
                    cur_pos_ms = base_ms;
                pthread_mutex_unlock(&state_lock);
                store_save_breakpoint(job->orig_url, job->title, job->subtitle,
                                      (int)(base_ms / 1000), job->dur_sec);
                last_bp_save_ms = player_monotonic_ms();
            }

            const int frame_bytes = (int)(PCM_CHANNELS * sizeof(int32_t));
            int bytes = 0;
            bool got_abort = false;
            uint64_t t_dec0 = player_monotonic_ms();
            if (fdec) {
                unsigned int nframes = 0;
                ff_dec_status_t frc = ff_dec_read(fdec, samples, BLOCK_FRAMES, &nframes);
                if (frc == FFDEC_ABORTED) {
                    got_abort = true;
                } else if (frc == FFDEC_OK) {
                    bytes = (int)(nframes * PCM_CHANNELS * sizeof(int32_t));
                } else if (frc == FFDEC_EOF) {
                    bytes = DECODE_EOF;
                } else {
                    bytes = (int)frc - 10; /* negative error */
                }
            } else {
                bytes = dec.read(handle, (char *)samples, (int)sizeof(samples));
            }
            uint64_t t_dec1 = player_monotonic_ms();
            if (got_abort || job_cancelled(job->gen))
                break;

            uint64_t dt_dec = t_dec1 >= t_dec0 ? t_dec1 - t_dec0 : 0;
            win_dec_ms += dt_dec;
            if (dt_dec > win_max_dec_ms)
                win_max_dec_ms = dt_dec;
            health_dec_ms += dt_dec;
            if (dt_dec > health_max_dec_ms)
                health_max_dec_ms = dt_dec;
            if (dt_dec >= 1000ULL && (t_dec1 - last_slow_read_log_ms >= 2000ULL)) {
                last_slow_read_log_ms = t_dec1;
                app_logf("player", "Slow decode read=%llums bytes=%d engine=%s alsa_st=%d",
                         (unsigned long long)dt_dec, bytes, fdec ? "ffdec" : "fiio_so",
                         audio_out_query_alsa_state(*out_ptr));
            }
            if (bytes == 0) {
                unsigned int max_empty = is_radio ? 400U : 200U;
                if (++empty_reads <= max_empty) {
                    usleep(15000);
                    continue;
                }
                app_logf("player", "Empty reads timeout (%u), radio_reopens=%u", empty_reads, radio_reopens);
                if (is_radio && radio_reopens < MAX_RADIO_REOPENS) {
                    radio_reopens++;
                    need_reopen = true;
                    break;
                }
                set_state(job->gen, PLAYER_ERROR, "音频缓冲超时");
                break;
            }
            if (bytes == DECODE_EOF) {
                int64_t cur_ms = base_ms + (int64_t)((played_frames * 1000ULL) / out_rate);
                if (is_radio || radio_reopens > 0) {
                    app_logf("player", "DECODE_EOF after %lldms played (frames=%llu, radio_reopens=%u)",
                             (long long)cur_ms, (unsigned long long)played_frames, radio_reopens);
                }
                if (is_podcast && wrote_audio) {
                    if (job->dur_sec > 0 && cur_ms < ((int64_t)job->dur_sec - 15) * 1000 &&
                        podcast_reopens < 2U) {
                        podcast_reopens++;
                        pause_reopen_used = true;
                        start_sec = (int)(cur_ms / 1000);
                        need_reopen = true;
                        break;
                    }
                    if (dsee && dsee_out_buf && pipe.dsee_active && *out_ptr) {
                        unsigned int flush_frames = 0;
                        if (dsee_stage_flush(dsee, dsee_out_buf, DSEE_STAGE_OUT_MAX_FRAMES, &flush_frames) == 0 &&
                            flush_frames > 0) {
                            player_abort_ctx_t fctx = {
                                .gen = job->gen,
                                .route_ver = audio_out_get_version(*out_ptr),
                            };
                            (void)audio_out_write_ex(*out_ptr, dsee_out_buf, flush_frames,
                                                     player_job_abort_cb, &fctx);
                            played_frames += flush_frames;
                            health_frames += flush_frames;
                        }
                    }
                    if (*out_ptr)
                        (void)audio_out_drain(*out_ptr);
                    finished = true;
                    break;
                }
                if (is_radio && radio_reopens < MAX_RADIO_REOPENS) {
                    radio_reopens++;
                    need_reopen = true;
                    break;
                }
                set_state(job->gen, PLAYER_ERROR, "音频流已断开");
                break;
            }

            if (bytes < 0 || bytes > (int)sizeof(samples) || bytes % frame_bytes != 0) {
                if (bytes < 0 && is_radio && ++bad_reads <= 3U) {
                    app_logf("player", "Transient decode read err=%d (skip %u/3)", bytes, bad_reads);
                    usleep(10000);
                    continue;
                }
                if (is_podcast && wrote_audio && podcast_reopens < 2U) {
                    int64_t cur_ms = base_ms + (int64_t)((played_frames * 1000ULL) / out_rate);
                    podcast_reopens++;
                    app_logf("player", "Podcast decode err=%d at %lldms, reopen %u/2",
                             bytes, (long long)cur_ms, podcast_reopens);
                    start_sec = (int)(cur_ms / 1000);
                    need_reopen = true;
                    break;
                }
                app_logf("player", "Invalid decode read bytes=%d (radio_reopens=%u)", bytes, radio_reopens);
                if (is_radio && radio_reopens < MAX_RADIO_REOPENS) {
                    radio_reopens++;
                    need_reopen = true;
                    break;
                }
                set_state(job->gen, PLAYER_ERROR, "解码数据异常");
                break;
            }

            unsigned int frames = (unsigned int)(bytes / frame_bytes);
            const int32_t *write_pcm = samples;
            unsigned int out_frames = frames;
            if (dsee && dsee_out_buf && pipe.dsee_active) {
                uint64_t t_dsp0 = player_monotonic_ms();
                unsigned int dout = 0;
                int drc = dsee_stage_process(dsee, samples, frames, dsee_out_buf,
                                             DSEE_STAGE_OUT_MAX_FRAMES, &dout);
                uint64_t t_dsp1 = player_monotonic_ms();
                uint64_t dt_dsp = t_dsp1 >= t_dsp0 ? t_dsp1 - t_dsp0 : 0;
                win_dsp_ms += dt_dsp;
                if (dt_dsp > win_max_dsp_ms)
                    win_max_dsp_ms = dt_dsp;
                health_dsp_ms += dt_dsp;
                if (dt_dsp > health_max_dsp_ms)
                    health_max_dsp_ms = dt_dsp;
                if (drc != 0) {
                    if (pipe.eff_mode == DSEE_MODE_HX_2X) {
                        app_logf("player", "DSEE proc err=%d, step down 2x->f76", drc);
                        runtime_cap_mode = DSEE_MODE_F76;
                        overload_windows = 0;
                        base_ms += (int64_t)((played_frames * 1000ULL) / out_rate);
                        played_frames = 0;
                        if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                         preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                            set_state(job->gen, PLAYER_ERROR, "切换音频输出失败");
                            break;
                        }
                        out_rate = pipe.out_rate;
                        reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                          &pace_safe_frames, played_frames,
                                          &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                          &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
                        continue;
                    }
                    app_logf("player", "DSEE proc err=%d, forcing bypass", drc);
                    dsee_stage_force_bypass(dsee, "proc_err");
                    pipe.dsee_active = false;
                    pipe.eff_mode = DSEE_MODE_OFF;
                    publish_dsee_state(job->gen, false, DSEE_MODE_OFF, out_rate);
                    if (pipe.dec_rate != pipe.out_rate)
                        continue;
                } else {
                    if (dout == 0) {
                        empty_reads = 0;
                        bad_reads = 0;
                        continue;
                    }
                    write_pcm = dsee_out_buf;
                    out_frames = dout;
                }
            }
            player_abort_ctx_t wctx = {
                .gen = job->gen,
                .route_ver = audio_out_get_version(*out_ptr),
            };
            uint64_t t_wr0 = player_monotonic_ms();
            int wr_ret = audio_out_write_ex(*out_ptr, write_pcm, out_frames, player_job_abort_cb, &wctx);
            uint64_t t_wr1 = player_monotonic_ms();
            uint64_t dt_wr = t_wr1 >= t_wr0 ? t_wr1 - t_wr0 : 0;
            win_wr_ms += dt_wr;
            if (dt_wr > win_max_wr_ms)
                win_max_wr_ms = dt_wr;
            health_wr_ms += dt_wr;
            if (dt_wr > health_max_wr_ms)
                health_max_wr_ms = dt_wr;
            if (job_cancelled(job->gen))
                break;
            if (*out_ptr && audio_out_get_version(*out_ptr) != audio_out_route_version())
                continue;
            if (wr_ret != 0) {
                bool was_bt = audio_out_is_bluetooth(*out_ptr);
                unsigned int prev_out_rate = out_rate;
                app_logf("player", "Write error (bt=%d), reopening output", was_bt ? 1 : 0);
                audio_out_close(*out_ptr);
                *out_ptr = NULL;
                if (was_bt) {
                    wireless_request_bt_check();
                    if (player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                    preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                        if (!audio_out_is_bluetooth(*out_ptr)) {
                            wireless_notify_bt_audio_lost();
                            audio_out_sync_version(*out_ptr);
                        }
                        out_rate = pipe.out_rate;
                        reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                          &pace_safe_frames, played_frames,
                                          &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                          &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
                        if (pipe.out_rate != prev_out_rate)
                            continue;
                        wctx.route_ver = audio_out_get_version(*out_ptr);
                        if (audio_out_write_ex(*out_ptr, write_pcm, out_frames, player_job_abort_cb, &wctx) == 0)
                            goto written_ok;
                    }
                    if (audio_out_bluetooth_active()) {
                        set_state(job->gen, PLAYER_ERROR, "蓝牙音频输出中断");
                        break;
                    }
                } else {
                    if (app.audio) {
                        (void)app_dac_set_power(true);
                        (void)app_dac_set_rate(out_rate);
                        (void)app_apply_volume(app.audio, app_get_local_volume());
                        (void)app_dac_set_mute(false);
                    }
                    if (player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                    preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                        out_rate = pipe.out_rate;
                        reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                          &pace_safe_frames, played_frames,
                                          &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                          &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
                        if (pipe.out_rate != prev_out_rate)
                            continue;
                        wctx.route_ver = audio_out_get_version(*out_ptr);
                        if (audio_out_write_ex(*out_ptr, write_pcm, out_frames, player_job_abort_cb, &wctx) == 0)
                            goto written_ok;
                    }
                }
                set_state(job->gen, PLAYER_ERROR, "音频输出失败");
                break;
            }
written_ok:
            empty_reads = 0;
            bad_reads = 0;
            played_frames += out_frames;
            health_frames += out_frames;
            uint64_t ten_sec_frames = (uint64_t)out_rate * 10ULL;
            if (is_radio && radio_reopens > 0 && played_frames >= ten_sec_frames) {
                radio_reopens = 0;
            }
            if (is_podcast && podcast_reopens > 0 && played_frames >= ten_sec_frames) {
                podcast_reopens = 0;
            }
            unsigned int pace_warmup_target = out_rate / 2U;
            unsigned int pace_window_target = out_rate * 2U;
            if (pace_warmup_frames < pace_warmup_target) {
                pace_warmup_frames += out_frames;
                if (pace_warmup_frames >= pace_warmup_target) {
                    pace_window_start_ms = player_monotonic_ms();
                    pace_window_frames = 0;
                    pace_safe_frames = played_frames;
                    win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                    win_dsp_ms = win_max_dsp_ms = 0;
                    if (fdec)
                        ff_dec_get_stats(fdec, &pace_ff_prev);
                    audio_out_stats_t dummy;
                    audio_out_get_and_reset_stats(*out_ptr, &dummy);
                }
            } else {
                pace_window_frames += out_frames;
                if (pace_window_frames >= pace_window_target) {
                    uint64_t now_ms = player_monotonic_ms();
                    uint64_t elapsed_ms = now_ms >= pace_window_start_ms ? now_ms - pace_window_start_ms : 0;
                    if (elapsed_ms < PACE_MIN_ELAPSED_MS) {
                        bool is_bt = audio_out_is_bluetooth(*out_ptr);
                        audio_out_stats_t st;
                        audio_out_get_and_reset_stats(*out_ptr, &st);
                        health_xruns += st.xrun_recoveries;
                        played_frames = pace_safe_frames;
                        int64_t safe_ms = base_ms + (int64_t)((played_frames * 1000ULL) / out_rate);
                        app_logf("player", "Audio runaway detected: %u frames in %llu ms (bt=%d), dec=%llums(max=%llu) dsp=%llums(max=%llu) wr=%llums(max=%llu) calls=%u zero=%u pos=%u xruns=%u alsa_st=%d avail=%ld delay=%ld appl=%lu hw=%lu, recovery=%u, safe_ms=%lld",
                                 pace_window_frames, (unsigned long long)elapsed_ms, is_bt ? 1 : 0,
                                 (unsigned long long)win_dec_ms, (unsigned long long)win_max_dec_ms,
                                 (unsigned long long)win_dsp_ms, (unsigned long long)win_max_dsp_ms,
                                 (unsigned long long)win_wr_ms, (unsigned long long)win_max_wr_ms,
                                 st.write_calls, st.zero_returns, st.pos_returns, st.xrun_recoveries,
                                 st.alsa_state, st.alsa_avail, st.alsa_delay, st.alsa_appl, st.alsa_hw,
                                 pace_recoveries + 1, (long long)safe_ms);
                        pthread_mutex_lock(&state_lock);
                        if (atomic_load(&active_gen) == job->gen)
                            cur_pos_ms = safe_ms;
                        pthread_mutex_unlock(&state_lock);
                        if (*out_ptr) {
                            audio_out_close(*out_ptr);
                            *out_ptr = NULL;
                        }
                        if (!audio_out_bluetooth_active() && app.audio) {
                            (void)app_dac_set_power(true);
                            (void)app_dac_set_rate(out_rate);
                            (void)app_apply_volume(app.audio, app_get_volume());
                            (void)app_dac_set_mute(false);
                        }
                        if (++pace_recoveries == 1) {
                            if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                             preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                                set_state(job->gen, PLAYER_ERROR, "音频输出恢复失败");
                                break;
                            }
                            out_rate = pipe.out_rate;
                            reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                              &pace_safe_frames, played_frames,
                                              &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                              &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
                            continue;
                        } else if (runaway_reopens < 1) {
                            runaway_reopens++;
                            start_sec = (int)(safe_ms / 1000);
                            need_reopen = true;
                            break;
                        } else {
                            set_state(job->gen, PLAYER_ERROR, "音频输出异常，请重试");
                            break;
                        }
                    } else {
                        pace_recoveries = 0;
                        audio_out_stats_t pst;
                        audio_out_get_and_reset_stats(*out_ptr, &pst);
                        health_xruns += pst.xrun_recoveries;
                        uint64_t pure_cpu_ms = win_dsp_ms;
                        if (fdec) {
                            ff_dec_stats_t fcur;
                            ff_dec_get_stats(fdec, &fcur);
                            uint64_t ddc = fcur.decode_time_us >= pace_ff_prev.decode_time_us
                                               ? fcur.decode_time_us - pace_ff_prev.decode_time_us
                                               : 0;
                            uint64_t dsw = fcur.swr_time_us >= pace_ff_prev.swr_time_us
                                               ? fcur.swr_time_us - pace_ff_prev.swr_time_us
                                               : 0;
                            /* Exclude demux_time_us because av_read_frame() wraps blocking network IO. */
                            pure_cpu_ms += (ddc + dsw) / 1000ULL;
                            pace_ff_prev = fcur;
                        }
                        uint64_t nominal_ms = (out_rate > 0)
                                                  ? (((uint64_t)pace_window_frames * 1000ULL) / out_rate)
                                                  : 0ULL;
                        bool cpu_hot = pipe.dsee_active && (nominal_ms > 0) &&
                                       (pure_cpu_ms > (nominal_ms * 3ULL) / 4ULL);
                        bool cpu_busy = pipe.dsee_active && (nominal_ms > 0) &&
                                        (pure_cpu_ms > (nominal_ms * 55ULL) / 100ULL);
                        bool net_stalled = (win_max_dec_ms >= 250ULL);
                        overload_windows = cpu_hot ? (overload_windows + 1U) : 0U;

                        if (dsee && pipe.dsee_active &&
                            (overload_windows >= 2U || (pst.xrun_recoveries > 0 && cpu_busy && !net_stalled))) {
                            const char *why = (pst.xrun_recoveries > 0) ? "xrun_guard" : "cpu_overload";
                            if (pipe.eff_mode == DSEE_MODE_HX_2X) {
                                app_logf("player", "DSEE step down 2x->f76 (%s: cpu=%llums/%llums dsp=%llums xruns=%u)",
                                         why, (unsigned long long)pure_cpu_ms,
                                         (unsigned long long)nominal_ms,
                                         (unsigned long long)win_dsp_ms,
                                         pst.xrun_recoveries);
                                runtime_cap_mode = DSEE_MODE_F76;
                                overload_windows = 0;
                                base_ms += (int64_t)((played_frames * 1000ULL) / out_rate);
                                played_frames = 0;
                                if (!player_sync_output_pipeline(out_ptr, job->gen, fdec, &finfo, use_legacy_so,
                                                                 preferred_rate, dsee, runtime_cap_mode, &pipe)) {
                                    set_state(job->gen, PLAYER_ERROR, "切换音频输出失败");
                                    break;
                                }
                                out_rate = pipe.out_rate;
                                reset_pace_window(&pace_warmup_frames, &pace_window_frames, &pace_window_start_ms,
                                                  &pace_safe_frames, played_frames,
                                                  &win_dec_ms, &win_max_dec_ms, &win_wr_ms, &win_max_wr_ms,
                                                  &win_dsp_ms, &win_max_dsp_ms, fdec, &pace_ff_prev);
                                continue;
                            }
                            app_logf("player", "DSEE force bypass (%s: cpu=%llums/%llums dsp=%llums xruns=%u)",
                                     why, (unsigned long long)pure_cpu_ms,
                                     (unsigned long long)nominal_ms,
                                     (unsigned long long)win_dsp_ms,
                                     pst.xrun_recoveries);
                            dsee_stage_force_bypass(dsee, why);
                            overload_windows = 0;
                            pipe.dsee_active = false;
                            pipe.eff_mode = DSEE_MODE_OFF;
                            publish_dsee_state(job->gen, false, DSEE_MODE_OFF, out_rate);
                        } else if (dsee && pipe.dsee_active && pst.xrun_recoveries > 0 &&
                                   (!cpu_busy || net_stalled)) {
                            app_logf("player", "DSEE kept active across non-CPU XRUN (cpu=%llums/%llums dsp=%llums max_dec=%llums xruns=%u)",
                                     (unsigned long long)pure_cpu_ms,
                                     (unsigned long long)nominal_ms,
                                     (unsigned long long)win_dsp_ms,
                                     (unsigned long long)win_max_dec_ms,
                                     pst.xrun_recoveries);
                        }

                        pace_window_start_ms = now_ms;
                        pace_window_frames = 0;
                        pace_safe_frames = played_frames;
                        win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                        win_dsp_ms = win_max_dsp_ms = 0;
                        if (now_ms >= health_start_ms + 30000ULL) {
                            audio_out_stats_t hst;
                            audio_out_get_and_reset_stats(*out_ptr, &hst);
                            health_xruns += hst.xrun_recoveries;
                            if (fdec) {
                                ff_dec_stats_t fnow;
                                ff_dec_get_stats(fdec, &fnow);
                                uint64_t dio = (fnow.io_time_us - health_ff_prev.io_time_us) / 1000ULL;
                                uint64_t ddm = (fnow.demux_time_us - health_ff_prev.demux_time_us) / 1000ULL;
                                uint64_t ddc = (fnow.decode_time_us - health_ff_prev.decode_time_us) / 1000ULL;
                                uint64_t dsw = (fnow.swr_time_us - health_ff_prev.swr_time_us) / 1000ULL;
                                uint64_t derr = fnow.decode_errors - health_ff_prev.decode_errors;
                                health_ff_prev = fnow;
                                if (derr > 0 || health_xruns > 0 || pipe.dsee_active) {
                                    app_logf("player", "Health (%llus) engine=ffdec(%s) out=%uHz frames=%llu io=%llums demux=%llums dec=%llums(max=%llu) swr=%llums dsp=%llums(max=%llu) wr=%llums(max=%llu) errs=%llu xruns=%u dsee=%d/%s rss=%uKB",
                                             (unsigned long long)((now_ms - health_start_ms) / 1000ULL),
                                             fnow.codec,
                                             out_rate,
                                             (unsigned long long)health_frames,
                                             (unsigned long long)dio,
                                             (unsigned long long)ddm,
                                             (unsigned long long)ddc,
                                             (unsigned long long)health_max_dec_ms,
                                             (unsigned long long)dsw,
                                             (unsigned long long)health_dsp_ms,
                                             (unsigned long long)health_max_dsp_ms,
                                             (unsigned long long)health_wr_ms,
                                             (unsigned long long)health_max_wr_ms,
                                             (unsigned long long)derr,
                                             health_xruns,
                                             pipe.dsee_active ? 1 : 0,
                                             dsee_stage_mode_name(pipe.eff_mode),
                                             player_read_rss_kb());
                                }
                            } else if (health_xruns > 0) {
                                app_logf("player", "Health (%llus) engine=fiio_so out=%uHz frames=%llu dec=%llums(max=%llu) wr=%llums(max=%llu) calls=%u zero=%u pos=%u xruns=%u alsa_st=%d delay=%ld rss=%uKB",
                                         (unsigned long long)((now_ms - health_start_ms) / 1000ULL),
                                         out_rate,
                                         (unsigned long long)health_frames,
                                         (unsigned long long)health_dec_ms, (unsigned long long)health_max_dec_ms,
                                         (unsigned long long)health_wr_ms, (unsigned long long)health_max_wr_ms,
                                         pst.write_calls, pst.zero_returns, pst.pos_returns, health_xruns,
                                         hst.alsa_state, hst.alsa_delay,
                                         player_read_rss_kb());
                            }
                            health_start_ms = now_ms;
                            health_dec_ms = health_max_dec_ms = 0;
                            health_wr_ms = health_max_wr_ms = 0;
                            health_dsp_ms = health_max_dsp_ms = 0;
                            health_xruns = 0;
                            health_frames = 0;
                        }
                    }
                }
            }
            if (!wrote_audio) {
                wrote_audio = true;
                uint64_t first_now = player_monotonic_ms();
                uint64_t open_to_sound = first_now - job_open_ms;
                set_state(job->gen, PLAYER_PLAYING, NULL);
                app_logf("player", "First audio playing (gen=%u, engine=%s, bt=%d, out=%uHz, dsee=%d/%s, open_to_sound=%llums)",
                         job->gen, fdec ? ff_dec_codec_name(fdec) : "fiio_so",
                         audio_out_is_bluetooth(*out_ptr) ? 1 : 0,
                         out_rate,
                         pipe.dsee_active ? 1 : 0,
                         dsee_stage_mode_name(pipe.eff_mode),
                         (unsigned long long)open_to_sound);
                if (open_to_sound >= 5000ULL) {
                    app_logf("player", "Slow open breakdown (open=%llums, seek=%llums, out=%llums, first_pcm=%llums)",
                             (unsigned long long)(t_after_open - job_open_ms),
                             (unsigned long long)(t_after_seek - t_after_open),
                             (unsigned long long)(t_after_out - t_after_seek),
                             (unsigned long long)(first_now - t_after_out));
                }
            }
            int64_t pos_ms = base_ms + (int64_t)((played_frames * 1000ULL) / out_rate);
            pthread_mutex_lock(&state_lock);
            if (atomic_load(&active_gen) == job->gen)
                cur_pos_ms = pos_ms;
            pthread_mutex_unlock(&state_lock);
            if (is_podcast && wrote_audio) {
                uint64_t now_bp = player_monotonic_ms();
                if (now_bp - last_bp_save_ms >= 15000ULL) {
                    last_bp_save_ms = now_bp;
                    store_save_breakpoint(job->orig_url, job->title, job->subtitle,
                                          (int)(pos_ms / 1000), job->dur_sec);
                }
            }
        }

        if (*out_ptr) {
            if (audio_out_is_bluetooth(*out_ptr)) {
                audio_out_soft_silence(*out_ptr, 50U);
            } else {
                audio_out_close(*out_ptr);
                *out_ptr = NULL;
            }
        }

        if (fdec)
            ff_dec_close(fdec);
        else
            dec.close(handle);
        (void)pause_reopen_used;

        if (finished) {
            if (is_podcast)
                store_clear_breakpoint(job->orig_url, job->title, job->subtitle);
            set_state(job->gen, PLAYER_FINISHED, NULL);
            downloader_set_playback_active(false);
            return;
        }
        if (need_reopen && !job_cancelled(job->gen)) {
            if (fast_reopen) {
                fast_reopen = false;
                continue;
            }
            int delay_ms = is_radio ? (radio_reopens <= 2U ? 800 : 1500) : 400;
            app_logf("player", "Reopening stream in %dms (radio_reopens=%u podcast_reopens=%u)",
                     delay_ms, radio_reopens, podcast_reopens);
            set_state(job->gen, PLAYER_CONNECTING, NULL);
            sleep_ms_interruptible(job->gen, delay_ms);
            continue;
        }
        downloader_set_playback_active(false);
        return;
    }
    downloader_set_playback_active(false);
}

static void *play_worker_main(void *arg)
{
    (void)arg;
    audio_out *shared_out = NULL;
    uint64_t bt_idle_since_ms = 0;
    dsee_stage_t *shared_dsee = dsee_stage_create();
    int32_t *dsee_out_buf = malloc(DSEE_STAGE_OUT_MAX_FRAMES * PCM_CHANNELS * sizeof(int32_t));
    if (!shared_dsee || !dsee_out_buf) {
        app_logf("player", "DSEE stage init failed (disabled)");
        dsee_stage_destroy(shared_dsee);
        shared_dsee = NULL;
        free(dsee_out_buf);
        dsee_out_buf = NULL;
    }

    for (;;) {
        play_job_t *job = NULL;
        pthread_mutex_lock(&job_lock);
        while (!pending_job && !atomic_load(&shutdown_flag)) {
            if (shared_out && !audio_out_is_bluetooth(shared_out)) {
                audio_out_close(shared_out);
                shared_out = NULL;
                bt_idle_since_ms = 0;
                (void)app_dac_set_mute(true);
            } else if (shared_out && audio_out_is_bluetooth(shared_out)) {
                if (bt_idle_since_ms == 0)
                    bt_idle_since_ms = player_monotonic_ms();
                bool bt_route_stale = (audio_out_get_version(shared_out) != audio_out_route_version());
                bool bt_idle_expired = (player_monotonic_ms() - bt_idle_since_ms >= 15000ULL);
                if (bt_route_stale || bt_idle_expired) {
                    audio_out *to_close = shared_out;
                    shared_out = NULL;
                    bt_idle_since_ms = 0;
                    pthread_mutex_unlock(&job_lock);
                    audio_out_close(to_close);
                    pthread_mutex_lock(&job_lock);
                    continue;
                }
                struct timespec ts;
                clock_gettime(job_cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
                ts.tv_sec += 1;
                (void)pthread_cond_timedwait(&job_cond, &job_lock, &ts);
                continue;
            }
            if (app_dac_is_powered()) {
                struct timespec ts;
                clock_gettime(job_cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
                ts.tv_sec += 5;
                int wr = pthread_cond_timedwait(&job_cond, &job_lock, &ts);
                if (wr == ETIMEDOUT && !pending_job && !atomic_load(&shutdown_flag)) {
                    pthread_mutex_unlock(&job_lock);
                    (void)app_dac_set_power(false);
                    pthread_mutex_lock(&job_lock);
                }
            } else {
                pthread_cond_wait(&job_cond, &job_lock);
            }
        }
        if (atomic_load(&shutdown_flag)) {
            pthread_mutex_unlock(&job_lock);
            break;
        }
        job = pending_job;
        pending_job = NULL;
        if (job && job->gen == atomic_load(&active_gen)) {
            atomic_store(&stop_flag, false);
            atomic_store(&pause_flag, false);
            atomic_store(&seek_flag, false);
        }
        pthread_mutex_unlock(&job_lock);

        if (!job)
            continue;
        if (job->gen == atomic_load(&active_gen) && !atomic_load(&shutdown_flag)) {
            bt_idle_since_ms = 0;
            run_play_job(job, &shared_out, shared_dsee, dsee_out_buf);
            if (shared_out && audio_out_is_bluetooth(shared_out)) {
                audio_out_soft_silence(shared_out, 50U);
                bt_idle_since_ms = player_monotonic_ms();
            }
            downloader_set_playback_active(false);
            if (atomic_load(&active_gen) == job->gen) {
                pthread_mutex_lock(&state_lock);
                cur_dsee_active = false;
                cur_dsee_eff_mode = DSEE_MODE_OFF;
                cur_out_rate = 0;
                if (cur_state == PLAYER_CONNECTING || (atomic_load(&stop_flag) && cur_state != PLAYER_FINISHED))
                    cur_state = PLAYER_STOPPED;
                pthread_mutex_unlock(&state_lock);
            }
        }
        free(job);
    }

    if (shared_out) {
        audio_out_close(shared_out);
        shared_out = NULL;
    }
    dsee_stage_destroy(shared_dsee);
    free(dsee_out_buf);
    atomic_store(&worker_exited, true);
    return NULL;
}

void player_set_connecting_hint(const char *media_type, const char *title, const char *subtitle)
{
    pthread_mutex_lock(&state_lock);
    cur_state = PLAYER_CONNECTING;
    if (media_type)
        snprintf(cur_type, sizeof(cur_type), "%s", media_type);
    if (title)
        snprintf(cur_title, sizeof(cur_title), "%s", title);
    if (subtitle)
        snprintf(cur_subtitle, sizeof(cur_subtitle), "%s", subtitle);
    cur_error[0] = '\0';
    cur_pos_ms = 0;
    pthread_mutex_unlock(&state_lock);
}

int player_play(const char *play_url, const char *orig_url,
                const char *media_type, const char *title,
                const char *subtitle, int resume_sec, int dur_sec)
{
    if (!play_url || !play_url[0])
        return -EINVAL;

    /* Save outgoing podcast breakpoint before replacing active track */
    save_current_breakpoint_sync();

    play_job_t *job = calloc(1, sizeof(*job));
    if (!job)
        return -ENOMEM;

    snprintf(job->url, sizeof(job->url), "%s", play_url);
    snprintf(job->orig_url, sizeof(job->orig_url), "%s", (orig_url && orig_url[0]) ? orig_url : play_url);
    snprintf(job->media_type, sizeof(job->media_type), "%s", (media_type && media_type[0]) ? media_type : "radio");
    snprintf(job->title, sizeof(job->title), "%s", title ? title : "");
    snprintf(job->subtitle, sizeof(job->subtitle), "%s", subtitle ? subtitle : "");
    job->resume_sec = resume_sec > 0 ? resume_sec : 0;
    job->dur_sec = dur_sec > 0 ? dur_sec : 0;

    pthread_mutex_lock(&job_lock);
    unsigned int gen = atomic_fetch_add(&active_gen, 1) + 1;
    job->gen = gen;
    atomic_store(&stop_flag, true);
    atomic_store(&pause_flag, false);
    atomic_store(&seek_flag, false);
    free(pending_job);
    pending_job = job;

    pthread_mutex_lock(&state_lock);
    cur_state = PLAYER_CONNECTING;
    snprintf(cur_url, sizeof(cur_url), "%s", job->url);
    snprintf(cur_orig_url, sizeof(cur_orig_url), "%s", job->orig_url);
    snprintf(cur_type, sizeof(cur_type), "%s", job->media_type);
    snprintf(cur_title, sizeof(cur_title), "%s", job->title);
    snprintf(cur_subtitle, sizeof(cur_subtitle), "%s", job->subtitle);
    cur_error[0] = '\0';
    cur_dur_sec = job->dur_sec;
    cur_pos_ms = (int64_t)job->resume_sec * 1000;
    cur_dsee_active = false;
    cur_dsee_eff_mode = DSEE_MODE_OFF;
    cur_out_rate = 0;
    pthread_mutex_unlock(&state_lock);

    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_lock);
    app_logf("player", "PLAY gen=%u type=%s resume=%ds dur=%ds title=%s",
             gen, job->media_type, job->resume_sec, job->dur_sec, job->title);
    return 0;
}

void player_request_stop(void)
{
    save_current_breakpoint_sync();
    pthread_mutex_lock(&job_lock);
    atomic_fetch_add(&active_gen, 1);
    atomic_store(&stop_flag, true);
    atomic_store(&pause_flag, false);
    free(pending_job);
    pending_job = NULL;
    pthread_mutex_lock(&state_lock);
    cur_state = PLAYER_STOPPED;
    cur_pos_ms = 0;
    cur_dsee_active = false;
    cur_dsee_eff_mode = DSEE_MODE_OFF;
    cur_out_rate = 0;
    pthread_mutex_unlock(&state_lock);
    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_lock);
}

void player_set_paused(bool paused)
{
    atomic_store(&pause_flag, paused);
}

void player_toggle_pause(void)
{
    pthread_mutex_lock(&state_lock);
    player_state_t st = cur_state;
    pthread_mutex_unlock(&state_lock);
    if (st == PLAYER_PLAYING)
        atomic_store(&pause_flag, true);
    else if (st == PLAYER_PAUSED)
        atomic_store(&pause_flag, false);
}

void player_request_seek(int sec)
{
    if (sec < 0)
        sec = 0;
    atomic_store(&seek_target_sec, sec);
    atomic_store(&seek_flag, true);
}

void player_seek_relative(int delta_sec)
{
    pthread_mutex_lock(&state_lock);
    int cur_sec = (int)(cur_pos_ms / 1000);
    int dur = cur_dur_sec;
    bool is_pod = strcmp(cur_type, "podcast") == 0;
    pthread_mutex_unlock(&state_lock);
    if (!is_pod)
        return;
    int next = cur_sec + delta_sec;
    if (next < 0)
        next = 0;
    if (dur > 0 && next > dur)
        next = dur;
    player_request_seek(next);
}

void player_set_dsee_mode(int mode)
{
    atomic_store(&dsee_req_mode, dsee_stage_clamp_profile(mode));
}

int player_get_dsee_mode(void)
{
    return atomic_load(&dsee_req_mode);
}

void player_set_dsee_upsample(bool enable)
{
    atomic_store(&dsee_req_upsample, enable);
}

bool player_get_dsee_upsample(void)
{
    return atomic_load(&dsee_req_upsample);
}

void player_get_snapshot(player_snapshot_t *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&state_lock);
    out->state = cur_state;
    out->gen = atomic_load(&active_gen);
    out->pos_sec = (int)(cur_pos_ms / 1000);
    out->dur_sec = cur_dur_sec;
    out->bt_active = cur_bt_active || audio_out_bluetooth_active();
    out->dsee_active = cur_dsee_active;
    out->dsee_eff_mode = cur_dsee_eff_mode;
    out->out_rate = cur_out_rate;
    snprintf(out->media_type, sizeof(out->media_type), "%s", cur_type);
    snprintf(out->title, sizeof(out->title), "%s", cur_title);
    snprintf(out->subtitle, sizeof(out->subtitle), "%s", cur_subtitle);
    snprintf(out->error_msg, sizeof(out->error_msg), "%s", cur_error);
    pthread_mutex_unlock(&state_lock);
}

int player_init(void)
{
    if (!job_cond_inited) {
        pthread_condattr_t attr;
        if (pthread_condattr_init(&attr) == 0) {
            if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
                pthread_cond_init(&job_cond, &attr) == 0) {
                job_cond_monotonic = true;
            }
            pthread_condattr_destroy(&attr);
        }
        job_cond_inited = true;
    }

    atomic_store(&shutdown_flag, false);
    atomic_store(&worker_exited, false);
    quick_exit_needed = false;

    if (pthread_create(&worker_thread, NULL, play_worker_main, NULL) != 0)
        return -1;
    worker_running = true;
    return 0;
}

bool player_needs_quick_exit(void)
{
    return quick_exit_needed;
}

void player_shutdown(void)
{
    save_current_breakpoint_sync();
    atomic_store(&shutdown_flag, true);
    atomic_store(&stop_flag, true);
    atomic_store(&pause_flag, false);

    pthread_mutex_lock(&job_lock);
    free(pending_job);
    pending_job = NULL;
    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_lock);

    if (worker_running) {
        bool exited = false;
        for (int i = 0; i < 75; ++i) {
            if (atomic_load(&worker_exited)) {
                exited = true;
                break;
            }
            usleep(20000);
        }
        if (exited) {
            pthread_join(worker_thread, NULL);
            worker_running = false;
            unload_decoder();
        } else {
            app_logf("player", "Shutdown timeout (1500ms), detaching blocked worker thread for fast exit");
            pthread_detach(worker_thread);
            worker_running = false;
            quick_exit_needed = true;
        }
    } else {
        unload_decoder();
    }
}
