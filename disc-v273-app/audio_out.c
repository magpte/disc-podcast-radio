#include "audio_out.h"

#include <asoundlib.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "app.h"
#include "disc_hw.h"

#define CHANNELS 2U
#define BT_OPEN_ATTEMPTS 20
#define BT_OPEN_DELAY_US 200000
#define BT_LATENCY_US 300000
#define BT_WRITE_RETRIES 10
#define BT_WRITE_DELAY_US 20000
#define BT_WRITE_WAIT_MS 50
#define BT_WRITE_STALL_TIMEOUT_MS 3000ULL
#define BT_RAMP_FRAMES 384U
#define BT_PRIME_SILENCE_MS 300U
#define BT_CLOSE_DRAIN_MS 320ULL
#define BT_SOFT_SILENCE_TIMEOUT_MS 200ULL
#define BT_SCALE_CHUNK 512U
#define LOCAL_CLOSE_DRAIN_MS 220ULL
#define LOCAL_MUTE_SETTLE_US 60000U

/* Perceptual BT curve: v=0 mute, v=1..120 spans -40.0 dB .. 0.0 dB (~0.336 dB/step), max 1.0 (zero clipping) */
static const uint32_t bt_gain_q16[APP_VOLUME_MAX + 1] = {
    0, 655, 681, 708, 736, 765, 795, 827, 859, 893, 928, 965, 1003, 1043, 1084, 1127,
    1171, 1217, 1265, 1315, 1367, 1421, 1477, 1535, 1596, 1659, 1724, 1792, 1863, 1937, 2013, 2093,
    2175, 2261, 2350, 2443, 2539, 2640, 2744, 2852, 2964, 3081, 3203, 3329, 3461, 3597, 3739, 3887,
    4040, 4200, 4365, 4537, 4717, 4903, 5096, 5297, 5506, 5723, 5949, 6184, 6428, 6682, 6945, 7219,
    7504, 7800, 8108, 8428, 8761, 9106, 9466, 9839, 10227, 10631, 11050, 11486, 11939, 12411, 12900, 13409,
    13938, 14488, 15060, 15654, 16272, 16914, 17581, 18275, 18996, 19746, 20525, 21335, 22176, 23051, 23961, 24906,
    25889, 26911, 27973, 29076, 30224, 31416, 32656, 33944, 35284, 36676, 38123, 39627, 41191, 42816, 44505, 46261,
    48087, 49984, 51956, 54007, 56137, 58353, 60655, 63048, 65536
};

typedef struct {
    void *library;
    int (*pcm_open)(void **pcm, const char *name, int stream, int mode);
    int (*pcm_set_params)(void *pcm, int format, int access, unsigned int channels,
                          unsigned int rate, int soft_resample, unsigned int latency);
    long (*pcm_writei)(void *pcm, const void *buffer, unsigned long frames);
    int (*pcm_wait)(void *pcm, int timeout);
    int (*pcm_state)(void *pcm);
    int (*pcm_prepare)(void *pcm);
    int (*pcm_start)(void *pcm);
    int (*pcm_drain)(void *pcm);
    int (*pcm_drop)(void *pcm);
    int (*pcm_close)(void *pcm);
    int (*hw_params_malloc)(void **ptr);
    void (*hw_params_free)(void *obj);
    int (*hw_params_any)(void *pcm, void *params);
    int (*hw_params_set_rate_resample)(void *pcm, void *params, unsigned int val);
    int (*hw_params_get_rate_min)(const void *params, unsigned int *val, int *dir);
    int (*hw_params_get_rate_max)(const void *params, unsigned int *val, int *dir);
    int (*hw_params_test_rate)(void *pcm, void *params, unsigned int val, int dir);
} alsa_api;

enum {
    ALSA_STREAM_PLAYBACK = 0,
    ALSA_OPEN_NONBLOCK = 1,
    ALSA_ACCESS_RW_INTERLEAVED = 3,
    ALSA_FORMAT_S32_LE = 10,
    ALSA_PCM_STATE_RUNNING = 3,
    ALSA_PCM_STATE_XRUN = 4,
    ALSA_PCM_STATE_SUSPENDED = 7,
};

struct audio_out {
    bool bluetooth;
    unsigned int rate;
    unsigned int version;
    unsigned int write_calls;
    unsigned int zero_returns;
    unsigned int pos_returns;
    unsigned int xrun_recoveries;
    unsigned int total_xruns;
    uint32_t bt_cur_gain_q16;
    bool bt_gain_init;
    unsigned int bt_fade_pos;
    unsigned int bt_fade_len;
    unsigned int bt_prime_silence;
    bool bt_playing;
    uint64_t bt_last_write_ms;
    int32_t bt_last_sample[CHANNELS];
    pthread_mutex_t bt_io_lock;
    pthread_cond_t bt_io_cond;
    pthread_t bt_sil_thread;
    bool bt_sync_inited;
    bool bt_io_cond_mono;
    bool bt_sil_running;
    bool bt_sil_active;
    bool bt_sil_quit;
    uint64_t bt_sil_started_ms;
    bool local_unmute_pending;
    bool local_first_write;
    bool local_playing;
    int32_t local_last_sample[CHANNELS];
    uint64_t local_sil_started_ms;
    pthread_mutex_t local_io_lock;
    pthread_cond_t local_io_cond;
    pthread_t local_sil_thread;
    bool local_sync_inited;
    bool local_io_cond_mono;
    bool local_sil_running;
    bool local_sil_active;
    bool local_sil_quit;
    unsigned int local_fade_pos;
    unsigned int local_fade_len;
    struct pcm *local;
    void *remote;
};

static uint64_t audio_out_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static alsa_api alsa;
static pthread_mutex_t route_lock = PTHREAD_MUTEX_INITIALIZER;
static char route_address[18];
static unsigned int route_version;
static unsigned int local_card = DISC_HW_PCM_CARD;
static unsigned int local_device = DISC_HW_PCM_DEVICE;

