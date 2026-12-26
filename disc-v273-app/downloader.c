#include "downloader.h"

#include "app.h"
#include "dyn_libs.h"
#include "store.h"
#include "util.h"
#include "version.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum {
    DT_QUEUED = 0,
    DT_RUNNING,
    DT_PAUSED,
    DT_DONE,
    DT_FAILED
} dl_state_e;

typedef struct {
    char feed[64];
    char title[160];
    char url[512];
    char dest_path[PATH_MAX];
    char part_path[PATH_MAX];
    dl_state_e state;
    int pct;
    int64_t written;
    int64_t total_bytes;
    char detail[64];
    bool cancel_req;
} dl_job_t;

static pthread_mutex_t g_dl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_dl_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_dl_thread;
static bool g_dl_running;
static atomic_bool g_dl_stop;
static atomic_bool g_playback_active;
static atomic_int g_limit_kbps = 512;

static downloader_update_cb g_on_update;
static char g_data_dir[PATH_MAX];
static char g_root_override[PATH_MAX];

static dl_job_t g_jobs[MAX_DL_TASKS];
static unsigned int g_job_count;
static int g_active_idx = -1;

static offline_list_t g_offline_cache;
static bool g_offline_dirty;
static dl_status_t g_status_cache;
static bool g_status_dirty;

void downloader_set_download_root(const char *root_dir)
{
    pthread_mutex_lock(&g_dl_lock);
    util_copy_str(g_root_override, sizeof(g_root_override), root_dir ? root_dir : "");
    pthread_mutex_unlock(&g_dl_lock);
}

static void get_download_root(char *out, size_t out_sz)
{
    pthread_mutex_lock(&g_dl_lock);
    if (g_root_override[0]) {
        util_copy_str(out, out_sz, g_root_override);
        pthread_mutex_unlock(&g_dl_lock);
        return;
    }
    char data_dir[PATH_MAX];
    util_copy_str(data_dir, sizeof(data_dir), g_data_dir);
    pthread_mutex_unlock(&g_dl_lock);

    if (util_tf_mounted())
        snprintf(out, out_sz, "%s/流媒体下载/播客", APP_TF_ROOT);
    else
        snprintf(out, out_sz, "%s/downloads/播客", data_dir);
}

static const char *job_state_str(dl_state_e st)
{
    switch (st) {
    case DT_QUEUED:  return "queued";
    case DT_RUNNING: return "downloading";
    case DT_PAUSED:  return "paused";
    case DT_DONE:    return "done";
    case DT_FAILED:  return "failed";
    default:         return "idle";
    }
}

static void format_size(int64_t bytes, char *out, size_t out_sz)
{
    if (bytes >= 1024 * 1024)
        snprintf(out, out_sz, "%.1fMB", (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024)
        snprintf(out, out_sz, "%lldKB", (long long)(bytes / 1024));
    else
        snprintf(out, out_sz, "%lldB", (long long)bytes);
}

static bool is_audio_file(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || dot[1] == '\0')
        return false;
    return strcasecmp(dot, ".mp3") == 0 || strcasecmp(dot, ".m4a") == 0 ||
           strcasecmp(dot, ".aac") == 0 || strcasecmp(dot, ".flac") == 0 ||
           strcasecmp(dot, ".ogg") == 0 || strcasecmp(dot, ".wav") == 0;
}

static void build_dest_paths(const char *root, const char *feed, const char *title,
                             const char *url, char *dest, size_t dest_sz,
                             char *part, size_t part_sz)
{
    char sfeed[96], stitle[160], ext[16];
    util_sanitize_filename(feed && feed[0] ? feed : "播客", sfeed, sizeof(sfeed));
    util_sanitize_filename(title && title[0] ? title : "未命名", stitle, sizeof(stitle));
    util_url_ext(url, ext, sizeof(ext));
    if (!ext[0] || (strcmp(ext, "mp3") != 0 && strcmp(ext, "m4a") != 0 &&
                    strcmp(ext, "aac") != 0 && strcmp(ext, "flac") != 0 &&
                    strcmp(ext, "ogg") != 0 && strcmp(ext, "wav") != 0)) {
        util_copy_str(ext, sizeof(ext), "mp3");
    }
    char dir[PATH_MAX + 128];
    snprintf(dir, sizeof(dir), "%s/%s", root, sfeed);
    util_mkdir_p(dir);
    if (snprintf(dest, dest_sz, "%s/%s.%s", dir, stitle, ext) >= (int)dest_sz)
        dest[dest_sz - 1] = '\0';
    if (snprintf(part, part_sz, "%s.part", dest) >= (int)part_sz)
        part[part_sz - 1] = '\0';
}

