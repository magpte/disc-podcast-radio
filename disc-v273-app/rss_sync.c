#include "rss_sync.h"

#include "app.h"
#include "dyn_libs.h"
#include "store.h"
#include "util.h"
#include "version.h"

#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#define RSS_MAX_BODY_BYTES (8U * 1024U * 1024U)
#define RSS_REFRESH_INTERVAL_MS (20ULL * 60ULL * 1000ULL)
#define RSS_TF_CHECK_INTERVAL_MS 5000ULL

static pthread_mutex_t g_rss_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rss_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_rss_thread;
static bool g_rss_running;
static atomic_bool g_rss_stop;
static bool g_rss_refresh_req;
static bool g_rss_export_pod_tf_req;
static rss_catalog_cb g_on_change;
static char g_tf_mount_override[PATH_MAX];
static char g_xyz_base[256] = "https://www.xiaoyuzhoufm.com";
static char g_itunes_base[256] = "https://itunes.apple.com";
static time_t g_last_pod_tf_mtime;
static time_t g_last_rad_tf_mtime;

void rss_sync_set_tf_mount(const char *mount_dir)
{
    pthread_mutex_lock(&g_rss_lock);
    util_copy_str(g_tf_mount_override, sizeof(g_tf_mount_override), mount_dir ? mount_dir : "");
    g_last_pod_tf_mtime = 0;
    g_last_rad_tf_mtime = 0;
    pthread_mutex_unlock(&g_rss_lock);
}

void rss_sync_set_xiaoyuzhou_base(const char *base_url)
{
    pthread_mutex_lock(&g_rss_lock);
    if (base_url && base_url[0])
        util_copy_str(g_xyz_base, sizeof(g_xyz_base), base_url);
    else
        util_copy_str(g_xyz_base, sizeof(g_xyz_base), "https://www.xiaoyuzhoufm.com");
    pthread_mutex_unlock(&g_rss_lock);
}

void rss_sync_set_itunes_base(const char *base_url)
{
    pthread_mutex_lock(&g_rss_lock);
    if (base_url && base_url[0]) {
        util_copy_str(g_itunes_base, sizeof(g_itunes_base), base_url);
        size_t n = strlen(g_itunes_base);
        while (n > 0 && g_itunes_base[n - 1] == '/')
            g_itunes_base[--n] = '\0';
    } else {
        util_copy_str(g_itunes_base, sizeof(g_itunes_base), "https://itunes.apple.com");
    }
    pthread_mutex_unlock(&g_rss_lock);
}

static const char *get_tf_mount(char *buf, size_t buf_sz)
{
    pthread_mutex_lock(&g_rss_lock);
    if (g_tf_mount_override[0]) {
        util_copy_str(buf, buf_sz, g_tf_mount_override);
        pthread_mutex_unlock(&g_rss_lock);
        return buf;
    }
    pthread_mutex_unlock(&g_rss_lock);
    if (util_tf_mounted()) {
        util_copy_str(buf, buf_sz, APP_TF_ROOT);
        return buf;
    }
    return NULL;
}

/* ======================== libcurl fetcher ======================== */

typedef struct {
    strbuf_t body;
    size_t max_bytes;
    bool overflow;
    char etag[128];
    char last_mod[128];
    char content_type[128];
    atomic_bool *abort_flag;
    bool (*abort_cb)(void *);
    void *abort_ctx;
} curl_fetch_ctx_t;

static inline bool fetch_aborted(const curl_fetch_ctx_t *ctx)
{
    if (!ctx)
        return false;
    if (ctx->abort_flag && atomic_load(ctx->abort_flag))
        return true;
    if (ctx->abort_cb && ctx->abort_cb(ctx->abort_ctx))
        return true;
    return false;
}

static size_t rss_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    curl_fetch_ctx_t *ctx = userdata;
    if (fetch_aborted(ctx))
        return 0;
    size_t total = size * nmemb;
    if (ctx->body.len + total > ctx->max_bytes) {
        ctx->overflow = true;
        return 0;
    }
    if (!sb_append_len(&ctx->body, ptr, total))
        return 0;
    return total;
}

static size_t rss_header_cb(char *buf, size_t size, size_t nitems, void *userdata)
{
    curl_fetch_ctx_t *ctx = userdata;
    size_t len = size * nitems;
    if (len >= 5 && strncasecmp(buf, "HTTP/", 5) == 0) {
        ctx->etag[0] = '\0';
        ctx->last_mod[0] = '\0';
        ctx->content_type[0] = '\0';
        return len;
    }
    if (len >= 5 && strncasecmp(buf, "etag:", 5) == 0) {
        char tmp[128];
        size_t cp = (len - 5 < sizeof(tmp) - 1) ? len - 5 : sizeof(tmp) - 1;
        memcpy(tmp, buf + 5, cp);
        tmp[cp] = '\0';
        util_trim_ws(tmp);
        util_copy_str(ctx->etag, sizeof(ctx->etag), tmp);
    } else if (len >= 14 && strncasecmp(buf, "last-modified:", 14) == 0) {
        char tmp[128];
        size_t cp = (len - 14 < sizeof(tmp) - 1) ? len - 14 : sizeof(tmp) - 1;
        memcpy(tmp, buf + 14, cp);
        tmp[cp] = '\0';
        util_trim_ws(tmp);
        util_copy_str(ctx->last_mod, sizeof(ctx->last_mod), tmp);
    } else if (len >= 13 && strncasecmp(buf, "content-type:", 13) == 0) {
        char tmp[128];
        size_t cp = (len - 13 < sizeof(tmp) - 1) ? len - 13 : sizeof(tmp) - 1;
        memcpy(tmp, buf + 13, cp);
        tmp[cp] = '\0';
        util_trim_ws(tmp);
        util_copy_str(ctx->content_type, sizeof(ctx->content_type), tmp);
    }
    return len;
}

static int rss_xferinfo_cb(void *clientp, int64_t dltotal, int64_t dlnow,
                           int64_t ultotal, int64_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    curl_fetch_ctx_t *ctx = clientp;
    if (fetch_aborted(ctx))
        return 1;
    return 0;
}

void rss_fetch_result_free(rss_fetch_result_t *res)
{
    if (!res)
        return;
    free(res->body);
    memset(res, 0, sizeof(*res));
}

static int do_curl_fetch_once(const dyn_curl_api_t *curl, const char *url,
                              const char *etag, const char *last_mod,
                              const char *user_agent, size_t max_bytes,
                              long timeout_sec, bool verify_tls,
                              rss_fetch_result_t *out, atomic_bool *abort_flag,
                              bool (*abort_cb)(void *), void *abort_ctx,
                              int *curl_rc_out)
{
    void *h = curl->easy_init();
    if (!h)
        return RSS_ERR;

    curl_fetch_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    sb_init(&ctx.body);
    ctx.max_bytes = max_bytes > 0 ? max_bytes : RSS_MAX_BODY_BYTES;
    ctx.abort_flag = abort_flag;
    ctx.abort_cb = abort_cb;
    ctx.abort_ctx = abort_ctx;

    void *hdrs = NULL;
    if (etag && etag[0]) {
        char line[192];
        snprintf(line, sizeof(line), "If-None-Match: %s", etag);
        hdrs = curl->slist_append(hdrs, line);
    }
    if (last_mod && last_mod[0]) {
        char line[192];
        snprintf(line, sizeof(line), "If-Modified-Since: %s", last_mod);
        hdrs = curl->slist_append(hdrs, line);
    }
    hdrs = curl->slist_append(hdrs, "Accept: application/rss+xml, application/xml, text/xml, application/atom+xml, text/html, */*");

    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_URL, url);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_USERAGENT, user_agent ? user_agent : APP_USER_AGENT);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_ACCEPT_ENCODING, "");
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_HTTPHEADER, hdrs);
    long eff_timeout = timeout_sec > 0 ? timeout_sec : 25L;
    long conn_timeout = eff_timeout < 12L ? eff_timeout : 12L;
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_FOLLOWLOCATION, 1L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_MAXREDIRS, 5L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_CONNECTTIMEOUT, conn_timeout);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_TIMEOUT, eff_timeout);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_NOSIGNAL, 1L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_IPRESOLVE, DYN_CURL_IPRESOLVE_V4);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_NOPROGRESS, 0L);
    dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_WRITEFUNCTION, (void *)rss_write_cb);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_WRITEDATA, &ctx);
    dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_HEADERFUNCTION, (void *)rss_header_cb);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_HEADERDATA, &ctx);
    dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_XFERINFOFUNCTION, (void *)rss_xferinfo_cb);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_XFERINFODATA, &ctx);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_SSL_VERIFYPEER, verify_tls ? 1L : 0L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_SSL_VERIFYHOST, verify_tls ? 2L : 0L);
#ifdef __mips__
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_CAPATH, "/etc/ssl/certs");
#endif

    int rc = curl->easy_perform(h);
    if (curl_rc_out)
        *curl_rc_out = rc;

    long status = 0;
    const char *eff = NULL;
    const char *ct = NULL;
    curl->easy_getinfo(h, DYN_CURLINFO_RESPONSE_CODE, &status);
    curl->easy_getinfo(h, DYN_CURLINFO_EFFECTIVE_URL, &eff);
    curl->easy_getinfo(h, DYN_CURLINFO_CONTENT_TYPE, &ct);

    memset(out, 0, sizeof(*out));
    out->status_code = (int)status;
    util_copy_str(out->etag, sizeof(out->etag), ctx.etag);
    util_copy_str(out->last_modified, sizeof(out->last_modified), ctx.last_mod);
    util_copy_str(out->content_type, sizeof(out->content_type), (ct && ct[0]) ? ct : ctx.content_type);
    util_copy_str(out->effective_url, sizeof(out->effective_url), eff ? eff : url);

    if (hdrs)
        curl->slist_free_all(hdrs);
    curl->easy_cleanup(h);

    if (fetch_aborted(&ctx)) {
        sb_free(&ctx.body);
        return RSS_ABORTED;
    }
    if (rc == DYN_CURLE_ABORTED_BY_CALLBACK) {
        sb_free(&ctx.body);
        return ctx.overflow ? RSS_ERR : RSS_ABORTED;
    }
    if (rc != DYN_CURLE_OK) {
        sb_free(&ctx.body);
        return RSS_ERR;
    }

    if (status == 304) {
        sb_free(&ctx.body);
        return RSS_NOT_MODIFIED;
    }
    if (status < 200 || status >= 300) {
        sb_free(&ctx.body);
        return RSS_ERR_HTTP;
    }
    out->body = ctx.body.data;
    out->body_len = ctx.body.len;
    return RSS_OK;
}