static bool load_alsa(void)
{
    if (alsa.library)
        return true;

    void *library = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        app_logf("audio_out", "Load libasound: %s", dlerror());
        return false;
    }

    alsa.pcm_open = dlsym(library, "snd_pcm_open");
    alsa.pcm_set_params = dlsym(library, "snd_pcm_set_params");
    alsa.pcm_writei = dlsym(library, "snd_pcm_writei");
    alsa.pcm_wait = dlsym(library, "snd_pcm_wait");
    alsa.pcm_state = dlsym(library, "snd_pcm_state");
    alsa.pcm_prepare = dlsym(library, "snd_pcm_prepare");
    alsa.pcm_start = dlsym(library, "snd_pcm_start");
    alsa.pcm_drain = dlsym(library, "snd_pcm_drain");
    alsa.pcm_drop = dlsym(library, "snd_pcm_drop");
    alsa.pcm_close = dlsym(library, "snd_pcm_close");
    alsa.hw_params_malloc = dlsym(library, "snd_pcm_hw_params_malloc");
    alsa.hw_params_free = dlsym(library, "snd_pcm_hw_params_free");
    alsa.hw_params_any = dlsym(library, "snd_pcm_hw_params_any");
    alsa.hw_params_set_rate_resample = dlsym(library, "snd_pcm_hw_params_set_rate_resample");
    alsa.hw_params_get_rate_min = dlsym(library, "snd_pcm_hw_params_get_rate_min");
    alsa.hw_params_get_rate_max = dlsym(library, "snd_pcm_hw_params_get_rate_max");
    alsa.hw_params_test_rate = dlsym(library, "snd_pcm_hw_params_test_rate");
    if (!alsa.pcm_open || !alsa.pcm_set_params || !alsa.pcm_writei ||
        !alsa.pcm_prepare || !alsa.pcm_start || !alsa.pcm_drain || !alsa.pcm_drop || !alsa.pcm_close) {
        app_logf("audio_out", "libasound missing PCM symbols");
        dlclose(library);
        memset(&alsa, 0, sizeof(alsa));
        return false;
    }
    if (!alsa.pcm_wait)
        app_logf("audio_out", "libasound missing snd_pcm_wait; using sleep fallback");
    alsa.library = library;
    return true;
}

unsigned int audio_out_supported_wired_rate(unsigned int src_rate)
{
    switch (src_rate) {
    case 44100:
    case 48000:
    case 88200:
    case 96000:
    case 176400:
    case 192000:
        return src_rate;
    case 11025:
    case 22050:
        return 44100;
    default:
        return APP_AUDIO_RATE;
    }
}

static void *open_bluetooth(const char *address, unsigned int preferred_rate,
                            unsigned int *actual_rate_out, unsigned int expected_version,
                            audio_out_abort_fn abort_cb, void *abort_ctx)
{
    char name[96];
    snprintf(name, sizeof(name), "bluealsa:SRV=org.bluealsa,DEV=%s,PROFILE=a2dp", address);
    if (!load_alsa())
        return NULL;

    bool has_hw_probe = alsa.hw_params_malloc && alsa.hw_params_free &&
                        alsa.hw_params_any && alsa.hw_params_set_rate_resample &&
                        alsa.hw_params_get_rate_min && alsa.hw_params_get_rate_max &&
                        alsa.hw_params_test_rate;

    int result = -EINVAL;
    for (unsigned int attempt = 0; attempt < BT_OPEN_ATTEMPTS; ++attempt) {
        if (audio_out_route_version() != expected_version || (abort_cb && abort_cb(abort_ctx)))
            return NULL;
        void *pcm = NULL;
        result = alsa.pcm_open(&pcm, name, ALSA_STREAM_PLAYBACK, ALSA_OPEN_NONBLOCK);
        if (result == 0) {
            unsigned int chosen_rate = APP_AUDIO_RATE;
            unsigned int rmin = 0, rmax = 0;
            bool probed = false;
            bool native_pass = false;

            if (has_hw_probe) {
                void *hw = NULL;
                if (alsa.hw_params_malloc(&hw) == 0 && hw) {
                    if (alsa.hw_params_any(pcm, hw) == 0) {
                        (void)alsa.hw_params_set_rate_resample(pcm, hw, 0);
                        int dir = 0;
                        (void)alsa.hw_params_get_rate_min(hw, &rmin, &dir);
                        dir = 0;
                        (void)alsa.hw_params_get_rate_max(hw, &rmax, &dir);
                        if (preferred_rate >= 8000 &&
                            alsa.hw_params_test_rate(pcm, hw, preferred_rate, 0) == 0) {
                            chosen_rate = preferred_rate;
                            probed = true;
                            native_pass = true;
                        } else if (rmin >= 8000 && rmin <= 192000) {
                            chosen_rate = rmin;
                            probed = true;
                            native_pass = false;
                        }
                    }
                    alsa.hw_params_free(hw);
                }
            }

            result = alsa.pcm_set_params(pcm, ALSA_FORMAT_S32_LE, ALSA_ACCESS_RW_INTERLEAVED,
                                         CHANNELS, chosen_rate, probed ? 0 : 1, BT_LATENCY_US);
            if (result != 0 && probed) {
                chosen_rate = APP_AUDIO_RATE;
                native_pass = false;
                result = alsa.pcm_set_params(pcm, ALSA_FORMAT_S32_LE, ALSA_ACCESS_RW_INTERLEAVED,
                                             CHANNELS, chosen_rate, 1, BT_LATENCY_US);
            }
            if (result == 0) {
                if (actual_rate_out)
                    *actual_rate_out = chosen_rate;
                (void)rmin;
                (void)rmax;
                (void)native_pass;
                return pcm;
            }
            app_logf("audio_out", "Configure BT PCM %u Hz: %s", chosen_rate, strerror(-result));
            alsa.pcm_close(pcm);
            return NULL;
        }
        for (int w = 0; w < 4; ++w) {
            if (audio_out_route_version() != expected_version || (abort_cb && abort_cb(abort_ctx)))
                return NULL;
            usleep(BT_OPEN_DELAY_US / 4);
        }
    }
    app_logf("audio_out", "Open BT PCM %u Hz failed: %s", preferred_rate, strerror(-result));
    return NULL;
}

static struct pcm *open_local_impl(unsigned int rate, bool log_open)
{
    (void)log_open;
    struct pcm_config config = {
        .channels = CHANNELS,
        .rate = rate,
        .period_size = rate / 50,
        .period_count = 8,
        .format = PCM_FORMAT_S32_LE,
        .start_threshold = (rate / 50) * 3,
    };
    struct pcm *pcm = pcm_open(local_card, local_device, PCM_OUT | PCM_NORESTART, &config);
    if (pcm && pcm_is_ready(pcm)) {
        int pfd = pcm_get_file_descriptor(pcm);
        if (pfd >= 0)
            (void)fcntl(pfd, F_SETFD, FD_CLOEXEC);
        return pcm;
    }
    app_logf("audio_out", "Open hw:%u,%u failed: %s", local_card, local_device,
             pcm ? pcm_get_error(pcm) : "ENOMEM");
    if (pcm)
        pcm_close(pcm);
    return NULL;
}

