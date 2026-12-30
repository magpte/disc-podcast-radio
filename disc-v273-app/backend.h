#ifndef DISC_PR_BACKEND_H
#define DISC_PR_BACKEND_H

#include <stdbool.h>
#include <stddef.h>

#define MAX_POD_FEEDS      64
#define MAX_POD_EPS        200
#define MAX_PLAYLIST_ITEMS 200
#define MAX_RADIO_CATS     32
#define MAX_RADIO_STATIONS 512
#define MAX_RADIO_TOTAL    2048
#define MAX_DOWNLOADS      64
#define MAX_DL_TASKS       20

typedef struct {
    char title[160];
    char url[512];
    int duration_sec;
    bool downloaded;
    bool in_playlist;
} pod_ep_t;

typedef struct {
    char id[64];
    char title[64];
    char url[512];
    char etag[128];
    char last_modified[128];
    long long refreshed_at;
    pod_ep_t *eps;
    unsigned int ep_count;
} pod_feed_t;

typedef struct {
    pod_feed_t *feeds;
    unsigned int count;
} pod_feed_list_t;

typedef struct {
    char name[96];
    char url[512];
    bool favorite;
} radio_station_t;

typedef struct {
    char name[48];
    radio_station_t *stations;
    unsigned int station_count;
} radio_cat_t;

typedef struct {
    radio_cat_t *cats;
    unsigned int count;
} radio_cat_list_t;

typedef struct {
    char title[128];
    char feed[64];
    char url[512];
    char path[256];
    char size[24];
} offline_item_t;

typedef struct {
    offline_item_t *items;
    unsigned int count;
} offline_list_t;

typedef struct {
    char title[160];
    char feed[64];
    char url[512];
    int duration_sec;
    bool downloaded;
} playlist_item_t;

typedef struct {
    playlist_item_t *items;
    unsigned int count;
} playlist_list_t;

typedef struct {
    char status[20];
    int pct;
    char feed[64];
    char title[160];
    char detail[64];
} dl_task_t;

typedef struct {
    char state[20];
    int active;
    int done;
    int failed;
    int pct;
    int offline_count;
    char cur_title[160];
    char msg[96];
    dl_task_t tasks[MAX_DL_TASKS];
    unsigned int task_count;
} dl_status_t;

void backend_free_feed_list(pod_feed_list_t *list);
void backend_free_radio_cat_list(radio_cat_list_t *list);
void backend_free_offline_list(offline_list_t *list);
void backend_free_playlist_list(playlist_list_t *list);

int backend_start(void);
void backend_stop(void);
bool backend_is_alive(void);

void backend_poll_files(void);
unsigned int backend_data_version(void);
unsigned int backend_episodes_version(void);
unsigned int backend_radios_version(void);
unsigned int backend_downloads_version(void);
unsigned int backend_dl_status_version(void);
unsigned int backend_playlist_version(void);

unsigned int backend_feed_count(void);
const pod_feed_t *backend_get_feed(unsigned int index);

unsigned int backend_radio_cat_count(void);
const radio_cat_t *backend_get_radio_cat(unsigned int index);

unsigned int backend_download_count(void);
const offline_item_t *backend_get_download(unsigned int index);

const dl_status_t *backend_get_dl_status(void);

unsigned int backend_playlist_count(void);
const playlist_item_t *backend_get_playlist_item(unsigned int index);
bool backend_request_toggle_playlist(const char *feed, const char *title, const char *url, int duration_sec);
bool backend_request_remove_playlist_item(const char *feed, const char *title, const char *url);
bool backend_request_clear_playlist(void);
void backend_play_from_playlist(unsigned int index);
void backend_stop_playlist_loop(void);
bool backend_is_playlist_loop_active(void);
unsigned int backend_playlist_current_index(void);
void backend_tick_playlist(void);

void backend_request_play(const char *type, const char *title, const char *url, const char *subtitle);
void backend_request_download(const char *feed, const char *title, const char *url);
void backend_request_download_batch(const char *feed, const pod_ep_t *eps, const bool *selected, unsigned int count);
void backend_request_pause_download(const char *feed, const char *title);
void backend_request_pause_all_downloads(void);
void backend_request_resume_download(const char *feed, const char *title);
void backend_request_delete_task(const char *feed, const char *title);
void backend_request_delete_download(const char *feed, const char *title, const char *url, const char *local_path);
void backend_request_refresh(void);
bool backend_has_podcast(const char *feed_url, const char *title);
bool backend_request_subscribe_podcast(const char *id, const char *title,
                                       const char *feed_url,
                                       const pod_ep_t *initial_eps,
                                       unsigned int initial_ep_count);
bool backend_request_unsubscribe_podcast(const char *feed_url);
bool backend_request_reorder_podcast(unsigned int from_idx, unsigned int to_idx);
bool backend_request_toggle_radio_favorite(const char *category, const char *url);
int backend_get_play_dl_limit_kbps(void);
void backend_request_set_play_dl_limit_kbps(int kbps);
int backend_get_auto_sleep_sec(void);
void backend_request_set_auto_sleep_sec(int sec);
void backend_get_bt_codec(char *out, size_t out_sz);
void backend_request_set_bt_codec(const char *codec);
int backend_get_dsee_mode(void);
void backend_request_set_dsee_mode(int mode);
bool backend_get_dsee_upsample(void);
void backend_request_set_dsee_upsample(bool enable);
void backend_apply_route_dsee(bool bt_active);

#endif