static void rebuild_status_locked(void)
{
    dl_status_t next;
    memset(&next, 0, sizeof(next));
    int active = 0, done = 0, failed = 0, cur_pct = 0;
    const char *cur_title = "";
    bool any_running = false;
    bool any_paused = false;
    for (unsigned int i = 0; i < g_job_count && next.task_count < MAX_DL_TASKS; ++i) {
        const dl_job_t *j = &g_jobs[i];
        dl_task_t *t = &next.tasks[next.task_count++];
        util_copy_str(t->status, sizeof(t->status), job_state_str(j->state));
        t->pct = j->pct;
        util_copy_str(t->feed, sizeof(t->feed), j->feed);
        util_copy_str(t->title, sizeof(t->title), j->title);
        util_copy_str(t->detail, sizeof(t->detail), j->detail);
        if (j->state == DT_RUNNING) {
            ++active;
            any_running = true;
            cur_pct = j->pct;
            cur_title = j->title;
        } else if (j->state == DT_QUEUED) {
            ++active;
        } else if (j->state == DT_PAUSED) {
            any_paused = true;
        } else if (j->state == DT_DONE) {
            ++done;
        } else if (j->state == DT_FAILED) {
            ++failed;
        }
    }
    next.active = active;
    next.done = done;
    next.failed = failed;
    next.pct = cur_pct;
    next.offline_count = (int)g_offline_cache.count;
    util_copy_str(next.cur_title, sizeof(next.cur_title), cur_title);
    if (any_running)
        util_copy_str(next.state, sizeof(next.state), "downloading");
    else if (active > 0)
        util_copy_str(next.state, sizeof(next.state), "queued");
    else if (any_paused)
        util_copy_str(next.state, sizeof(next.state), "paused");
    else
        util_copy_str(next.state, sizeof(next.state), "idle");

    g_status_cache = next;
    g_status_dirty = true;
}

static void scan_offline_dir(const char *root)
{
    offline_item_t *items = calloc(MAX_DOWNLOADS, sizeof(*items));
    if (!items)
        return;
    unsigned int cnt = 0;

    DIR *d = opendir(root);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && cnt < MAX_DOWNLOADS) {
            if (ent->d_name[0] == '.')
                continue;
            char fdir[PATH_MAX + 260];
            snprintf(fdir, sizeof(fdir), "%s/%s", root, ent->d_name);
            struct stat st;
            if (stat(fdir, &st) != 0)
                continue;
            if (S_ISDIR(st.st_mode)) {
                DIR *sd = opendir(fdir);
                if (!sd)
                    continue;
                struct dirent *sent;
                while ((sent = readdir(sd)) != NULL && cnt < MAX_DOWNLOADS) {
                    if (sent->d_name[0] == '.' || !is_audio_file(sent->d_name))
                        continue;
                    char fpath[PATH_MAX + 520];
                    snprintf(fpath, sizeof(fpath), "%s/%s", fdir, sent->d_name);
                    struct stat fst;
                    if (stat(fpath, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size == 0)
                        continue;
                    offline_item_t *it = &items[cnt++];
                    char stem[160];
                    util_copy_str(stem, sizeof(stem), sent->d_name);
                    char *dot = strrchr(stem, '.');
                    if (dot) *dot = '\0';
                    util_copy_str(it->title, sizeof(it->title), stem);
                    util_copy_str(it->feed, sizeof(it->feed), ent->d_name);
                    util_copy_str(it->path, sizeof(it->path), fpath);
                    format_size((int64_t)fst.st_size, it->size, sizeof(it->size));
                }
                closedir(sd);
            } else if (S_ISREG(st.st_mode) && is_audio_file(ent->d_name) && st.st_size > 0) {
                offline_item_t *it = &items[cnt++];
                char stem[160];
                util_copy_str(stem, sizeof(stem), ent->d_name);
                char *dot = strrchr(stem, '.');
                if (dot) *dot = '\0';
                util_copy_str(it->title, sizeof(it->title), stem);
                util_copy_str(it->feed, sizeof(it->feed), "离线播客");
                util_copy_str(it->path, sizeof(it->path), fdir);
                format_size((int64_t)st.st_size, it->size, sizeof(it->size));
            }
        }
        closedir(d);
    }

    pthread_mutex_lock(&g_dl_lock);
    free(g_offline_cache.items);
    g_offline_cache.items = (cnt > 0) ? items : NULL;
    g_offline_cache.count = cnt;
    if (cnt == 0)
        free(items);
    g_offline_dirty = true;
    rebuild_status_locked();
    downloader_update_cb cb = g_on_update;
    pthread_mutex_unlock(&g_dl_lock);
    if (cb)
        cb(true, true);
}