static struct pcm *open_local(unsigned int rate)
{
    return open_local_impl(rate, true);
}

static int local_write_chunk(audio_out *out, const int32_t *src, unsigned int frames)
{
    int written = pcm_writei(out->local, src, frames);
    if (written == 0 && out->local_first_write) {
        out->local_first_write = false;
        return (int)frames;
    }
    if (written > 0)
        out->local_first_write = false;
    return written;
}

static void *local_sil_thread_main(void *arg)
{
    audio_out *out = arg;
    int32_t zeros[512U * CHANNELS];
    memset(zeros, 0, sizeof(zeros));

    pthread_mutex_lock(&out->local_io_lock);
    while (!out->local_sil_quit) {
        if (!out->local_sil_active || !out->local || out->local_unmute_pending) {
            pthread_cond_wait(&out->local_io_cond, &out->local_io_lock);
            continue;
        }
        if (audio_out_route_version() != out->version) {
            out->local_sil_active = false;
            continue;
        }
        struct snd_pcm_status st;
        memset(&st, 0, sizeof(st));
        int sr = ioctl(pcm_get_file_descriptor(out->local), SNDRV_PCM_IOCTL_STATUS, &st);
        if (sr == 0 && st.state == SNDRV_PCM_STATE_RUNNING && st.avail >= 512U) {
            unsigned int todo = st.avail > 512U ? 512U : (unsigned int)st.avail;
            int wr = local_write_chunk(out, zeros, todo);
            if (wr > 0)
                continue;
            if (wr == -EPIPE) {
                out->local_sil_active = false;
                continue;
            }
        } else if (sr == 0 && (st.state == SNDRV_PCM_STATE_XRUN ||
                               st.state == SNDRV_PCM_STATE_DISCONNECTED)) {
            out->local_sil_active = false;
            continue;
        }
        struct timespec ts;
        clock_gettime(out->local_io_cond_mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
        ts.tv_nsec += 10000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&out->local_io_cond, &out->local_io_lock, &ts);
    }
    pthread_mutex_unlock(&out->local_io_lock);
    return NULL;
}

static void local_sil_pause(audio_out *out)
{
    if (!out || !out->local_sil_running)
        return;
    pthread_mutex_lock(&out->local_io_lock);
    out->local_sil_active = false;
    pthread_cond_signal(&out->local_io_cond);
    pthread_mutex_unlock(&out->local_io_lock);
}

static void local_sil_start(audio_out *out)
{
    if (!out || !out->local_sil_running)
        return;
    pthread_mutex_lock(&out->local_io_lock);
    if (!out->local_sil_quit) {
        out->local_sil_active = true;
        pthread_cond_signal(&out->local_io_cond);
    }
    pthread_mutex_unlock(&out->local_io_lock);
}

static int local_prime_and_unmute(audio_out *out)
{
    int32_t zeros[512U * CHANNELS];
    memset(zeros, 0, sizeof(zeros));
    unsigned int prime_left = (out->rate / 50U) * 6U;
    if (prime_left < 2048U)
        prime_left = 2048U;
    unsigned int retries = 0;
    while (prime_left > 0) {
        unsigned int n = prime_left > 512U ? 512U : prime_left;
        int pw = local_write_chunk(out, zeros, n);
        if (pw < 0) {
            if (pw == -EPIPE && retries++ < 2U) {
                pcm_close(out->local);
                out->local = open_local_impl(out->rate, false);
                if (!out->local)
                    return -1;
                out->local_first_write = true;
                prime_left = (out->rate / 50U) * 6U;
                if (prime_left < 2048U)
                    prime_left = 2048U;
                continue;
            }
            return -1;
        }
        if (pw == 0)
            break;
        prime_left -= (unsigned int)pw;
    }
    usleep(30000);
    (void)app_dac_set_mute(false);
    unsigned int tail_left = (out->rate / 50U) * 2U;
    if (tail_left < 512U)
        tail_left = 512U;
    while (tail_left > 0) {
        unsigned int n = tail_left > 512U ? 512U : tail_left;
        int tw = local_write_chunk(out, zeros, n);
        if (tw < 0)
            break;
        if (tw == 0)
            break;
        tail_left -= (unsigned int)tw;
    }
    out->local_unmute_pending = false;
    out->local_fade_pos = 0;
    return 0;
}

static int write_local(audio_out *out, const int32_t *frames, unsigned int count)
{
    local_sil_pause(out);
    int32_t ramped[512U * CHANNELS];
    if (out->local_unmute_pending) {
        if (local_prime_and_unmute(out) != 0)
            return -1;
    }
    unsigned int xrun_retries = 0;
    while (count) {
        const int32_t *src = frames;
        unsigned int chunk = count;
        bool fading = (out->local_fade_pos < out->local_fade_len && out->local_fade_len > 0);
        if (fading) {
            if (chunk > 512U)
                chunk = 512U;
            unsigned int pos = out->local_fade_pos;
            unsigned int len = out->local_fade_len;
            for (unsigned int f = 0; f < chunk; ++f) {
                size_t base = (size_t)f * CHANNELS;
                if (pos < len) {
                    uint32_t g_q16 = (uint32_t)(((uint64_t)(pos + 1U) * (uint64_t)(pos + 1U) * 65536ULL) /
                                                ((uint64_t)len * (uint64_t)len));
                    if (g_q16 > 65536U)
                        g_q16 = 65536U;
                    ramped[base]     = (int32_t)(((int64_t)frames[base] * (int64_t)g_q16) / 65536LL);
                    ramped[base + 1] = (int32_t)(((int64_t)frames[base + 1] * (int64_t)g_q16) / 65536LL);
                    pos++;
                } else {
                    ramped[base]     = frames[base];
                    ramped[base + 1] = frames[base + 1];
                }
            }
            src = ramped;
        }
        out->write_calls++;
        int written = local_write_chunk(out, src, chunk);
        if (written == -EPIPE && xrun_retries++ < 2) {
            out->xrun_recoveries++;
            out->total_xruns++;
            uint64_t t0 = audio_out_monotonic_ms();
            (void)app_dac_set_mute(true);
            usleep(LOCAL_MUTE_SETTLE_US);
            pcm_close(out->local);
            out->local = open_local_impl(out->rate, false);
            if (!out->local) {
                app_logf("audio_out", "Local PCM XRUN reopen failed");
                return -1;
            }
            out->local_first_write = true;
            out->local_unmute_pending = true;
            out->local_fade_pos = 0;
            if (local_prime_and_unmute(out) != 0) {
                app_logf("audio_out", "Local PCM XRUN prime failed");
                return -1;
            }
            app_logf("audio_out", "Local PCM XRUN (-EPIPE #%u), reopened hw:%u,%u in %llums",
                     out->total_xruns, local_card, local_device,
                     (unsigned long long)(audio_out_monotonic_ms() - t0));
            continue;
        }
        if (written < 0) {
            app_logf("audio_out", "Local PCM write failed (%d): %s", written, pcm_get_error(out->local));
            return -1;
        }
        if (written == 0) {
            out->zero_returns++;
            return 0;
        }
        if ((unsigned int)written > chunk)
            return -1;
        out->pos_returns++;
        out->local_last_sample[0] = src[(size_t)(written - 1) * CHANNELS];
        out->local_last_sample[1] = src[(size_t)(written - 1) * CHANNELS + 1U];
        out->local_playing = true;
        out->local_sil_started_ms = 0;
        if (fading) {
            unsigned int next_pos = out->local_fade_pos + (unsigned int)written;
            out->local_fade_pos = (next_pos > out->local_fade_len) ? out->local_fade_len : next_pos;
        }
        frames += (unsigned int)written * CHANNELS;
        count -= (unsigned int)written;
    }
    return 0;
}

