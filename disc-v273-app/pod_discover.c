#include "pod_discover.h"

#include "app.h"
#include "rss_sync.h"
#include "util.h"
#include "version.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DISC_MAX_JSON_BYTES   (512U * 1024U)
#define DISC_LOOKUP_MAX_BYTES (256U * 1024U)
#define DISC_CACHE_SLOTS      4U
#define DISC_CACHE_TTL_MS     (10ULL * 60ULL * 1000ULL)

static const pod_chart_cat_t k_chart_cats[] = {
    {"",     "热门总榜"},
    {"1324", "社会与文化"},
    {"1318", "科技"},
    {"1321", "商业"},
    {"1303", "喜剧"},
    {"1489", "新闻"},
    {"1487", "历史"},
    {"1304", "教育"},
    {"1301", "艺术"},
    {"1533", "科学"},
    {"1502", "休闲"},
    {"1310", "音乐"},
};

unsigned int pod_discover_chart_cat_count(void)
{
    return (unsigned int)(sizeof(k_chart_cats) / sizeof(k_chart_cats[0]));
}

const pod_chart_cat_t *pod_discover_get_chart_cat(unsigned int idx)
{
    return (idx < pod_discover_chart_cat_count()) ? &k_chart_cats[idx] : NULL;
}

typedef enum {
    JOB_NONE = 0,
    JOB_CHART,
    JOB_SEARCH,
    JOB_PREVIEW
} disc_job_type_t;

typedef struct {
    char genre_id[16];
    uint64_t stored_ms;
    pod_discover_item_t *items;
    unsigned int count;
} chart_cache_slot_t;

typedef struct {
    unsigned int seq;
} abort_ctx_t;

static pthread_mutex_t g_disc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_disc_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_disc_thread;
static bool g_disc_running;
static atomic_bool g_disc_stop;
static atomic_bool g_disc_busy;
static atomic_uint g_active_seq;
static atomic_uint g_list_ver = 1;
static atomic_uint g_preview_ver = 1;

static char g_api_base[256] = "https://itunes.apple.com";

static disc_job_type_t g_pending_job;
static unsigned int g_pending_seq;
static char g_pending_genre[16];
static char g_pending_arg[160];
static pod_discover_item_t g_pending_item;

static pod_discover_list_t g_list;
static pod_preview_t g_preview;
static chart_cache_slot_t g_chart_cache[DISC_CACHE_SLOTS];
static unsigned int g_cache_next;

void pod_discover_set_api_base(const char *base_url)
{
    pthread_mutex_lock(&g_disc_lock);
    if (base_url && base_url[0]) {
        util_copy_str(g_api_base, sizeof(g_api_base), base_url);
        size_t n = strlen(g_api_base);
        while (n > 0 && g_api_base[n - 1] == '/')
            g_api_base[--n] = '\0';
    } else {
        util_copy_str(g_api_base, sizeof(g_api_base), "https://itunes.apple.com");
    }
    for (unsigned int i = 0; i < DISC_CACHE_SLOTS; ++i) {
        free(g_chart_cache[i].items);
        memset(&g_chart_cache[i], 0, sizeof(g_chart_cache[i]));
    }
    pthread_mutex_unlock(&g_disc_lock);
    rss_sync_set_itunes_base(base_url);
}

void pod_discover_free_list(pod_discover_list_t *list)
{
    if (!list)
        return;
    free(list->items);
    memset(list, 0, sizeof(*list));
}

void pod_discover_free_preview(pod_preview_t *pv)
{
    if (!pv)
        return;
    free(pv->eps);
    memset(pv, 0, sizeof(*pv));
}

static void extract_itunes_id(const mjson_val_t *v, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!v)
        return;
    if (v->type == MJSON_STRING && v->str_val) {
        util_copy_str(out, out_sz, v->str_val);
    } else if (v->type == MJSON_NUMBER) {
        long long iv = (long long)v->num_val;
        if (iv > 0)
            snprintf(out, out_sz, "%lld", iv);
    }
}

