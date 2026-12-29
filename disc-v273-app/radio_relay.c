#include "radio_relay.h"

#include "app.h"
#include "hls_demux.h"
#include "mp3_seek.h"
#include "rss_sync.h"
#include "util.h"
#include "version.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RELAY_RING_CAP (384U * 1024U)
#define RELAY_MAX_SEG_ERR 12

struct radio_relay {
    char raw_url[1024];
    char active_url[1024];
    char content_type[64];
    bool is_hls;
    bool is_mp3;

    uint8_t ring[RELAY_RING_CAP];
    uint64_t write_pos;
    uint64_t read_pos;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool closed;
    int fatal_err;

    atomic_bool stop_flag;
    pthread_t pump_thread;
    bool pump_running;

    /* Initial state transferred to pump thread */
    stream_io_t *initial_direct;
    hls_playlist_t init_pl;
    int64_t next_seq;
    ts_demux_t demux;
    frame_asm_t asm_state;
    uint8_t silent_mp3[1440];
    size_t silent_mp3_len;

    stream_abort_fn reader_abort_cb;
    void *reader_abort_ctx;
};

static void ring_push(radio_relay_t *r, const uint8_t *data, size_t len)
{
    if (!data || len == 0)
        return;
    pthread_mutex_lock(&r->mu);
    if (len >= RELAY_RING_CAP) {
        data += (len - RELAY_RING_CAP);
        len = RELAY_RING_CAP;
        r->read_pos = r->write_pos;
    }
    uint64_t avail = r->write_pos - r->read_pos;
    if (avail + len > RELAY_RING_CAP) {
        /* Drop oldest unread audio to stay live without blocking upstream */
        r->read_pos = r->write_pos + len - RELAY_RING_CAP;
    }
    size_t woff = (size_t)(r->write_pos % RELAY_RING_CAP);
    size_t first = RELAY_RING_CAP - woff;
    if (first > len)
        first = len;
    memcpy(r->ring + woff, data, first);
    if (len > first)
        memcpy(r->ring, data + first, len - first);
    r->write_pos += len;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

static void ring_close(radio_relay_t *r, int err)
{
    pthread_mutex_lock(&r->mu);
    r->closed = true;
    r->fatal_err = err;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);
}

static bool relay_pump_abort(void *ctx)
{
    radio_relay_t *r = ctx;
    return atomic_load(&r->stop_flag) ||
           (r->reader_abort_cb && r->reader_abort_cb(r->reader_abort_ctx));
}

static void sleep_interruptible(radio_relay_t *r, uint64_t ms)
{
    uint64_t elapsed = 0;
    while (elapsed < ms && !relay_pump_abort(r)) {
        uint64_t step = ms - elapsed;
        if (step > 50) step = 50;
        struct timespec ts = {0, (long)(step * 1000000ULL)};
        nanosleep(&ts, NULL);
        elapsed += step;
    }
}