int rss_fetch_url_ex(const char *url, const char *etag, const char *last_mod,
                     const char *user_agent, size_t max_bytes, long timeout_sec,
                     rss_fetch_result_t *out, atomic_bool *abort_flag,
                     bool (*abort_cb)(void *), void *abort_ctx)
{
    if (!url || !url[0] || !out)
        return RSS_ERR;
    memset(out, 0, sizeof(*out));

    const dyn_curl_api_t *curl = dyn_curl_get();
    if (!curl)
        return RSS_ERR;

    char host[192] = {0};
    bool is_https = false;
    (void)util_url_extract_host(url, host, sizeof(host), NULL, &is_https);
    bool verify_tls = !(is_https && tls_host_is_broken(host));

    int curl_rc = 0;
    int r = do_curl_fetch_once(curl, url, etag, last_mod, user_agent, max_bytes,
                               timeout_sec, verify_tls, out, abort_flag,
                               abort_cb, abort_ctx, &curl_rc);
    if (r == RSS_ERR && verify_tls && is_https && dyn_curl_is_ssl_error(curl_rc)) {
        app_logf("rss", "TLS verify failed for %s (%s), retrying insecure", host, curl->easy_strerror(curl_rc));
        tls_host_mark_broken(host);
        r = do_curl_fetch_once(curl, url, etag, last_mod, user_agent, max_bytes,
                               timeout_sec, false, out, abort_flag,
                               abort_cb, abort_ctx, &curl_rc);
    }
    if (r == RSS_ERR && curl_rc != 0)
        app_logf("rss", "Fetch failed (%s): curl_rc=%d http=%d (%s)",
                 url, curl_rc, out->status_code, curl->easy_strerror(curl_rc));
    return r;
}

int rss_fetch_url(const char *url, const char *etag, const char *last_mod,
                  const char *user_agent, size_t max_bytes, long timeout_sec,
                  rss_fetch_result_t *out, atomic_bool *abort_flag)
{
    return rss_fetch_url_ex(url, etag, last_mod, user_agent, max_bytes,
                            timeout_sec, out, abort_flag, NULL, NULL);
}

/* ======================== Xiaoyuzhou fallback ======================== */

static const char *xyzfm_slug_to_podcast_id(const char *slug)
{
    if (!slug)
        return NULL;
    if (strcmp(slug, "ww7cqnybekty") == 0) return "5e280fb8418a84a0461fd076"; /* 不合时宜 */
    if (strcmp(slug, "cv4bkgpuglwp") == 0) return "5e4ee557418a84a0466737b7"; /* 忽左忽右 */
    return NULL;
}

static bool xiaoyuzhou_page_url_for_feed(const char *feed_url, char *out, size_t out_sz)
{
    char host[192];
    if (!util_url_extract_host(feed_url, host, sizeof(host), NULL, NULL))
        return false;
    if (strcasecmp(host, "feed.xyzfm.space") != 0)
        return false;
    const char *p = strstr(feed_url, "://");
    if (!p)
        return false;
    const char *slash = strchr(p + 3, '/');
    if (!slash)
        return false;
    char slug[128];
    util_copy_str(slug, sizeof(slug), slash + 1);
    char *q = strchr(slug, '?');
    if (q) *q = '\0';
    size_t n = strlen(slug);
    while (n > 0 && slug[n - 1] == '/')
        slug[--n] = '\0';
    const char *pid = xyzfm_slug_to_podcast_id(slug);
    if (!pid)
        return false;
    pthread_mutex_lock(&g_rss_lock);
    char base[256];
    util_copy_str(base, sizeof(base), g_xyz_base);
    pthread_mutex_unlock(&g_rss_lock);
    size_t bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/')
        base[--bl] = '\0';
    return snprintf(out, out_sz, "%s/podcast/%s", base, pid) < (int)out_sz;
}

int rss_parse_xiaoyuzhou_html(const char *html, size_t len,
                              char *feed_title_out, size_t title_sz,
                              pod_ep_t **eps_out, unsigned int *ep_count_out)
{
    if (!html || len == 0 || !eps_out || !ep_count_out)
        return RSS_ERR;
    *eps_out = NULL;
    *ep_count_out = 0;
    if (feed_title_out && title_sz > 0)
        feed_title_out[0] = '\0';

    /* Find <script ... id="__NEXT_DATA__" ...>...</script> */
    const char *marker = strstr(html, "__NEXT_DATA__");
    if (!marker)
        return RSS_ERR;
    const char *gt = strchr(marker, '>');
    if (!gt)
        return RSS_ERR;
    const char *jstart = gt + 1;
    const char *jend = strstr(jstart, "</script>");
    if (!jend || jend <= jstart)
        return RSS_ERR;

    mjson_val_t *root = mjson_parse(jstart, (size_t)(jend - jstart));
    if (!root)
        return RSS_ERR;

    const mjson_val_t *pod = mjson_get(mjson_get(mjson_get(root, "props"), "pageProps"), "podcast");
    if (!pod) {
        mjson_free(root);
        return RSS_ERR;
    }
    const char *ptitle = mjson_str(mjson_get(pod, "title"));
    if (feed_title_out && title_sz > 0 && ptitle && ptitle[0])
        util_copy_str(feed_title_out, title_sz, ptitle);

    const mjson_val_t *earr = mjson_get(pod, "episodes");
    size_t n = mjson_arr_len(earr);
    if (n > 60)
        n = 60;
    if (n == 0) {
        mjson_free(root);
        return RSS_ERR;
    }
    pod_ep_t *eps = calloc(n, sizeof(*eps));
    if (!eps) {
        mjson_free(root);
        return RSS_ERR;
    }
    unsigned int cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        const mjson_val_t *ep = mjson_arr_get(earr, i);
        const char *title = mjson_str(mjson_get(ep, "title"));
        const char *audio = mjson_str(mjson_get(mjson_get(ep, "enclosure"), "url"));
        if (!audio || !audio[0])
            audio = mjson_str(mjson_get(mjson_get(mjson_get(ep, "media"), "source"), "url"));
        char media_url[512];
        if ((!audio || !audio[0])) {
            const char *mkey = mjson_str(mjson_get(ep, "mediaKey"));
            if (mkey && mkey[0]) {
                while (*mkey == '/')
                    ++mkey;
                snprintf(media_url, sizeof(media_url), "https://media.xyzcdn.net/%s", mkey);
                audio = media_url;
            }
        }
        if (!title || !title[0] || !audio || !audio[0])
            continue;
        util_copy_str(eps[cnt].title, sizeof(eps[cnt].title), title);
        util_copy_str(eps[cnt].url, sizeof(eps[cnt].url), audio);
        int dur = (int)mjson_num(mjson_get(ep, "duration"), 0);
        eps[cnt].duration_sec = dur > 0 ? dur : 0;
        ++cnt;
    }
    mjson_free(root);
    if (cnt == 0) {
        free(eps);
        return RSS_ERR;
    }
    *eps_out = eps;
    *ep_count_out = cnt;
    return RSS_OK;
}

/* ======================== Streaming Expat XML parser ======================== */

static const char *local_name(const char *tag)
{
    const char *colon = strchr(tag, ':');
    return colon ? colon + 1 : tag;
}

static bool looks_audio_url_or_type(const char *href, const char *type)
{
    if (type && strncasecmp(type, "audio/", 6) == 0)
        return true;
    char ext[16];
    util_url_ext(href, ext, sizeof(ext));
    return strcmp(ext, "mp3") == 0 || strcmp(ext, "m4a") == 0 ||
           strcmp(ext, "aac") == 0 || strcmp(ext, "flac") == 0 ||
           strcmp(ext, "ogg") == 0 || strcmp(ext, "wav") == 0;
}

typedef struct {
    const char *feed_url;
    char feed_title[64];
    pod_ep_t *eps;
    unsigned int ep_count;
    unsigned int ep_cap;

    int depth;
    bool in_channel;
    bool in_feed;
    bool in_item;
    bool in_title;
    bool in_duration;
    bool in_skip;
    int skip_depth;
    int item_depth;

    strbuf_t text;
    char cur_title[160];
    char cur_audio[512];
    int cur_dur_sec;
} xml_parse_ctx_t;

static void push_episode(xml_parse_ctx_t *p)
{
    if (!p->cur_audio[0] || p->ep_count >= MAX_POD_EPS)
        return;
    if (p->ep_count == p->ep_cap) {
        unsigned int ncap = p->ep_cap ? p->ep_cap * 2 : 32;
        if (ncap > MAX_POD_EPS)
            ncap = MAX_POD_EPS;
        pod_ep_t *ne = realloc(p->eps, ncap * sizeof(pod_ep_t));
        if (!ne)
            return;
        p->eps = ne;
        p->ep_cap = ncap;
    }
    pod_ep_t *ep = &p->eps[p->ep_count++];
    memset(ep, 0, sizeof(*ep));
    util_copy_str(ep->title, sizeof(ep->title), p->cur_title[0] ? p->cur_title : "未命名单集");
    util_url_resolve(p->feed_url, p->cur_audio, ep->url, sizeof(ep->url));
    ep->duration_sec = p->cur_dur_sec > 0 ? p->cur_dur_sec : 0;
}