bool downloader_find_local_file(const char *feed_title, const char *ep_title,
                                const char *url, char *out_path, size_t out_sz)
{
    if (!out_path || out_sz == 0)
        return false;
    out_path[0] = '\0';
    char sfeed[96], stitle[160];
    util_sanitize_filename(feed_title ? feed_title : "", sfeed, sizeof(sfeed));
    util_sanitize_filename(ep_title ? ep_title : "", stitle, sizeof(stitle));

    pthread_mutex_lock(&g_dl_lock);
    bool found = false;
    for (unsigned int i = 0; i < g_offline_cache.count; ++i) {
        const offline_item_t *it = &g_offline_cache.items[i];
        if (url && url[0] && it->url[0] && strcmp(it->url, url) == 0) {
            util_copy_str(out_path, out_sz, it->path);
            found = true;
            break;
        }
        if (stitle[0] && strcasecmp(it->title, stitle) == 0 &&
            (!sfeed[0] || strcasecmp(it->feed, sfeed) == 0)) {
            util_copy_str(out_path, out_sz, it->path);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_dl_lock);

    if (found) {
        struct stat st;
        if (stat(out_path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
            return true;
        out_path[0] = '\0';
    }
    return false;
}

/* ======================== Transfer worker ======================== */

typedef struct {
    int job_idx;
    FILE *fp;
    const char *part_path;
    int64_t resume_offset;
    int64_t written;
    int64_t total_bytes;
    int http_status;
    bool opened;
    uint64_t bucket_start_ms;
    int64_t bucket_bytes;
    uint64_t last_ui_ms;
} dl_xfer_ctx_t;

static bool job_should_abort(int idx)
{
    if (atomic_load(&g_dl_stop))
        return true;
    pthread_mutex_lock(&g_dl_lock);
    bool abort = (idx < 0 || (unsigned int)idx >= g_job_count || g_jobs[idx].cancel_req);
    pthread_mutex_unlock(&g_dl_lock);
    return abort;
}

static void throttle_sleep(dl_xfer_ctx_t *ctx, size_t nbytes)
{
    if (!atomic_load(&g_playback_active)) {
        ctx->bucket_start_ms = util_mono_ms();
        ctx->bucket_bytes = 0;
        return;
    }
    int limit_kbps = atomic_load(&g_limit_kbps);
    if (limit_kbps <= 0) {
        ctx->bucket_start_ms = util_mono_ms();
        ctx->bucket_bytes = 0;
        return;
    }
    int64_t limit_bps = (int64_t)limit_kbps * 1024;
    uint64_t now = util_mono_ms();
    if (ctx->bucket_start_ms == 0 || now - ctx->bucket_start_ms > 2000ULL) {
        ctx->bucket_start_ms = now;
        ctx->bucket_bytes = 0;
    }
    ctx->bucket_bytes += (int64_t)nbytes;
    uint64_t want_ms = (uint64_t)((ctx->bucket_bytes * 1000LL) / limit_bps);
    while (!job_should_abort(ctx->job_idx) && atomic_load(&g_playback_active)) {
        uint64_t elapsed = util_mono_ms() - ctx->bucket_start_ms;
        if (elapsed >= want_ms)
            break;
        uint64_t diff = want_ms - elapsed;
        if (diff > 50ULL) diff = 50ULL;
        usleep((useconds_t)(diff * 1000ULL));
        /* Check if limit was changed mid-sleep */
        if (atomic_load(&g_limit_kbps) != limit_kbps)
            break;
    }
}

static size_t dl_header_cb(char *buf, size_t size, size_t nitems, void *userdata)
{
    dl_xfer_ctx_t *ctx = userdata;
    size_t len = size * nitems;
    if (len >= 5 && strncasecmp(buf, "HTTP/", 5) == 0) {
        int code = 0;
        if (sscanf(buf, "HTTP/%*d.%*d %d", &code) == 1)
            ctx->http_status = code;
        return len;
    }
    if (ctx->http_status == 206 && len >= 14 && strncasecmp(buf, "content-range:", 14) == 0) {
        const char *slash = memchr(buf + 14, '/', len - 14);
        if (slash && slash + 1 < buf + len) {
            long long total = strtoll(slash + 1, NULL, 10);
            if (total > 0)
                ctx->total_bytes = (int64_t)total;
        }
    } else if (ctx->http_status == 200 && len >= 15 && strncasecmp(buf, "content-length:", 15) == 0) {
        long long cl = strtoll(buf + 15, NULL, 10);
        if (cl > 0)
            ctx->total_bytes = (int64_t)cl;
    }
    return len;
}

static size_t dl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    dl_xfer_ctx_t *ctx = userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    if (job_should_abort(ctx->job_idx))
        return 0;
    if (!ctx->opened) {
        bool append = (ctx->resume_offset > 0 && ctx->http_status == 206);
        if (!append && ctx->resume_offset > 0) {
            /* Server ignored Range header (returned 200): restart cleanly from 0 */
            ctx->resume_offset = 0;
            ctx->written = 0;
        }
        ctx->fp = fopen(ctx->part_path, append ? "ab" : "wb");
        if (!ctx->fp)
            return 0;
        ctx->opened = true;
    }
    if (fwrite(ptr, 1, n, ctx->fp) != n)
        return 0;
    ctx->written += (int64_t)n;
    throttle_sleep(ctx, n);

    uint64_t now = util_mono_ms();
    if (now - ctx->last_ui_ms >= 350ULL) {
        ctx->last_ui_ms = now;
        int pct = 0;
        if (ctx->total_bytes > 0) {
            pct = (int)((ctx->written * 100LL) / ctx->total_bytes);
            if (pct > 99) pct = 99;
        }
        pthread_mutex_lock(&g_dl_lock);
        if (ctx->job_idx >= 0 && (unsigned int)ctx->job_idx < g_job_count) {
            dl_job_t *j = &g_jobs[ctx->job_idx];
            j->written = ctx->written;
            j->total_bytes = ctx->total_bytes;
            j->pct = pct;
            char wb[24], tb[24];
            format_size(ctx->written, wb, sizeof(wb));
            if (ctx->total_bytes > 0) {
                format_size(ctx->total_bytes, tb, sizeof(tb));
                snprintf(j->detail, sizeof(j->detail), "%s/%s", wb, tb);
            } else {
                util_copy_str(j->detail, sizeof(j->detail), wb);
            }
            rebuild_status_locked();
        }
        downloader_update_cb cb = g_on_update;
        pthread_mutex_unlock(&g_dl_lock);
        if (cb)
            cb(false, true);
    }
    return n;
}

static int dl_xferinfo_cb(void *clientp, int64_t dltotal, int64_t dlnow,
                          int64_t ultotal, int64_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    dl_xfer_ctx_t *ctx = clientp;
    return job_should_abort(ctx->job_idx) ? 1 : 0;
}

static int run_download_job(int idx, const char *url, const char *dest_path,
                            const char *part_path, int64_t *out_written, int64_t *out_total)
{
    const dyn_curl_api_t *curl = dyn_curl_get();
    if (!curl)
        return DYN_CURLE_SSL_CONNECT_ERROR;

    char unwrapped[1024];
    const char *target = util_url_unwrap_redirect(url, unwrapped, sizeof(unwrapped)) ? unwrapped : url;

    struct stat pst;
    int64_t resume_off = 0;
    if (stat(part_path, &pst) == 0 && S_ISREG(pst.st_mode) && pst.st_size > 0)
        resume_off = (int64_t)pst.st_size;

    char host[192] = {0};
    bool is_https = false;
    (void)util_url_extract_host(target, host, sizeof(host), NULL, &is_https);
    bool verify_tls = !(is_https && tls_host_is_broken(host));

    for (int attempt = 0; attempt < 2; ++attempt) {
        void *h = curl->easy_init();
        if (!h)
            return -1;
        dl_xfer_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.job_idx = idx;
        ctx.part_path = part_path;
        ctx.resume_offset = resume_off;
        ctx.written = resume_off;
        ctx.last_ui_ms = util_mono_ms();

        dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_URL, target);
        dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_USERAGENT, APP_USER_AGENT);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_FOLLOWLOCATION, 1L);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_MAXREDIRS, 6L);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_CONNECTTIMEOUT, 15L);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_LOW_SPEED_LIMIT, 1024L);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_LOW_SPEED_TIME, 25L);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_NOSIGNAL, 1L);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_IPRESOLVE, DYN_CURL_IPRESOLVE_V4);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_NOPROGRESS, 0L);
        dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_WRITEFUNCTION, (void *)dl_write_cb);
        dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_WRITEDATA, &ctx);
        dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_HEADERFUNCTION, (void *)dl_header_cb);
        dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_HEADERDATA, &ctx);
        dyn_curl_setopt_fn(curl, h, DYN_CURLOPT_XFERINFOFUNCTION, (void *)dl_xferinfo_cb);
        dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_XFERINFODATA, &ctx);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_SSL_VERIFYPEER, verify_tls ? 1L : 0L);
        dyn_curl_setopt_long(curl, h, DYN_CURLOPT_SSL_VERIFYHOST, verify_tls ? 2L : 0L);