int pod_discover_parse_search_json(const char *json, size_t len,
                                   pod_discover_item_t **out_items,
                                   unsigned int *out_count)
{
    if (out_items) *out_items = NULL;
    if (out_count) *out_count = 0;
    if (!json || len == 0 || !out_items || !out_count)
        return -1;

    mjson_val_t *root = mjson_parse(json, len);
    if (!root || root->type != MJSON_OBJECT) {
        mjson_free(root);
        return -1;
    }

    const mjson_val_t *results = mjson_get(root, "results");
    size_t n = mjson_arr_len(results);
    if (n == 0) {
        mjson_free(root);
        return 0;
    }

    pod_discover_item_t *arr = calloc(POD_DISCOVER_MAX_ITEMS, sizeof(*arr));
    if (!arr) {
        mjson_free(root);
        return -1;
    }

    unsigned int cnt = 0;
    for (size_t i = 0; i < n && cnt < POD_DISCOVER_MAX_ITEMS; ++i) {
        const mjson_val_t *it = mjson_arr_get(results, i);
        if (!it || it->type != MJSON_OBJECT)
            continue;
        const char *title = mjson_str(mjson_get(it, "collectionName"));
        const char *feed = mjson_str(mjson_get(it, "feedUrl"));
        if (!title || !title[0] || !feed || !util_url_is_http(feed))
            continue;

        bool dup = false;
        for (unsigned int k = 0; k < cnt; ++k) {
            if (strcmp(arr[k].feed_url, feed) == 0) {
                dup = true;
                break;
            }
        }
        if (dup)
            continue;

        pod_discover_item_t *dst = &arr[cnt++];
        extract_itunes_id(mjson_get(it, "collectionId"), dst->itunes_id, sizeof(dst->itunes_id));
        util_copy_str(dst->title, sizeof(dst->title), title);
        const char *author = mjson_str(mjson_get(it, "artistName"));
        util_copy_str(dst->author, sizeof(dst->author), author ? author : "");
        const char *genre = mjson_str(mjson_get(it, "primaryGenreName"));
        util_copy_str(dst->genre, sizeof(dst->genre), genre ? genre : "");
        util_copy_str(dst->feed_url, sizeof(dst->feed_url), feed);
        dst->ep_count = (int)mjson_num(mjson_get(it, "trackCount"), 0);
    }

    mjson_free(root);
    if (cnt == 0) {
        free(arr);
        return 0;
    }
    pod_discover_item_t *shrunk = realloc(arr, (size_t)cnt * sizeof(*arr));
    *out_items = shrunk ? shrunk : arr;
    *out_count = cnt;
    return 0;
}

static bool parse_chart_entry(const mjson_val_t *entry, pod_discover_item_t *dst)
{
    if (!entry || entry->type != MJSON_OBJECT || !dst)
        return false;
    const mjson_val_t *name_obj = mjson_get(entry, "im:name");
    const char *title = mjson_str(mjson_get(name_obj, "label"));
    if (!title || !title[0])
        return false;

    const mjson_val_t *id_obj = mjson_get(entry, "id");
    const mjson_val_t *id_attrs = mjson_get(id_obj, "attributes");
    extract_itunes_id(mjson_get(id_attrs, "im:id"), dst->itunes_id, sizeof(dst->itunes_id));
    if (!dst->itunes_id[0])
        return false;

    util_copy_str(dst->title, sizeof(dst->title), title);
    const mjson_val_t *artist_obj = mjson_get(entry, "im:artist");
    const char *author = mjson_str(mjson_get(artist_obj, "label"));
    util_copy_str(dst->author, sizeof(dst->author), author ? author : "");

    const mjson_val_t *cat_obj = mjson_get(entry, "category");
    const mjson_val_t *cat_attrs = mjson_get(cat_obj, "attributes");
    const char *genre = mjson_str(mjson_get(cat_attrs, "label"));
    util_copy_str(dst->genre, sizeof(dst->genre), genre ? genre : "");
    dst->feed_url[0] = '\0';
    dst->ep_count = 0;
    return true;
}