static void xml_start_el(void *user, const char *name, const char **atts)
{
    xml_parse_ctx_t *p = user;
    p->depth++;
    if (p->in_skip)
        return;

    const char *ln = local_name(name);
    if (strcmp(ln, "encoded") == 0 || strcmp(ln, "description") == 0 ||
        strcmp(ln, "summary") == 0 || strcmp(ln, "content") == 0) {
        /* Skip large show-notes HTML unless it is <media:content url="..."> */
        bool is_media_content = (strcmp(name, "media:content") == 0);
        if (!is_media_content) {
            p->in_skip = true;
            p->skip_depth = p->depth;
            return;
        }
    }

    if (strcmp(ln, "channel") == 0) {
        p->in_channel = true;
    } else if (strcmp(ln, "feed") == 0 && !p->in_channel) {
        p->in_feed = true;
    } else if ((strcmp(ln, "item") == 0 || strcmp(ln, "entry") == 0) && !p->in_item) {
        p->in_item = true;
        p->item_depth = p->depth;
        p->cur_title[0] = '\0';
        p->cur_audio[0] = '\0';
        p->cur_dur_sec = 0;
    } else if (p->in_item) {
        if (strcmp(ln, "title") == 0 && p->depth == p->item_depth + 1) {
            p->in_title = true;
            sb_reset(&p->text);
        } else if (strcmp(ln, "duration") == 0) {
            p->in_duration = true;
            sb_reset(&p->text);
        } else if (strcmp(ln, "enclosure") == 0) {
            const char *url = NULL;
            for (int i = 0; atts && atts[i]; i += 2) {
                if (strcasecmp(atts[i], "url") == 0)
                    url = atts[i + 1];
            }
            if (url && url[0] && !p->cur_audio[0])
                util_copy_str(p->cur_audio, sizeof(p->cur_audio), url);
        } else if (strcmp(name, "media:content") == 0) {
            const char *url = NULL, *type = NULL;
            for (int i = 0; atts && atts[i]; i += 2) {
                if (strcasecmp(atts[i], "url") == 0) url = atts[i + 1];
                else if (strcasecmp(atts[i], "type") == 0) type = atts[i + 1];
            }
            if (url && url[0] && !p->cur_audio[0] && looks_audio_url_or_type(url, type))
                util_copy_str(p->cur_audio, sizeof(p->cur_audio), url);
        } else if (strcmp(ln, "link") == 0) {
            const char *rel = NULL, *href = NULL, *type = NULL;
            for (int i = 0; atts && atts[i]; i += 2) {
                if (strcasecmp(atts[i], "rel") == 0) rel = atts[i + 1];
                else if (strcasecmp(atts[i], "href") == 0) href = atts[i + 1];
                else if (strcasecmp(atts[i], "type") == 0) type = atts[i + 1];
            }
            if (rel && strcasecmp(rel, "enclosure") == 0 && href && href[0] &&
                !p->cur_audio[0] && looks_audio_url_or_type(href, type)) {
                util_copy_str(p->cur_audio, sizeof(p->cur_audio), href);
            }
        }
    } else if ((p->in_channel || p->in_feed) && strcmp(ln, "title") == 0 && !p->feed_title[0]) {
        p->in_title = true;
        sb_reset(&p->text);
    }
}

static void xml_end_el(void *user, const char *name)
{
    xml_parse_ctx_t *p = user;
    if (p->in_skip) {
        if (p->depth == p->skip_depth)
            p->in_skip = false;
        p->depth--;
        return;
    }
    const char *ln = local_name(name);
    if (p->in_item) {
        if (p->in_title && strcmp(ln, "title") == 0) {
            p->in_title = false;
            if (p->text.data) {
                util_trim_ws(p->text.data);
                if (!p->cur_title[0])
                    util_copy_str(p->cur_title, sizeof(p->cur_title), p->text.data);
            }
        } else if (p->in_duration && strcmp(ln, "duration") == 0) {
            p->in_duration = false;
            if (p->text.data)
                p->cur_dur_sec = util_parse_duration_sec(p->text.data);
        } else if ((strcmp(ln, "item") == 0 || strcmp(ln, "entry") == 0) && p->depth == p->item_depth) {
            push_episode(p);
            p->in_item = false;
        }
    } else if (p->in_title && strcmp(ln, "title") == 0) {
        p->in_title = false;
        if (p->text.data) {
            util_trim_ws(p->text.data);
            if (!p->feed_title[0])
                util_copy_str(p->feed_title, sizeof(p->feed_title), p->text.data);
        }
    }
    p->depth--;
}

static void xml_cdata(void *user, const char *s, int len)
{
    xml_parse_ctx_t *p = user;
    if (p->in_skip || len <= 0)
        return;
    if ((p->in_title || p->in_duration) && p->text.len < 1024)
        sb_append_len(&p->text, s, (size_t)len);
}

static int xml_unknown_enc(void *data, const char *name, dyn_xml_encoding_t *info)
{
    (void)data;
    if (strcasecmp(name, "iso-8859-1") == 0 || strcasecmp(name, "latin1") == 0 ||
        strcasecmp(name, "latin-1") == 0) {
        for (int i = 0; i < 256; ++i)
            info->map[i] = i;
        info->data = NULL;
        info->convert = NULL;
        info->release = NULL;
        return DYN_XML_STATUS_OK;
    }
    return DYN_XML_STATUS_ERROR;
}

static char *detect_non_utf8_decl(const char *xml, size_t len, char *out_enc, size_t enc_sz,
                                  size_t *enc_val_off, size_t *enc_val_len)
{
    size_t scan = len < 256 ? len : 256;
    const char *decl_end = memchr(xml, '>', scan);
    if (!decl_end)
        return NULL;
    size_t dlen = (size_t)(decl_end - xml + 1);
    char head[260];
    memcpy(head, xml, dlen);
    head[dlen] = '\0';
    for (char *p = head; *p; ++p)
        *p = (char)tolower((unsigned char)*p);
    const char *ep = strstr(head, "encoding=");
    if (!ep)
        return NULL;
    ep += 9;
    char q = *ep;
    if (q != '"' && q != '\'')
        return NULL;
    ++ep;
    const char *end = strchr(ep, q);
    if (!end || end <= ep)
        return NULL;
    size_t elen = (size_t)(end - ep);
    if (elen >= enc_sz)
        return NULL;
    memcpy(out_enc, ep, elen);
    out_enc[elen] = '\0';
    if (strcmp(out_enc, "utf-8") == 0 || strcmp(out_enc, "utf8") == 0 ||
        strcmp(out_enc, "us-ascii") == 0 || strcmp(out_enc, "iso-8859-1") == 0 ||
        strcmp(out_enc, "latin1") == 0)
        return NULL;
    *enc_val_off = (size_t)(ep - head);
    *enc_val_len = elen;
    return out_enc;
}

int rss_parse_xml(const char *xml, size_t len, const char *feed_url,
                  char *feed_title_out, size_t title_sz,
                  pod_ep_t **eps_out, unsigned int *ep_count_out)
{
    if (!xml || len == 0 || !eps_out || !ep_count_out)
        return RSS_ERR;
    *eps_out = NULL;
    *ep_count_out = 0;
    if (feed_title_out && title_sz > 0)
        feed_title_out[0] = '\0';

    /* Strip UTF-8 BOM */
    if (len >= 3 && (unsigned char)xml[0] == 0xEF &&
        (unsigned char)xml[1] == 0xBB && (unsigned char)xml[2] == 0xBF) {
        xml += 3;
        len -= 3;
    }
    while (len > 0 && ((unsigned char)*xml <= ' ')) {
        ++xml;
        --len;
    }
    if (len == 0)
        return RSS_ERR;

    /* HTML page fallback (Xiaoyuzhou) */
    if ((len >= 15 && strncasecmp(xml, "<!doctype html", 14) == 0) ||
        (len >= 6 && strncasecmp(xml, "<html", 5) == 0)) {
        return rss_parse_xiaoyuzhou_html(xml, len, feed_title_out, title_sz, eps_out, ep_count_out);
    }

    char *converted = NULL;
    const char *parse_buf = xml;
    size_t parse_len = len;
    char enc_name[32];
    size_t enc_off = 0, enc_len = 0;
    if (detect_non_utf8_decl(xml, len, enc_name, sizeof(enc_name), &enc_off, &enc_len)) {
        size_t conv_len = 0;
        char *utf8 = dyn_icu_convert_to_utf8(enc_name, xml, len, &conv_len);
        if (utf8) {
            /* Replace encoding value in XML declaration with UTF-8 */
            size_t new_off = 0, new_len = 0;
            char dummy[32];
            if (detect_non_utf8_decl(utf8, conv_len, dummy, sizeof(dummy), &new_off, &new_len)) {
                strbuf_t fixed;
                sb_init(&fixed);
                sb_append_len(&fixed, utf8, new_off);
                sb_append(&fixed, "UTF-8");
                sb_append_len(&fixed, utf8 + new_off + new_len, conv_len - (new_off + new_len));
                free(utf8);
                converted = fixed.data;
                parse_buf = fixed.data;
                parse_len = fixed.len;
            } else {
                converted = utf8;
                parse_buf = utf8;
                parse_len = conv_len;
            }
        }
    }

    const dyn_expat_api_t *exp = dyn_expat_get();
    if (!exp) {
        free(converted);
        return RSS_ERR;
    }

    void *parser = exp->XML_ParserCreate(NULL);
    if (!parser) {
        free(converted);
        return RSS_ERR;
    }

    xml_parse_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.feed_url = feed_url ? feed_url : "";
    sb_init(&ctx.text);

    exp->XML_SetUserData(parser, &ctx);
    exp->XML_SetElementHandler(parser, xml_start_el, xml_end_el);
    exp->XML_SetCharacterDataHandler(parser, xml_cdata);
    exp->XML_SetUnknownEncodingHandler(parser, xml_unknown_enc, NULL);

    const size_t chunk = 32 * 1024;
    size_t off = 0;
    while (off < parse_len) {
        size_t n = parse_len - off;
        if (n > chunk)
            n = chunk;
        int is_final = (off + n == parse_len) ? 1 : 0;
        int st = exp->XML_Parse(parser, parse_buf + off, (int)n, is_final);
        off += n;
        if (st == DYN_XML_STATUS_ERROR || ctx.ep_count >= MAX_POD_EPS)
            break;
    }

    exp->XML_ParserFree(parser);
    sb_free(&ctx.text);
    free(converted);

    if (!ctx.feed_title[0] && ctx.ep_count == 0) {
        free(ctx.eps);
        return RSS_ERR;
    }
    if (feed_title_out && title_sz > 0)
        util_copy_str(feed_title_out, title_sz, ctx.feed_title[0] ? ctx.feed_title : "未命名播客");
    *eps_out = ctx.eps;
    *ep_count_out = ctx.ep_count;
    return RSS_OK;
}

