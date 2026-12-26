#include "backend.h"

#include "app.h"
#include "downloader.h"
#include "player.h"
#include "rss_sync.h"
#include "store.h"
#include "util.h"
#include "version.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool g_backend_started;
static pthread_mutex_t g_pending_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool g_pending_dirty;
static bool g_pending_feeds_reload;
static bool g_pending_radios_reload;
static bool g_pending_dl_check;

/* Main-thread (LVGL) owned snapshots — zero static BSS! */
static pod_feed_list_t g_feeds;
static radio_cat_list_t g_radios;
static offline_list_t g_offline;
static dl_status_t g_dl_status = {.state = "idle", .offline_count = -1};

static unsigned int g_data_ver = 1;
static unsigned int g_ep_ver = 1;
static unsigned int g_radio_ver = 1;
static unsigned int g_dl_ver = 1;
static unsigned int g_dlst_ver = 1;
static atomic_int g_auto_sleep_sec = 60;
static pthread_mutex_t g_bt_codec_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_bt_codec[16] = "sbc";

void backend_free_feed_list(pod_feed_list_t *list)
{
    if (!list)
        return;
    for (unsigned int i = 0; i < list->count; ++i)
        free(list->feeds[i].eps);
    free(list->feeds);
    list->feeds = NULL;
    list->count = 0;
}

void backend_free_radio_cat_list(radio_cat_list_t *list)
{
    if (!list)
        return;
    for (unsigned int i = 0; i < list->count; ++i)
        free(list->cats[i].stations);
    free(list->cats);
    list->cats = NULL;
    list->count = 0;
}