#ifdef __mips__
        dyn_curl_setopt_ptr(curl, h, DYN_CURLOPT_CAPATH, "/etc/ssl/certs");
#endif
        if (resume_off > 0)
            dyn_curl_setopt_off(curl, h, DYN_CURLOPT_RESUME_FROM_LARGE, resume_off);

        int rc = curl->easy_perform(h);
        long status = 0;
        curl->easy_getinfo(h, DYN_CURLINFO_RESPONSE_CODE, &status);
        curl->easy_cleanup(h);

        if (ctx.fp) {
            fflush(ctx.fp);
            fclose(ctx.fp);
            ctx.fp = NULL;
        }
        *out_written = ctx.written;
        *out_total = ctx.total_bytes;

        if (attempt == 0 && verify_tls && is_https && dyn_curl_is_ssl_error(rc)) {
            tls_host_mark_broken(host);
            verify_tls = false;
            continue;
        }
        if (job_should_abort(idx))
            return DYN_CURLE_ABORTED_BY_CALLBACK;
        if (rc == DYN_CURLE_OK && (status == 200 || status == 206 || status == 416)) {
            if (status == 416 && resume_off > 0) {
                /* Already completely downloaded on disk */
            }
            if (rename(part_path, dest_path) != 0)
                return -1;
            return 0;
        }
        return rc != 0 ? rc : (int)status;
    }
    return -1;
}