static void *hls_pump_main(void *arg)
{
    radio_relay_t *r = arg;
    hls_playlist_t pl = r->init_pl;
    memset(&r->init_pl, 0, sizeof(r->init_pl));
    int64_t next_seq = r->next_seq;
    int consec_err = 0;
    bool pl_fetch_failed = false;

    uint8_t *demux_out = NULL;
    size_t demux_len = 0, demux_cap = 0;
    uint8_t *aligned_out = NULL;
    size_t aligned_len = 0, aligned_cap = 0;

    while (!relay_pump_abort(r)) {
        bool progressed = false;
        for (unsigned int i = 0; i < pl.seg_count && !relay_pump_abort(r); ++i) {
            if (pl.segments[i].seq < next_seq)
                continue;
            rss_fetch_result_t seg_res;
            int rc = rss_fetch_url_ex(pl.segments[i].url, NULL, NULL, APP_USER_AGENT,
                                      4U * 1024U * 1024U, 5L, &seg_res, &r->stop_flag,
                                      relay_pump_abort, r);
            if (relay_pump_abort(r)) {
                rss_fetch_result_free(&seg_res);
                break;
            }
            if (rc != RSS_OK || !seg_res.body || seg_res.body_len == 0) {
                rss_fetch_result_free(&seg_res);
                consec_err++;
                app_logf("relay", "HLS seg fetch failed (%d/%d seq=%lld)",
                         consec_err, RELAY_MAX_SEG_ERR, (long long)pl.segments[i].seq);
                if (consec_err >= RELAY_MAX_SEG_ERR) {
                    hls_playlist_free(&pl);
                    free(demux_out);
                    free(aligned_out);
                    ring_close(r, STREAM_ERR_IO);
                    return NULL;
                }
                if (r->is_mp3 && r->silent_mp3_len > 0)
                    ring_push(r, r->silent_mp3, r->silent_mp3_len);
                sleep_interruptible(r, 300);
                continue;
            }

            const char *fmt = hls_detect_segment_format((const uint8_t *)seg_res.body, seg_res.body_len);
            demux_len = 0;
            aligned_len = 0;
            if (strcmp(fmt, "ts") == 0) {
                ts_demux_feed(&r->demux, (const uint8_t *)seg_res.body, seg_res.body_len,
                              &demux_out, &demux_len, &demux_cap);
            } else {
                if (seg_res.body_len > demux_cap) {
                    uint8_t *nb = realloc(demux_out, seg_res.body_len);
                    if (nb) { demux_out = nb; demux_cap = seg_res.body_len; }
                }
                if (demux_out && seg_res.body_len <= demux_cap) {
                    memcpy(demux_out, seg_res.body, seg_res.body_len);
                    demux_len = seg_res.body_len;
                }
            }
            rss_fetch_result_free(&seg_res);

            if (demux_len > 0) {
                if (r->is_mp3)
                    mp3_asm_push(&r->asm_state, demux_out, demux_len,
                                 &aligned_out, &aligned_len, &aligned_cap);
                else
                    adts_asm_push(&r->asm_state, demux_out, demux_len,
                                  &aligned_out, &aligned_len, &aligned_cap);
                if (aligned_len > 0)
                    ring_push(r, aligned_out, aligned_len);
                else
                    ring_push(r, demux_out, demux_len);
            }
            next_seq = pl.segments[i].seq + 1;
            consec_err = 0;
            progressed = true;
        }
        if (relay_pump_abort(r))
            break;
        if (pl.end_list && !progressed) {
            hls_playlist_free(&pl);
            free(demux_out);
            free(aligned_out);
            ring_close(r, 0);
            return NULL;
        }

        if (pl_fetch_failed) {
            sleep_interruptible(r, (consec_err <= 2) ? 300ULL : 600ULL);
        } else {
            uint64_t wait_ms = (pl.target_duration > 1.0) ? (uint64_t)(pl.target_duration * 500.0) : 1000ULL;
            if (wait_ms > 2000ULL) wait_ms = 2000ULL;
            if (progressed)
                sleep_interruptible(r, wait_ms > 800ULL ? 800ULL : wait_ms);
            else
                sleep_interruptible(r, wait_ms);
        }

        if (relay_pump_abort(r))
            break;

        rss_fetch_result_t pl_res;
        int rc = rss_fetch_url_ex(r->active_url, NULL, NULL, APP_USER_AGENT,
                                  512U * 1024U, 3L, &pl_res, &r->stop_flag,
                                  relay_pump_abort, r);
        if (rc == RSS_OK && pl_res.body && pl_res.body_len > 0) {
            hls_playlist_t next_pl;
            if (hls_parse_playlist(pl_res.body, pl_res.body_len,
                                   pl_res.effective_url[0] ? pl_res.effective_url : r->active_url,
                                   &next_pl) == 0 && !next_pl.master && next_pl.seg_count > 0) {
                hls_playlist_free(&pl);
                pl = next_pl;
                consec_err = 0;
                pl_fetch_failed = false;
            } else {
                hls_playlist_free(&next_pl);
                consec_err++;
                pl_fetch_failed = true;
                app_logf("relay", "HLS playlist refresh failed (%d/%d), fast retry",
                         consec_err, RELAY_MAX_SEG_ERR);
            }
        } else if (!relay_pump_abort(r)) {
            consec_err++;
            pl_fetch_failed = true;
            app_logf("relay", "HLS playlist refresh failed (%d/%d), fast retry",
                     consec_err, RELAY_MAX_SEG_ERR);
            if (consec_err >= RELAY_MAX_SEG_ERR) {
                rss_fetch_result_free(&pl_res);
                hls_playlist_free(&pl);
                free(demux_out);
                free(aligned_out);
                ring_close(r, STREAM_ERR_IO);
                return NULL;
            }
        }
        rss_fetch_result_free(&pl_res);
    }

    hls_playlist_free(&pl);
    free(demux_out);
    free(aligned_out);
    ring_close(r, 0);
    return NULL;
}

