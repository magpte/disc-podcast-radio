#include "backend.h"

#include "app.h"
#include "downloader.h"
#include "dsee_stage.h"
#include "player.h"
#include "pod_discover.h"
#include "rss_sync.h"
#include "store.h"
#include "util.h"
#include "version.h"
#include "wireless.h"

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
static playlist_list_t g_playlist;
static dl_status_t g_dl_status = {.state = "idle", .offline_count = -1};

static unsigned int g_data_ver = 1;
static unsigned int g_ep_ver = 1;
static unsigned int g_radio_ver = 1;
static unsigned int g_dl_ver = 1;
static unsigned int g_dlst_ver = 1;
static unsigned int g_playlist_ver = 1;
static bool g_pl_loop_active;
static unsigned int g_pl_loop_idx;
static unsigned int g_pl_last_handled_gen;
static char g_pl_cur_url[512];
static char g_pl_cur_title[160];
static char g_pl_cur_feed[64];
static atomic_int g_auto_sleep_sec = 60;
static atomic_int g_dsee_mode = 0;
static atomic_bool g_dsee_upsample = false;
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

void backend_free_playlist_list(playlist_list_t *list)
{
    if (!list)
        return;
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

static bool playlist_item_matches(const playlist_item_t *it, const char *feed,
                                  const char *title, const char *url)
{
    if (!it)
        return false;
    if (url && url[0] && strcmp(it->url, url) == 0)
        return true;
    if (feed && feed[0] && title && title[0] &&
        strcasecmp(it->feed, feed) == 0 && strcasecmp(it->title, title) == 0)
        return true;
    return false;
}

static void mark_playlist_flags(pod_feed_list_t *feeds, const playlist_list_t *pl)
{
    if (!feeds || !feeds->feeds)
        return;
    for (unsigned int i = 0; i < feeds->count; ++i) {
        pod_feed_t *f = &feeds->feeds[i];
        for (unsigned int j = 0; j < f->ep_count; ++j) {
            pod_ep_t *ep = &f->eps[j];
            bool found = false;
            if (pl && pl->items && pl->count > 0) {
                for (unsigned int k = 0; k < pl->count; ++k) {
                    if (playlist_item_matches(&pl->items[k], f->title, ep->title, ep->url)) {
                        found = true;
                        break;
                    }
                }
            }
            ep->in_playlist = found;
        }
    }
}

static void mark_playlist_downloaded_flags(playlist_list_t *pl, const offline_list_t *offline)
{
    if (!pl || !pl->items)
        return;
    for (unsigned int i = 0; i < pl->count; ++i) {
        playlist_item_t *it = &pl->items[i];
        bool dl = false;
        if (offline && offline->count > 0) {
            char sfeed[96];
            char stitle[160];
            util_sanitize_filename(it->feed, sfeed, sizeof(sfeed));
            util_sanitize_filename(it->title, stitle, sizeof(stitle));
            for (unsigned int k = 0; k < offline->count; ++k) {
                if (strcasecmp(offline->items[k].title, stitle) == 0 &&
                    strcasecmp(offline->items[k].feed, sfeed) == 0) {
                    dl = true;
                    break;
                }
            }
        }
        it->downloaded = dl;
    }
}

static void sync_playlist_loop_index(void)
{
    if (g_playlist.count == 0) {
        g_pl_loop_active = false;
        g_pl_loop_idx = 0;
        g_pl_cur_url[0] = '\0';
        g_pl_cur_title[0] = '\0';
        g_pl_cur_feed[0] = '\0';
        return;
    }
    if (!g_pl_loop_active)
        return;
    for (unsigned int i = 0; i < g_playlist.count; ++i) {
        if (playlist_item_matches(&g_playlist.items[i], g_pl_cur_feed, g_pl_cur_title, g_pl_cur_url)) {
            g_pl_loop_idx = i;
            return;
        }
    }
    if (g_pl_loop_idx >= g_playlist.count)
        g_pl_loop_idx = g_playlist.count - 1U;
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
        store_load_playlist_snapshot(&g_playlist);
        mark_playlist_flags(&g_feeds, &g_playlist);
        atomic_store(&g_auto_sleep_sec, store_get_auto_sleep_sec());
        char codec[16];
        store_get_bt_codec(codec, sizeof(codec));
        pthread_mutex_lock(&g_bt_codec_lock);
        util_copy_str(g_bt_codec, sizeof(g_bt_codec), codec);
        pthread_mutex_unlock(&g_bt_codec_lock);
        ++g_ep_ver;
        ++g_radio_ver;
        ++g_playlist_ver;
        ++g_data_ver;
    }

    (void)downloader_start(app.data_dir, on_downloader_updated);
    (void)rss_sync_start(on_catalog_updated);
    (void)pod_discover_start();
    g_backend_started = true;
    backend_apply_route_dsee(app_volume_is_bluetooth());
    app_logf("backend", "In-process backend v%s started (feeds=%u radio_cats=%u)",
             APP_VERSION, g_feeds.count, g_radios.count);
    return 0;
}

