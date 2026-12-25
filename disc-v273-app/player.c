#define MAKE_NEW_FIIO_DECODER
#include "fiio_decoder.h"
#include "ff_dec.h"
#include "player.h"

#include "app.h"
#include "audio_out.h"
#include "disc_hw.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef FIIO_DECODER_PATH
#define FIIO_DECODER_PATH "/usr/lib/libfiio_decoder.so"
#endif

#define PCM_CHANNELS 2U
#define BLOCK_FRAMES 512U
#define DECODE_EOF (-1)
#define MAX_RADIO_REOPENS 8U
#define PACE_WARMUP_FRAMES 24000U   /* 0.5s prefill warmup */
#define PACE_WINDOW_FRAMES 96000U   /* 2.0s measurement window */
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
static char cur_type[16];
static char cur_title[192];
static char cur_subtitle[128];
static char cur_error[192];
static int cur_dur_sec;
static int64_t cur_pos_ms;
static bool cur_bt_active;

static atomic_uint active_gen;
static atomic_bool stop_flag;
static atomic_bool pause_flag;
static atomic_bool seek_flag;
static atomic_int seek_target_sec;
static atomic_bool shutdown_flag;
static atomic_bool worker_exited;
static bool quick_exit_needed;

static pthread_t worker_thread;
static bool worker_running;
static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_cond = PTHREAD_COND_INITIALIZER;
static play_job_t *pending_job;

static pthread_t ctrl_thread;
static bool ctrl_running;
static int ctrl_listen_fd = -1;