static void *direct_pump_main(void *arg)
{
    radio_relay_t *r = arg;
    stream_io_t *io = r->initial_direct;
    r->initial_direct = NULL;

    uint8_t buf[8192];
    uint8_t *aligned_out = NULL;
    size_t aligned_len = 0, aligned_cap = 0;
    int reconnects = 0;
    const int max_reconnects = 8;

    while (!relay_pump_abort(r)) {
        if (!io) {
            if (reconnects >= max_reconnects) {
                ring_close(r, STREAM_ERR_IO);
                break;
            }
            if (r->is_mp3 && r->silent_mp3_len > 0)
                ring_push(r, r->silent_mp3, r->silent_mp3_len);
            sleep_interruptible(r, reconnects < 2 ? 500 : 1200);
            if (relay_pump_abort(r))
                break;
            reconnects++;
            if (stream_io_open(&io, r->active_url, true, relay_pump_abort, r) != STREAM_OK) {
                io = NULL;
                continue;
            }
            frame_asm_reset(&r->asm_state);
        }

        size_t got = 0;
        int rc = stream_io_read(io, buf, sizeof(buf), &got);
        if (rc == STREAM_OK && got > 0) {
            reconnects = 0;
            aligned_len = 0;
            if (r->is_mp3) {
                mp3_asm_push(&r->asm_state, buf, got, &aligned_out, &aligned_len, &aligned_cap);
                if (aligned_len > 0)
                    ring_push(r, aligned_out, aligned_len);
            } else if (util_str_contains_ci(r->content_type, "aac")) {
                adts_asm_push(&r->asm_state, buf, got, &aligned_out, &aligned_len, &aligned_cap);
                if (aligned_len > 0)
                    ring_push(r, aligned_out, aligned_len);
            } else {
                ring_push(r, buf, got);
            }
            continue;
        }

        stream_io_close(io);
        io = NULL;
        if (relay_pump_abort(r))
            break;
        app_logf("relay", "Direct radio drop (rc=%d), reconnecting (%d/%d)", rc, reconnects + 1, max_reconnects);
    }

    if (io)
        stream_io_close(io);
    free(aligned_out);
    ring_close(r, 0);
    return NULL;
}