static int write_bt_raw(audio_out *out, const int32_t *src, unsigned int frames,
                        audio_out_abort_fn abort_cb, void *abort_ctx,
                        uint64_t stall_timeout_ms, bool allow_reprepare,
                        bool log_xrun)
{
    unsigned int xrun_retries = 0;
    unsigned int zero_streak = 0;
    uint64_t stall_start_ms = 0;
    unsigned int left = frames;
    while (left) {
        if (abort_cb && abort_cb(abort_ctx))
            return -1;
        out->write_calls++;
        long written = alsa.pcm_writei(out->remote, src, left);
        if (written == -EAGAIN) {
            uint64_t now_ms = audio_out_monotonic_ms();
            if (stall_start_ms == 0) {
                stall_start_ms = now_ms;
            } else if (now_ms - stall_start_ms >= stall_timeout_ms) {
                if (log_xrun)
                    app_logf("audio_out", "BT PCM write timeout (%llums, nonblock stall)",
                             (unsigned long long)(now_ms - stall_start_ms));
                return -1;
            }
            if (abort_cb && abort_cb(abort_ctx))
                return -1;
            int wait_rc = alsa.pcm_wait ? alsa.pcm_wait(out->remote, BT_WRITE_WAIT_MS)
                                        : (usleep(10000), 0);
            if (wait_rc < 0) {
                if (wait_rc == -EINTR)
                    continue;
                if (wait_rc == -EPIPE || wait_rc == -ESTRPIPE) {
                    if (!allow_reprepare)
                        return -1;
                    if (xrun_retries++ < BT_WRITE_RETRIES) {
                        if (log_xrun && xrun_retries == 1)
                            app_logf("audio_out", "BT PCM wait err=%s (%d), retrying", strerror(-wait_rc), wait_rc);
                        (void)alsa.pcm_prepare(out->remote);
                        continue;
                    }
                }
                if (log_xrun)
                    app_logf("audio_out", "BT PCM wait failed: %s", strerror(-wait_rc));
                return -1;
            }
            continue;
        }
        if (written == -EPIPE || written == -ESTRPIPE) {
            if (!allow_reprepare)
                return -1;
            if (xrun_retries++ < BT_WRITE_RETRIES) {
                if (log_xrun && xrun_retries == 1)
                    app_logf("audio_out", "BT PCM write err=%s (%ld), retrying", strerror((int)-written), written);
                (void)alsa.pcm_prepare(out->remote);
                if (abort_cb && abort_cb(abort_ctx))
                    return -1;
                usleep(BT_WRITE_DELAY_US);
                continue;
            }
            if (log_xrun)
                app_logf("audio_out", "BT PCM write failed: %s", strerror((int)-written));
            return -1;
        }
        if (written < 0) {
            if (log_xrun)
                app_logf("audio_out", "BT PCM write failed: %s", strerror((int)-written));
            return -1;
        }
        if (written == 0) {
            out->zero_returns++;
            zero_streak++;
            uint64_t now_ms = audio_out_monotonic_ms();
            if (stall_start_ms == 0) {
                stall_start_ms = now_ms;
            } else if (now_ms - stall_start_ms >= stall_timeout_ms) {
                if (log_xrun)
                    app_logf("audio_out", "BT PCM write stalled (0 frames)");
                return -1;
            }
            if (log_xrun && zero_streak == 1)
                app_logf("audio_out", "BT PCM write returned 0 frames, retrying");
            if (zero_streak >= 2) {
                if (!allow_reprepare)
                    return -1;
                (void)alsa.pcm_prepare(out->remote);
            }
            if (abort_cb && abort_cb(abort_ctx))
                return -1;
            usleep(BT_WRITE_DELAY_US);
            continue;
        }
        if ((unsigned long)written > left)
            return -1;
        stall_start_ms = 0;
        xrun_retries = 0;
        zero_streak = 0;
        out->pos_returns++;
        src += (unsigned int)written * CHANNELS;
        left -= (unsigned int)written;
    }
    return 0;
}

typedef struct {
    unsigned int expected_version;
} bt_soft_abort_ctx_t;