static void *dl_worker_main(void *arg)
{
    (void)arg;
    char root[PATH_MAX];
    get_download_root(root, sizeof(root));
    scan_offline_dir(root);

    for (;;) {
        int idx = -1;
        char url[512] = {0}, dest[PATH_MAX] = {0}, part[PATH_MAX] = {0};

        pthread_mutex_lock(&g_dl_lock);
        while (!atomic_load(&g_dl_stop)) {
            for (unsigned int i = 0; i < g_job_count; ++i) {
                if (g_jobs[i].state == DT_QUEUED) {
                    idx = (int)i;
                    break;
                }
            }
            if (idx >= 0)
                break;
            g_active_idx = -1;
            pthread_cond_wait(&g_dl_cond, &g_dl_lock);
        }
        if (atomic_load(&g_dl_stop)) {
            pthread_mutex_unlock(&g_dl_lock);
            break;
        }
        g_active_idx = idx;
        g_jobs[idx].state = DT_RUNNING;
        g_jobs[idx].cancel_req = false;
        util_copy_str(url, sizeof(url), g_jobs[idx].url);
        util_copy_str(dest, sizeof(dest), g_jobs[idx].dest_path);
        util_copy_str(part, sizeof(part), g_jobs[idx].part_path);
        rebuild_status_locked();
        downloader_update_cb cb = g_on_update;
        pthread_mutex_unlock(&g_dl_lock);
        if (cb)
            cb(false, true);

        int64_t written = 0, total = 0;
        int rc = run_download_job(idx, url, dest, part, &written, &total);

        pthread_mutex_lock(&g_dl_lock);
        g_active_idx = -1;
        if (idx >= 0 && (unsigned int)idx < g_job_count) {
            dl_job_t *j = &g_jobs[idx];
            j->written = written;
            j->total_bytes = total;
            if (rc == 0) {
                j->state = DT_DONE;
                j->pct = 100;
                format_size(written, j->detail, sizeof(j->detail));
            } else if (rc == DYN_CURLE_ABORTED_BY_CALLBACK || j->cancel_req || atomic_load(&g_dl_stop)) {
                if (j->state == DT_RUNNING)
                    j->state = DT_PAUSED;
            } else {
                j->state = DT_FAILED;
                snprintf(j->detail, sizeof(j->detail), "err=%d", rc);
            }
            j->cancel_req = false;
        }
        rebuild_status_locked();
        cb = g_on_update;
        pthread_mutex_unlock(&g_dl_lock);

        if (rc == 0) {
            get_download_root(root, sizeof(root));
            scan_offline_dir(root);
        } else if (cb) {
            cb(false, true);
        }
    }
    return NULL;
}