int pod_discover_parse_chart_json(const char *json, size_t len,
                                  pod_discover_item_t **out_items,
                                  unsigned int *out_count)
{
    if (out_items) *out_items = NULL;
    if (out_count) *out_count = 0;
    if (!json || len == 0 || !out_items || !out_count)
        return -1;

    mjson_val_t *root = mjson_parse(json, len);
    if (!root || root->type != MJSON_OBJECT) {
        mjson_free(root);
        return -1;
    }

    const mjson_val_t *feed = mjson_get(root, "feed");
    const mjson_val_t *entry = mjson_get(feed, "entry");
    if (!entry) {
        mjson_free(root);
        return 0;
    }

    pod_discover_item_t *arr = calloc(POD_DISCOVER_MAX_ITEMS, sizeof(*arr));
    if (!arr) {
        mjson_free(root);
        return -1;
    }

    unsigned int cnt = 0;
    if (entry->type == MJSON_ARRAY) {
        for (size_t i = 0; i < entry->count && cnt < POD_DISCOVER_MAX_ITEMS; ++i) {
            if (parse_chart_entry(&entry->items[i], &arr[cnt]))
                ++cnt;
        }
    } else if (entry->type == MJSON_OBJECT) {
        if (parse_chart_entry(entry, &arr[cnt]))
            ++cnt;
    }

    mjson_free(root);
    if (cnt == 0) {
        free(arr);
        return 0;
    }
    pod_discover_item_t *shrunk = realloc(arr, (size_t)cnt * sizeof(*arr));
    *out_items = shrunk ? shrunk : arr;
    *out_count = cnt;
    return 0;
}

static bool job_abort_cb(void *ctx)
{
    const abort_ctx_t *ac = ctx;
    if (atomic_load(&g_disc_stop))
        return true;
    return ac && atomic_load(&g_active_seq) != ac->seq;
}

static void store_chart_cache_locked(const char *genre_id, const pod_discover_item_t *items, unsigned int count)
{
    const char *gid = genre_id ? genre_id : "";
    int slot = -1;
    for (unsigned int i = 0; i < DISC_CACHE_SLOTS; ++i) {
        if (g_chart_cache[i].items && strcmp(g_chart_cache[i].genre_id, gid) == 0) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        slot = (int)(g_cache_next % DISC_CACHE_SLOTS);
        ++g_cache_next;
    }
    free(g_chart_cache[slot].items);
    g_chart_cache[slot].items = NULL;
    g_chart_cache[slot].count = 0;
    if (!items || count == 0)
        return;
    pod_discover_item_t *copy = malloc((size_t)count * sizeof(*copy));
    if (!copy)
        return;
    memcpy(copy, items, (size_t)count * sizeof(*copy));
    util_copy_str(g_chart_cache[slot].genre_id, sizeof(g_chart_cache[slot].genre_id), gid);
    g_chart_cache[slot].stored_ms = util_mono_ms();
    g_chart_cache[slot].items = copy;
    g_chart_cache[slot].count = count;
}

static bool lookup_chart_cache_locked(const char *genre_id, pod_discover_item_t **out_items, unsigned int *out_count)
{
    const char *gid = genre_id ? genre_id : "";
    uint64_t now = util_mono_ms();
    for (unsigned int i = 0; i < DISC_CACHE_SLOTS; ++i) {
        chart_cache_slot_t *s = &g_chart_cache[i];
        if (!s->items || strcmp(s->genre_id, gid) != 0)
            continue;
        if (now < s->stored_ms || (now - s->stored_ms) >= DISC_CACHE_TTL_MS)
            return false;
        pod_discover_item_t *copy = malloc((size_t)s->count * sizeof(*copy));
        if (!copy)
            return false;
        memcpy(copy, s->items, (size_t)s->count * sizeof(*copy));
        *out_items = copy;
        *out_count = s->count;
        return true;
    }
    return false;
}