static int load_media_playlist_follow(const char *url, int depth, hls_playlist_t *out,
                                      atomic_bool *stop, stream_abort_fn abort_cb, void *abort_ctx)
{
    if (depth > 3)
        return -1;
    rss_fetch_result_t res;
    int rc = rss_fetch_url_ex(url, NULL, NULL, APP_USER_AGENT, 512U * 1024U, 7L,
                              &res, stop, abort_cb, abort_ctx);
    if (rc != RSS_OK || !res.body || res.body_len == 0) {
        rss_fetch_result_free(&res);
        return -1;
    }
    hls_playlist_t pl;
    int prc = hls_parse_playlist(res.body, res.body_len,
                                 res.effective_url[0] ? res.effective_url : url, &pl);
    rss_fetch_result_free(&res);
    if (prc != 0)
        return -1;
    if (pl.encrypted) {
        hls_playlist_free(&pl);
        return -1;
    }
    if (pl.master && pl.var_count > 0) {
        /* Choose lowest/moderate bandwidth variant suited for portable player */
        unsigned int best = 0;
        for (unsigned int i = 1; i < pl.var_count; ++i) {
            if (pl.variants[i].bandwidth > 0 &&
                (pl.variants[best].bandwidth == 0 ||
                 pl.variants[i].bandwidth < pl.variants[best].bandwidth)) {
                best = i;
            }
        }
        char vurl[1024];
        util_copy_str(vurl, sizeof(vurl), pl.variants[best].url);
        hls_playlist_free(&pl);
        return load_media_playlist_follow(vurl, depth + 1, out, stop, abort_cb, abort_ctx);
    }
    if (pl.seg_count == 0) {
        hls_playlist_free(&pl);
        return -1;
    }
    *out = pl;
    return 0;
}

static int start_hls_mode(radio_relay_t *r, const char *hls_url,
                          atomic_bool *abort_flag, stream_abort_fn abort_cb, void *abort_ctx)
{
    hls_playlist_t pl;
    if (load_media_playlist_follow(hls_url, 0, &pl, abort_flag, abort_cb, abort_ctx) != 0)
        return -1;

    unsigned int start = (!pl.end_list && pl.seg_count > 3) ? (pl.seg_count - 3) : 0;
    unsigned int end = (pl.end_list && pl.seg_count > 2) ? 2 : pl.seg_count;

    uint8_t *init_raw = NULL;
    size_t init_len = 0, init_cap = 0;
    int got_segs = 0;
    int64_t next_seq = 0;
    bool is_mp3 = false;

    for (unsigned int i = start; i < end; ++i) {
        if ((abort_flag && atomic_load(abort_flag)) || (abort_cb && abort_cb(abort_ctx))) {
            hls_playlist_free(&pl);
            free(init_raw);
            return STREAM_ABORTED;
        }
        rss_fetch_result_t sres;
        int rc = rss_fetch_url_ex(pl.segments[i].url, NULL, NULL, APP_USER_AGENT,
                                  4U * 1024U * 1024U, 7L, &sres, abort_flag,
                                  abort_cb, abort_ctx);
        if (rc != RSS_OK || !sres.body || sres.body_len == 0) {
            rss_fetch_result_free(&sres);
            continue;
        }
        const char *fmt = hls_detect_segment_format((const uint8_t *)sres.body, sres.body_len);
        if (strcmp(fmt, "mp4") == 0) {
            rss_fetch_result_free(&sres);
            hls_playlist_free(&pl);
            free(init_raw);
            return -1;
        }
        if (strcmp(fmt, "ts") == 0) {
            ts_demux_feed(&r->demux, (const uint8_t *)sres.body, sres.body_len,
                          &init_raw, &init_len, &init_cap);
            if (strcmp(r->demux.audio_format, "mp3") == 0)
                is_mp3 = true;
        } else {
            if (strcmp(fmt, "mp3") == 0)
                is_mp3 = true;
            if (init_len + sres.body_len > init_cap) {
                size_t ncap = init_len + sres.body_len;
                uint8_t *nb = realloc(init_raw, ncap);
                if (nb) { init_raw = nb; init_cap = ncap; }
            }
            if (init_raw && init_len + sres.body_len <= init_cap) {
                memcpy(init_raw + init_len, sres.body, sres.body_len);
                init_len += sres.body_len;
            }
        }
        rss_fetch_result_free(&sres);
        got_segs++;
        next_seq = pl.segments[i].seq + 1;
    }

    if (got_segs == 0 || init_len == 0) {
        hls_playlist_free(&pl);
        free(init_raw);
        return -1;
    }

    r->is_hls = true;
    r->is_mp3 = is_mp3;
    util_copy_str(r->active_url, sizeof(r->active_url), pl.url);
    util_copy_str(r->content_type, sizeof(r->content_type), is_mp3 ? "audio/mpeg" : "audio/aac");

    uint8_t *aligned = NULL;
    size_t alen = 0, acap = 0;
    if (is_mp3) {
        mp3_asm_push(&r->asm_state, init_raw, init_len, &aligned, &alen, &acap);
        const uint8_t *sample = (alen > 0) ? aligned : init_raw;
        size_t slen = (alen > 0) ? alen : init_len;
        r->silent_mp3_len = mp3_build_silent_frame(sample, slen, r->silent_mp3, sizeof(r->silent_mp3));
    } else {
        adts_asm_push(&r->asm_state, init_raw, init_len, &aligned, &alen, &acap);
    }
    if (alen > 0)
        ring_push(r, aligned, alen);
    else
        ring_push(r, init_raw, init_len);

    free(aligned);
    free(init_raw);
    r->init_pl = pl;
    r->next_seq = next_seq;
    return STREAM_OK;
}

