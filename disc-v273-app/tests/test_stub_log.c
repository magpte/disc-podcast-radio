#include "backend.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void app_logf(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}

void app_get_wifi_state(bool *ready, bool *connected, char *ip, size_t ip_sz, char *ssid, size_t ssid_sz)
{
    if (ready) *ready = true;
    if (connected) *connected = false;
    if (ip && ip_sz > 0) ip[0] = '\0';
    if (ssid && ssid_sz > 0) ssid[0] = '\0';
}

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