void backend_free_offline_list(offline_list_t *list)
{
    if (!list)
        return;
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

static void mark_downloaded_flags(pod_feed_list_t *feeds, const offline_list_t *offline)
{
    if (!feeds || !feeds->feeds)
        return;
    for (unsigned int i = 0; i < feeds->count; ++i) {
        pod_feed_t *f = &feeds->feeds[i];
        char sfeed[96];
        util_sanitize_filename(f->title, sfeed, sizeof(sfeed));
        for (unsigned int j = 0; j < f->ep_count; ++j) {
            pod_ep_t *ep = &f->eps[j];
            bool dl = false;
            if (offline && offline->count > 0) {
                char stitle[160];
                util_sanitize_filename(ep->title, stitle, sizeof(stitle));
                for (unsigned int k = 0; k < offline->count; ++k) {
                    if (strcasecmp(offline->items[k].title, stitle) == 0 &&
                        strcasecmp(offline->items[k].feed, sfeed) == 0) {
                        dl = true;
                        break;
                    }
                }
            }
            ep->downloaded = dl;
        }
    }
}

static void on_catalog_updated(bool feeds_changed, bool radios_changed)
{
    pthread_mutex_lock(&g_pending_lock);
    if (feeds_changed)
        g_pending_feeds_reload = true;
    if (radios_changed)
        g_pending_radios_reload = true;
    if (feeds_changed || radios_changed)
        atomic_store(&g_pending_dirty, true);
    pthread_mutex_unlock(&g_pending_lock);
}

static void on_downloader_updated(bool offline_changed, bool status_changed)
{
    (void)offline_changed;
    (void)status_changed;
    pthread_mutex_lock(&g_pending_lock);
    g_pending_dl_check = true;
    atomic_store(&g_pending_dirty, true);
    pthread_mutex_unlock(&g_pending_lock);
}

int backend_start(void)
{
    if (g_backend_started)
        return 0;

    if (store_init(app.data_dir) != 0) {
        app_logf("backend", "store_init failed; running with empty catalog");
    } else {
        store_load_feeds_snapshot(&g_feeds);
        store_load_radios_snapshot(&g_radios);
        atomic_store(&g_auto_sleep_sec, store_get_auto_sleep_sec());
        char codec[16];
        store_get_bt_codec(codec, sizeof(codec));
        pthread_mutex_lock(&g_bt_codec_lock);
        util_copy_str(g_bt_codec, sizeof(g_bt_codec), codec);
        pthread_mutex_unlock(&g_bt_codec_lock);
        ++g_ep_ver;
        ++g_radio_ver;
        ++g_data_ver;
    }

    (void)downloader_start(app.data_dir, on_downloader_updated);
    (void)rss_sync_start(on_catalog_updated);
    g_backend_started = true;
    app_logf("backend", "In-process backend v%s started (feeds=%u radio_cats=%u)",
             APP_VERSION, g_feeds.count, g_radios.count);
    return 0;
}

void backend_stop(void)
{
    if (!g_backend_started)
        return;
    rss_sync_stop();
    downloader_stop();
    store_close();
    backend_free_feed_list(&g_feeds);
    backend_free_radio_cat_list(&g_radios);
    backend_free_offline_list(&g_offline);
    atomic_store(&g_pending_dirty, false);
    g_backend_started = false;
    app_logf("backend", "In-process backend stopped cleanly");
}

bool backend_is_alive(void)
{
    return g_backend_started;
}

void backend_poll_files(void)
{
    /* Lock-free fast path: returns immediately when nothing changed */
    if (!atomic_load(&g_pending_dirty))
        return;

    bool reload_feeds = false;
    bool reload_radios = false;
    bool check_dl = false;

    pthread_mutex_lock(&g_pending_lock);
    reload_feeds = g_pending_feeds_reload;
    reload_radios = g_pending_radios_reload;
    check_dl = g_pending_dl_check;
    g_pending_feeds_reload = false;
    g_pending_radios_reload = false;
    g_pending_dl_check = false;
    atomic_store(&g_pending_dirty, false);
    pthread_mutex_unlock(&g_pending_lock);

    bool changed = false;
    bool offline_updated = false;

    if (check_dl) {
        offline_list_t next_off = {0};
        dl_status_t next_st;
        bool has_off = false, has_st = false;
        downloader_take_snapshots(&next_off, &has_off, &next_st, &has_st);
        if (has_off) {
            backend_free_offline_list(&g_offline);
            g_offline = next_off;
            ++g_dl_ver;
            offline_updated = true;
            changed = true;
        }
        if (has_st) {
            g_dl_status = next_st;
            ++g_dlst_ver;
            changed = true;
        }
    }

    if (reload_feeds) {
        pod_feed_list_t next_feeds = {0};
        if (store_load_feeds_snapshot(&next_feeds)) {
            mark_downloaded_flags(&next_feeds, &g_offline);
            backend_free_feed_list(&g_feeds);
            g_feeds = next_feeds;
            ++g_ep_ver;
            changed = true;
        }
    } else if (offline_updated) {
        mark_downloaded_flags(&g_feeds, &g_offline);
        ++g_ep_ver;
    }

    if (reload_radios) {
        radio_cat_list_t next_radios = {0};
        if (store_load_radios_snapshot(&next_radios)) {
            backend_free_radio_cat_list(&g_radios);
            g_radios = next_radios;
            ++g_radio_ver;
            changed = true;
        }
    }

    if (changed)
        ++g_data_ver;
}

unsigned int backend_data_version(void) { return g_data_ver; }
unsigned int backend_episodes_version(void) { return g_ep_ver; }
unsigned int backend_radios_version(void) { return g_radio_ver; }
unsigned int backend_downloads_version(void) { return g_dl_ver; }
unsigned int backend_dl_status_version(void) { return g_dlst_ver; }

unsigned int backend_feed_count(void) { return g_feeds.count; }
const pod_feed_t *backend_get_feed(unsigned int index)
{
    return (index < g_feeds.count && g_feeds.feeds) ? &g_feeds.feeds[index] : NULL;
}

unsigned int backend_radio_cat_count(void) { return g_radios.count; }
const radio_cat_t *backend_get_radio_cat(unsigned int index)
{
    return (index < g_radios.count && g_radios.cats) ? &g_radios.cats[index] : NULL;
}

unsigned int backend_download_count(void) { return g_offline.count; }
const offline_item_t *backend_get_download(unsigned int index)
{
    return (index < g_offline.count && g_offline.items) ? &g_offline.items[index] : NULL;
}

const dl_status_t *backend_get_dl_status(void) { return &g_dl_status; }

void backend_request_play(const char *type, const char *title, const char *url, const char *subtitle)
{
    if (!url || !url[0])
        return;
    const char *mtype = (type && type[0]) ? type : "radio";
    bool is_pod = (strcmp(mtype, "podcast") == 0);

    char play_target[1024];
    char orig_url[1024];
    util_copy_str(orig_url, sizeof(orig_url), url);

    if (is_pod && url[0] != '/') {
        char local_path[PATH_MAX];
        if (downloader_find_local_file(subtitle, title, url, local_path, sizeof(local_path))) {
            app_logf("backend", "Playing offline cache: %s -> %s", title ? title : "", local_path);
            util_copy_str(play_target, sizeof(play_target), local_path);
        } else {
            char unwrapped[1024];
            if (util_url_unwrap_redirect(url, unwrapped, sizeof(unwrapped))) {
                app_logf("backend", "Unwrapped redirect URL: %s", unwrapped);
                util_copy_str(play_target, sizeof(play_target), unwrapped);
            } else {
                util_copy_str(play_target, sizeof(play_target), url);
            }
        }
    } else {
        util_copy_str(play_target, sizeof(play_target), url);
    }

    int dur_sec = 0;
    int resume_sec = 0;
    if (is_pod) {
        dur_sec = store_find_episode_duration(orig_url, title);
        int bp_pos = 0, bp_dur = 0;
        if (store_get_breakpoint(orig_url, title, subtitle, &bp_pos, &bp_dur)) {
            resume_sec = bp_pos;
            if (dur_sec <= 0 && bp_dur > 0)
                dur_sec = bp_dur;
            app_logf("backend", "Resume breakpoint: %s -> %ds / %ds", title ? title : "", resume_sec, dur_sec);
        }
    }

    player_play(play_target, orig_url, mtype, title, subtitle, resume_sec, dur_sec);
}

void backend_request_download(const char *feed, const char *title, const char *url)
{
    downloader_enqueue(feed, title, url);
}

void backend_request_download_batch(const char *feed, const pod_ep_t *eps, const bool *selected, unsigned int count)
{
    downloader_enqueue_batch(feed, eps, selected, count);
}

void backend_request_pause_download(const char *feed, const char *title)
{
    downloader_pause(feed, title);
}

void backend_request_pause_all_downloads(void)
{
    downloader_pause_all();
}

void backend_request_resume_download(const char *feed, const char *title)
{
    downloader_resume(feed, title);
}

void backend_request_delete_task(const char *feed, const char *title)
{
    downloader_delete_task(feed, title);
}

void backend_request_delete_download(const char *feed, const char *title, const char *url, const char *local_path)
{
    downloader_delete_offline(feed, title, url, local_path);
}

void backend_request_refresh(void)
{
    rss_sync_request_refresh();
}

int backend_get_play_dl_limit_kbps(void)
{
    return downloader_get_limit_kbps();
}

void backend_request_set_play_dl_limit_kbps(int kbps)
{
    downloader_set_limit_kbps(kbps);
}

int backend_get_auto_sleep_sec(void)
{
    return atomic_load(&g_auto_sleep_sec);
}

void backend_request_set_auto_sleep_sec(int sec)
{
    int norm = (sec <= 0) ? 0 : ((sec == 30) ? 30 : 60);
    atomic_store(&g_auto_sleep_sec, norm);
    (void)store_set_auto_sleep_sec(norm);
}

void backend_get_bt_codec(char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    pthread_mutex_lock(&g_bt_codec_lock);
    util_copy_str(out, out_sz, g_bt_codec[0] ? g_bt_codec : "sbc");
    pthread_mutex_unlock(&g_bt_codec_lock);
}

void backend_request_set_bt_codec(const char *codec)
{
    const char *norm = (codec && strcasecmp(codec, "aac") == 0) ? "aac" : "sbc";
    pthread_mutex_lock(&g_bt_codec_lock);
    util_copy_str(g_bt_codec, sizeof(g_bt_codec), norm);
    pthread_mutex_unlock(&g_bt_codec_lock);
    (void)store_set_bt_codec(norm);
}