/* ======================== TF Card Sync ======================== */

static const char *k_podcast_tf_header =
    "# ====================================================================\n"
    "# FiiO DISC 播客订阅列表 (TF 卡自由编辑)\n"
    "#\n"
    "# 使用说明：\n"
    "# 1. 每一行输入一个播客订阅，格式为：播客名称,RSS订阅地址\n"
    "# 2. 也可以使用标准换行格式：\n"
    "#    [播客名称]\n"
    "#    https://example.com/feed.xml\n"
    "# 3. 以井号(#)开头的行是注释，将被系统忽略。\n"
    "# 4. 保存文件后无需重启，系统将在几秒内自动加载更新。\n"
    "# ====================================================================\n\n";

static const char *k_radio_tf_header =
    "# ====================================================================\n"
    "# FiiO DISC 网络收音机电台列表 (TF 卡自由编辑)\n"
    "#\n"
    "# 使用说明：\n"
    "# 1. 每一行输入一个电台，格式为：分类,电台名称,流媒体播放地址\n"
    "# 2. 也可以按分类分组编写：\n"
    "#    [分类名称]\n"
    "#    电台名称,流媒体播放地址\n"
    "# 3. 分隔符支持英文逗号(,)、中文逗号(，)或制表符(Tab)。\n"
    "# 4. 以井号(#)开头的行是注释，将被系统忽略。\n"
    "# ====================================================================\n\n";

