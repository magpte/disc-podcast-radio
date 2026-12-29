#ifndef DISC_PR_POD_DISCOVER_H
#define DISC_PR_POD_DISCOVER_H

#include "backend.h"

#include <stdbool.h>
#include <stddef.h>

#define POD_DISCOVER_MAX_ITEMS 30U

typedef struct {
    const char *genre_id; /* "" for overall top chart */
    const char *name;
} pod_chart_cat_t;

typedef struct {
    char itunes_id[24];
    char title[96];
    char author[64];
    char genre[32];
    char feed_url[512];
    int ep_count;
} pod_discover_item_t;

typedef enum {
    POD_DISC_IDLE = 0,
    POD_DISC_LOADING,
    POD_DISC_READY,
    POD_DISC_ERROR
} pod_discover_state_t;

typedef struct {
    pod_discover_state_t state;
    bool is_chart;
    char label[64];
    char error_msg[96];
    pod_discover_item_t *items;
    unsigned int count;
    unsigned int seq;
} pod_discover_list_t;

typedef struct {
    pod_discover_state_t state;
    pod_discover_item_t meta;
    char error_msg[96];
    pod_ep_t *eps;
    unsigned int ep_count;
    unsigned int seq;
} pod_preview_t;

/* Chart categories */
unsigned int pod_discover_chart_cat_count(void);
const pod_chart_cat_t *pod_discover_get_chart_cat(unsigned int idx);

/* Test hook & pure JSON parsers */
void pod_discover_set_api_base(const char *base_url);
int pod_discover_parse_search_json(const char *json, size_t len,
                                   pod_discover_item_t **out_items,
                                   unsigned int *out_count);
int pod_discover_parse_chart_json(const char *json, size_t len,
                                  pod_discover_item_t **out_items,
                                  unsigned int *out_count);

void pod_discover_free_list(pod_discover_list_t *list);
void pod_discover_free_preview(pod_preview_t *pv);

/* Async worker lifecycle & requests */
int pod_discover_start(void);
void pod_discover_stop(void);
bool pod_discover_is_busy(void);

unsigned int pod_discover_request_chart(const char *genre_id, const char *label);
unsigned int pod_discover_request_search(const char *query);
unsigned int pod_discover_request_preview(const pod_discover_item_t *item);
void pod_discover_cancel_preview(void);
void pod_discover_cancel_all(void);

unsigned int pod_discover_list_version(void);
unsigned int pod_discover_preview_version(void);
bool pod_discover_copy_list(pod_discover_list_t *out);
bool pod_discover_copy_preview(pod_preview_t *out);

#endif /* DISC_PR_POD_DISCOVER_H */