static void backfill_feed_url_locked(const char *itunes_id, const char *feed_url,
                                     const char *genre, int ep_count)
{
    if (!itunes_id || !itunes_id[0] || !feed_url || !feed_url[0])
        return;
    for (unsigned int i = 0; i < g_list.count; ++i) {
        if (strcmp(g_list.items[i].itunes_id, itunes_id) == 0) {
            util_copy_str(g_list.items[i].feed_url, sizeof(g_list.items[i].feed_url), feed_url);
            if (!g_list.items[i].genre[0] && genre && genre[0])
                util_copy_str(g_list.items[i].genre, sizeof(g_list.items[i].genre), genre);
            if (g_list.items[i].ep_count <= 0 && ep_count > 0)
                g_list.items[i].ep_count = ep_count;
        }
    }
    for (unsigned int s = 0; s < DISC_CACHE_SLOTS; ++s) {
        for (unsigned int i = 0; i < g_chart_cache[s].count; ++i) {
            pod_discover_item_t *it = &g_chart_cache[s].items[i];
            if (strcmp(it->itunes_id, itunes_id) == 0) {
                util_copy_str(it->feed_url, sizeof(it->feed_url), feed_url);
                if (!it->genre[0] && genre && genre[0])
                    util_copy_str(it->genre, sizeof(it->genre), genre);
                if (it->ep_count <= 0 && ep_count > 0)
                    it->ep_count = ep_count;
            }
        }
    }
}

static void set_list_error_if_current(unsigned int seq, const char *msg)
{
    pthread_mutex_lock(&g_disc_lock);
    if (atomic_load(&g_active_seq) == seq && !atomic_load(&g_disc_stop)) {
        free(g_list.items);
        g_list.items = NULL;
        g_list.count = 0;
        g_list.state = POD_DISC_ERROR;
        util_copy_str(g_list.error_msg, sizeof(g_list.error_msg), msg);
        atomic_fetch_add(&g_list_ver, 1);
    }
    pthread_mutex_unlock(&g_disc_lock);
}

static void set_preview_error_if_current(unsigned int seq, const char *msg)
{
    pthread_mutex_lock(&g_disc_lock);
    if (atomic_load(&g_active_seq) == seq && !atomic_load(&g_disc_stop)) {
        free(g_preview.eps);
        g_preview.eps = NULL;
        g_preview.ep_count = 0;
        g_preview.state = POD_DISC_ERROR;
        util_copy_str(g_preview.error_msg, sizeof(g_preview.error_msg), msg);
        atomic_fetch_add(&g_preview_ver, 1);
    }
    pthread_mutex_unlock(&g_disc_lock);
}

static void run_chart_job(unsigned int seq, const char *base, const char *genre_id)
{
    abort_ctx_t ac = {.seq = seq};
    char url[512];
    if (genre_id && genre_id[0])
        snprintf(url, sizeof(url), "%s/cn/rss/toppodcasts/limit=%u/genre=%s/json",
                 base, POD_DISCOVER_MAX_ITEMS, genre_id);
    else
        snprintf(url, sizeof(url), "%s/cn/rss/toppodcasts/limit=%u/json",
                 base, POD_DISCOVER_MAX_ITEMS);

    rss_fetch_result_t res;
    int rc = rss_fetch_url_ex(url, NULL, NULL, APP_USER_AGENT,
                              DISC_MAX_JSON_BYTES, 12L, &res, &g_disc_stop,
                              job_abort_cb, &ac);
    if (rc == RSS_ABORTED || atomic_load(&g_active_seq) != seq || atomic_load(&g_disc_stop)) {
        rss_fetch_result_free(&res);
        return;
    }
    if (rc != RSS_OK || !res.body || res.body_len == 0) {
        app_logf("discover", "Chart fetch failed (%s): rc=%d status=%d", genre_id, rc, res.status_code);
        rss_fetch_result_free(&res);
        set_list_error_if_current(seq, "无法加载榜单，请检查网络");
        return;
    }

    pod_discover_item_t *items = NULL;
    unsigned int cnt = 0;
    int prc = pod_discover_parse_chart_json(res.body, res.body_len, &items, &cnt);
    rss_fetch_result_free(&res);
    if (prc != 0) {
        free(items);
        set_list_error_if_current(seq, "榜单数据解析失败");
        return;
    }

    pthread_mutex_lock(&g_disc_lock);
    if (atomic_load(&g_active_seq) == seq && !atomic_load(&g_disc_stop)) {
        if (cnt > 0)
            store_chart_cache_locked(genre_id, items, cnt);
        free(g_list.items);
        g_list.items = items;
        g_list.count = cnt;
        g_list.state = POD_DISC_READY;
        g_list.error_msg[0] = '\0';
        atomic_fetch_add(&g_list_ver, 1);
    } else {
        free(items);
    }
    pthread_mutex_unlock(&g_disc_lock);
}