static void normalize_tf_delims(char *line)
{
    /* Replace UTF-8 Chinese comma U+FF0C (EF BC 8C) with ASCII ',' */
    char *r = line, *w = line;
    while (*r) {
        if ((unsigned char)r[0] == 0xEF && (unsigned char)r[1] == 0xBC && (unsigned char)r[2] == 0x8C) {
            *w++ = ',';
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

static bool parse_tf_podcasts(const char *content, store_podcast_meta_t **out_arr, unsigned int *out_count)
{
    *out_arr = NULL;
    *out_count = 0;
    if (!content)
        return false;
    char *dup = strdup(content);
    if (!dup)
        return false;
    store_podcast_meta_t *arr = calloc(MAX_POD_FEEDS, sizeof(*arr));
    if (!arr) {
        free(dup);
        return false;
    }
    unsigned int cnt = 0;
    char cur_title[64] = {0};
    char *line = dup;
    while (line && *line && cnt < MAX_POD_FEEDS) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        util_trim_ws(line);
        if (line[0] == '\0' || line[0] == '#') {
            line = nl ? nl + 1 : NULL;
            continue;
        }
        if (line[0] == '[') {
            char *rb = strrchr(line, ']');
            if (rb && rb > line + 1) {
                *rb = '\0';
                util_copy_str(cur_title, sizeof(cur_title), line + 1);
                util_trim_ws(cur_title);
            }
            line = nl ? nl + 1 : NULL;
            continue;
        }
        normalize_tf_delims(line);
        if (util_url_is_http(line)) {
            util_copy_str(arr[cnt].title, sizeof(arr[cnt].title), cur_title[0] ? cur_title : "未命名播客");
            util_copy_str(arr[cnt].url, sizeof(arr[cnt].url), line);
            util_fnv1a_64_hex(line, strlen(line), arr[cnt].id);
            ++cnt;
            cur_title[0] = '\0';
        } else {
            char *sep = strchr(line, ',');
            if (!sep) sep = strchr(line, '\t');
            if (sep) {
                *sep = '\0';
                char *u = sep + 1;
                util_trim_ws(line);
                util_trim_ws(u);
                if (util_url_is_http(u)) {
                    util_copy_str(arr[cnt].title, sizeof(arr[cnt].title), line[0] ? line : "未命名播客");
                    util_copy_str(arr[cnt].url, sizeof(arr[cnt].url), u);
                    util_fnv1a_64_hex(u, strlen(u), arr[cnt].id);
                    ++cnt;
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(dup);
    if (cnt == 0) {
        free(arr);
        return false;
    }
    *out_arr = arr;
    *out_count = cnt;
    return true;
}

static bool parse_tf_radios(const char *content, store_station_t **out_arr, unsigned int *out_count)
{
    *out_arr = NULL;
    *out_count = 0;
    if (!content)
        return false;
    char *dup = strdup(content);
    if (!dup)
        return false;
    unsigned int cap = 64;
    unsigned int max_cnt = MAX_RADIO_TOTAL;
    store_station_t *arr = calloc(cap, sizeof(*arr));
    if (!arr) {
        free(dup);
        return false;
    }
    unsigned int cnt = 0;
    char cur_cat[48] = "网络电台";
    char *line = dup;
    while (line && *line && cnt < max_cnt) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        util_trim_ws(line);
        if (line[0] == '\0' || line[0] == '#') {
            line = nl ? nl + 1 : NULL;
            continue;
        }
        if (line[0] == '[') {
            char *rb = strrchr(line, ']');
            if (rb && rb > line + 1) {
                *rb = '\0';
                util_copy_str(cur_cat, sizeof(cur_cat), line + 1);
                util_trim_ws(cur_cat);
            }
            line = nl ? nl + 1 : NULL;
            continue;
        }
        normalize_tf_delims(line);
        /* Split into up to 3 fields by ',' or '\t' */
        char *f[3] = {0};
        int nf = 0;
        char *p = line;
        while (nf < 3 && p) {
            f[nf++] = p;
            if (nf == 3)
                break;
            char *sep = strchr(p, ',');
            char *tab = strchr(p, '\t');
            if (sep && tab) sep = (sep < tab) ? sep : tab;
            else if (!sep) sep = tab;
            if (!sep)
                break;
            *sep = '\0';
            p = sep + 1;
        }
        for (int i = 0; i < nf; ++i)
            util_trim_ws(f[i]);
        if ((nf == 3 && f[1][0] && util_url_is_http(f[2])) ||
            (nf == 2 && f[0][0] && util_url_is_http(f[1]))) {
            if (cnt >= cap) {
                unsigned int ncap = cap * 2U;
                if (ncap > max_cnt)
                    ncap = max_cnt;
                store_station_t *narr = realloc(arr, (size_t)ncap * sizeof(*arr));
                if (!narr)
                    break;
                memset(narr + cap, 0, (size_t)(ncap - cap) * sizeof(*narr));
                arr = narr;
                cap = ncap;
            }
            if (nf == 3) {
                util_copy_str(arr[cnt].category, sizeof(arr[cnt].category), f[0][0] ? f[0] : "网络电台");
                util_copy_str(arr[cnt].name, sizeof(arr[cnt].name), f[1]);
                util_copy_str(arr[cnt].url, sizeof(arr[cnt].url), f[2]);
            } else {
                util_copy_str(arr[cnt].category, sizeof(arr[cnt].category), cur_cat[0] ? cur_cat : "网络电台");
                util_copy_str(arr[cnt].name, sizeof(arr[cnt].name), f[0]);
                util_copy_str(arr[cnt].url, sizeof(arr[cnt].url), f[1]);
            }
            ++cnt;
        }
        line = nl ? nl + 1 : NULL;
    }
    free(dup);
    if (cnt == 0) {
        free(arr);
        return false;
    }
    *out_arr = arr;
    *out_count = cnt;
    return true;
}

static char *build_podcasts_tf_content(void)
{
    store_podcast_meta_t *items = NULL;
    unsigned int cnt = 0;
    store_list_podcast_meta(&items, &cnt);
    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, k_podcast_tf_header);
    const store_podcast_meta_t *src = (cnt > 0 && items) ? items : store_default_podcasts();
    unsigned int n = (cnt > 0 && items) ? cnt : store_default_podcast_count();
    for (unsigned int i = 0; i < n; ++i) {
        if (src[i].title[0] && src[i].url[0])
            sb_appendf(&sb, "%s,%s\n", src[i].title, src[i].url);
    }
    free(items);
    return sb.data;
}

static char *build_radios_tf_content(void)
{
    store_station_t *items = NULL;
    unsigned int cnt = 0;
    store_list_stations(&items, &cnt);
    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, k_radio_tf_header);
    const store_station_t *src = (cnt > 0 && items) ? items : store_default_stations();
    unsigned int n = (cnt > 0 && items) ? cnt : store_default_station_count();
    for (unsigned int i = 0; i < n; ++i) {
        if (src[i].name[0] && src[i].url[0])
            sb_appendf(&sb, "%s,%s,%s\n", src[i].category[0] ? src[i].category : "网络电台",
                       src[i].name, src[i].url);
    }
    free(items);
    return sb.data;
}

bool rss_sync_tf_once(const char *mount_dir, bool first_run,
                      bool *feeds_changed, bool *radios_changed)
{
    if (feeds_changed) *feeds_changed = false;
    if (radios_changed) *radios_changed = false;
    if (!mount_dir || !mount_dir[0])
        return false;

    char ppath[PATH_MAX + 64], rpath[PATH_MAX + 64];
    snprintf(ppath, sizeof(ppath), "%s/podcasts.txt", mount_dir);
    snprintf(rpath, sizeof(rpath), "%s/radios.txt", mount_dir);

    struct stat st;
    if (stat(ppath, &st) != 0) {
        char *tmpl = build_podcasts_tf_content();
        if (tmpl) {
            if (util_write_file_atomic(ppath, tmpl, strlen(tmpl))) {
                char hex[17];
                util_fnv1a_64_hex(tmpl, strlen(tmpl), hex);
                store_kv_set("tf_podcasts_hash", hex);
            }
            free(tmpl);
        }
    } else {
        char last_hash[32] = {0};
        store_kv_get("tf_podcasts_hash", last_hash, sizeof(last_hash));
        size_t len = 0;
        char *raw = util_read_file_alloc(ppath, &len, 512 * 1024);
        if (raw) {
            char cur_hash[17];
            util_fnv1a_64_hex(raw, len, cur_hash);
            bool should_import = (last_hash[0] == '\0' && first_run) ||
                                 (last_hash[0] != '\0' && strcmp(cur_hash, last_hash) != 0);
            if (should_import) {
                store_podcast_meta_t *parsed = NULL;
                unsigned int pcnt = 0;
                if (parse_tf_podcasts(raw, &parsed, &pcnt)) {
                    store_replace_podcasts_preserve_cache(parsed, pcnt);
                    store_kv_set("tf_podcasts_hash", cur_hash);
                    if (feeds_changed) *feeds_changed = true;
                    app_logf("rss", "Imported %u podcasts from TF podcasts.txt", pcnt);
                    free(parsed);
                }
            } else if (last_hash[0] == '\0') {
                char *tmpl = build_podcasts_tf_content();
                if (tmpl) {
                    if (util_write_file_atomic(ppath, tmpl, strlen(tmpl))) {
                        char hex[17];
                        util_fnv1a_64_hex(tmpl, strlen(tmpl), hex);
                        store_kv_set("tf_podcasts_hash", hex);
                    }
                    free(tmpl);
                }
            }
            free(raw);
        }
        if (stat(ppath, &st) == 0)
            g_last_pod_tf_mtime = st.st_mtime;
    }

    if (stat(rpath, &st) != 0) {
        char *tmpl = build_radios_tf_content();
        if (tmpl) {
            if (util_write_file_atomic(rpath, tmpl, strlen(tmpl))) {
                char hex[17];
                util_fnv1a_64_hex(tmpl, strlen(tmpl), hex);
                store_kv_set("tf_radios_hash", hex);
            }
            free(tmpl);
        }
    } else {
        char last_hash[32] = {0};
        store_kv_get("tf_radios_hash", last_hash, sizeof(last_hash));
        size_t len = 0;
        char *raw = util_read_file_alloc(rpath, &len, 512 * 1024);
        if (raw) {
            char cur_hash[17];
            util_fnv1a_64_hex(raw, len, cur_hash);
            bool should_import = (last_hash[0] == '\0' && first_run) ||
                                 (last_hash[0] != '\0' && strcmp(cur_hash, last_hash) != 0);
            if (should_import) {
                store_station_t *parsed = NULL;
                unsigned int scnt = 0;
                if (parse_tf_radios(raw, &parsed, &scnt)) {
                    store_replace_stations(parsed, scnt);
                    store_kv_set("tf_radios_hash", cur_hash);
                    if (radios_changed) *radios_changed = true;
                    app_logf("rss", "Imported %u radio stations from TF radios.txt", scnt);
                    free(parsed);
                }
            } else if (last_hash[0] == '\0') {
                char *tmpl = build_radios_tf_content();
                if (tmpl) {
                    if (util_write_file_atomic(rpath, tmpl, strlen(tmpl))) {
                        char hex[17];
                        util_fnv1a_64_hex(tmpl, strlen(tmpl), hex);
                        store_kv_set("tf_radios_hash", hex);
                    }
                    free(tmpl);
                }
            }
            free(raw);
        }
        if (stat(rpath, &st) == 0)
            g_last_rad_tf_mtime = st.st_mtime;
    }

    return true;
}

/* ======================== Streaming libcurl + Expat XML fetch ======================== */

enum {
    STREAM_XML_SNIFF = 0,
    STREAM_XML_EXPAT = 1,
    STREAM_XML_BUFFERED = 2
};

typedef struct {
    const char *feed_url;
    int http_status;
    char etag[128];
    char last_mod[128];
    char content_type[128];
    atomic_bool *abort_flag;
    bool (*abort_cb)(void *);
    void *abort_ctx;

    strbuf_t head;
    int mode;
    const dyn_expat_api_t *exp;
    void *parser;
    xml_parse_ctx_t xctx;
    bool reached_cap;
    bool xml_err;
    bool overflow;
} stream_xml_ctx_t;

static inline bool stream_xml_aborted(const stream_xml_ctx_t *ctx)
{
    if (!ctx)
        return false;
    if (ctx->abort_flag && atomic_load(ctx->abort_flag))
        return true;
    if (ctx->abort_cb && ctx->abort_cb(ctx->abort_ctx))
        return true;
    return false;
}

static size_t stream_xml_header_cb(char *buf, size_t size, size_t nitems, void *userdata)
{
    stream_xml_ctx_t *ctx = userdata;
    size_t len = size * nitems;
    if (len >= 5 && strncasecmp(buf, "HTTP/", 5) == 0) {
        ctx->etag[0] = '\0';
        ctx->last_mod[0] = '\0';
        ctx->content_type[0] = '\0';
        ctx->http_status = 0;
        const char *sp = memchr(buf, ' ', len);
        if (sp && (size_t)(sp - buf + 1) < len)
            ctx->http_status = atoi(sp + 1);
        return len;
    }
    if (len >= 5 && strncasecmp(buf, "etag:", 5) == 0) {
        char tmp[128];
        size_t cp = (len - 5 < sizeof(tmp) - 1) ? len - 5 : sizeof(tmp) - 1;
        memcpy(tmp, buf + 5, cp);
        tmp[cp] = '\0';
        util_trim_ws(tmp);
        util_copy_str(ctx->etag, sizeof(ctx->etag), tmp);
    } else if (len >= 14 && strncasecmp(buf, "last-modified:", 14) == 0) {
        char tmp[128];
        size_t cp = (len - 14 < sizeof(tmp) - 1) ? len - 14 : sizeof(tmp) - 1;
        memcpy(tmp, buf + 14, cp);
        tmp[cp] = '\0';
        util_trim_ws(tmp);
        util_copy_str(ctx->last_mod, sizeof(ctx->last_mod), tmp);
    } else if (len >= 13 && strncasecmp(buf, "content-type:", 13) == 0) {
        char tmp[128];
        size_t cp = (len - 13 < sizeof(tmp) - 1) ? len - 13 : sizeof(tmp) - 1;
        memcpy(tmp, buf + 13, cp);
        tmp[cp] = '\0';
        util_trim_ws(tmp);
        util_copy_str(ctx->content_type, sizeof(ctx->content_type), tmp);
    }
    return len;
}

static size_t stream_xml_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    stream_xml_ctx_t *ctx = userdata;
    if (stream_xml_aborted(ctx))
        return 0;
    size_t total = size * nmemb;
    if (total == 0)
        return 0;
    if (ctx->http_status >= 300 || (ctx->http_status != 0 && ctx->http_status < 200))
        return total;

    if (ctx->mode == STREAM_XML_SNIFF) {
        if (ctx->head.len + total > RSS_MAX_BODY_BYTES) {
            ctx->overflow = true;
            return 0;
        }
        if (!sb_append_len(&ctx->head, ptr, total))
            return 0;
        if (ctx->head.len < 512)
            return total;

        const char *s = ctx->head.data;
        size_t slen = ctx->head.len;
        if (slen >= 3 && (unsigned char)s[0] == 0xEF &&
            (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) {
            s += 3;
            slen -= 3;
        }
        while (slen > 0 && (unsigned char)*s <= ' ') {
            ++s;
            --slen;
        }
        if (slen == 0)
            return total;

        char enc_name[32];
        size_t enc_off = 0, enc_len = 0;
        bool is_html = (slen >= 14 && strncasecmp(s, "<!doctype html", 14) == 0) ||
                       (slen >= 5 && strncasecmp(s, "<html", 5) == 0);
        bool non_utf8 = detect_non_utf8_decl(s, slen, enc_name, sizeof(enc_name), &enc_off, &enc_len) != NULL;
        if (is_html || non_utf8) {
            ctx->mode = STREAM_XML_BUFFERED;
            return total;
        }

        const dyn_expat_api_t *exp = dyn_expat_get();
        void *parser = exp ? exp->XML_ParserCreate(NULL) : NULL;
        if (!exp || !parser) {
            if (parser && exp)
                exp->XML_ParserFree(parser);
            ctx->mode = STREAM_XML_BUFFERED;
            return total;
        }

        ctx->exp = exp;
        ctx->parser = parser;
        memset(&ctx->xctx, 0, sizeof(ctx->xctx));
        ctx->xctx.feed_url = ctx->feed_url ? ctx->feed_url : "";
        sb_init(&ctx->xctx.text);
        exp->XML_SetUserData(parser, &ctx->xctx);
        exp->XML_SetElementHandler(parser, xml_start_el, xml_end_el);
        exp->XML_SetCharacterDataHandler(parser, xml_cdata);
        exp->XML_SetUnknownEncodingHandler(parser, xml_unknown_enc, NULL);
        ctx->mode = STREAM_XML_EXPAT;

        int st = exp->XML_Parse(parser, s, (int)slen, 0);
        sb_free(&ctx->head);
        if (ctx->xctx.ep_count >= MAX_POD_EPS) {
            ctx->reached_cap = true;
            return 0;
        }
        if (st == DYN_XML_STATUS_ERROR) {
            ctx->xml_err = true;
            return 0;
        }
        return total;
    }

    if (ctx->mode == STREAM_XML_EXPAT) {
        int st = ctx->exp->XML_Parse(ctx->parser, ptr, (int)total, 0);
        if (ctx->xctx.ep_count >= MAX_POD_EPS) {
            ctx->reached_cap = true;
            return 0;
        }
        if (st == DYN_XML_STATUS_ERROR) {
            ctx->xml_err = true;
            return 0;
        }
        return total;
    }

    /* STREAM_XML_BUFFERED */
    if (ctx->head.len + total > RSS_MAX_BODY_BYTES) {
        ctx->overflow = true;
        return 0;
    }
    if (!sb_append_len(&ctx->head, ptr, total))
        return 0;
    return total;
}

static int stream_xml_xferinfo_cb(void *clientp, int64_t dltotal, int64_t dlnow,
                                  int64_t ultotal, int64_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    return stream_xml_aborted((const stream_xml_ctx_t *)clientp) ? 1 : 0;
}

static void stream_xml_ctx_cleanup(stream_xml_ctx_t *ctx, bool free_eps)
{
    if (ctx->parser && ctx->exp) {
        ctx->exp->XML_ParserFree(ctx->parser);
        ctx->parser = NULL;
    }
    sb_free(&ctx->xctx.text);
    sb_free(&ctx->head);
    if (free_eps) {
        free(ctx->xctx.eps);
        ctx->xctx.eps = NULL;
        ctx->xctx.ep_count = 0;
        ctx->xctx.ep_cap = 0;
    }
}

static int do_stream_xml_once(const dyn_curl_api_t *curl, const char *url,
                              const char *etag, const char *last_mod,
                              long timeout_sec, bool verify_tls,
                              char *feed_title_out, size_t title_sz,
                              pod_ep_t **eps_out, unsigned int *ep_count_out,
                              char *etag_out, size_t etag_sz,
                              char *lm_out, size_t lm_sz,
                              int *http_status_out, int *curl_rc_out,
                              atomic_bool *abort_flag,
                              bool (*abort_cb)(void *), void *abort_ctx)
{
    void *h = curl->easy_init();
    if (!h)
        return RSS_ERR;

    stream_xml_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.feed_url = url;
    ctx.abort_flag = abort_flag;
    ctx.abort_cb = abort_cb;
    ctx.abort_ctx = abort_ctx;
    sb_init(&ctx.head);

    void *hdrs = NULL;
    if (etag && etag[0]) {
        char line[192];
        snprintf(line, sizeof(line), "If-None-Match: %s", etag);
        hdrs = curl->slist_append(hdrs, line);
    }
    if (last_mod && last_mod[0]) {
        char line[192];
        snprintf(line, sizeof(line), "If-Modified-Since: %s", last_mod);
        hdrs = curl->slist_append(hdrs, line);
    }
    hdrs = curl->slist_append(hdrs, "Accept: application/rss+xml, application/xml, text/xml, application/atom+xml, text/html, */*");

    long eff_timeout = timeout_sec > 0 ? timeout_sec : 25L;
    long conn_timeout = eff_timeout < 12L ? eff_timeout : 12L;
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_URL, url);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_USERAGENT, APP_USER_AGENT);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_ACCEPT_ENCODING, "");
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_HTTPHEADER, hdrs);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_FOLLOWLOCATION, 1L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_MAXREDIRS, 5L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_CONNECTTIMEOUT, conn_timeout);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_TIMEOUT, eff_timeout);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_NOSIGNAL, 1L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_IPRESOLVE, DYN_CURL_IPRESOLVE_V4);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_NOPROGRESS, 0L);
    dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_WRITEFUNCTION, (void *)stream_xml_write_cb);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_WRITEDATA, &ctx);
    dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_HEADERFUNCTION, (void *)stream_xml_header_cb);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_HEADERDATA, &ctx);
    dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_XFERINFOFUNCTION, (void *)stream_xml_xferinfo_cb);
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_XFERINFODATA, &ctx);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_SSL_VERIFYPEER, verify_tls ? 1L : 0L);
    dyn_curl_setopt_long(curl, h, DYN_CURLOPT_SSL_VERIFYHOST, verify_tls ? 2L : 0L);