static int start_direct_mode(radio_relay_t *r, const char *url,
                             stream_abort_fn abort_cb, void *abort_ctx)
{
    stream_io_t *io = NULL;
    int rc = stream_io_open(&io, url, true, abort_cb, abort_ctx);
    if (rc != STREAM_OK)
        return rc;

    const uint8_t *pk = NULL;
    size_t avail = 0;
    rc = stream_io_peek(io, &pk, 16384, &avail);
    if (rc != STREAM_OK && avail == 0) {
        stream_io_close(io);
        return rc;
    }

    const char *ct = stream_io_content_type(io);
    /* Follow playlist body if direct radio returned .m3u8 / .pls */
    if (hls_body_is_playlist(pk, avail, ct)) {
        char next_url[1024];
        bool ok = hls_first_playlist_url((const char *)pk, avail, stream_io_final_url(io),
                                         next_url, sizeof(next_url));
        stream_io_close(io);
        if (ok) {
            if (util_url_looks_like_hls(next_url))
                return start_hls_mode(r, next_url, NULL, abort_cb, abort_ctx);
            return start_direct_mode(r, next_url, abort_cb, abort_ctx);
        }
        return STREAM_ERR_IO;
    }

    bool is_aac = util_str_contains_ci(ct, "aac") ||
                  (avail >= 2 && pk[0] == 0xFF && (pk[1] & 0xF6) == 0xF0);
    bool is_mp3 = util_str_contains_ci(ct, "mpeg") || util_str_contains_ci(ct, "mp3") ||
                  (!is_aac && avail >= 4 && (memcmp(pk, "ID3", 3) == 0 || mp3_find_frame_sync(pk, avail) > 0 || mp3_frame_details(pk, avail, NULL)));

    r->is_mp3 = is_mp3;
    util_copy_str(r->active_url, sizeof(r->active_url), stream_io_final_url(io));
    util_copy_str(r->content_type, sizeof(r->content_type), is_aac ? "audio/aac" : (is_mp3 ? "audio/mpeg" : (ct[0] ? ct : "audio/mpeg")));

    if (is_mp3) {
        r->silent_mp3_len = mp3_build_silent_frame(pk, avail, r->silent_mp3, sizeof(r->silent_mp3));
    }

    r->initial_direct = io;
    return STREAM_OK;
}