static const char *state_name(player_state_t s)
{
    switch (s) {
    case PLAYER_CONNECTING: return "CONNECTING";
    case PLAYER_PLAYING: return "PLAYING";
    case PLAYER_PAUSED: return "PAUSED";
    case PLAYER_FINISHED: return "FINISHED";
    case PLAYER_ERROR: return "ERROR";
    default: return "STOPPED";
    }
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
    app_logf("player", "libfiio_decoder.so loaded");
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
    bool log_fin = false;
    pthread_mutex_lock(&state_lock);
    if (gen == 0 || gen == atomic_load(&active_gen)) {
        cur_state = st;
        if (err)
            snprintf(cur_error, sizeof(cur_error), "%s", err);
        else if (st == PLAYER_PLAYING || st == PLAYER_CONNECTING)
            cur_error[0] = '\0';
        if (st == PLAYER_ERROR)
            log_err = true;
        else if (st == PLAYER_FINISHED)
            log_fin = true;
    }
    pthread_mutex_unlock(&state_lock);
    if (log_err)
        app_logf("player", "State -> ERROR: %s", err ? err : "");
    else if (log_fin)
        app_logf("player", "State -> FINISHED");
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

static bool is_http_mp3_url(const char *url)
{
    if (!url || !url[0])
        return false;
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
        return false;
    const char *q = strchr(url, '?');
    const char *end = q ? q : (url + strlen(url));
    if (end - url < 4)
        return false;
    return strncasecmp(end - 4, ".mp3", 4) == 0;
}

static void build_mp3_seek_url(const char *base_url, int seek_sec, int dur_sec, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    if (!base_url) {
        out[0] = '\0';
        return;
    }
    if (seek_sec <= 0) {
        snprintf(out, out_sz, "%s", base_url);
        return;
    }
    char sep = strchr(base_url, '?') ? '&' : '?';
    snprintf(out, out_sz, "%s%cseek=%d&dur=%d", base_url, sep, seek_sec, dur_sec > 0 ? dur_sec : 0);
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
        if (handle >= 0) {
            app_logf("player", "AudioCodecOpen ok handle=%d elapsed=%llums", handle, (unsigned long long)elapsed);
            return handle;
        }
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
    if (audio_out_reset(*out_ptr) != 0) {
        audio_out_close(*out_ptr);
        *out_ptr = NULL;
    }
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

static bool ensure_audio_out(audio_out **out_ptr, unsigned int gen)
{
    if (*out_ptr && audio_out_get_version(*out_ptr) != audio_out_route_version()) {
        audio_out_close(*out_ptr);
        *out_ptr = NULL;
    }
    if (!*out_ptr) {
        player_abort_ctx_t octx = {.gen = gen, .route_ver = 0};
        *out_ptr = audio_out_open_ex(APP_AUDIO_RATE, player_job_abort_cb, &octx);
        if (!*out_ptr)
            return false;
    }
    bool is_bt = audio_out_is_bluetooth(*out_ptr);
    if (app.audio) {
        if (is_bt) {
            (void)disc_hw_audio_set_mute(app.audio, 1);
        } else {
            (void)app_apply_volume(app.audio, app_get_volume());
            (void)disc_hw_audio_set_mute(app.audio, 0);
        }
    }
    pthread_mutex_lock(&state_lock);
    if (atomic_load(&active_gen) == gen)
        cur_bt_active = is_bt;
    pthread_mutex_unlock(&state_lock);
    return true;
}

static void run_play_job(play_job_t *job, audio_out **out_ptr)
{
    bool is_podcast = strcmp(job->media_type, "podcast") == 0;
    bool is_radio = !is_podcast;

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
    bool use_proxy_seek = is_podcast && is_http_mp3_url(job->url);
    bool fast_reopen = false;
    unsigned int radio_reopens = 0;
    unsigned int podcast_reopens = 0;
    bool pause_reopen_used = false;
    unsigned int runaway_reopens = 0;
    bool use_legacy_so = false;
    int32_t samples[BLOCK_FRAMES * PCM_CHANNELS];

    while (!job_cancelled(job->gen)) {
        uint64_t job_open_ms = player_monotonic_ms();
        char open_url[1152];
        if (use_proxy_seek && start_sec > 0)
            build_mp3_seek_url(job->url, start_sec, job->dur_sec, open_url, sizeof(open_url));
        else
            snprintf(open_url, sizeof(open_url), "%s", job->url);

        ff_dec_t *fdec = NULL;
        ff_dec_info_t finfo;
        memset(&finfo, 0, sizeof(finfo));
        int handle = -1;

        if (!use_legacy_so) {
            ff_dec_status_t frc = open_ffdec_with_retry(job, open_url, is_radio, &fdec, &finfo);
            if (frc == FFDEC_ABORTED || job_cancelled(job->gen)) {
                ff_dec_close(fdec);
                return;
            }
            if (frc == FFDEC_UNAVAILABLE) {
                app_logf("player", "Direct FFmpeg 4.2.2 unavailable, falling back to libfiio_decoder.so");
                use_legacy_so = true;
            } else if (frc != FFDEC_OK) {
                set_state(job->gen, PLAYER_ERROR, "无法打开音频流");
                return;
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
                app_logf("player", "Job cancelled during AudioCodecOpen, closing handle=%d immediately", handle);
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

        int64_t base_ms = 0;
        uint64_t played_frames = 0;
        if (is_podcast && start_sec > 0) {
            if (use_proxy_seek) {
                base_ms = (int64_t)start_sec * 1000;
                app_logf("player", "Proxy byte-offset seek ready target=%ds", start_sec);
            } else if (fdec) {
                int64_t actual_ms = 0;
                app_logf("player", "Seek start target=%ds (ffdec)", start_sec);
                ff_dec_status_t src = ff_dec_seek(fdec, (int64_t)start_sec * 1000, &actual_ms);
                if (src == FFDEC_ABORTED || job_cancelled(job->gen)) {
                    ff_dec_close(fdec);
                    return;
                }
                if (src == FFDEC_OK)
                    base_ms = actual_ms;
            } else {
                app_logf("player", "Seek start target=%ds", start_sec);
                uint64_t st0 = player_monotonic_ms();
                int sr = dec.seek(handle, (double)start_sec * 1000.0);
                uint64_t sel = player_monotonic_ms() - st0;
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

        reset_or_reopen_audio_out(out_ptr);
        if (!ensure_audio_out(out_ptr, job->gen)) {
            if (fdec) ff_dec_close(fdec);
            else dec.close(handle);
            if (!job_cancelled(job->gen))
                set_state(job->gen, PLAYER_ERROR, "打开音频输出失败");
            return;
        }

        unsigned int empty_reads = 0;
        unsigned int bad_reads = 0;
        unsigned int pace_warmup_frames = 0;
        unsigned int pace_window_frames = 0;
        uint64_t pace_window_start_ms = 0;
        uint64_t pace_safe_frames = 0;
        unsigned int pace_recoveries = 0;
        uint64_t win_dec_ms = 0;
        uint64_t win_max_dec_ms = 0;
        uint64_t win_wr_ms = 0;
        uint64_t win_max_wr_ms = 0;
        uint64_t health_start_ms = player_monotonic_ms();
        uint64_t health_dec_ms = 0;
        uint64_t health_max_dec_ms = 0;
        uint64_t health_wr_ms = 0;
        uint64_t health_max_wr_ms = 0;
        uint64_t health_frames = 0;
        uint64_t last_slow_read_log_ms = 0;
        ff_dec_stats_t health_ff_prev;
        memset(&health_ff_prev, 0, sizeof(health_ff_prev));
        if (fdec)
            ff_dec_get_stats(fdec, &health_ff_prev);
        bool wrote_audio = false;
        bool need_reopen = false;
        bool finished = false;
        bool was_paused = false;

        while (!job_cancelled(job->gen)) {
            if (atomic_load(&pause_flag)) {
                if (!was_paused) {
                    was_paused = true;
                    set_state(job->gen, PLAYER_PAUSED, NULL);
                    if (*out_ptr) {
                        audio_out_close(*out_ptr);
                        *out_ptr = NULL;
                    }
                    if (app.audio)
                        (void)disc_hw_audio_set_mute(app.audio, 1);
                }
                usleep(30000);
                continue;
            }
            if (was_paused) {
                was_paused = false;
                if (!ensure_audio_out(out_ptr, job->gen)) {
                    if (fdec) ff_dec_close(fdec);
                    else dec.close(handle);
                    if (!job_cancelled(job->gen))
                        set_state(job->gen, PLAYER_ERROR, "恢复音频输出失败");
                    return;
                }
                pace_warmup_frames = 0;
                pace_window_frames = 0;
                pace_window_start_ms = 0;
                pace_safe_frames = played_frames;
                win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                if (wrote_audio)
                    set_state(job->gen, PLAYER_PLAYING, NULL);
            }

            /* Live output route switch (BT connected/disconnected) */
            if (*out_ptr && audio_out_get_version(*out_ptr) != audio_out_route_version()) {
                if (!ensure_audio_out(out_ptr, job->gen)) {
                    if (fdec) ff_dec_close(fdec);
                    else dec.close(handle);
                    if (!job_cancelled(job->gen))
                        set_state(job->gen, PLAYER_ERROR, "切换音频输出失败");
                    return;
                }
                pace_warmup_frames = 0;
                pace_window_frames = 0;
                pace_window_start_ms = 0;
                pace_safe_frames = played_frames;
                win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
            }

            if (atomic_exchange(&seek_flag, false) && is_podcast) {
                int target = atomic_load(&seek_target_sec);
                if (target < 0)
                    target = 0;
                if (job->dur_sec > 0 && target > job->dur_sec)
                    target = job->dur_sec;
                if (use_proxy_seek) {
                    app_logf("player", "Proxy seek reopen target=%ds", target);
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
                    app_logf("player", "Seek start target=%ds", target);
                    uint64_t st0 = player_monotonic_ms();
                    sr = dec.seek(handle, (double)target * 1000.0);
                    uint64_t sel = player_monotonic_ms() - st0;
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
                pace_warmup_frames = 0;
                pace_window_frames = 0;
                pace_window_start_ms = 0;
                pace_safe_frames = 0;
                win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                reset_or_reopen_audio_out(out_ptr);
                if (!ensure_audio_out(out_ptr, job->gen)) {
                    if (fdec) ff_dec_close(fdec);
                    else dec.close(handle);
                    if (!job_cancelled(job->gen))
                        set_state(job->gen, PLAYER_ERROR, "恢复音频输出失败");
                    return;
                }
                pthread_mutex_lock(&state_lock);
                if (atomic_load(&active_gen) == job->gen)
                    cur_pos_ms = base_ms;
                pthread_mutex_unlock(&state_lock);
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
            if (dt_dec >= 300ULL && (t_dec1 - last_slow_read_log_ms >= 2000ULL)) {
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
                int64_t cur_ms = base_ms + (int64_t)((played_frames * 1000ULL) / APP_AUDIO_RATE);
                app_logf("player", "DECODE_EOF after %lldms played (frames=%llu, radio_reopens=%u)",
                         (long long)cur_ms, (unsigned long long)played_frames, radio_reopens);
                if (is_podcast && wrote_audio) {
                    if (job->dur_sec > 0 && cur_ms < ((int64_t)job->dur_sec - 15) * 1000 &&
                        podcast_reopens < 2U) {
                        podcast_reopens++;
                        pause_reopen_used = true;
                        start_sec = (int)(cur_ms / 1000);
                        need_reopen = true;
                        break;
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
                    int64_t cur_ms = base_ms + (int64_t)((played_frames * 1000ULL) / APP_AUDIO_RATE);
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
            player_abort_ctx_t wctx = {
                .gen = job->gen,
                .route_ver = audio_out_get_version(*out_ptr),
            };
            uint64_t t_wr0 = player_monotonic_ms();
            int wr_ret = audio_out_write_ex(*out_ptr, samples, frames, player_job_abort_cb, &wctx);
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
                app_logf("player", "Write error (bt=%d), reopening output", was_bt ? 1 : 0);
                audio_out_close(*out_ptr);
                *out_ptr = NULL;
                if (was_bt) {
                    if (ensure_audio_out(out_ptr, job->gen) &&
                        audio_out_is_bluetooth(*out_ptr) &&
                        audio_out_write(*out_ptr, samples, frames) == 0) {
                        pace_warmup_frames = 0;
                        pace_window_frames = 0;
                        pace_window_start_ms = 0;
                        pace_safe_frames = played_frames;
                        win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                        goto written_ok;
                    }
                    if (audio_out_bluetooth_active()) {
                        set_state(job->gen, PLAYER_ERROR, "蓝牙音频输出中断");
                        break;
                    }
                } else {
                    if (app.audio) {
                        (void)disc_hw_audio_set_rate(app.audio, APP_AUDIO_RATE);
                        (void)app_apply_volume(app.audio, app_get_volume());
                        (void)disc_hw_audio_set_mute(app.audio, 0);
                    }
                    if (ensure_audio_out(out_ptr, job->gen) &&
                        audio_out_write(*out_ptr, samples, frames) == 0) {
                        pace_warmup_frames = 0;
                        pace_window_frames = 0;
                        pace_window_start_ms = 0;
                        pace_safe_frames = played_frames;
                        win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                        goto written_ok;
                    }
                }
                set_state(job->gen, PLAYER_ERROR, "音频输出失败");
                break;
            }
written_ok:
            empty_reads = 0;
            bad_reads = 0;
            played_frames += frames;
            health_frames += frames;
            if (is_radio && radio_reopens > 0 &&
                played_frames >= (uint64_t)APP_AUDIO_RATE * 10ULL) {
                radio_reopens = 0;
            }
            if (is_podcast && podcast_reopens > 0 &&
                played_frames >= (uint64_t)APP_AUDIO_RATE * 10ULL) {
                podcast_reopens = 0;
            }
            if (pace_warmup_frames < PACE_WARMUP_FRAMES) {
                pace_warmup_frames += frames;
                if (pace_warmup_frames >= PACE_WARMUP_FRAMES) {
                    pace_window_start_ms = player_monotonic_ms();
                    pace_window_frames = 0;
                    pace_safe_frames = played_frames;
                    win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                    audio_out_stats_t dummy;
                    audio_out_get_and_reset_stats(*out_ptr, &dummy);
                }
            } else {
                pace_window_frames += frames;
                if (pace_window_frames >= PACE_WINDOW_FRAMES) {
                    uint64_t now_ms = player_monotonic_ms();
                    uint64_t elapsed_ms = now_ms >= pace_window_start_ms ? now_ms - pace_window_start_ms : 0;
                    if (elapsed_ms < PACE_MIN_ELAPSED_MS) {
                        bool is_bt = audio_out_is_bluetooth(*out_ptr);
                        audio_out_stats_t st;
                        audio_out_get_and_reset_stats(*out_ptr, &st);
                        played_frames = pace_safe_frames;
                        int64_t safe_ms = base_ms + (int64_t)((played_frames * 1000ULL) / APP_AUDIO_RATE);
                        app_logf("player", "Audio runaway detected: %u frames in %llu ms (bt=%d), dec=%llums(max=%llu) wr=%llums(max=%llu) calls=%u zero=%u pos=%u xruns=%u alsa_st=%d avail=%ld delay=%ld appl=%lu hw=%lu, recovery=%u, safe_ms=%lld",
                                 pace_window_frames, (unsigned long long)elapsed_ms, is_bt ? 1 : 0,
                                 (unsigned long long)win_dec_ms, (unsigned long long)win_max_dec_ms,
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
                            (void)disc_hw_audio_set_rate(app.audio, APP_AUDIO_RATE);
                            (void)app_apply_volume(app.audio, app_get_volume());
                            (void)disc_hw_audio_set_mute(app.audio, 0);
                        }
                        if (++pace_recoveries == 1) {
                            if (!ensure_audio_out(out_ptr, job->gen)) {
                                set_state(job->gen, PLAYER_ERROR, "音频输出恢复失败");
                                break;
                            }
                            pace_warmup_frames = 0;
                            pace_window_frames = 0;
                            pace_window_start_ms = 0;
                            win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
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
                        pace_window_start_ms = now_ms;
                        pace_window_frames = 0;
                        pace_safe_frames = played_frames;
                        win_dec_ms = win_max_dec_ms = win_wr_ms = win_max_wr_ms = 0;
                        if (now_ms >= health_start_ms + 30000ULL) {
                            audio_out_stats_t hst;
                            audio_out_get_and_reset_stats(*out_ptr, &hst);
                            if (fdec) {
                                ff_dec_stats_t fnow;
                                ff_dec_get_stats(fdec, &fnow);
                                uint64_t dio = (fnow.io_time_us - health_ff_prev.io_time_us) / 1000ULL;
                                uint64_t ddm = (fnow.demux_time_us - health_ff_prev.demux_time_us) / 1000ULL;
                                uint64_t ddc = (fnow.decode_time_us - health_ff_prev.decode_time_us) / 1000ULL;
                                uint64_t dsw = (fnow.swr_time_us - health_ff_prev.swr_time_us) / 1000ULL;
                                uint64_t derr = fnow.decode_errors - health_ff_prev.decode_errors;
                                health_ff_prev = fnow;
                                app_logf("player", "Health (%llus) engine=ffdec(%s) frames=%llu io=%llums demux=%llums dec=%llums(max=%llu) swr=%llums wr=%llums(max=%llu) errs=%llu xruns=%u rss=%uKB",
                                         (unsigned long long)((now_ms - health_start_ms) / 1000ULL),
                                         fnow.codec,
                                         (unsigned long long)health_frames,
                                         (unsigned long long)dio,
                                         (unsigned long long)ddm,
                                         (unsigned long long)ddc,
                                         (unsigned long long)health_max_dec_ms,
                                         (unsigned long long)dsw,
                                         (unsigned long long)health_wr_ms,
                                         (unsigned long long)health_max_wr_ms,
                                         (unsigned long long)derr,
                                         hst.xrun_recoveries,
                                         player_read_rss_kb());
                            } else {
                                app_logf("player", "Health (%llus) engine=fiio_so frames=%llu dec=%llums(max=%llu) wr=%llums(max=%llu) calls=%u zero=%u pos=%u xruns=%u alsa_st=%d delay=%ld rss=%uKB",
                                         (unsigned long long)((now_ms - health_start_ms) / 1000ULL),
                                         (unsigned long long)health_frames,
                                         (unsigned long long)health_dec_ms, (unsigned long long)health_max_dec_ms,
                                         (unsigned long long)health_wr_ms, (unsigned long long)health_max_wr_ms,
                                         hst.write_calls, hst.zero_returns, hst.pos_returns, hst.xrun_recoveries,
                                         hst.alsa_state, hst.alsa_delay,
                                         player_read_rss_kb());
                            }
                            health_start_ms = now_ms;
                            health_dec_ms = health_max_dec_ms = 0;
                            health_wr_ms = health_max_wr_ms = 0;
                            health_frames = 0;
                        }
                    }
                }
            }
            if (!wrote_audio) {
                wrote_audio = true;
                set_state(job->gen, PLAYER_PLAYING, NULL);
                app_logf("player", "First audio playing (gen=%u, engine=%s, bt=%d, open_to_sound=%llums)",
                         job->gen, fdec ? ff_dec_codec_name(fdec) : "fiio_so",
                         audio_out_is_bluetooth(*out_ptr) ? 1 : 0,
                         (unsigned long long)(player_monotonic_ms() - job_open_ms));
            }
            int64_t pos_ms = base_ms + (int64_t)((played_frames * 1000ULL) / APP_AUDIO_RATE);
            pthread_mutex_lock(&state_lock);
            if (atomic_load(&active_gen) == job->gen)
                cur_pos_ms = pos_ms;
            pthread_mutex_unlock(&state_lock);
        }

        if (fdec)
            ff_dec_close(fdec);
        else
            dec.close(handle);
        (void)pause_reopen_used;

        if (finished) {
            set_state(job->gen, PLAYER_FINISHED, NULL);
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
        return;
    }
}

static void *play_worker_main(void *arg)
{
    (void)arg;
    audio_out *shared_out = NULL;

    for (;;) {
        play_job_t *job = NULL;
        pthread_mutex_lock(&job_lock);
        while (!pending_job && !atomic_load(&shutdown_flag)) {
            if (shared_out) {
                audio_out_close(shared_out);
                shared_out = NULL;
                if (app.audio)
                    (void)disc_hw_audio_set_mute(app.audio, 1);
            }
            pthread_cond_wait(&job_cond, &job_lock);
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
            run_play_job(job, &shared_out);
            if (atomic_load(&active_gen) == job->gen) {
                pthread_mutex_lock(&state_lock);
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

int player_play(const char *url, const char *media_type,
                const char *title, const char *subtitle,
                int resume_sec, int dur_sec)
{
    if (!url || !url[0])
        return -EINVAL;

    play_job_t *job = calloc(1, sizeof(*job));
    if (!job)
        return -ENOMEM;

    snprintf(job->url, sizeof(job->url), "%s", url);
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
    snprintf(cur_type, sizeof(cur_type), "%s", job->media_type);
    snprintf(cur_title, sizeof(cur_title), "%s", job->title);
    snprintf(cur_subtitle, sizeof(cur_subtitle), "%s", job->subtitle);
    cur_error[0] = '\0';
    cur_dur_sec = job->dur_sec;
    cur_pos_ms = (int64_t)job->resume_sec * 1000;
    pthread_mutex_unlock(&state_lock);

    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_lock);
    app_logf("player", "PLAY gen=%u type=%s resume=%ds dur=%ds title=%s",
             gen, job->media_type, job->resume_sec, job->dur_sec, job->title);
    return 0;
}

static void player_cancel_current(void)
{
    pthread_mutex_lock(&job_lock);
    atomic_fetch_add(&active_gen, 1);
    atomic_store(&stop_flag, true);
    atomic_store(&pause_flag, false);
    atomic_store(&seek_flag, false);
    free(pending_job);
    pending_job = NULL;
    pthread_mutex_lock(&state_lock);
    cur_state = PLAYER_CONNECTING;
    cur_error[0] = '\0';
    pthread_mutex_unlock(&state_lock);
    pthread_cond_signal(&job_cond);
    pthread_mutex_unlock(&job_lock);
    app_logf("player", "CANCEL active job (state -> CONNECTING)");
}

void player_request_stop(void)
{
    pthread_mutex_lock(&job_lock);
    atomic_fetch_add(&active_gen, 1);
    atomic_store(&stop_flag, true);
    atomic_store(&pause_flag, false);
    free(pending_job);
    pending_job = NULL;
    pthread_mutex_lock(&state_lock);
    cur_state = PLAYER_STOPPED;
    cur_pos_ms = 0;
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
    app_logf("player", "Seek requested target=%ds", sec);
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

void player_get_snapshot(player_snapshot_t *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&state_lock);
    out->state = cur_state;
    out->pos_sec = (int)(cur_pos_ms / 1000);
    out->dur_sec = cur_dur_sec;
    out->bt_active = cur_bt_active || audio_out_bluetooth_active();
    snprintf(out->media_type, sizeof(out->media_type), "%s", cur_type);
    snprintf(out->title, sizeof(out->title), "%s", cur_title);
    snprintf(out->subtitle, sizeof(out->subtitle), "%s", cur_subtitle);
    snprintf(out->error_msg, sizeof(out->error_msg), "%s", cur_error);
    pthread_mutex_unlock(&state_lock);
}

static void handle_ctrl_line(int client_fd, char *line)
{
    char resp[512];
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';

    if (strncmp(line, "PLAY\t", 5) == 0) {
        char *fields[7] = {0};
        int n = 0;
        char *p = line + 5;
        while (n < 7) {
            fields[n++] = p;
            char *tab = strchr(p, '\t');
            if (!tab)
                break;
            *tab = '\0';
            p = tab + 1;
        }
        const char *url = fields[0] ? fields[0] : "";
        const char *mtype = fields[1] ? fields[1] : "radio";
        const char *title = fields[2] ? fields[2] : "";
        const char *subtitle = fields[3] ? fields[3] : "";
        int resume = fields[4] ? atoi(fields[4]) : 0;
        int dur = fields[5] ? atoi(fields[5]) : 0;
        int r = player_play(url, mtype, title, subtitle, resume, dur);
        if (r == 0)
            snprintf(resp, sizeof(resp), "OK\n");
        else
            snprintf(resp, sizeof(resp), "ERR\tplay_failed_%d\n", -r);
    } else if (strcmp(line, "PAUSE") == 0) {
        player_set_paused(true);
        snprintf(resp, sizeof(resp), "OK\n");
    } else if (strcmp(line, "RESUME") == 0) {
        player_set_paused(false);
        snprintf(resp, sizeof(resp), "OK\n");
    } else if (strcmp(line, "STOP") == 0) {
        player_request_stop();
        snprintf(resp, sizeof(resp), "OK\n");
    } else if (strcmp(line, "CANCEL") == 0) {
        player_cancel_current();
        snprintf(resp, sizeof(resp), "OK\n");
    } else if (strncmp(line, "SEEK\t", 5) == 0) {
        int sec = atoi(line + 5);
        player_request_seek(sec);
        snprintf(resp, sizeof(resp), "OK\n");
    } else if (strncmp(line, "VOLUME\t", 7) == 0) {
        int vol = atoi(line + 7);
        if (vol < 0) vol = 0;
        if (vol > 100) vol = 100;
        unsigned int mapped = (unsigned int)((vol * (int)APP_VOLUME_MAX + 50) / 100);
        if (app_set_volume(mapped) == 0) {
            app_sync_system_volume();
            snprintf(resp, sizeof(resp), "OK\n");
        } else {
            snprintf(resp, sizeof(resp), "ERR\tvolume_failed\n");
        }
    } else if (strncmp(line, "ERROR\t", 6) == 0) {
        pthread_mutex_lock(&state_lock);
        if (cur_state == PLAYER_CONNECTING) {
            cur_state = PLAYER_ERROR;
            snprintf(cur_error, sizeof(cur_error), "%s", line + 6);
        }
        pthread_mutex_unlock(&state_lock);
        snprintf(resp, sizeof(resp), "OK\n");
    } else if (strcmp(line, "STATUS") == 0) {
        player_snapshot_t snap;
        player_get_snapshot(&snap);
        unsigned int pct = (app_get_volume() * 100U + APP_VOLUME_MAX / 2U) / APP_VOLUME_MAX;
        snprintf(resp, sizeof(resp), "STATE\t%s\t%d\t%d\t%u\t%d\t%s\n",
                 state_name(snap.state), snap.pos_sec, snap.dur_sec,
                 pct, snap.bt_active ? 1 : 0, snap.error_msg);
    } else {
        snprintf(resp, sizeof(resp), "ERR\tunknown_cmd\n");
    }

    (void)send(client_fd, resp, strlen(resp), MSG_NOSIGNAL);
}

static void *ctrl_server_main(void *arg)
{
    (void)arg;
    while (!atomic_load(&shutdown_flag)) {
        int client = accept(ctrl_listen_fd, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR)
                continue;
            if (atomic_load(&shutdown_flag))
                break;
            usleep(20000);
            continue;
        }
        struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        char buf[2048];
        size_t pos = 0;
        while (pos + 1 < sizeof(buf)) {
            ssize_t n = recv(client, buf + pos, sizeof(buf) - 1 - pos, 0);
            if (n <= 0)
                break;
            pos += (size_t)n;
            buf[pos] = '\0';
            if (strchr(buf, '\n'))
                break;
        }
        if (pos > 0)
            handle_ctrl_line(client, buf);
        close(client);
    }
    return NULL;
}

int player_init(void)
{
    atomic_store(&shutdown_flag, false);
    atomic_store(&worker_exited, false);
    quick_exit_needed = false;
    mkdir(APP_IPC_DIR, 0755);
    unlink(APP_NATIVE_SOCK);

    ctrl_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ctrl_listen_fd < 0) {
        perror("[player] socket");
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", APP_NATIVE_SOCK);
    if (bind(ctrl_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("[player] bind");
        close(ctrl_listen_fd);
        ctrl_listen_fd = -1;
        return -1;
    }
    if (listen(ctrl_listen_fd, 16) < 0) {
        perror("[player] listen");
        close(ctrl_listen_fd);
        ctrl_listen_fd = -1;
        unlink(APP_NATIVE_SOCK);
        return -1;
    }

    if (pthread_create(&worker_thread, NULL, play_worker_main, NULL) != 0) {
        close(ctrl_listen_fd);
        ctrl_listen_fd = -1;
        unlink(APP_NATIVE_SOCK);
        return -1;
    }
    worker_running = true;

    if (pthread_create(&ctrl_thread, NULL, ctrl_server_main, NULL) != 0) {
        atomic_store(&shutdown_flag, true);
        pthread_mutex_lock(&job_lock);
        pthread_cond_signal(&job_cond);
        pthread_mutex_unlock(&job_lock);
        pthread_join(worker_thread, NULL);
        worker_running = false;
        close(ctrl_listen_fd);
        ctrl_listen_fd = -1;
        unlink(APP_NATIVE_SOCK);
        return -1;
    }
    ctrl_running = true;
    return 0;
}

bool player_needs_quick_exit(void)
{
    return quick_exit_needed;
}

void player_shutdown(void)
{
    uint64_t t0 = player_monotonic_ms();
    atomic_store(&shutdown_flag, true);
    atomic_store(&stop_flag, true);
    atomic_store(&pause_flag, false);
    if (ctrl_listen_fd >= 0) {
        shutdown(ctrl_listen_fd, SHUT_RDWR);
        close(ctrl_listen_fd);
        ctrl_listen_fd = -1;
    }
    if (ctrl_running) {
        pthread_join(ctrl_thread, NULL);
        ctrl_running = false;
    }
    unlink(APP_NATIVE_SOCK);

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
            app_logf("player", "Shutdown clean in %llums", (unsigned long long)(player_monotonic_ms() - t0));
        } else {
            app_logf("player", "Shutdown timeout (1500ms), detaching blocked worker thread for fast exit");
            pthread_detach(worker_thread);
            worker_running = false;
            quick_exit_needed = true;
        }
    } else {
        unload_decoder();
        app_logf("player", "Shutdown clean in %llums", (unsigned long long)(player_monotonic_ms() - t0));
    }
}