#ifdef __mips__
    dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_CAPATH, "/etc/ssl/certs");
#endif

    int rc = curl->easy_perform(h);
    if (curl_rc_out)
        *curl_rc_out = rc;

    long status = 0;
    curl->easy_getinfo(h, DYN_CURLINFO_RESPONSE_CODE, &status);
    if (http_status_out)
        *http_status_out = (int)status;
    if (etag_out && etag_sz > 0)
        util_copy_str(etag_out, etag_sz, ctx.etag);
    if (lm_out && lm_sz > 0)
        util_copy_str(lm_out, lm_sz, ctx.last_mod);

    if (hdrs)
        curl->slist_free_all(hdrs);
    curl->easy_cleanup(h);

    if (stream_xml_aborted(&ctx)) {
        stream_xml_ctx_cleanup(&ctx, true);
        return RSS_ABORTED;
    }

    if (ctx.reached_cap && ctx.xctx.ep_count > 0) {
        if (feed_title_out && title_sz > 0)
            util_copy_str(feed_title_out, title_sz,
                          ctx.xctx.feed_title[0] ? ctx.xctx.feed_title : "未命名播客");
        *eps_out = ctx.xctx.eps;
        *ep_count_out = ctx.xctx.ep_count;
        stream_xml_ctx_cleanup(&ctx, false);
        return RSS_OK;
    }

    if (status == 304) {
        stream_xml_ctx_cleanup(&ctx, true);
        return RSS_NOT_MODIFIED;
    }

    if (ctx.mode == STREAM_XML_EXPAT) {
        if (rc == DYN_CURLE_OK && !ctx.xml_err && ctx.parser && ctx.exp)
            (void)ctx.exp->XML_Parse(ctx.parser, "", 0, 1);
        if (ctx.xctx.ep_count > 0) {
            if (feed_title_out && title_sz > 0)
                util_copy_str(feed_title_out, title_sz,
                              ctx.xctx.feed_title[0] ? ctx.xctx.feed_title : "未命名播客");
            *eps_out = ctx.xctx.eps;
            *ep_count_out = ctx.xctx.ep_count;
            stream_xml_ctx_cleanup(&ctx, false);
            return RSS_OK;
        }
        stream_xml_ctx_cleanup(&ctx, true);
        return (status >= 200 && status < 300) ? RSS_ERR : RSS_ERR_HTTP;
    }

    if (rc == DYN_CURLE_ABORTED_BY_CALLBACK) {
        bool ov = ctx.overflow;
        stream_xml_ctx_cleanup(&ctx, true);
        return ov ? RSS_ERR : RSS_ABORTED;
    }
    if (rc != DYN_CURLE_OK) {
        stream_xml_ctx_cleanup(&ctx, true);
        return RSS_ERR;
    }
    if (status < 200 || status >= 300) {
        stream_xml_ctx_cleanup(&ctx, true);
        return RSS_ERR_HTTP;
    }

    int prc = RSS_ERR;
    if (ctx.head.data && ctx.head.len > 0) {
        prc = rss_parse_xml(ctx.head.data, ctx.head.len, url,
                            feed_title_out, title_sz, eps_out, ep_count_out);
    }
    stream_xml_ctx_cleanup(&ctx, true);
    return prc;
}

static int rss_stream_fetch_xml(const char *url, const char *etag, const char *last_mod,
                                long timeout_sec,
                                char *feed_title_out, size_t title_sz,
                                pod_ep_t **eps_out, unsigned int *ep_count_out,
                                char *etag_out, size_t etag_sz,
                                char *lm_out, size_t lm_sz,
                                int *http_status_out,
                                atomic_bool *abort_flag,
                                bool (*abort_cb)(void *), void *abort_ctx)
{
    if (feed_title_out && title_sz > 0) feed_title_out[0] = '\0';
    if (eps_out) *eps_out = NULL;
    if (ep_count_out) *ep_count_out = 0;
    if (etag_out && etag_sz > 0) etag_out[0] = '\0';
    if (lm_out && lm_sz > 0) lm_out[0] = '\0';
    if (http_status_out) *http_status_out = 0;

    const dyn_curl_api_t *curl = dyn_curl_get();
    if (!curl || !url || !url[0])
        return RSS_ERR;

    char host[192] = {0};
    bool is_https = false;
    (void)util_url_extract_host(url, host, sizeof(host), NULL, &is_https);
    bool verify_tls = !(is_https && tls_host_is_broken(host));

    int curl_rc = 0;
    int status = 0;
    int r = do_stream_xml_once(curl, url, etag, last_mod, timeout_sec, verify_tls,
                               feed_title_out, title_sz, eps_out, ep_count_out,
                               etag_out, etag_sz, lm_out, lm_sz, &status, &curl_rc,
                               abort_flag, abort_cb, abort_ctx);
    if (r == RSS_ERR && verify_tls && is_https && dyn_curl_is_ssl_error(curl_rc)) {
        app_logf("rss", "TLS verify failed for %s (%s), retrying insecure",
                 host, curl->easy_strerror(curl_rc));
        tls_host_mark_broken(host);
        r = do_stream_xml_once(curl, url, etag, last_mod, timeout_sec, false,
                               feed_title_out, title_sz, eps_out, ep_count_out,
                               etag_out, etag_sz, lm_out, lm_sz, &status, &curl_rc,
                               abort_flag, abort_cb, abort_ctx);
    }
    if (http_status_out)
        *http_status_out = status;
    if (r == RSS_ERR && curl_rc != 0 && curl_rc != 23)
        app_logf("rss", "Stream fetch failed (%s): curl_rc=%d http=%d (%s)",
                 url, curl_rc, status, curl->easy_strerror(curl_rc));
    return r;
}

/* ======================== Apple iTunes episode lookup ======================== */

static bool is_numeric_itunes_id(const char *s)
{
    if (!s || !s[0])
        return false;
    size_t len = strlen(s);
    if (len < 6 || len > 20)
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (!isdigit((unsigned char)s[i]))
            return false;
    }
    return true;
}

static void extract_itunes_id_str(const mjson_val_t *v, char *out, size_t out_sz)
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