static void run_search_job(unsigned int seq, const char *base, const char *query)
{
    abort_ctx_t ac = {.seq = seq};
    char encoded[512];
    if (!util_url_encode(query, encoded, sizeof(encoded))) {
        set_list_error_if_current(seq, "搜索词过长");
        return;
    }

    char url[1024];
    snprintf(url, sizeof(url),
             "%s/search?media=podcast&entity=podcast&country=cn&lang=zh_cn&limit=25&term=%s",
             base, encoded);

    rss_fetch_result_t res;
    int rc = rss_fetch_url_ex(url, NULL, NULL, APP_USER_AGENT,
                              DISC_MAX_JSON_BYTES, 12L, &res, &g_disc_stop,
                              job_abort_cb, &ac);
    if (rc == RSS_ABORTED || atomic_load(&g_active_seq) != seq || atomic_load(&g_disc_stop)) {
        rss_fetch_result_free(&res);
        return;
    }
    if (rc != RSS_OK || !res.body || res.body_len == 0) {
        app_logf("discover", "Search fetch failed (%s): rc=%d status=%d", query, rc, res.status_code);
        rss_fetch_result_free(&res);
        set_list_error_if_current(seq, "搜索失败，请检查网络");
        return;
    }

    pod_discover_item_t *items = NULL;
    unsigned int cnt = 0;
    int prc = pod_discover_parse_search_json(res.body, res.body_len, &items, &cnt);
    rss_fetch_result_free(&res);
    if (prc != 0) {
        free(items);
        set_list_error_if_current(seq, "搜索结果解析失败");
        return;
    }

    pthread_mutex_lock(&g_disc_lock);
    if (atomic_load(&g_active_seq) == seq && !atomic_load(&g_disc_stop)) {
        free(g_list.items);
        g_list.items = items;
        g_list.count = cnt;
        g_list.state = POD_DISC_READY;
        g_list.error_msg[0] = '\0';
        atomic_fetch_add(&g_list_ver, 1);
    } else {
        free(items);
    }
    pthread_mutex_unlock(&g_disc_lock);
}

static bool is_xyzfm_feed_url(const char *url)
{
    char host[192];
    if (!url || !util_url_extract_host(url, host, sizeof(host), NULL, NULL))
        return false;
    return strcasecmp(host, "feed.xyzfm.space") == 0;
}

static void publish_preview_ready(unsigned int seq, const pod_discover_item_t *meta,
                                  pod_ep_t *eps, unsigned int ep_count)
{
    pthread_mutex_lock(&g_disc_lock);
    if (atomic_load(&g_active_seq) == seq && !atomic_load(&g_disc_stop)) {
        free(g_preview.eps);
        g_preview.meta = *meta;
        g_preview.eps = eps;
        g_preview.ep_count = ep_count;
        g_preview.state = POD_DISC_READY;
        g_preview.error_msg[0] = '\0';
        atomic_fetch_add(&g_preview_ver, 1);
    } else {
        free(eps);
    }
    pthread_mutex_unlock(&g_disc_lock);
}