static void *bt_sil_thread_main(void *arg)
{
    audio_out *out = arg;
    int32_t zeros[1024U * CHANNELS];
    memset(zeros, 0, sizeof(zeros));

    pthread_mutex_lock(&out->bt_io_lock);
    while (!out->bt_sil_quit) {
        if (!out->bt_sil_active) {
            pthread_cond_wait(&out->bt_io_cond, &out->bt_io_lock);
            continue;
        }
        if (audio_out_route_version() != out->version) {
            out->bt_sil_active = false;
            continue;
        }
        long wr = alsa.pcm_writei(out->remote, zeros, 1024U);
        if (wr > 0) {
            out->bt_last_write_ms = audio_out_monotonic_ms();
            continue;
        }
        if (wr == -EPIPE || wr == -ESTRPIPE) {
            (void)alsa.pcm_drop(out->remote);
            (void)alsa.pcm_prepare(out->remote);
            continue;
        }
        if (wr < 0 && wr != -EAGAIN) {
            out->bt_sil_active = false;
            continue;
        }
        struct timespec ts;
        clock_gettime(out->bt_io_cond_mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
        ts.tv_nsec += 20000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        (void)pthread_cond_timedwait(&out->bt_io_cond, &out->bt_io_lock, &ts);
    }
    pthread_mutex_unlock(&out->bt_io_lock);
    return NULL;
}

static void bt_sil_pause(audio_out *out)
{
    if (!out || !out->bt_sil_running)
        return;
    pthread_mutex_lock(&out->bt_io_lock);
    out->bt_sil_active = false;
    pthread_cond_signal(&out->bt_io_cond);
    pthread_mutex_unlock(&out->bt_io_lock);
}

static void bt_sil_start(audio_out *out)
{
    if (!out || !out->bt_sil_running)
        return;
    pthread_mutex_lock(&out->bt_io_lock);
    if (!out->bt_sil_quit) {
        out->bt_sil_active = true;
        pthread_cond_signal(&out->bt_io_cond);
    }
    pthread_mutex_unlock(&out->bt_io_lock);
}

static bool bt_soft_abort_cb(void *ctx)
{
    const bt_soft_abort_ctx_t *c = ctx;
    return audio_out_route_version() != c->expected_version;
}

void audio_out_soft_silence(audio_out *out, unsigned int silence_ms)
{
    if (!out)
        return;
    if (!out->bluetooth) {
        if (!out->local || out->local_unmute_pending)
            return;
        local_sil_pause(out);
        if (!out->local_playing) {
            out->local_fade_pos = 0;
            out->local_last_sample[0] = 0;
            out->local_last_sample[1] = 0;
            if (out->local_sil_started_ms == 0)
                out->local_sil_started_ms = audio_out_monotonic_ms();
            local_sil_start(out);
            return;
        }
        bool ok = true;
        if (out->local_last_sample[0] != 0 || out->local_last_sample[1] != 0) {
            unsigned int decay_frames = out->rate / 100U;
            if (decay_frames < 256U)
                decay_frames = 256U;
            if (decay_frames > 1024U)
                decay_frames = 1024U;
            int32_t decay[1024U * CHANNELS];
            int32_t s0 = out->local_last_sample[0];
            int32_t s1 = out->local_last_sample[1];
            for (unsigned int f = 0; f < decay_frames; ++f) {
                uint64_t rem = (uint64_t)(decay_frames - 1U - f);
                uint64_t den = (uint64_t)decay_frames;
                uint32_t g_q16 = (uint32_t)((rem * rem * 65536ULL) / (den * den));
                decay[(size_t)f * CHANNELS]      = (int32_t)(((int64_t)s0 * (int64_t)g_q16) / 65536LL);
                decay[(size_t)f * CHANNELS + 1U] = (int32_t)(((int64_t)s1 * (int64_t)g_q16) / 65536LL);
            }
            unsigned int off = 0;
            while (off < decay_frames) {
                unsigned int n = decay_frames - off;
                if (n > 512U)
                    n = 512U;
                int wr = local_write_chunk(out, decay + (size_t)off * CHANNELS, n);
                if (wr <= 0) {
                    ok = false;
                    break;
                }
                off += (unsigned int)wr;
            }
        }
        if (ok && silence_ms > 0) {
            unsigned int sil_frames = (unsigned int)(((uint64_t)out->rate * (uint64_t)silence_ms) / 1000ULL);
            unsigned int max_sil = out->rate / 10U;
            if (sil_frames > max_sil)
                sil_frames = max_sil;
            int32_t zeros[512U * CHANNELS];
            memset(zeros, 0, sizeof(zeros));
            while (sil_frames > 0) {
                unsigned int n = sil_frames > 512U ? 512U : sil_frames;
                int wr = local_write_chunk(out, zeros, n);
                if (wr <= 0)
                    break;
                sil_frames -= (unsigned int)wr;
            }
        }
        out->local_playing = false;
        out->local_fade_pos = 0;
        out->local_last_sample[0] = 0;
        out->local_last_sample[1] = 0;
        out->local_sil_started_ms = audio_out_monotonic_ms();
        local_sil_start(out);
        return;
    }
    if (!out->remote)
        return;
    bt_sil_pause(out);
    if (!out->bt_playing) {
        out->bt_fade_pos = 0;
        out->bt_last_sample[0] = 0;
        out->bt_last_sample[1] = 0;
        bt_sil_start(out);
        return;
    }

    bt_soft_abort_ctx_t sctx = {.expected_version = out->version};
    bool ok = true;
    if (out->bt_last_sample[0] != 0 || out->bt_last_sample[1] != 0) {
        int32_t decay[256U * CHANNELS];
        int32_t s0 = out->bt_last_sample[0];
        int32_t s1 = out->bt_last_sample[1];
        for (unsigned int f = 0; f < 256U; ++f) {
            if (f < 240U) {
                s0 = (int32_t)(((int64_t)s0 * 63700LL) / 65536LL);
                s1 = (int32_t)(((int64_t)s1 * 63700LL) / 65536LL);
            } else {
                s0 = 0;
                s1 = 0;
            }
            decay[(size_t)f * CHANNELS]      = s0;
            decay[(size_t)f * CHANNELS + 1U] = s1;
        }
        if (write_bt_raw(out, decay, 256U, bt_soft_abort_cb, &sctx,
                         BT_SOFT_SILENCE_TIMEOUT_MS, false, false) != 0) {
            ok = false;
        }
    }

    if (ok && silence_ms > 0) {
        unsigned int sil_frames = (unsigned int)(((uint64_t)out->rate * (uint64_t)silence_ms) / 1000ULL);
        unsigned int max_sil = out->rate / 4U;
        if (sil_frames > max_sil)
            sil_frames = max_sil;
        int32_t zeros[BT_SCALE_CHUNK * CHANNELS];
        memset(zeros, 0, sizeof(zeros));
        while (sil_frames > 0) {
            unsigned int n = sil_frames > BT_SCALE_CHUNK ? BT_SCALE_CHUNK : sil_frames;
            if (write_bt_raw(out, zeros, n, bt_soft_abort_cb, &sctx,
                             BT_SOFT_SILENCE_TIMEOUT_MS, false, false) != 0) {
                break;
            }
            sil_frames -= n;
        }
    }

    out->bt_playing = false;
    out->bt_fade_pos = 0;
    out->bt_last_sample[0] = 0;
    out->bt_last_sample[1] = 0;
    out->bt_last_write_ms = audio_out_monotonic_ms();
    out->bt_sil_started_ms = out->bt_last_write_ms;
    bt_sil_start(out);
}

static int write_bluetooth(audio_out *out, const int32_t *frames, unsigned int count,
                           audio_out_abort_fn abort_cb, void *abort_ctx)
{
    bt_sil_pause(out);
    int32_t scaled[BT_SCALE_CHUNK * CHANNELS];
    if (!out->bt_playing && out->bt_prime_silence == 0) {
        if (alsa.pcm_state) {
            int st = alsa.pcm_state(out->remote);
            if (st != ALSA_PCM_STATE_RUNNING) {
                if (st == ALSA_PCM_STATE_XRUN || st == ALSA_PCM_STATE_SUSPENDED)
                    (void)alsa.pcm_prepare(out->remote);
                out->bt_prime_silence = (unsigned int)(((uint64_t)out->rate * BT_PRIME_SILENCE_MS) / 1000ULL);
                out->bt_fade_pos = 0;
            }
        } else if (out->bt_last_write_ms == 0 ||
                   (audio_out_monotonic_ms() - out->bt_last_write_ms) >= 150ULL) {
            out->bt_prime_silence = (unsigned int)(((uint64_t)out->rate * BT_PRIME_SILENCE_MS) / 1000ULL);
            out->bt_fade_pos = 0;
        }
    }
    if (out->bt_prime_silence > 0) {
        memset(scaled, 0, sizeof(scaled));
        unsigned int prime_left = out->bt_prime_silence;
        while (prime_left > 0) {
            unsigned int n = prime_left > BT_SCALE_CHUNK ? BT_SCALE_CHUNK : prime_left;
            if (write_bt_raw(out, scaled, n, abort_cb, abort_ctx,
                             BT_WRITE_STALL_TIMEOUT_MS, true, false) != 0)
                return -1;
            prime_left -= n;
        }
        out->bt_prime_silence = 0;
    }

    while (count) {
        unsigned int chunk = count > BT_SCALE_CHUNK ? BT_SCALE_CHUNK : count;
        unsigned int vol = app_get_volume();
        if (vol > APP_VOLUME_MAX)
            vol = APP_VOLUME_MAX;
        uint32_t target = bt_gain_q16[vol];
        if (!out->bt_gain_init) {
            out->bt_cur_gain_q16 = target;
            out->bt_gain_init = true;
        }
        uint32_t cur = out->bt_cur_gain_q16;
        bool fading = (out->bt_fade_pos < out->bt_fade_len && out->bt_fade_len > 0);

        const int32_t *src = frames;
        if (cur == 0 && target == 0) {
            memset(scaled, 0, (size_t)chunk * CHANNELS * sizeof(int32_t));
            if (fading) {
                unsigned int next_pos = out->bt_fade_pos + chunk;
                out->bt_fade_pos = (next_pos > out->bt_fade_len) ? out->bt_fade_len : next_pos;
            }
            src = scaled;
        } else if (!fading && cur == 65536U && target == 65536U) {
            src = frames;
        } else if (!fading && cur == target) {
            size_t samples = (size_t)chunk * CHANNELS;
            for (size_t i = 0; i < samples; ++i)
                scaled[i] = (int32_t)(((int64_t)frames[i] * (int64_t)cur) / 65536LL);
            src = scaled;
        } else {
            int32_t diff = (int32_t)target - (int32_t)cur;
            uint32_t abs_diff = diff < 0 ? (uint32_t)(-diff) : (uint32_t)diff;
            uint32_t step = (abs_diff + BT_RAMP_FRAMES - 1U) / BT_RAMP_FRAMES;
            if (step == 0 && cur != target)
                step = 1;
            unsigned int pos = out->bt_fade_pos;
            unsigned int len = out->bt_fade_len;
            for (unsigned int f = 0; f < chunk; ++f) {
                if (cur < target)
                    cur = (target - cur <= step) ? target : (cur + step);
                else if (cur > target)
                    cur = (cur - target <= step) ? target : (cur - step);
                uint32_t eff_gain = cur;
                if (pos < len && len > 0) {
                    uint32_t fade_q16 = (uint32_t)(((uint64_t)(pos + 1U) * (uint64_t)(pos + 1U) * 65536ULL) /
                                                   ((uint64_t)len * (uint64_t)len));
                    if (fade_q16 > 65536U)
                        fade_q16 = 65536U;
                    eff_gain = (uint32_t)(((uint64_t)cur * (uint64_t)fade_q16) / 65536ULL);
                    pos++;
                }
                size_t base = (size_t)f * CHANNELS;
                scaled[base]     = (int32_t)(((int64_t)frames[base] * (int64_t)eff_gain) / 65536LL);
                scaled[base + 1] = (int32_t)(((int64_t)frames[base + 1] * (int64_t)eff_gain) / 65536LL);
            }
            out->bt_cur_gain_q16 = cur;
            out->bt_fade_pos = pos;
            src = scaled;
        }

        if (write_bt_raw(out, src, chunk, abort_cb, abort_ctx,
                         BT_WRITE_STALL_TIMEOUT_MS, true, out->bt_playing) != 0)
            return -1;

        out->bt_last_sample[0] = src[(size_t)(chunk - 1U) * CHANNELS];
        out->bt_last_sample[1] = src[(size_t)(chunk - 1U) * CHANNELS + 1U];
        out->bt_playing = true;
        out->bt_sil_started_ms = 0;
        out->bt_last_write_ms = audio_out_monotonic_ms();

        frames += chunk * CHANNELS;
        count -= chunk;
    }
    return 0;
}

static int drain_local(audio_out *out)
{
    local_sil_pause(out);
    if (out->local_unmute_pending)
        return 0;
    int result;
    do {
        result = ioctl(pcm_get_file_descriptor(out->local), SNDRV_PCM_IOCTL_DRAIN);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        perror("[audio_out] PCM drain");
        return -1;
    }
    if (pcm_stop(out->local) < 0)
        return -1;
    return 0;
}

static int drain_bluetooth(audio_out *out)
{
    bt_sil_pause(out);
    alsa.pcm_start(out->remote);
    int result = 0;
    for (int i = 0; i < 25; ++i) {
        if (app_exiting())
            return -1;
        errno = 0;
        result = alsa.pcm_drain(out->remote);
        if (result == 0)
            return 0;
        if (result != -EAGAIN && result != -EINTR)
            break;
        usleep(20000);
    }
    return result < 0 ? -1 : 0;
}

void audio_out_set_bluetooth(const char *address)
{
    if (!address)
        address = "";
    pthread_mutex_lock(&route_lock);
    if (strcmp(route_address, address) == 0) {
        pthread_mutex_unlock(&route_lock);
        return;
    }
    snprintf(route_address, sizeof(route_address), "%s", address);
    ++route_version;
    pthread_mutex_unlock(&route_lock);
}

bool audio_out_bluetooth_active(void)
{
    pthread_mutex_lock(&route_lock);
    bool active = route_address[0] != '\0';
    pthread_mutex_unlock(&route_lock);
    return active;
}

unsigned int audio_out_route_version(void)
{
    pthread_mutex_lock(&route_lock);
    unsigned int v = route_version;
    pthread_mutex_unlock(&route_lock);
    return v;
}

void audio_out_set_local(unsigned int card, unsigned int device)
{
    local_card = card;
    local_device = device;
}

audio_out *audio_out_open_ex(unsigned int preferred_rate, audio_out_abort_fn abort_cb, void *abort_ctx)
{
    audio_out *out = calloc(1, sizeof(*out));
    if (!out)
        return NULL;
    if (preferred_rate == 0)
        preferred_rate = APP_AUDIO_RATE;

    char address[sizeof(route_address)];
    pthread_mutex_lock(&route_lock);
    memcpy(address, route_address, sizeof(address));
    out->version = route_version;
    pthread_mutex_unlock(&route_lock);

    if (address[0]) {
        unsigned int actual_rate = APP_AUDIO_RATE;
        out->remote = open_bluetooth(address, preferred_rate, &actual_rate, out->version, abort_cb, abort_ctx);
        if (out->remote) {
            out->rate = actual_rate;
            out->bluetooth = true;
            out->bt_cur_gain_q16 = 0;
            out->bt_gain_init = false;
            out->bt_fade_pos = 0;
            out->bt_fade_len = actual_rate / 25U; /* ~40 ms quadratic ease-in */
            if (out->bt_fade_len < 256U)
                out->bt_fade_len = 256U;
            out->bt_prime_silence = (unsigned int)(((uint64_t)actual_rate * BT_PRIME_SILENCE_MS) / 1000ULL);
            out->bt_playing = false;
            out->bt_last_write_ms = 0;
            out->bt_sil_started_ms = 0;
            if (pthread_mutex_init(&out->bt_io_lock, NULL) == 0) {
                pthread_condattr_t cattr;
                bool cond_ok = false;
                if (pthread_condattr_init(&cattr) == 0) {
                    if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0 &&
                        pthread_cond_init(&out->bt_io_cond, &cattr) == 0) {
                        out->bt_io_cond_mono = true;
                        cond_ok = true;
                    }
                    pthread_condattr_destroy(&cattr);
                }
                if (!cond_ok && pthread_cond_init(&out->bt_io_cond, NULL) == 0) {
                    out->bt_io_cond_mono = false;
                    cond_ok = true;
                }
                if (cond_ok) {
                    out->bt_sync_inited = true;
                    if (pthread_create(&out->bt_sil_thread, NULL, bt_sil_thread_main, out) == 0)
                        out->bt_sil_running = true;
                } else {
                    pthread_mutex_destroy(&out->bt_io_lock);
                }
            }
            return out;
        }
        if (abort_cb && abort_cb(abort_ctx)) {
            free(out);
            return NULL;
        }
    }

    pthread_mutex_lock(&route_lock);
    if (route_address[0] == '\0')
        out->version = route_version;
    pthread_mutex_unlock(&route_lock);

    unsigned int wired_rate = audio_out_supported_wired_rate(preferred_rate);
    unsigned int cands[4];
    unsigned int ncand = 0;
    cands[ncand++] = wired_rate;
    if (wired_rate >= 176400U) {
        cands[ncand++] = wired_rate / 2U;
        cands[ncand++] = wired_rate / 4U;
    } else if (wired_rate >= 88200U) {
        cands[ncand++] = wired_rate / 2U;
    }
    bool have_app = false;
    for (unsigned int i = 0; i < ncand; ++i) {
        if (cands[i] == APP_AUDIO_RATE) {
            have_app = true;
            break;
        }
    }
    if (!have_app && ncand < 4U)
        cands[ncand++] = APP_AUDIO_RATE;

    (void)app_dac_set_power(true);
    (void)app_dac_set_mute(true);
    unsigned int chosen_rate = wired_rate;
    for (unsigned int i = 0; i < ncand; ++i) {
        unsigned int r = cands[i];
        if (app_dac_set_rate(r) != 0)
            continue;
        out->local = open_local(r);
        if (out->local) {
            chosen_rate = r;
            break;
        }
    }
    if (!out->local) {
        free(out);
        return NULL;
    }
    out->rate = chosen_rate;
    out->local_unmute_pending = true;
    out->local_first_write = true;
    out->local_playing = false;
    out->local_sil_started_ms = 0;
    out->local_fade_pos = 0;
    out->local_fade_len = chosen_rate / 33U; /* ~30 ms quadratic ease-in */
    if (out->local_fade_len < 128U)
        out->local_fade_len = 128U;
    if (pthread_mutex_init(&out->local_io_lock, NULL) == 0) {
        pthread_condattr_t cattr;
        bool cond_ok = false;
        if (pthread_condattr_init(&cattr) == 0) {
            if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0 &&
                pthread_cond_init(&out->local_io_cond, &cattr) == 0) {
                out->local_io_cond_mono = true;
                cond_ok = true;
            }
            pthread_condattr_destroy(&cattr);
        }
        if (!cond_ok && pthread_cond_init(&out->local_io_cond, NULL) == 0) {
            out->local_io_cond_mono = false;
            cond_ok = true;
        }
        if (cond_ok) {
            out->local_sync_inited = true;
            if (pthread_create(&out->local_sil_thread, NULL, local_sil_thread_main, out) == 0)
                out->local_sil_running = true;
        } else {
            pthread_mutex_destroy(&out->local_io_lock);
        }
    }
    return out;
}