int rss_parse_itunes_episodes_json(const char *json, size_t len,
                                   rss_itunes_meta_t *meta_out,
                                   pod_ep_t **eps_out,
                                   unsigned int *ep_count_out)
{
    if (meta_out) memset(meta_out, 0, sizeof(*meta_out));
    if (eps_out) *eps_out = NULL;
    if (ep_count_out) *ep_count_out = 0;
    if (!json || len == 0)
        return RSS_ERR;

    mjson_val_t *root = mjson_parse(json, len);
    if (!root || root->type != MJSON_OBJECT) {
        mjson_free(root);
        return RSS_ERR;
    }

    const mjson_val_t *results = mjson_get(root, "results");
    size_t n = mjson_arr_len(results);
    if (n == 0) {
        mjson_free(root);
        return RSS_ERR;
    }

    pod_ep_t *eps = NULL;
    unsigned int ecnt = 0;
    unsigned int ecap = 0;
    bool got_meta = false;

    for (size_t i = 0; i < n; ++i) {
        const mjson_val_t *it = mjson_arr_get(results, i);
        if (!it || it->type != MJSON_OBJECT)
            continue;
        const char *wtype = mjson_str(mjson_get(it, "wrapperType"));
        const char *ep_url = mjson_str(mjson_get(it, "episodeUrl"));
        const char *feed_url = mjson_str(mjson_get(it, "feedUrl"));

        if ((wtype && strcmp(wtype, "collection") == 0) ||
            (feed_url && util_url_is_http(feed_url) && (!ep_url || !ep_url[0]))) {
            if (meta_out && !got_meta) {
                extract_itunes_id_str(mjson_get(it, "collectionId"), meta_out->itunes_id, sizeof(meta_out->itunes_id));
                const char *cname = mjson_str(mjson_get(it, "collectionName"));
                const char *artist = mjson_str(mjson_get(it, "artistName"));
                const char *genre = mjson_str(mjson_get(it, "primaryGenreName"));
                util_copy_str(meta_out->title, sizeof(meta_out->title), cname ? cname : "");
                util_copy_str(meta_out->author, sizeof(meta_out->author), artist ? artist : "");
                util_copy_str(meta_out->genre, sizeof(meta_out->genre), genre ? genre : "");
                if (feed_url && util_url_is_http(feed_url))
                    util_copy_str(meta_out->feed_url, sizeof(meta_out->feed_url), feed_url);
                meta_out->ep_count = (int)mjson_num(mjson_get(it, "trackCount"), 0);
                got_meta = true;
            }
            continue;
        }

        if (eps_out && ep_count_out && ecnt < MAX_POD_EPS &&
            ((wtype && strcmp(wtype, "podcastEpisode") == 0) || (ep_url && ep_url[0]))) {
            const char *tname = mjson_str(mjson_get(it, "trackName"));
            if (!tname || !tname[0] || !ep_url || !util_url_is_http(ep_url))
                continue;
            if (ecnt == ecap) {
                unsigned int ncap = ecap ? ecap * 2U : 32U;
                if (ncap > MAX_POD_EPS)
                    ncap = MAX_POD_EPS;
                pod_ep_t *ne = realloc(eps, (size_t)ncap * sizeof(*ne));
                if (!ne)
                    break;
                eps = ne;
                ecap = ncap;
            }
            memset(&eps[ecnt], 0, sizeof(eps[ecnt]));
            util_copy_str(eps[ecnt].title, sizeof(eps[ecnt].title), tname);
            util_copy_str(eps[ecnt].url, sizeof(eps[ecnt].url), ep_url);
            double ms = mjson_num(mjson_get(it, "trackTimeMillis"), 0);
            eps[ecnt].duration_sec = ms > 0 ? (int)(ms / 1000.0) : 0;
            ++ecnt;
        }
    }

    mjson_free(root);
    if (ecnt > 0 && eps_out && ep_count_out) {
        *eps_out = eps;
        *ep_count_out = ecnt;
        return RSS_OK;
    }
    free(eps);
    if (meta_out && meta_out->feed_url[0])
        return RSS_OK;
    return RSS_ERR;
}

int rss_fetch_itunes_episodes(const char *itunes_id,
                              rss_itunes_meta_t *meta_out,
                              pod_ep_t **eps_out,
                              unsigned int *ep_count_out,
                              long timeout_sec,
                              atomic_bool *abort_flag,
                              bool (*abort_cb)(void *), void *abort_ctx)
{
    if (meta_out) memset(meta_out, 0, sizeof(*meta_out));
    if (eps_out) *eps_out = NULL;
    if (ep_count_out) *ep_count_out = 0;
    if (!itunes_id || !itunes_id[0])
        return RSS_ERR;

    pthread_mutex_lock(&g_rss_lock);
    char base[256];
    util_copy_str(base, sizeof(base), g_itunes_base);
    pthread_mutex_unlock(&g_rss_lock);

    char url[512];
    snprintf(url, sizeof(url),
             "%s/lookup?id=%s&country=cn&media=podcast&entity=podcastEpisode&limit=100",
             base, itunes_id);

    rss_fetch_result_t res;
    int rc = rss_fetch_url_ex(url, NULL, NULL, APP_USER_AGENT,
                              2U * 1024U * 1024U, timeout_sec > 0 ? timeout_sec : 12L,
                              &res, abort_flag, abort_cb, abort_ctx);
    if (rc == RSS_ABORTED) {
        rss_fetch_result_free(&res);
        return RSS_ABORTED;
    }
    if (rc != RSS_OK || !res.body || res.body_len == 0) {
        rss_fetch_result_free(&res);
        return (rc == RSS_ERR_HTTP) ? RSS_ERR_HTTP : RSS_ERR;
    }
    int prc = rss_parse_itunes_episodes_json(res.body, res.body_len,
                                             meta_out, eps_out, ep_count_out);
    rss_fetch_result_free(&res);
    return prc;
}

/* ======================== Single-feed fetch & parse ======================== */

int rss_fetch_and_parse_feed(const char *feed_url,
                             char *feed_title_out, size_t title_sz,
                             pod_ep_t **eps_out, unsigned int *ep_count_out,
                             char *etag_out, size_t etag_sz,
                             char *last_mod_out, size_t lm_sz,
                             bool *used_xyz_fallback_out,
                             long timeout_sec,
                             atomic_bool *abort_flag,
                             bool (*abort_cb)(void *), void *abort_ctx)
{
    if (feed_title_out && title_sz > 0) feed_title_out[0] = '\0';
    if (eps_out) *eps_out = NULL;
    if (ep_count_out) *ep_count_out = 0;
    if (etag_out && etag_sz > 0) etag_out[0] = '\0';
    if (last_mod_out && lm_sz > 0) last_mod_out[0] = '\0';
    if (used_xyz_fallback_out) *used_xyz_fallback_out = false;
    if (!feed_url || !feed_url[0] || !eps_out || !ep_count_out)
        return RSS_ERR;

    long eff_to = timeout_sec > 0 ? timeout_sec : 25L;
    char parsed_title[64] = {0};
    char etag[128] = {0};
    char lm[128] = {0};
    pod_ep_t *eps = NULL;
    unsigned int ep_count = 0;
    int status = 0;

    int rc = rss_stream_fetch_xml(feed_url, NULL, NULL, eff_to,
                                  parsed_title, sizeof(parsed_title),
                                  &eps, &ep_count,
                                  etag, sizeof(etag), lm, sizeof(lm),
                                  &status, abort_flag, abort_cb, abort_ctx);
    if (rc == RSS_ABORTED) {
        free(eps);
        return RSS_ABORTED;
    }

    bool used_xyz_fallback = false;
    if (rc != RSS_OK || ep_count == 0) {
        free(eps);
        eps = NULL;
        ep_count = 0;
        char xyz_url[512];
        if (xiaoyuzhou_page_url_for_feed(feed_url, xyz_url, sizeof(xyz_url))) {
            rss_fetch_result_t hres;
            int hrc = rss_fetch_url_ex(xyz_url, NULL, NULL,
                                       "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/126.0.0.0 Safari/537.36",
                                       RSS_MAX_BODY_BYTES, eff_to, &hres, abort_flag,
                                       abort_cb, abort_ctx);
            if (hrc == RSS_ABORTED) {
                rss_fetch_result_free(&hres);
                return RSS_ABORTED;
            }
            if (hrc == RSS_OK && hres.body && hres.body_len > 0) {
                if (rss_parse_xiaoyuzhou_html(hres.body, hres.body_len,
                                              parsed_title, sizeof(parsed_title),
                                              &eps, &ep_count) == RSS_OK && ep_count > 0) {
                    used_xyz_fallback = true;
                    rc = RSS_OK;
                }
            }
            rss_fetch_result_free(&hres);
        }
    }

    if (rc == RSS_OK && ep_count > 0) {
        if (feed_title_out && title_sz > 0)
            util_copy_str(feed_title_out, title_sz, parsed_title);
        if (etag_out && etag_sz > 0 && !used_xyz_fallback)
            util_copy_str(etag_out, etag_sz, etag);
        if (last_mod_out && lm_sz > 0 && !used_xyz_fallback)
            util_copy_str(last_mod_out, lm_sz, lm);
        if (used_xyz_fallback_out)
            *used_xyz_fallback_out = used_xyz_fallback;
        *eps_out = eps;
        *ep_count_out = ep_count;
        return RSS_OK;
    }

    free(eps);
    return (rc == RSS_ERR_HTTP) ? RSS_ERR_HTTP : RSS_ERR;
}

bool rss_sync_export_podcasts_tf_now(const char *mount_dir)
{
    if (!mount_dir || !mount_dir[0])
        return false;
    char *content = build_podcasts_tf_content();
    if (!content)
        return false;
    char ppath[PATH_MAX + 64];
    snprintf(ppath, sizeof(ppath), "%s/podcasts.txt", mount_dir);
    bool ok = util_write_file_atomic(ppath, content, strlen(content));
    if (ok) {
        char hex[17];
        util_fnv1a_64_hex(content, strlen(content), hex);
        store_kv_set("tf_podcasts_hash", hex);
        struct stat st;
        if (stat(ppath, &st) == 0) {
            pthread_mutex_lock(&g_rss_lock);
            g_last_pod_tf_mtime = st.st_mtime;
            pthread_mutex_unlock(&g_rss_lock);
        }
        app_logf("rss", "Exported podcasts.txt to TF card (hash=%s)", hex);
    }
    free(content);
    return ok;
}