static void run_preview_job(unsigned int seq, const char *base, pod_discover_item_t meta)
{
    (void)base;
    abort_ctx_t ac = {.seq = seq};
    bool use_itunes_first = (!meta.feed_url[0] || is_xyzfm_feed_url(meta.feed_url)) &&
                            meta.itunes_id[0] != '\0';

    /* Fast path: Chart items (no feedUrl yet) & feed.xyzfm.space (blocked with fake 403 HTML). */
    if (use_itunes_first) {
        rss_itunes_meta_t imeta;
        pod_ep_t *eps = NULL;
        unsigned int ep_count = 0;
        int irc = rss_fetch_itunes_episodes(meta.itunes_id, &imeta, &eps, &ep_count,
                                            12L, &g_disc_stop, job_abort_cb, &ac);
        if (irc == RSS_ABORTED || atomic_load(&g_active_seq) != seq || atomic_load(&g_disc_stop)) {
            free(eps);
            return;
        }
        if (imeta.feed_url[0] && !meta.feed_url[0])
            util_copy_str(meta.feed_url, sizeof(meta.feed_url), imeta.feed_url);
        if (!meta.genre[0] && imeta.genre[0])
            util_copy_str(meta.genre, sizeof(meta.genre), imeta.genre);
        if (meta.ep_count <= 0 && imeta.ep_count > 0)
            meta.ep_count = imeta.ep_count;
        if (!meta.title[0] && imeta.title[0])
            util_copy_str(meta.title, sizeof(meta.title), imeta.title);

        if (meta.feed_url[0]) {
            pthread_mutex_lock(&g_disc_lock);
            backfill_feed_url_locked(meta.itunes_id, meta.feed_url, meta.genre, meta.ep_count);
            if (atomic_load(&g_active_seq) == seq) {
                util_copy_str(g_preview.meta.feed_url, sizeof(g_preview.meta.feed_url), meta.feed_url);
                atomic_fetch_add(&g_preview_ver, 1);
            }
            pthread_mutex_unlock(&g_disc_lock);
        }

        if (irc == RSS_OK && ep_count > 0) {
            publish_preview_ready(seq, &meta, eps, ep_count);
            return;
        }
        free(eps);

        if (!meta.feed_url[0]) {
            app_logf("discover", "iTunes lookup returned no feed/eps (id=%s): rc=%d",
                     meta.itunes_id, irc);
            set_preview_error_if_current(seq, "该播客无公开RSS源");
            return;
        }
        if (is_xyzfm_feed_url(meta.feed_url)) {
            set_preview_error_if_current(seq, "该播客源暂无法访问");
            return;
        }
    }

    if (!meta.feed_url[0]) {
        set_preview_error_if_current(seq, "缺少播客ID或RSS地址");
        return;
    }

    /* Direct streaming RSS path (handles 10MB+ Ximalaya XML with early-stop at 200 eps). */
    char parsed_title[64] = {0};
    pod_ep_t *eps = NULL;
    unsigned int ep_count = 0;
    long rss_to = meta.itunes_id[0] ? 8L : 15L;
    int frc = rss_fetch_and_parse_feed(meta.feed_url, parsed_title, sizeof(parsed_title),
                                       &eps, &ep_count, NULL, 0, NULL, 0, NULL,
                                       rss_to, &g_disc_stop, job_abort_cb, &ac);
    if (frc == RSS_ABORTED || atomic_load(&g_active_seq) != seq || atomic_load(&g_disc_stop)) {
        free(eps);
        return;
    }
    if (frc == RSS_OK && ep_count > 0) {
        if (!meta.title[0] && parsed_title[0])
            util_copy_str(meta.title, sizeof(meta.title), parsed_title);
        publish_preview_ready(seq, &meta, eps, ep_count);
        return;
    }
    free(eps);
    eps = NULL;
    ep_count = 0;

    /* Fallback to Apple iTunes official episode list (covers overseas RSS timeouts/403). */
    if (!use_itunes_first && meta.itunes_id[0]) {
        int irc = rss_fetch_itunes_episodes(meta.itunes_id, NULL, &eps, &ep_count,
                                            12L, &g_disc_stop, job_abort_cb, &ac);
        if (irc == RSS_ABORTED || atomic_load(&g_active_seq) != seq || atomic_load(&g_disc_stop)) {
            free(eps);
            return;
        }
        if (irc == RSS_OK && ep_count > 0) {
            publish_preview_ready(seq, &meta, eps, ep_count);
            return;
        }
        free(eps);
    }

    app_logf("discover", "Preview RSS failed (%s): rc=%d", meta.feed_url, frc);
    set_preview_error_if_current(seq, "该播客源暂无法访问");
}

static void *pod_discover_worker(void *arg)
{
    (void)arg;
    while (true) {
        disc_job_type_t job = JOB_NONE;
        unsigned int seq = 0;
        char base[256];
        char genre[16];
        char qarg[160];
        pod_discover_item_t item;

        pthread_mutex_lock(&g_disc_lock);
        while (!atomic_load(&g_disc_stop) && g_pending_job == JOB_NONE)
            pthread_cond_wait(&g_disc_cond, &g_disc_lock);
        if (atomic_load(&g_disc_stop)) {
            pthread_mutex_unlock(&g_disc_lock);
            break;
        }
        job = g_pending_job;
        seq = g_pending_seq;
        g_pending_job = JOB_NONE;
        util_copy_str(base, sizeof(base), g_api_base);
        util_copy_str(genre, sizeof(genre), g_pending_genre);
        util_copy_str(qarg, sizeof(qarg), g_pending_arg);
        item = g_pending_item;
        pthread_mutex_unlock(&g_disc_lock);

        atomic_store(&g_disc_busy, true);
        if (job == JOB_CHART)
            run_chart_job(seq, base, genre);
        else if (job == JOB_SEARCH)
            run_search_job(seq, base, qarg);
        else if (job == JOB_PREVIEW)
            run_preview_job(seq, base, item);
        atomic_store(&g_disc_busy, false);
    }
    return NULL;
}

