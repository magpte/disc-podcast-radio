#ifndef DISC_PR_RSS_SYNC_H
#define DISC_PR_RSS_SYNC_H

#include "backend.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

#define RSS_OK           0
#define RSS_NOT_MODIFIED 1
#define RSS_ABORTED      2
#define RSS_ERR         -1
#define RSS_ERR_HTTP    -2

typedef struct {
    int status_code;
    char *body;
    size_t body_len;
    char etag[128];
    char last_modified[128];
    char content_type[128];
    char effective_url[1024];
} rss_fetch_result_t;

typedef void (*rss_catalog_cb)(bool feeds_changed, bool radios_changed);

void rss_fetch_result_free(rss_fetch_result_t *res);

/* Reusable libcurl GET helper (IPv4-only, auto gzip/deflate, TLS cert fallback, abortable). */
int rss_fetch_url(const char *url, const char *etag, const char *last_mod,
                  const char *user_agent, size_t max_bytes, long timeout_sec,
                  rss_fetch_result_t *out, atomic_bool *abort_flag);

int rss_fetch_url_ex(const char *url, const char *etag, const char *last_mod,
                     const char *user_agent, size_t max_bytes, long timeout_sec,
                     rss_fetch_result_t *out, atomic_bool *abort_flag,
                     bool (*abort_cb)(void *), void *abort_ctx);

/* Pure parsers (exported for host unit tests). */
int rss_parse_xml(const char *xml, size_t len, const char *feed_url,
                  char *feed_title_out, size_t title_sz,
                  pod_ep_t **eps_out, unsigned int *ep_count_out);
int rss_parse_xiaoyuzhou_html(const char *html, size_t len,
                              char *feed_title_out, size_t title_sz,
                              pod_ep_t **eps_out, unsigned int *ep_count_out);

/* Fetch and parse a single RSS/Atom feed (with Xiaoyuzhou HTML fallback). */
int rss_fetch_and_parse_feed(const char *feed_url,
                             char *feed_title_out, size_t title_sz,
                             pod_ep_t **eps_out, unsigned int *ep_count_out,
                             char *etag_out, size_t etag_sz,
                             char *last_mod_out, size_t lm_sz,
                             bool *used_xyz_fallback_out,
                             long timeout_sec,
                             atomic_bool *abort_flag,
                             bool (*abort_cb)(void *), void *abort_ctx);

/* TF card sync (podcasts.txt / radios.txt). */
bool rss_sync_tf_once(const char *mount_dir, bool first_run,
                      bool *feeds_changed, bool *radios_changed);
bool rss_sync_export_podcasts_tf_now(const char *mount_dir);
void rss_sync_request_export_podcasts_tf(void);

typedef struct {
    char itunes_id[24];
    char title[96];
    char author[64];
    char genre[32];
    char feed_url[512];
    int ep_count;
} rss_itunes_meta_t;

/* Test configuration hooks. */
void rss_sync_set_tf_mount(const char *mount_dir);
void rss_sync_set_xiaoyuzhou_base(const char *base_url);
void rss_sync_set_itunes_base(const char *base_url);

/* Official Apple iTunes Lookup API (entity=podcastEpisode) parser & fetcher. */
int rss_parse_itunes_episodes_json(const char *json, size_t len,
                                   rss_itunes_meta_t *meta_out,
                                   pod_ep_t **eps_out,
                                   unsigned int *ep_count_out);
int rss_fetch_itunes_episodes(const char *itunes_id,
                              rss_itunes_meta_t *meta_out,
                              pod_ep_t **eps_out,
                              unsigned int *ep_count_out,
                              long timeout_sec,
                              atomic_bool *abort_flag,
                              bool (*abort_cb)(void *), void *abort_ctx);

/* Background sync service lifecycle. */
int rss_sync_start(rss_catalog_cb on_change);
void rss_sync_stop(void);
void rss_sync_request_refresh(void);

#endif /* DISC_PR_RSS_SYNC_H */