int radio_relay_start(const char *raw_url,
                      stream_abort_fn abort_cb, void *abort_ctx,
                      radio_relay_t **out)
{
    if (!raw_url || !raw_url[0] || !out)
        return STREAM_ERR_IO;
    *out = NULL;

    radio_relay_t *r = calloc(1, sizeof(*r));
    if (!r)
        return STREAM_ERR_IO;
    pthread_mutex_init(&r->mu, NULL);
    pthread_cond_init(&r->cv, NULL);
    atomic_init(&r->stop_flag, false);
    ts_demux_init(&r->demux);
    frame_asm_init(&r->asm_state);
    util_copy_str(r->raw_url, sizeof(r->raw_url), raw_url);

    int rc = -1;
    char qt_hls[1024];
    if (hls_qingting_url(raw_url, qt_hls, sizeof(qt_hls))) {
        rc = start_hls_mode(r, qt_hls, NULL, abort_cb, abort_ctx);
    }
    if (rc != STREAM_OK && util_url_looks_like_hls(raw_url)) {
        rc = start_hls_mode(r, raw_url, NULL, abort_cb, abort_ctx);
    }
    if (rc != STREAM_OK) {
        rc = start_direct_mode(r, raw_url, abort_cb, abort_ctx);
    }
    if (rc != STREAM_OK) {
        radio_relay_destroy(r);
        return rc;
    }

    r->reader_abort_cb = abort_cb;
    r->reader_abort_ctx = abort_ctx;

    void *(*fn)(void *) = r->is_hls ? hls_pump_main : direct_pump_main;
    if (pthread_create(&r->pump_thread, NULL, fn, r) != 0) {
        radio_relay_destroy(r);
        return STREAM_ERR_IO;
    }
    r->pump_running = true;
    *out = r;
    return STREAM_OK;
}

static int relay_custom_read(void *ctx, uint8_t *buf, size_t len, size_t *got)
{
    radio_relay_t *r = ctx;
    *got = 0;

    pthread_mutex_lock(&r->mu);
    for (;;) {
        if (r->reader_abort_cb && r->reader_abort_cb(r->reader_abort_ctx)) {
            pthread_mutex_unlock(&r->mu);
            return STREAM_ABORTED;
        }
        uint64_t avail = r->write_pos - r->read_pos;
        if (avail > 0) {
            size_t n = (avail < (uint64_t)len) ? (size_t)avail : len;
            size_t roff = (size_t)(r->read_pos % RELAY_RING_CAP);
            size_t first = RELAY_RING_CAP - roff;
            if (first > n)
                first = n;
            memcpy(buf, r->ring + roff, first);
            if (n > first)
                memcpy(buf + first, r->ring, n - first);
            r->read_pos += n;
            *got = n;
            pthread_mutex_unlock(&r->mu);
            return STREAM_OK;
        }
        if (r->closed) {
            int err = r->fatal_err;
            pthread_mutex_unlock(&r->mu);
            return err < 0 ? err : STREAM_EOF;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&r->cv, &r->mu, &ts);
    }
}

static void relay_custom_close(void *ctx)
{
    radio_relay_destroy((radio_relay_t *)ctx);
}

int radio_relay_open_stream(radio_relay_t *relay,
                            stream_abort_fn abort_cb, void *abort_ctx,
                            stream_io_t **out_io)
{
    if (!relay || !out_io)
        return STREAM_ERR_IO;
    relay->reader_abort_cb = abort_cb;
    relay->reader_abort_ctx = abort_ctx;
    int rc = stream_io_open_custom(out_io, relay_custom_read, relay_custom_close,
                                   relay, relay->content_type, true, abort_cb, abort_ctx);
    if (rc != STREAM_OK)
        radio_relay_destroy(relay);
    return rc;
}

const char *radio_relay_hint_filename(const radio_relay_t *relay)
{
    if (!relay)
        return "relay.mp3";
    return relay->is_mp3 ? "relay.mp3" : "relay.aac";
}

const char *radio_relay_content_type(const radio_relay_t *relay)
{
    return relay ? relay->content_type : "audio/mpeg";
}

void radio_relay_destroy(radio_relay_t *r)
{
    if (!r)
        return;
    atomic_store(&r->stop_flag, true);
    pthread_mutex_lock(&r->mu);
    r->closed = true;
    pthread_cond_broadcast(&r->cv);
    pthread_mutex_unlock(&r->mu);

    if (r->pump_running) {
        pthread_join(r->pump_thread, NULL);
        r->pump_running = false;
    }
    if (r->initial_direct) {
        stream_io_close(r->initial_direct);
        r->initial_direct = NULL;
    }
    hls_playlist_free(&r->init_pl);
    ts_demux_free(&r->demux);
    frame_asm_free(&r->asm_state);
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
    free(r);
}