void backend_stop(void)
{
    if (!g_backend_started)
        return;
    pod_discover_stop();
    rss_sync_stop();
    downloader_stop();
    store_close();
    backend_free_feed_list(&g_feeds);
    backend_free_radio_cat_list(&g_radios);
    backend_free_offline_list(&g_offline);
    backend_free_playlist_list(&g_playlist);
    g_pl_loop_active = false;
    g_pl_loop_idx = 0;
    g_pl_cur_url[0] = '\0';
    g_pl_cur_title[0] = '\0';
    g_pl_cur_feed[0] = '\0';
    atomic_store(&g_pending_dirty, false);
    g_backend_started = false;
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
            mark_playlist_flags(&next_feeds, &g_playlist);
            backend_free_feed_list(&g_feeds);
            g_feeds = next_feeds;
            ++g_ep_ver;
            changed = true;
        }
    } else if (offline_updated) {
        mark_downloaded_flags(&g_feeds, &g_offline);
        ++g_ep_ver;
    }

    if (offline_updated) {
        mark_playlist_downloaded_flags(&g_playlist, &g_offline);
        ++g_playlist_ver;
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
unsigned int backend_playlist_version(void) { return g_playlist_ver; }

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

unsigned int backend_playlist_count(void) { return g_playlist.count; }
const playlist_item_t *backend_get_playlist_item(unsigned int index)
{
    return (index < g_playlist.count && g_playlist.items) ? &g_playlist.items[index] : NULL;
}

static void reload_playlist_snapshot(void)
{
    playlist_list_t next_pl = {0};
    if (store_load_playlist_snapshot(&next_pl)) {
        mark_playlist_downloaded_flags(&next_pl, &g_offline);
        backend_free_playlist_list(&g_playlist);
        g_playlist = next_pl;
        mark_playlist_flags(&g_feeds, &g_playlist);
        sync_playlist_loop_index();
        ++g_playlist_ver;
        ++g_ep_ver;
        ++g_data_ver;
    }
}

bool backend_request_toggle_playlist(const char *feed, const char *title, const char *url, int duration_sec)
{
    bool in_pl = false;
    if (!store_playlist_toggle(feed, title, url, duration_sec, &in_pl))
        return in_pl;
    reload_playlist_snapshot();
    return in_pl;
}

bool backend_request_remove_playlist_item(const char *feed, const char *title, const char *url)
{
    if (!store_playlist_remove(feed, title, url))
        return false;
    reload_playlist_snapshot();
    return true;
}

bool backend_request_clear_playlist(void)
{
    if (!store_playlist_clear())
        return false;
    backend_free_playlist_list(&g_playlist);
    backend_stop_playlist_loop();
    mark_playlist_flags(&g_feeds, &g_playlist);
    ++g_playlist_ver;
    ++g_ep_ver;
    ++g_data_ver;
    return true;
}

void backend_stop_playlist_loop(void)
{
    g_pl_loop_active = false;
    g_pl_loop_idx = 0;
    g_pl_cur_url[0] = '\0';
    g_pl_cur_title[0] = '\0';
    g_pl_cur_feed[0] = '\0';
}

bool backend_is_playlist_loop_active(void)
{
    return g_pl_loop_active;
}

unsigned int backend_playlist_current_index(void)
{
    return g_pl_loop_idx;
}

static void request_play_internal(const char *type, const char *title, const char *url,
                                  const char *subtitle, bool keep_playlist_loop)
{
    if (!url || !url[0])
        return;
    if (!keep_playlist_loop)
        backend_stop_playlist_loop();
    const char *mtype = (type && type[0]) ? type : "radio";
    bool is_pod = (strcmp(mtype, "podcast") == 0);

    char play_target[1024];
    char orig_url[1024];
    util_copy_str(orig_url, sizeof(orig_url), url);

    if (is_pod && url[0] != '/') {
        char local_path[PATH_MAX];
        if (downloader_find_local_file(subtitle, title, url, local_path, sizeof(local_path))) {
            util_copy_str(play_target, sizeof(play_target), local_path);
        } else {
            char unwrapped[1024];
            if (util_url_unwrap_redirect(url, unwrapped, sizeof(unwrapped))) {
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
        }
    }

    if (play_target[0] != '/')
        wireless_set_wifi_powersave(false);

    player_play(play_target, orig_url, mtype, title, subtitle, resume_sec, dur_sec);
}

void backend_request_play(const char *type, const char *title, const char *url, const char *subtitle)
{
    request_play_internal(type, title, url, subtitle, false);
}

void backend_play_from_playlist(unsigned int index)
{
    if (index >= g_playlist.count || !g_playlist.items)
        return;
    const playlist_item_t *it = &g_playlist.items[index];
    char feed[64];
    char title[160];
    char url[512];
    util_copy_str(feed, sizeof(feed), it->feed);
    util_copy_str(title, sizeof(title), it->title);
    util_copy_str(url, sizeof(url), it->url);

    g_pl_loop_active = true;
    g_pl_loop_idx = index;
    util_copy_str(g_pl_cur_feed, sizeof(g_pl_cur_feed), feed);
    util_copy_str(g_pl_cur_title, sizeof(g_pl_cur_title), title);
    util_copy_str(g_pl_cur_url, sizeof(g_pl_cur_url), url);

    player_set_connecting_hint("podcast", title, feed);
    request_play_internal("podcast", title, url, feed, true);
}

void backend_tick_playlist(void)
{
    if (!g_pl_loop_active)
        return;
    player_snapshot_t snap;
    player_get_snapshot(&snap);
    if (snap.state != PLAYER_FINISHED || snap.gen == 0 || snap.gen == g_pl_last_handled_gen)
        return;
    g_pl_last_handled_gen = snap.gen;

    if (g_playlist.count == 0 || !g_playlist.items) {
        backend_stop_playlist_loop();
        return;
    }
    unsigned int cur_idx = (g_pl_loop_idx < g_playlist.count) ? g_pl_loop_idx : 0U;
    for (unsigned int i = 0; i < g_playlist.count; ++i) {
        if (playlist_item_matches(&g_playlist.items[i], g_pl_cur_feed, g_pl_cur_title, g_pl_cur_url)) {
            cur_idx = i;
            break;
        }
    }
    unsigned int next_idx = (cur_idx + 1U) % g_playlist.count;
    backend_play_from_playlist(next_idx);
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

bool backend_has_podcast(const char *feed_url, const char *title)
{
    for (unsigned int i = 0; i < g_feeds.count; ++i) {
        const pod_feed_t *f = &g_feeds.feeds[i];
        if (feed_url && feed_url[0]) {
            if (strcmp(f->url, feed_url) == 0)
                return true;
        } else if (title && title[0]) {
            if (strcasecmp(f->title, title) == 0)
                return true;
        }
    }
    return false;
}

bool backend_request_subscribe_podcast(const char *id, const char *title,
                                       const char *feed_url,
                                       const pod_ep_t *initial_eps,
                                       unsigned int initial_ep_count)
{
    if (!feed_url || !feed_url[0])
        return false;
    if (!store_add_podcast(id, title, feed_url, initial_eps, initial_ep_count))
        return false;

    pod_feed_list_t next_feeds = {0};
    if (store_load_feeds_snapshot(&next_feeds)) {
        mark_downloaded_flags(&next_feeds, &g_offline);
        mark_playlist_flags(&next_feeds, &g_playlist);
        backend_free_feed_list(&g_feeds);
        g_feeds = next_feeds;
        ++g_ep_ver;
        ++g_data_ver;
    }
    rss_sync_request_export_podcasts_tf();
    if (initial_ep_count == 0)
        rss_sync_request_refresh();
    app_logf("backend", "Subscribed podcast: <%s> %s (eps=%u)",
             title ? title : "", feed_url, initial_ep_count);
    return true;
}

bool backend_request_unsubscribe_podcast(const char *feed_url)
{
    if (!feed_url || !feed_url[0])
        return false;
    if (!store_remove_podcast(feed_url))
        return false;

    pod_feed_list_t next_feeds = {0};
    if (store_load_feeds_snapshot(&next_feeds)) {
        mark_downloaded_flags(&next_feeds, &g_offline);
        mark_playlist_flags(&next_feeds, &g_playlist);
        backend_free_feed_list(&g_feeds);
        g_feeds = next_feeds;
        ++g_ep_ver;
        ++g_data_ver;
    }
    rss_sync_request_export_podcasts_tf();
    app_logf("backend", "Unsubscribed podcast: %s", feed_url);
    return true;
}

bool backend_request_reorder_podcast(unsigned int from_idx, unsigned int to_idx)
{
    if (from_idx >= g_feeds.count || to_idx >= g_feeds.count)
        return false;
    if (from_idx == to_idx)
        return true;
    if (!store_reorder_podcast(from_idx, to_idx))
        return false;

    pod_feed_list_t next_feeds = {0};
    if (store_load_feeds_snapshot(&next_feeds)) {
        mark_downloaded_flags(&next_feeds, &g_offline);
        mark_playlist_flags(&next_feeds, &g_playlist);
        backend_free_feed_list(&g_feeds);
        g_feeds = next_feeds;
        ++g_ep_ver;
        ++g_data_ver;
    }
    rss_sync_request_export_podcasts_tf();
    app_logf("backend", "Reordered podcast: %u -> %u", from_idx, to_idx);
    return true;
}

bool backend_request_toggle_radio_favorite(const char *category, const char *url)
{
    if (!url || !url[0])
        return false;
    char cat_copy[48];
    char url_copy[512];
    util_copy_str(cat_copy, sizeof(cat_copy), (category && category[0]) ? category : "网络电台");
    util_copy_str(url_copy, sizeof(url_copy), url);

    bool is_fav = false;
    if (!store_toggle_station_favorite(cat_copy, url_copy, &is_fav))
        return false;

    radio_cat_list_t next_radios = {0};
    if (store_load_radios_snapshot(&next_radios)) {
        backend_free_radio_cat_list(&g_radios);
        g_radios = next_radios;
        ++g_radio_ver;
        ++g_data_ver;
    }
    return is_fav;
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

int backend_get_dsee_mode(void)
{
    return atomic_load(&g_dsee_mode);
}

void backend_request_set_dsee_mode(int mode)
{
    int norm = dsee_stage_clamp_profile(mode);
    atomic_store(&g_dsee_mode, norm);
    player_set_dsee_mode(norm);
    (void)store_set_dsee_mode(norm);
}

bool backend_get_dsee_upsample(void)
{
    return atomic_load(&g_dsee_upsample);
}

void backend_request_set_dsee_upsample(bool enable)
{
    atomic_store(&g_dsee_upsample, enable);
    player_set_dsee_upsample(enable);
    (void)store_set_dsee_upsample(enable);
}

void backend_apply_route_dsee(bool bt_active)
{
    int mode = DSEE_PROFILE_STANDARD;
    bool upsample = !bt_active;
    atomic_store(&g_dsee_mode, mode);
    atomic_store(&g_dsee_upsample, upsample);
    player_set_dsee_mode(mode);
    player_set_dsee_upsample(upsample);
    if (g_backend_started && !app_exiting()) {
        (void)store_set_dsee_mode(mode);
        (void)store_set_dsee_upsample(upsample);
    }
    app_logf("backend", "Auto DSEE route=%s -> prof=%s up=%d",
             bt_active ? "bt" : "wired",
             dsee_stage_profile_name((dsee_profile_t)mode),
             upsample ? 1 : 0);
}