audio_out *audio_out_open(unsigned int rate)
{
    return audio_out_open_ex(rate, NULL, NULL);
}

bool audio_out_is_bluetooth(const audio_out *out)
{
    return out && out->bluetooth;
}

bool audio_out_local_unmute_pending(const audio_out *out)
{
    return out && !out->bluetooth && out->local_unmute_pending;
}

void audio_out_trigger_fade_in(audio_out *out)
{
    if (!out)
        return;
    if (out->bluetooth) {
        out->bt_fade_pos = 0;
    } else {
        out->local_fade_pos = 0;
    }
}

unsigned int audio_out_get_rate(const audio_out *out)
{
    return out ? out->rate : APP_AUDIO_RATE;
}

unsigned int audio_out_get_version(const audio_out *out)
{
    return out ? out->version : 0;
}

void audio_out_sync_version(audio_out *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&route_lock);
    if (!out->bluetooth && route_address[0] == '\0')
        out->version = route_version;
    pthread_mutex_unlock(&route_lock);
}

int audio_out_write_ex(audio_out *out, const int32_t *frames, unsigned int count,
                       audio_out_abort_fn abort_cb, void *abort_ctx)
{
    if (!out)
        return -1;
    return out->bluetooth ? write_bluetooth(out, frames, count, abort_cb, abort_ctx)
                          : write_local(out, frames, count);
}