/* ======================== Public API ======================== */

int downloader_start(const char *data_dir, downloader_update_cb on_update)
{
    pthread_mutex_lock(&g_dl_lock);
    if (g_dl_running) {
        pthread_mutex_unlock(&g_dl_lock);
        return 0;
    }
    util_copy_str(g_data_dir, sizeof(g_data_dir), data_dir ? data_dir : ".");
    g_on_update = on_update;
    atomic_store(&g_dl_stop, false);
    atomic_store(&g_limit_kbps, store_get_dl_limit_kbps());
    memset(&g_status_cache, 0, sizeof(g_status_cache));
    util_copy_str(g_status_cache.state, sizeof(g_status_cache.state), "idle");
    g_status_cache.offline_count = -1;
    if (pthread_create(&g_dl_thread, NULL, dl_worker_main, NULL) != 0) {
        pthread_mutex_unlock(&g_dl_lock);
        return -1;
    }
    g_dl_running = true;
    pthread_mutex_unlock(&g_dl_lock);
    return 0;
}

void downloader_stop(void)
{
    pthread_mutex_lock(&g_dl_lock);
    if (!g_dl_running) {
        pthread_mutex_unlock(&g_dl_lock);
        return;
    }
    atomic_store(&g_dl_stop, true);
    if (g_active_idx >= 0 && (unsigned int)g_active_idx < g_job_count)
        g_jobs[g_active_idx].cancel_req = true;
    pthread_cond_broadcast(&g_dl_cond);
    pthread_mutex_unlock(&g_dl_lock);

    pthread_join(g_dl_thread, NULL);

    pthread_mutex_lock(&g_dl_lock);
    g_dl_running = false;
    free(g_offline_cache.items);
    g_offline_cache.items = NULL;
    g_offline_cache.count = 0;
    pthread_mutex_unlock(&g_dl_lock);
}

void downloader_set_playback_active(bool active)
{
    atomic_store(&g_playback_active, active);
}

void downloader_set_limit_kbps(int kbps)
{
    if (kbps < 0) kbps = 0;
    if (kbps > 8192) kbps = 8192;
    atomic_store(&g_limit_kbps, kbps);
    store_set_dl_limit_kbps(kbps);
}

int downloader_get_limit_kbps(void)
{
    return atomic_load(&g_limit_kbps);
}