int pod_discover_start(void)
{
    pthread_mutex_lock(&g_disc_lock);
    if (g_disc_running) {
        pthread_mutex_unlock(&g_disc_lock);
        return 0;
    }
    atomic_store(&g_disc_stop, false);
    atomic_store(&g_disc_busy, false);
    g_pending_job = JOB_NONE;
    if (pthread_create(&g_disc_thread, NULL, pod_discover_worker, NULL) != 0) {
        pthread_mutex_unlock(&g_disc_lock);
        return -1;
    }
    g_disc_running = true;
    pthread_mutex_unlock(&g_disc_lock);
    return 0;
}

void pod_discover_stop(void)
{
    pthread_mutex_lock(&g_disc_lock);
    if (!g_disc_running) {
        pthread_mutex_unlock(&g_disc_lock);
        return;
    }
    atomic_store(&g_disc_stop, true);
    atomic_fetch_add(&g_active_seq, 1);
    g_pending_job = JOB_NONE;
    pthread_cond_broadcast(&g_disc_cond);
    pthread_mutex_unlock(&g_disc_lock);

    pthread_join(g_disc_thread, NULL);

    pthread_mutex_lock(&g_disc_lock);
    g_disc_running = false;
    atomic_store(&g_disc_busy, false);
    pod_discover_free_list(&g_list);
    pod_discover_free_preview(&g_preview);
    for (unsigned int i = 0; i < DISC_CACHE_SLOTS; ++i) {
        free(g_chart_cache[i].items);
        memset(&g_chart_cache[i], 0, sizeof(g_chart_cache[i]));
    }
    pthread_mutex_unlock(&g_disc_lock);
}

bool pod_discover_is_busy(void)
{
    return atomic_load(&g_disc_busy);
}

unsigned int pod_discover_request_chart(const char *genre_id, const char *label)
{
    const char *gid = genre_id ? genre_id : "";
    const char *lbl = (label && label[0]) ? label : "热门总榜";
    unsigned int seq = atomic_fetch_add(&g_active_seq, 1) + 1;

    pthread_mutex_lock(&g_disc_lock);
    free(g_list.items);
    g_list.items = NULL;
    g_list.count = 0;
    g_list.is_chart = true;
    g_list.seq = seq;
    util_copy_str(g_list.label, sizeof(g_list.label), lbl);
    g_list.error_msg[0] = '\0';

    pod_discover_item_t *cached = NULL;
    unsigned int ccnt = 0;
    if (lookup_chart_cache_locked(gid, &cached, &ccnt)) {
        g_list.items = cached;
        g_list.count = ccnt;
        g_list.state = POD_DISC_READY;
        g_pending_job = JOB_NONE;
        atomic_fetch_add(&g_list_ver, 1);
        pthread_mutex_unlock(&g_disc_lock);
        return seq;
    }

    g_list.state = POD_DISC_LOADING;
    g_pending_job = JOB_CHART;
    g_pending_seq = seq;
    util_copy_str(g_pending_genre, sizeof(g_pending_genre), gid);
    g_pending_arg[0] = '\0';
    atomic_fetch_add(&g_list_ver, 1);
    pthread_cond_broadcast(&g_disc_cond);
    pthread_mutex_unlock(&g_disc_lock);
    return seq;
}