int audio_out_write(audio_out *out, const int32_t *frames, unsigned int count)
{
    return audio_out_write_ex(out, frames, count, NULL, NULL);
}

int audio_out_reset(audio_out *out)
{
    if (!out)
        return -1;
    out->bt_fade_pos = 0;
    out->bt_playing = false;
    out->bt_sil_started_ms = 0;
    out->bt_prime_silence = (unsigned int)(((uint64_t)out->rate * BT_PRIME_SILENCE_MS) / 1000ULL);
    out->bt_last_sample[0] = 0;
    out->bt_last_sample[1] = 0;
    out->local_fade_pos = 0;
    if (out->bluetooth) {
        bt_sil_pause(out);
        (void)alsa.pcm_drop(out->remote);
        int r = alsa.pcm_prepare(out->remote);
        if (r != 0)
            app_logf("audio_out", "BT PCM prepare after drop failed: %s", strerror(-r));
        return r == 0 ? 0 : -1;
    }
    local_sil_pause(out);
    out->local_playing = false;
    out->local_sil_started_ms = 0;
    out->local_last_sample[0] = 0;
    out->local_last_sample[1] = 0;
    out->local_first_write = true;
    (void)pcm_stop(out->local);
    int r = pcm_prepare(out->local);
    if (r != 0)
        app_logf("audio_out", "Local PCM prepare after stop failed: %s", pcm_get_error(out->local));
    return r == 0 ? 0 : -1;
}

