#ifndef DISC_PR_BACKEND_H
#define DISC_PR_BACKEND_H

#include <stdbool.h>

#define MAX_POD_FEEDS 16
#define MAX_POD_EPS 200
#define MAX_RADIO_CATS 8
#define MAX_RADIO_STATIONS 48
#define MAX_DOWNLOADS 64
#define MAX_DL_TASKS 20

typedef struct {
    char title[160];
    char url[512];
    bool downloaded;
} pod_ep_t;

typedef struct {
    char title[64];
    pod_ep_t eps[MAX_POD_EPS];
    unsigned int ep_count;
} pod_feed_t;

typedef struct {
    char name[96];
    char url[512];
} radio_station_t;

typedef struct {
    char name[48];
    radio_station_t stations[MAX_RADIO_STATIONS];
    unsigned int station_count;
} radio_cat_t;

typedef struct {
    char title[128];
    char feed[64];
    char url[512];
    char path[256];
    char size[24];
} offline_item_t;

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

int backend_start(void);
void backend_stop(void);
bool backend_is_alive(void);

void backend_poll_files(void);
unsigned int backend_data_version(void);
unsigned int backend_episodes_version(void);
unsigned int backend_radios_version(void);
unsigned int backend_downloads_version(void);
unsigned int backend_dl_status_version(void);

unsigned int backend_feed_count(void);
const pod_feed_t *backend_get_feed(unsigned int index);

unsigned int backend_radio_cat_count(void);
const radio_cat_t *backend_get_radio_cat(unsigned int index);

unsigned int backend_download_count(void);
const offline_item_t *backend_get_download(unsigned int index);

const dl_status_t *backend_get_dl_status(void);

void backend_request_play(const char *type, const char *title, const char *url, const char *subtitle);
void backend_request_download(const char *feed, const char *title, const char *url);
void backend_request_download_batch(const char *feed, const pod_ep_t *eps, const bool *selected, unsigned int count);
void backend_request_pause_download(const char *feed, const char *title);
void backend_request_pause_all_downloads(void);
void backend_request_resume_download(const char *feed, const char *title);
void backend_request_delete_task(const char *feed, const char *title);
void backend_request_delete_download(const char *feed, const char *title, const char *url, const char *local_path);
void backend_request_refresh(void);
int backend_get_play_dl_limit_kbps(void);
void backend_request_set_play_dl_limit_kbps(int kbps);

#endif