unsigned int pod_discover_request_search(const char *query)
{
    char clean[160];
    util_copy_str(clean, sizeof(clean), query ? query : "");
    util_trim_ws(clean);
    unsigned int seq = atomic_fetch_add(&g_active_seq, 1) + 1;

    pthread_mutex_lock(&g_disc_lock);
    free(g_list.items);
    g_list.items = NULL;
    g_list.count = 0;
    g_list.is_chart = false;
    g_list.seq = seq;
    util_copy_str(g_list.label, sizeof(g_list.label), clean);
    g_list.error_msg[0] = '\0';

    if (!clean[0]) {
        g_list.state = POD_DISC_ERROR;
        util_copy_str(g_list.error_msg, sizeof(g_list.error_msg), "请输入关键词");
        g_pending_job = JOB_NONE;
    } else {
        g_list.state = POD_DISC_LOADING;
        g_pending_job = JOB_SEARCH;
        g_pending_seq = seq;
        g_pending_genre[0] = '\0';
        util_copy_str(g_pending_arg, sizeof(g_pending_arg), clean);
        pthread_cond_broadcast(&g_disc_cond);
    }
    atomic_fetch_add(&g_list_ver, 1);
    pthread_mutex_unlock(&g_disc_lock);
    return seq;
}

unsigned int pod_discover_request_preview(const pod_discover_item_t *item)
{
    if (!item)
        return 0;
    unsigned int seq = atomic_fetch_add(&g_active_seq, 1) + 1;

    pthread_mutex_lock(&g_disc_lock);
    free(g_preview.eps);
    g_preview.eps = NULL;
    g_preview.ep_count = 0;
    g_preview.meta = *item;
    g_preview.state = POD_DISC_LOADING;
    g_preview.error_msg[0] = '\0';
    g_preview.seq = seq;

    g_pending_job = JOB_PREVIEW;
    g_pending_seq = seq;
    g_pending_item = *item;
    atomic_fetch_add(&g_preview_ver, 1);
    pthread_cond_broadcast(&g_disc_cond);
    pthread_mutex_unlock(&g_disc_lock);
    return seq;
}

void pod_discover_cancel_preview(void)
{
    pthread_mutex_lock(&g_disc_lock);
    if (g_pending_job == JOB_PREVIEW)
        g_pending_job = JOB_NONE;
    if (g_preview.state == POD_DISC_LOADING) {
        atomic_fetch_add(&g_active_seq, 1);
        g_preview.state = POD_DISC_IDLE;
        atomic_fetch_add(&g_preview_ver, 1);
    }
    pthread_mutex_unlock(&g_disc_lock);
}

void pod_discover_cancel_all(void)
{
    pthread_mutex_lock(&g_disc_lock);
    atomic_fetch_add(&g_active_seq, 1);
    g_pending_job = JOB_NONE;
    pthread_mutex_unlock(&g_disc_lock);
}

unsigned int pod_discover_list_version(void)
{
    return atomic_load(&g_list_ver);
}

unsigned int pod_discover_preview_version(void)
{
    return atomic_load(&g_preview_ver);
}

bool pod_discover_copy_list(pod_discover_list_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_disc_lock);
    out->state = g_list.state;
    out->is_chart = g_list.is_chart;
    out->seq = g_list.seq;
    util_copy_str(out->label, sizeof(out->label), g_list.label);
    util_copy_str(out->error_msg, sizeof(out->error_msg), g_list.error_msg);
    if (g_list.items && g_list.count > 0) {
        out->items = malloc((size_t)g_list.count * sizeof(*out->items));
        if (out->items) {
            memcpy(out->items, g_list.items, (size_t)g_list.count * sizeof(*out->items));
            out->count = g_list.count;
        }
    }
    pthread_mutex_unlock(&g_disc_lock);
    return true;
}

bool pod_discover_copy_preview(pod_preview_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_disc_lock);
    out->state = g_preview.state;
    out->meta = g_preview.meta;
    out->seq = g_preview.seq;
    util_copy_str(out->error_msg, sizeof(out->error_msg), g_preview.error_msg);
    if (g_preview.eps && g_preview.ep_count > 0) {
        out->eps = malloc((size_t)g_preview.ep_count * sizeof(*out->eps));
        if (out->eps) {
            memcpy(out->eps, g_preview.eps, (size_t)g_preview.ep_count * sizeof(*out->eps));
            out->ep_count = g_preview.ep_count;
        }
    }
    pthread_mutex_unlock(&g_disc_lock);
    return true;
}