void rss_sync_request_export_podcasts_tf(void)
{
    pthread_mutex_lock(&g_rss_lock);
    g_rss_export_pod_tf_req = true;
    pthread_cond_broadcast(&g_rss_cond);
    pthread_mutex_unlock(&g_rss_lock);
}

/* ======================== Background sync thread ======================== */

static bool refresh_all_feeds(bool force)
{
    store_podcast_meta_t *metas = NULL;
    unsigned int mcnt = 0;
    if (!store_list_podcast_meta(&metas, &mcnt) || mcnt == 0) {
        free(metas);
        return false;
    }

    bool any_changed = false;
    unsigned int updated_cnt = 0;
    unsigned int failed_cnt = 0;
    for (unsigned int i = 0; i < mcnt && !atomic_load(&g_rss_stop); ++i) {
        const char *etag = force ? NULL : metas[i].etag;
        const char *lm = force ? NULL : metas[i].last_modified;
        char parsed_title[64] = {0};
        char out_etag[128] = {0};
        char out_lm[128] = {0};
        pod_ep_t *eps = NULL;
        unsigned int ep_count = 0;
        int status = 0;

        int rc = rss_stream_fetch_xml(metas[i].url, etag, lm, 25L,
                                      parsed_title, sizeof(parsed_title),
                                      &eps, &ep_count,
                                      out_etag, sizeof(out_etag),
                                      out_lm, sizeof(out_lm),
                                      &status, &g_rss_stop, NULL, NULL);
        if (rc == RSS_ABORTED) {
            free(eps);
            break;
        }
        if (rc == RSS_NOT_MODIFIED) {
            store_update_feed_validated(metas[i].url, out_etag, out_lm, (int64_t)time(NULL));
            free(eps);
        } else {
            bool used_fallback = false;
            if (rc != RSS_OK || ep_count == 0) {
                free(eps);
                eps = NULL;
                ep_count = 0;
                char xyz_url[512];
                if (xiaoyuzhou_page_url_for_feed(metas[i].url, xyz_url, sizeof(xyz_url))) {
                    rss_fetch_result_t hres;
                    int hrc = rss_fetch_url(xyz_url, NULL, NULL,
                                            "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/126.0.0.0 Safari/537.36",
                                            RSS_MAX_BODY_BYTES, 25L, &hres, &g_rss_stop);
                    if (hrc == RSS_OK && hres.body && hres.body_len > 0) {
                        if (rss_parse_xiaoyuzhou_html(hres.body, hres.body_len,
                                                      parsed_title, sizeof(parsed_title),
                                                      &eps, &ep_count) == RSS_OK && ep_count > 0) {
                            used_fallback = true;
                            rc = RSS_OK;
                        }
                    }
                    rss_fetch_result_free(&hres);
                }
            }
            if ((rc != RSS_OK || ep_count == 0) && is_numeric_itunes_id(metas[i].id)) {
                free(eps);
                eps = NULL;
                ep_count = 0;
                if (rss_fetch_itunes_episodes(metas[i].id, NULL, &eps, &ep_count,
                                              15L, &g_rss_stop, NULL, NULL) == RSS_OK && ep_count > 0) {
                    used_fallback = true;
                    rc = RSS_OK;
                }
            }
            if (rc == RSS_OK && ep_count > 0) {
                const char *title = parsed_title[0] ? parsed_title : metas[i].title;
                store_save_feed_episodes(metas[i].url, title,
                                         used_fallback ? "" : out_etag,
                                         used_fallback ? "" : out_lm,
                                         (int64_t)time(NULL), eps, ep_count);
                any_changed = true;
                ++updated_cnt;
            } else {
                ++failed_cnt;
                app_logf("rss", "Refresh failed: %s (rc=%d, status=%d)", metas[i].url, rc, status);
            }
            free(eps);
        }

        /* Pace between feeds (1s) so Wi-Fi stays responsive for streaming. */
        if (i + 1 < mcnt && !atomic_load(&g_rss_stop)) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_mutex_lock(&g_rss_lock);
            if (!atomic_load(&g_rss_stop))
                pthread_cond_timedwait(&g_rss_cond, &g_rss_lock, &ts);
            pthread_mutex_unlock(&g_rss_lock);
        }
    }
    free(metas);
    if (updated_cnt > 0 || failed_cnt > 0)
        app_logf("rss", "Refresh summary: total=%u updated=%u failed=%u", mcnt, updated_cnt, failed_cnt);
    return any_changed;
}

static void *rss_worker_main(void *arg)
{
    (void)arg;
    char mount[PATH_MAX];
    bool initial_refresh_done = false;
    uint64_t last_refresh_ms = 0;
    uint64_t last_tf_check_ms = 0;

    if (get_tf_mount(mount, sizeof(mount))) {
        bool fc = false, rc = false;
        rss_sync_tf_once(mount, false, &fc, &rc);
        if ((fc || rc) && g_on_change)
            g_on_change(fc, rc);
    }

    while (!atomic_load(&g_rss_stop)) {
        uint64_t now = util_mono_ms();
        bool do_refresh = false;
        bool force = false;
        bool do_export_pod = false;

        pthread_mutex_lock(&g_rss_lock);
        if (g_rss_refresh_req) {
            g_rss_refresh_req = false;
            do_refresh = true;
            force = true;
        }
        if (g_rss_export_pod_tf_req) {
            g_rss_export_pod_tf_req = false;
            do_export_pod = true;
        }
        pthread_mutex_unlock(&g_rss_lock);

        /* Export pending UI subscribe/unsubscribe BEFORE checking TF mtime. */
        if (do_export_pod && get_tf_mount(mount, sizeof(mount)))
            rss_sync_export_podcasts_tf_now(mount);

        bool wifi_up = false;
        app_get_wifi_state(NULL, &wifi_up, NULL, 0, NULL, 0);
        if (!do_refresh && wifi_up) {
            if (!initial_refresh_done || (now - last_refresh_ms) >= RSS_REFRESH_INTERVAL_MS)
                do_refresh = true;
        }

        if (do_refresh) {
            initial_refresh_done = true;
            last_refresh_ms = util_mono_ms();
            bool changed = refresh_all_feeds(force);
            if (changed && g_on_change)
                g_on_change(true, false);
            if (force && !changed && g_on_change)
                g_on_change(true, false);
        }

        /* Re-check pending export if subscribe occurred during refresh_all_feeds. */
        pthread_mutex_lock(&g_rss_lock);
        if (g_rss_export_pod_tf_req) {
            g_rss_export_pod_tf_req = false;
            do_export_pod = true;
        } else {
            do_export_pod = false;
        }
        pthread_mutex_unlock(&g_rss_lock);
        if (do_export_pod && get_tf_mount(mount, sizeof(mount)))
            rss_sync_export_podcasts_tf_now(mount);

        if ((util_mono_ms() - last_tf_check_ms) >= RSS_TF_CHECK_INTERVAL_MS) {
            last_tf_check_ms = util_mono_ms();
            if (get_tf_mount(mount, sizeof(mount))) {
                struct stat ps, rs;
                char pp[PATH_MAX + 64], rp[PATH_MAX + 64];
                snprintf(pp, sizeof(pp), "%s/podcasts.txt", mount);
                snprintf(rp, sizeof(rp), "%s/radios.txt", mount);
                bool pmod = (stat(pp, &ps) == 0 && ps.st_mtime != g_last_pod_tf_mtime);
                bool rmod = (stat(rp, &rs) == 0 && rs.st_mtime != g_last_rad_tf_mtime);
                if (pmod || rmod) {
                    bool fc = false, rc = false;
                    rss_sync_tf_once(mount, false, &fc, &rc);
                    if ((fc || rc) && g_on_change)
                        g_on_change(fc, rc);
                }
            }
        }

        pthread_mutex_lock(&g_rss_lock);
        if (!atomic_load(&g_rss_stop) && !g_rss_refresh_req && !g_rss_export_pod_tf_req) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 2;
            pthread_cond_timedwait(&g_rss_cond, &g_rss_lock, &ts);
        }
        pthread_mutex_unlock(&g_rss_lock);
    }
    return NULL;
}

int rss_sync_start(rss_catalog_cb on_change)
{
    pthread_mutex_lock(&g_rss_lock);
    if (g_rss_running) {
        pthread_mutex_unlock(&g_rss_lock);
        return 0;
    }
    g_on_change = on_change;
    atomic_store(&g_rss_stop, false);
    g_rss_refresh_req = false;
    g_rss_export_pod_tf_req = false;
    if (pthread_create(&g_rss_thread, NULL, rss_worker_main, NULL) != 0) {
        pthread_mutex_unlock(&g_rss_lock);
        return -1;
    }
    g_rss_running = true;
    pthread_mutex_unlock(&g_rss_lock);
    return 0;
}

void rss_sync_stop(void)
{
    pthread_mutex_lock(&g_rss_lock);
    if (!g_rss_running) {
        pthread_mutex_unlock(&g_rss_lock);
        return;
    }
    atomic_store(&g_rss_stop, true);
    pthread_cond_broadcast(&g_rss_cond);
    pthread_mutex_unlock(&g_rss_lock);

    pthread_join(g_rss_thread, NULL);
    pthread_mutex_lock(&g_rss_lock);
    g_rss_running = false;
    pthread_mutex_unlock(&g_rss_lock);
}

void rss_sync_request_refresh(void)
{
    pthread_mutex_lock(&g_rss_lock);
    g_rss_refresh_req = true;
    pthread_cond_broadcast(&g_rss_cond);
    pthread_mutex_unlock(&g_rss_lock);
}
