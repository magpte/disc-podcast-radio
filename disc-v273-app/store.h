#ifndef DISC_PR_STORE_H
#define DISC_PR_STORE_H

#include "backend.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char id[64];
    char title[64];
    char url[512];
    char etag[128];
    char last_modified[128];
    int64_t refreshed_at;
} store_podcast_meta_t;

typedef struct {
    char category[48];
    char name[96];
    char url[512];
} store_station_t;

int store_init(const char *data_dir);
void store_close(void);
bool store_is_ready(void);

/* Key-value config helpers */
bool store_kv_get(const char *key, char *out, size_t out_sz);
bool store_kv_set(const char *key, const char *val);
int store_get_dl_limit_kbps(void);
bool store_set_dl_limit_kbps(int kbps);
int store_get_auto_sleep_sec(void);
bool store_set_auto_sleep_sec(int sec);
void store_get_bt_codec(char *out, size_t out_sz);
bool store_set_bt_codec(const char *codec);
int store_get_dsee_mode(void);
bool store_set_dsee_mode(int mode);
bool store_get_dsee_upsample(void);
bool store_set_dsee_upsample(bool enable);

/* Podcasts & episodes */
bool store_load_feeds_snapshot(pod_feed_list_t *out);
bool store_list_podcast_meta(store_podcast_meta_t **out_arr, unsigned int *out_count);
bool store_replace_podcasts_preserve_cache(const store_podcast_meta_t *items, unsigned int count);
bool store_has_podcast_url(const char *feed_url);
bool store_add_podcast(const char *id, const char *title, const char *feed_url,
                       const pod_ep_t *initial_eps, unsigned int initial_ep_count);
bool store_remove_podcast(const char *feed_url);
bool store_reorder_podcast(unsigned int from_idx, unsigned int to_idx);
bool store_save_feed_episodes(const char *feed_url, const char *feed_title,
                              const char *etag, const char *last_modified,
                              int64_t refreshed_at,
                              const pod_ep_t *eps, unsigned int ep_count);
bool store_update_feed_validated(const char *feed_url, const char *etag,
                                 const char *last_modified, int64_t refreshed_at);
int store_find_episode_duration(const char *audio_url, const char *title);

/* Radio stations */
bool store_load_radios_snapshot(radio_cat_list_t *out);
bool store_list_stations(store_station_t **out_arr, unsigned int *out_count);
bool store_replace_stations(const store_station_t *items, unsigned int count);
bool store_toggle_station_favorite(const char *category, const char *url, bool *is_fav_out);

/* Breakpoints */
bool store_get_breakpoint(const char *url, const char *title, const char *subtitle,
                          int *pos_out, int *dur_out);
bool store_save_breakpoint(const char *url, const char *title, const char *subtitle,
                           int pos_sec, int dur_sec);
bool store_clear_breakpoint(const char *url, const char *title, const char *subtitle);

/* Podcast playlist */
bool store_load_playlist_snapshot(playlist_list_t *out);
bool store_playlist_toggle(const char *feed_title, const char *title,
                           const char *audio_url, int duration_sec,
                           bool *in_playlist_out);
bool store_playlist_remove(const char *feed_title, const char *title, const char *audio_url);
bool store_playlist_clear(void);

/* Default built-in seeds (shared with rss_sync / TF card templates) */
unsigned int store_default_podcast_count(void);
const store_podcast_meta_t *store_default_podcasts(void);
unsigned int store_default_station_count(void);
const store_station_t *store_default_stations(void);

#endif /* DISC_PR_STORE_H */