int audio_out_drain(audio_out *out)
{
    if (!out)
        return -1;
    return out->bluetooth ? drain_bluetooth(out) : drain_local(out);
}

int audio_out_query_alsa_state(audio_out *out)
{
    if (!out || out->bluetooth || !out->local)
        return -1;
    struct snd_pcm_status status;
    memset(&status, 0, sizeof(status));
    int r = ioctl(pcm_get_file_descriptor(out->local), SNDRV_PCM_IOCTL_STATUS, &status);
    return r == 0 ? (int)status.state : -errno;
}

void audio_out_get_and_reset_stats(audio_out *out, audio_out_stats_t *st)
{
    if (!st)
        return;
    memset(st, 0, sizeof(*st));
    if (!out) {
        st->alsa_state = -1;
        return;
    }
    st->write_calls = out->write_calls;
    st->zero_returns = out->zero_returns;
    st->pos_returns = out->pos_returns;
    st->xrun_recoveries = out->xrun_recoveries;
    out->write_calls = 0;
    out->zero_returns = 0;
    out->pos_returns = 0;
    out->xrun_recoveries = 0;
    if (!out->bluetooth && out->local) {
        struct snd_pcm_status status;
        memset(&status, 0, sizeof(status));
        if (ioctl(pcm_get_file_descriptor(out->local), SNDRV_PCM_IOCTL_STATUS, &status) == 0) {
            st->alsa_state = (int)status.state;
            st->alsa_avail = (long)status.avail;
            st->alsa_delay = (long)status.delay;
            st->alsa_appl = (unsigned long)status.appl_ptr;
            st->alsa_hw = (unsigned long)status.hw_ptr;
        } else {
            st->alsa_state = -errno;
        }
    } else {
        st->alsa_state = -1;
    }
}

void audio_out_close(audio_out *out)
{
    if (!out)
        return;
    if (out->bluetooth) {
        if (out->bt_playing)
            audio_out_soft_silence(out, 50U);
        if (out->bt_sil_running && out->bt_sil_started_ms > 0 &&
            audio_out_route_version() == out->version) {
            while (audio_out_route_version() == out->version) {
                uint64_t now_ms = audio_out_monotonic_ms();
                if (now_ms >= out->bt_sil_started_ms &&
                    (now_ms - out->bt_sil_started_ms) >= BT_CLOSE_DRAIN_MS) {
                    break;
                }
                usleep(20000);
            }
        }
        if (out->bt_sil_running) {
            pthread_mutex_lock(&out->bt_io_lock);
            out->bt_sil_active = false;
            out->bt_sil_quit = true;
            pthread_cond_signal(&out->bt_io_cond);
            pthread_mutex_unlock(&out->bt_io_lock);
            pthread_join(out->bt_sil_thread, NULL);
            out->bt_sil_running = false;
        }
        if (out->bt_sync_inited) {
            pthread_cond_destroy(&out->bt_io_cond);
            pthread_mutex_destroy(&out->bt_io_lock);
            out->bt_sync_inited = false;
        }
        alsa.pcm_drop(out->remote);
        alsa.pcm_close(out->remote);
    } else {
        if (!out->local_unmute_pending) {
            if (out->local_playing)
                audio_out_soft_silence(out, 20U);
            if (out->local_sil_running && out->local_sil_started_ms > 0) {
                while (true) {
                    uint64_t now_ms = audio_out_monotonic_ms();
                    if (now_ms >= out->local_sil_started_ms &&
                        (now_ms - out->local_sil_started_ms) >= LOCAL_CLOSE_DRAIN_MS) {
                        break;
                    }
                    usleep(15000);
                }
            }
            (void)app_dac_set_mute(true);
            usleep(LOCAL_MUTE_SETTLE_US);
        } else {
            (void)app_dac_set_mute(true);
        }
        if (out->local_sil_running) {
            pthread_mutex_lock(&out->local_io_lock);
            out->local_sil_active = false;
            out->local_sil_quit = true;
            pthread_cond_signal(&out->local_io_cond);
            pthread_mutex_unlock(&out->local_io_lock);
            pthread_join(out->local_sil_thread, NULL);
            out->local_sil_running = false;
        }
        if (out->local_sync_inited) {
            pthread_cond_destroy(&out->local_io_cond);
            pthread_mutex_destroy(&out->local_io_lock);
            out->local_sync_inited = false;
        }
        pcm_close(out->local);
    }
    free(out);
}
