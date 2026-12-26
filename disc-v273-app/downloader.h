#ifndef DISC_PR_DOWNLOADER_H
#define DISC_PR_DOWNLOADER_H

#include "backend.h"

#include <stdbool.h>
#include <stddef.h>

typedef void (*downloader_update_cb)(bool offline_changed, bool status_changed);

void downloader_set_download_root(const char *root_dir);

int downloader_start(const char *data_dir, downloader_update_cb on_update);
void downloader_stop(void);

void downloader_set_playback_active(bool active);
void downloader_set_limit_kbps(int kbps);
int downloader_get_limit_kbps(void);

void downloader_enqueue(const char *feed, const char *title, const char *url);
void downloader_enqueue_batch(const char *feed, const pod_ep_t *eps,
                              const bool *selected, unsigned int count);
void downloader_pause(const char *feed, const char *title);
void downloader_pause_all(void);
void downloader_resume(const char *feed, const char *title);
void downloader_delete_task(const char *feed, const char *title);
void downloader_delete_offline(const char *feed, const char *title,
                               const char *url, const char *local_path);

bool downloader_find_local_file(const char *feed_title, const char *ep_title,
                                const char *url, char *out_path, size_t out_sz);

/* Called by backend_poll_files() to pull updated snapshots onto LVGL main thread. */
bool downloader_take_snapshots(offline_list_t *offline_out, bool *has_offline,
                               dl_status_t *status_out, bool *has_status);

#endif /* DISC_PR_DOWNLOADER_H */