static int find_job_locked(const char *feed, const char *title)
{
    for (unsigned int i = 0; i < g_job_count; ++i) {
        if (strcmp(g_jobs[i].title, title ? title : "") == 0 &&
            (!feed || !feed[0] || strcmp(g_jobs[i].feed, feed) == 0))
            return (int)i;
    }
    return -1;
}

static void enqueue_one_locked(const char *root, const char *feed, const char *title, const char *url)
{
    if (!title || !title[0] || !url || !util_url_is_http(url))
        return;
    int existing = find_job_locked(feed, title);
    if (existing >= 0) {
        g_jobs[existing].state = DT_QUEUED;
        g_jobs[existing].cancel_req = false;
        util_copy_str(g_jobs[existing].url, sizeof(g_jobs[existing].url), url);
        return;
    }
    if (g_job_count >= MAX_DL_TASKS) {
        /* Evict oldest completed/failed task if full */
        int evict = -1;
        for (unsigned int i = 0; i < g_job_count; ++i) {
            if (g_jobs[i].state == DT_DONE || g_jobs[i].state == DT_FAILED) {
                evict = (int)i;
                break;
            }
        }
        if (evict < 0)
            return;
        if ((unsigned int)evict + 1 < g_job_count)
            memmove(&g_jobs[evict], &g_jobs[evict + 1], (g_job_count - 1 - (unsigned int)evict) * sizeof(dl_job_t));
        --g_job_count;
        if (g_active_idx > evict)
            --g_active_idx;
    }
    dl_job_t *j = &g_jobs[g_job_count++];
    memset(j, 0, sizeof(*j));
    util_copy_str(j->feed, sizeof(j->feed), feed ? feed : "");
    util_copy_str(j->title, sizeof(j->title), title);
    util_copy_str(j->url, sizeof(j->url), url);
    build_dest_paths(root, j->feed, j->title, j->url,
                     j->dest_path, sizeof(j->dest_path),
                     j->part_path, sizeof(j->part_path));
    j->state = DT_QUEUED;
}

void downloader_enqueue(const char *feed, const char *title, const char *url)
{
    char root[PATH_MAX];
    get_download_root(root, sizeof(root));
    pthread_mutex_lock(&g_dl_lock);
    enqueue_one_locked(root, feed, title, url);
    rebuild_status_locked();
    pthread_cond_broadcast(&g_dl_cond);
    downloader_update_cb cb = g_on_update;
    pthread_mutex_unlock(&g_dl_lock);
    if (cb)
        cb(false, true);
}

void downloader_enqueue_batch(const char *feed, const pod_ep_t *eps,
                              const bool *selected, unsigned int count)
{
    if (!eps || !selected || count == 0)
        return;
    char root[PATH_MAX];
    get_download_root(root, sizeof(root));
    pthread_mutex_lock(&g_dl_lock);
    for (unsigned int i = 0; i < count; ++i) {
        if (selected[i])
            enqueue_one_locked(root, feed, eps[i].title, eps[i].url);
    }
    rebuild_status_locked();
    pthread_cond_broadcast(&g_dl_cond);
    downloader_update_cb cb = g_on_update;
    pthread_mutex_unlock(&g_dl_lock);
    if (cb)
        cb(false, true);
}

void downloader_pause(const char *feed, const char *title)
{
    pthread_mutex_lock(&g_dl_lock);
    int idx = find_job_locked(feed, title);
    if (idx >= 0) {
        if (g_jobs[idx].state == DT_RUNNING)
            g_jobs[idx].cancel_req = true;
        if (g_jobs[idx].state == DT_RUNNING || g_jobs[idx].state == DT_QUEUED)
            g_jobs[idx].state = DT_PAUSED;
        rebuild_status_locked();
    }
    downloader_update_cb cb = g_on_update;
    pthread_mutex_unlock(&g_dl_lock);
    if (cb)
        cb(false, true);
}

void downloader_pause_all(void)
{
    pthread_mutex_lock(&g_dl_lock);
    for (unsigned int i = 0; i < g_job_count; ++i) {
        if (g_jobs[i].state == DT_RUNNING)
            g_jobs[i].cancel_req = true;
        if (g_jobs[i].state == DT_RUNNING || g_jobs[i].state == DT_QUEUED)
            g_jobs[i].state = DT_PAUSED;
    }
    rebuild_status_locked();
    downloader_update_cb cb = g_on_update;
    pthread_mutex_unlock(&g_dl_lock);
    if (cb)
        cb(false, true);
}

void downloader_resume(const char *feed, const char *title)
{
    pthread_mutex_lock(&g_dl_lock);
    int idx = find_job_locked(feed, title);
    if (idx >= 0 && (g_jobs[idx].state == DT_PAUSED || g_jobs[idx].state == DT_FAILED)) {
        g_jobs[idx].state = DT_QUEUED;
        g_jobs[idx].cancel_req = false;
        rebuild_status_locked();
        pthread_cond_broadcast(&g_dl_cond);
    }
    downloader_update_cb cb = g_on_update;
    pthread_mutex_unlock(&g_dl_lock);
    if (cb)
        cb(false, true);
}

void downloader_delete_task(const char *feed, const char *title)
{
    char part_rm[PATH_MAX] = {0};
    pthread_mutex_lock(&g_dl_lock);
    int idx = find_job_locked(feed, title);
    if (idx >= 0) {
        if (g_active_idx == idx) {
            g_jobs[idx].cancel_req = true;
            pthread_mutex_unlock(&g_dl_lock);
            /* Brief wait for active transfer to stop before removing slot */
            for (int w = 0; w < 25; ++w) {
                usleep(20000);
                pthread_mutex_lock(&g_dl_lock);
                if (g_active_idx != idx)
                    break;
                pthread_mutex_unlock(&g_dl_lock);
                if (w == 24)
                    pthread_mutex_lock(&g_dl_lock);
            }
            idx = find_job_locked(feed, title);
        }
        if (idx >= 0) {
            util_copy_str(part_rm, sizeof(part_rm), g_jobs[idx].part_path);
            if ((unsigned int)idx + 1 < g_job_count)
                memmove(&g_jobs[idx], &g_jobs[idx + 1], (g_job_count - 1 - (unsigned int)idx) * sizeof(dl_job_t));
            --g_job_count;
            if (g_active_idx > idx)
                --g_active_idx;
            rebuild_status_locked();
        }
    }
    downloader_update_cb cb = g_on_update;
    pthread_mutex_unlock(&g_dl_lock);
    if (part_rm[0])
        unlink(part_rm);
    if (cb)
        cb(false, true);
}

void downloader_delete_offline(const char *feed, const char *title,
                               const char *url, const char *local_path)
{
    (void)url;
    char target[PATH_MAX] = {0};
    if (local_path && local_path[0]) {
        util_copy_str(target, sizeof(target), local_path);
    } else if (title && title[0]) {
        downloader_find_local_file(feed, title, url, target, sizeof(target));
    }
    if (target[0]) {
        /* Guard against accidental deletion outside download root */
        char root[PATH_MAX];
        get_download_root(root, sizeof(root));
        if (strncmp(target, root, strlen(root)) == 0) {
            unlink(target);
            app_logf("dl", "Deleted offline file: %s", target);
        }
    }
    char root[PATH_MAX];
    get_download_root(root, sizeof(root));
    scan_offline_dir(root);
}

bool downloader_take_snapshots(offline_list_t *offline_out, bool *has_offline,
                               dl_status_t *status_out, bool *has_status)
{
    bool any = false;
    if (has_offline) *has_offline = false;
    if (has_status) *has_status = false;

    pthread_mutex_lock(&g_dl_lock);
    if (g_offline_dirty && offline_out && has_offline) {
        g_offline_dirty = false;
        memset(offline_out, 0, sizeof(*offline_out));
        if (g_offline_cache.count > 0 && g_offline_cache.items) {
            offline_out->items = malloc(g_offline_cache.count * sizeof(offline_item_t));
            if (offline_out->items) {
                memcpy(offline_out->items, g_offline_cache.items,
                       g_offline_cache.count * sizeof(offline_item_t));
                offline_out->count = g_offline_cache.count;
            }
        }
        *has_offline = true;
        any = true;
    }
    if (g_status_dirty && status_out && has_status) {
        g_status_dirty = false;
        *status_out = g_status_cache;
        *has_status = true;
        any = true;
    }
    pthread_mutex_unlock(&g_dl_lock);
    return any;
}
