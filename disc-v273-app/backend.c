#include "backend.h"

#include "app.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pod_feed_t feeds[MAX_POD_FEEDS];
static unsigned int feed_count;

static radio_cat_t radio_cats[MAX_RADIO_CATS];
static unsigned int radio_cat_count;

static offline_item_t downloads[MAX_DOWNLOADS];
static unsigned int download_count;

static dl_status_t dl_status = {.state = "idle", .offline_count = -1};
static int play_dl_limit_kbps = 512;
static uint32_t last_dl_limit_set_ms;

static unsigned int data_version = 1;
static unsigned int episodes_version = 1;
static unsigned int radios_version = 1;
static unsigned int downloads_version = 1;
static unsigned int dl_status_version = 1;
static unsigned int last_ep_hash;
static unsigned int last_radio_hash;
static unsigned int last_dl_hash;
static unsigned int last_dlst_hash;
static uint32_t last_poll_ms;

static uint32_t mono_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static unsigned int fnv1a(const char *s, size_t len)
{
    unsigned int h = 2166136261u;
    for (size_t i = 0; i < len; ++i)
        h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

static char *read_file_alloc(const char *path, size_t *out_len)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0 || st.st_size > (2 * 1024 * 1024)) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t total = 0;
    while (total < sz) {
        ssize_t n = read(fd, buf + total, sz - total);
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    if (out_len)
        *out_len = total;
    return buf;
}

static void trim_ws(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

static char *skip_ws(char *s)
{
    while (*s == ' ' || *s == '\t')
        ++s;
    return s;
}

static void load_default_radios(void)
{
    radio_cat_count = 3;
    memset(radio_cats, 0, sizeof(radio_cats));

    snprintf(radio_cats[0].name, sizeof(radio_cats[0].name), "国家电台");
    radio_cats[0].station_count = 3;
    snprintf(radio_cats[0].stations[0].name, sizeof(radio_cats[0].stations[0].name), "中国之声 CNR-1");
    snprintf(radio_cats[0].stations[0].url, sizeof(radio_cats[0].stations[0].url), "https://lhttp.qtfm.cn/live/15318317/64k.mp3");
    snprintf(radio_cats[0].stations[1].name, sizeof(radio_cats[0].stations[1].name), "经济之声 CNR-2");
    snprintf(radio_cats[0].stations[1].url, sizeof(radio_cats[0].stations[1].url), "http://ngcdn002.cnr.cn/live/jjzs/index.m3u8");
    snprintf(radio_cats[0].stations[2].name, sizeof(radio_cats[0].stations[2].name), "音乐之声 CNR-3");
    snprintf(radio_cats[0].stations[2].url, sizeof(radio_cats[0].stations[2].url), "http://ngcdn003.cnr.cn/live/yyzs/index.m3u8");

    snprintf(radio_cats[1].name, sizeof(radio_cats[1].name), "省市广播");
    radio_cats[1].station_count = 3;
    snprintf(radio_cats[1].stations[0].name, sizeof(radio_cats[1].stations[0].name), "广东音乐之声");
    snprintf(radio_cats[1].stations[0].url, sizeof(radio_cats[1].stations[0].url), "https://lhttp.qtfm.cn/live/1260/64k.mp3");
    snprintf(radio_cats[1].stations[1].name, sizeof(radio_cats[1].stations[1].name), "北京新闻广播");
    snprintf(radio_cats[1].stations[1].url, sizeof(radio_cats[1].stations[1].url), "https://lhttp.qtfm.cn/live/339/64k.mp3");
    snprintf(radio_cats[1].stations[2].name, sizeof(radio_cats[1].stations[2].name), "上海新闻广播");
    snprintf(radio_cats[1].stations[2].url, sizeof(radio_cats[1].stations[2].url), "http://lhttp.qingting.fm/live/270/64k.mp3");

    snprintf(radio_cats[2].name, sizeof(radio_cats[2].name), "网络电台");
    radio_cats[2].station_count = 2;
    snprintf(radio_cats[2].stations[0].name, sizeof(radio_cats[2].stations[0].name), "清晨音乐台");
    snprintf(radio_cats[2].stations[0].url, sizeof(radio_cats[2].stations[0].url), "http://lhttp.qingting.fm/live/4915/64k.mp3");
    snprintf(radio_cats[2].stations[1].name, sizeof(radio_cats[2].stations[1].name), "怀旧金曲");
    snprintf(radio_cats[2].stations[1].url, sizeof(radio_cats[2].stations[1].url), "http://lhttp.qingting.fm/live/4917/64k.mp3");
}

static bool parse_episodes(const char *path)
{
    size_t len = 0;
    char *buf = read_file_alloc(path, &len);
    if (!buf)
        return false;
    unsigned int h = fnv1a(buf, len);
    if (h == last_ep_hash && feed_count > 0) {
        free(buf);
        return false;
    }
    last_ep_hash = h;

    unsigned int new_count = 0;
    pod_feed_t *cur = NULL;
    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        trim_ws(line);
        if (line[0] == '[') {
            char *end = strrchr(line, ']');
            if (end && end > line + 1 && new_count < MAX_POD_FEEDS) {
                *end = '\0';
                cur = &feeds[new_count++];
                memset(cur, 0, sizeof(*cur));
                snprintf(cur->title, sizeof(cur->title), "%s", line + 1);
            }
        } else if (cur && cur->ep_count < MAX_POD_EPS && line[0] != '\0') {
            char *sep = strstr(line, " | ");
            if (sep) {
                *sep = '\0';
                char *url = skip_ws(sep + 3);
                bool dl = false;
                char *sep2 = strstr(url, " | ");
                if (sep2) {
                    *sep2 = '\0';
                    dl = atoi(skip_ws(sep2 + 3)) != 0;
                }
                trim_ws(line);
                trim_ws(url);
                if (line[0] && url[0]) {
                    pod_ep_t *ep = &cur->eps[cur->ep_count++];
                    snprintf(ep->title, sizeof(ep->title), "%s", line);
                    snprintf(ep->url, sizeof(ep->url), "%s", url);
                    ep->downloaded = dl;
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(buf);
    if (new_count > 0) {
        feed_count = new_count;
        return true;
    }
    return false;
}

static bool parse_radios(const char *path)
{
    size_t len = 0;
    char *buf = read_file_alloc(path, &len);
    if (!buf)
        return false;
    unsigned int h = fnv1a(buf, len);
    if (h == last_radio_hash && radio_cat_count > 0) {
        free(buf);
        return false;
    }
    last_radio_hash = h;

    unsigned int new_count = 0;
    radio_cat_t *cur = NULL;
    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        trim_ws(line);
        if (line[0] == '[') {
            char *end = strrchr(line, ']');
            if (end && end > line + 1 && new_count < MAX_RADIO_CATS) {
                *end = '\0';
                cur = &radio_cats[new_count++];
                memset(cur, 0, sizeof(*cur));
                snprintf(cur->name, sizeof(cur->name), "%s", line + 1);
            }
        } else if (cur && cur->station_count < MAX_RADIO_STATIONS && line[0] != '\0') {
            char *sep = strstr(line, " | ");
            if (sep) {
                *sep = '\0';
                char *url = skip_ws(sep + 3);
                char *sep2 = strstr(url, " | ");
                if (sep2)
                    *sep2 = '\0';
                trim_ws(line);
                trim_ws(url);
                if (line[0] && url[0]) {
                    radio_station_t *st = &cur->stations[cur->station_count++];
                    snprintf(st->name, sizeof(st->name), "%s", line);
                    snprintf(st->url, sizeof(st->url), "%s", url);
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(buf);
    if (new_count > 0) {
        radio_cat_count = new_count;
        return true;
    }
    return false;
}

static bool parse_downloads(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size == 0) {
        if (download_count > 0 || last_dl_hash != 0) {
            download_count = 0;
            last_dl_hash = 0;
            return true;
        }
        return false;
    }
    size_t len = 0;
    char *buf = read_file_alloc(path, &len);
    if (!buf)
        return false;
    unsigned int h = fnv1a(buf, len);
    if (h == last_dl_hash) {
        free(buf);
        return false;
    }
    last_dl_hash = h;

    unsigned int new_count = 0;
    char *line = buf;
    while (line && *line && new_count < MAX_DOWNLOADS) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        trim_ws(line);
        if (line[0] != '\0') {
            char *parts[5] = {0};
            int n = 0;
            char *p = line;
            while (n < 5) {
                parts[n++] = p;
                char *sep = strstr(p, " | ");
                if (!sep)
                    break;
                *sep = '\0';
                p = skip_ws(sep + 3);
            }
            if (n >= 4 && parts[0][0]) {
                offline_item_t *it = &downloads[new_count++];
                memset(it, 0, sizeof(*it));
                snprintf(it->title, sizeof(it->title), "%s", parts[0]);
                snprintf(it->feed, sizeof(it->feed), "%s", parts[1] ? parts[1] : "");
                snprintf(it->url, sizeof(it->url), "%s", parts[2] ? parts[2] : "");
                snprintf(it->path, sizeof(it->path), "%s", parts[3] ? parts[3] : "");
                snprintf(it->size, sizeof(it->size), "%s", (n >= 5 && parts[4]) ? parts[4] : "");
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(buf);
    download_count = new_count;
    return true;
}

static bool parse_dl_status(const char *path)
{
    size_t len = 0;
    char *buf = read_file_alloc(path, &len);
    if (!buf)
        return false;
    unsigned int h = fnv1a(buf, len);
    if (h == last_dlst_hash) {
        free(buf);
        return false;
    }
    last_dlst_hash = h;

    dl_status_t next;
    memset(&next, 0, sizeof(next));
    snprintf(next.state, sizeof(next.state), "idle");
    next.offline_count = -1;

    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        trim_ws(line);
        if (strncmp(line, "active=", 7) == 0) {
            char *p = line;
            while (p && *p) {
                char *sep = strchr(p, '|');
                if (sep)
                    *sep = '\0';
                char *eq = strchr(p, '=');
                if (eq) {
                    *eq = '\0';
                    char *k = skip_ws(p);
                    trim_ws(k);
                    char *v = skip_ws(eq + 1);
                    trim_ws(v);
                    if (strcmp(k, "active") == 0)
                        next.active = atoi(v);
                    else if (strcmp(k, "done") == 0)
                        next.done = atoi(v);
                    else if (strcmp(k, "failed") == 0)
                        next.failed = atoi(v);
                    else if (strcmp(k, "offline") == 0)
                        next.offline_count = atoi(v);
                    else if (strcmp(k, "state") == 0)
                        snprintf(next.state, sizeof(next.state), "%s", v);
                    else if (strcmp(k, "pct") == 0)
                        next.pct = atoi(v);
                    else if (strcmp(k, "title") == 0)
                        snprintf(next.cur_title, sizeof(next.cur_title), "%s", v);
                    else if (strcmp(k, "msg") == 0)
                        snprintf(next.msg, sizeof(next.msg), "%s", v);
                }
                p = sep ? sep + 1 : NULL;
            }
        } else if (strncmp(line, "SUMMARY\t", 8) == 0) {
            char *f[8] = {0};
            int n = 0;
            char *p = line + 8;
            while (n < 8) {
                f[n++] = p;
                char *tab = strchr(p, '\t');
                if (!tab)
                    break;
                *tab = '\0';
                p = tab + 1;
            }
            if (n >= 5) {
                snprintf(next.state, sizeof(next.state), "%s", f[0]);
                next.active = atoi(f[1]);
                next.done = atoi(f[2]);
                next.failed = atoi(f[3]);
                next.pct = atoi(f[4]);
                if (n >= 6)
                    snprintf(next.cur_title, sizeof(next.cur_title), "%s", f[5]);
                if (n >= 7)
                    snprintf(next.msg, sizeof(next.msg), "%s", f[6]);
                if (n >= 8)
                    next.offline_count = atoi(f[7]);
            }
        } else if (strncmp(line, "TASK\t", 5) == 0 && next.task_count < MAX_DL_TASKS) {
            char *f[5] = {0};
            int n = 0;
            char *p = line + 5;
            while (n < 5) {
                f[n++] = p;
                char *tab = strchr(p, '\t');
                if (!tab)
                    break;
                *tab = '\0';
                p = tab + 1;
            }
            if (n >= 4) {
                dl_task_t *t = &next.tasks[next.task_count++];
                snprintf(t->status, sizeof(t->status), "%s", f[0]);
                t->pct = atoi(f[1]);
                snprintf(t->feed, sizeof(t->feed), "%s", f[2]);
                snprintf(t->title, sizeof(t->title), "%s", f[3]);
                if (n >= 5)
                    snprintf(t->detail, sizeof(t->detail), "%s", f[4]);
            }
        } else if (strchr(line, '|') != NULL && next.task_count < MAX_DL_TASKS) {
            char *f[5] = {0};
            int n = 0;
            char *p = line;
            while (n < 5) {
                char *sep = (n < 4) ? strchr(p, '|') : NULL;
                if (sep)
                    *sep = '\0';
                char *tok = skip_ws(p);
                trim_ws(tok);
                f[n++] = tok;
                if (!sep)
                    break;
                p = sep + 1;
            }
            if (n >= 4 && f[0][0]) {
                dl_task_t *t = &next.tasks[next.task_count++];
                snprintf(t->status, sizeof(t->status), "%s", f[0]);
                t->pct = atoi(f[1]);
                snprintf(t->feed, sizeof(t->feed), "%s", f[2]);
                snprintf(t->title, sizeof(t->title), "%s", f[3]);
                snprintf(t->detail, sizeof(t->detail), "%s", (n >= 5 && f[4]) ? f[4] : "");
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(buf);
    dl_status = next;
    return true;
}

static void write_cmd_atomic(const char *filename, const char *content)
{
    mkdir(APP_IPC_DIR, 0755);
    char tmp[PATH_MAX], dst[PATH_MAX];
    snprintf(dst, sizeof(dst), "%s/%s", APP_IPC_DIR, filename);
    snprintf(tmp, sizeof(tmp), "%s/%s.tmp", APP_IPC_DIR, filename);
    FILE *fp = fopen(tmp, "w");
    if (!fp)
        return;
    fputs(content, fp);
    fclose(fp);
    rename(tmp, dst);
}

int backend_start(void)
{
    load_default_radios();
    mkdir(APP_IPC_DIR, 0755);
    mkdir(app.data_dir, 0755);

    char bin[PATH_MAX];
    snprintf(bin, sizeof(bin), "%s/disc-podcast-radio", app.app_dir);
    if (access(bin, X_OK) != 0) {
        fprintf(stderr, "[backend] Missing executable: %s\n", bin);
        return -1;
    }

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", APP_BACKEND_PORT);

    pid_t pid = fork();
    if (pid < 0) {
        perror("[backend] fork");
        return -1;
    }
    if (pid == 0) {
        int log_fd = open(APP_IPC_DIR "/backend_stderr.log",
                          O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log_fd >= 0) {
            dup2(log_fd, STDERR_FILENO);
            dup2(log_fd, STDOUT_FILENO);
            close(log_fd);
        }
        long max_fd = sysconf(_SC_OPEN_MAX);
        if (max_fd < 0 || max_fd > 1024)
            max_fd = 1024;
        for (int fd = 3; fd < (int)max_fd; ++fd)
            close(fd);
        execl(bin, bin,
              "-port", port_str,
              "-data", app.data_dir,
              "-player-mode", "native",
              "-native-sock", APP_NATIVE_SOCK,
              (char *)NULL);
        _exit(127);
    }
    app.backend_pid = pid;
    return 0;
}

void backend_stop(void)
{
    if (app.backend_pid <= 0)
        return;
    pid_t pid = app.backend_pid;
    kill(pid, SIGTERM);
    for (int i = 0; i < 40; ++i) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || r < 0) {
            app.backend_pid = -1;
            return;
        }
        usleep(50000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    app.backend_pid = -1;
}

bool backend_is_alive(void)
{
    if (app.backend_pid <= 0)
        return false;
    int status = 0;
    pid_t r = waitpid(app.backend_pid, &status, WNOHANG);
    if (r == app.backend_pid) {
        app.backend_pid = -1;
        return false;
    }
    return true;
}

void backend_poll_files(void)
{
    uint32_t now = mono_ms();
    if (last_poll_ms != 0 && (uint32_t)(now - last_poll_ms) < 500)
        return;
    last_poll_ms = now;

    bool changed = false;
    if (parse_episodes(APP_IPC_DIR "/episodes.txt")) {
        ++episodes_version;
        changed = true;
    }
    if (parse_radios(APP_IPC_DIR "/radios.txt")) {
        ++radios_version;
        changed = true;
    }
    if (parse_downloads(APP_IPC_DIR "/downloads.txt")) {
        ++downloads_version;
        changed = true;
    }
    if (parse_dl_status(APP_IPC_DIR "/download_status")) {
        ++dl_status_version;
        changed = true;
    }
    if (last_dl_limit_set_ms == 0 || (uint32_t)(now - last_dl_limit_set_ms) >= 1500U) {
        size_t lsz = 0;
        char *lbuf = read_file_alloc(APP_IPC_DIR "/dl_limit", &lsz);
        if (lbuf) {
            trim_ws(lbuf);
            if (lbuf[0] != '\0') {
                char *endp = NULL;
                long v = strtol(lbuf, &endp, 10);
                if (endp != lbuf && v >= 0 && v <= 8192)
                    play_dl_limit_kbps = (int)v;
            }
            free(lbuf);
        }
    }
    if (changed)
        ++data_version;
}

unsigned int backend_data_version(void) { return data_version; }
unsigned int backend_episodes_version(void) { return episodes_version; }
unsigned int backend_radios_version(void) { return radios_version; }
unsigned int backend_downloads_version(void) { return downloads_version; }
unsigned int backend_dl_status_version(void) { return dl_status_version; }
unsigned int backend_feed_count(void) { return feed_count; }
const pod_feed_t *backend_get_feed(unsigned int index) { return index < feed_count ? &feeds[index] : NULL; }
unsigned int backend_radio_cat_count(void) { return radio_cat_count; }
const radio_cat_t *backend_get_radio_cat(unsigned int index) { return index < radio_cat_count ? &radio_cats[index] : NULL; }
unsigned int backend_download_count(void) { return download_count; }
const offline_item_t *backend_get_download(unsigned int index) { return index < download_count ? &downloads[index] : NULL; }
const dl_status_t *backend_get_dl_status(void) { return &dl_status; }

void backend_request_play(const char *type, const char *title, const char *url, const char *subtitle)
{
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s\t%s\t%s\t%s\n",
             type ? type : "radio",
             title ? title : "",
             url ? url : "",
             subtitle ? subtitle : "");
    write_cmd_atomic("play_cmd", buf);
}

static void append_download_cmd_line(const char *line)
{
    if (!line || !line[0])
        return;
    mkdir(APP_IPC_DIR, 0755);
    char dst[PATH_MAX], tmp[PATH_MAX];
    snprintf(dst, sizeof(dst), "%s/download_cmd", APP_IPC_DIR);
    snprintf(tmp, sizeof(tmp), "%s/download_cmd.tmp", APP_IPC_DIR);

    FILE *fp = fopen(tmp, "w");
    if (!fp)
        return;

    struct stat st;
    if (stat(dst, &st) == 0 && st.st_size > 0 && st.st_size < (16 * 1024)) {
        size_t elen = 0;
        char *existing = read_file_alloc(dst, &elen);
        if (existing && elen > 0) {
            fwrite(existing, 1, elen, fp);
            if (existing[elen - 1] != '\n')
                fputc('\n', fp);
        }
        free(existing);
    }

    fputs(line, fp);
    fclose(fp);
    rename(tmp, dst);
}

void backend_request_download(const char *feed, const char *title, const char *url)
{
    char buf[1024];
    snprintf(buf, sizeof(buf), "dl\t%s\t%s\t%s\n",
             feed ? feed : "", title ? title : "", url ? url : "");
    append_download_cmd_line(buf);
}

void backend_request_pause_download(const char *feed, const char *title)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "pause\t%s\t%s\n",
             feed ? feed : "", title ? title : "");
    append_download_cmd_line(buf);
}

void backend_request_pause_all_downloads(void)
{
    append_download_cmd_line("pauseall\n");
}

int backend_get_play_dl_limit_kbps(void)
{
    return play_dl_limit_kbps;
}

void backend_request_set_play_dl_limit_kbps(int kbps)
{
    if (kbps < 0)
        kbps = 0;
    if (kbps > 8192)
        kbps = 8192;
    play_dl_limit_kbps = kbps;
    last_dl_limit_set_ms = mono_ms();
    char buf[64];
    snprintf(buf, sizeof(buf), "setlimit\t%d\n", kbps);
    append_download_cmd_line(buf);
}

void backend_request_resume_download(const char *feed, const char *title)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "resume\t%s\t%s\n",
             feed ? feed : "", title ? title : "");
    append_download_cmd_line(buf);
}

void backend_request_delete_task(const char *feed, const char *title)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "rmtask\t%s\t%s\n",
             feed ? feed : "", title ? title : "");
    append_download_cmd_line(buf);
}

void backend_request_download_batch(const char *feed, const pod_ep_t *eps, const bool *selected, unsigned int count)
{
    if (!eps || !selected || count == 0)
        return;
    mkdir(APP_IPC_DIR, 0755);
    FILE *fp = fopen(APP_IPC_DIR "/download_cmd.tmp", "w");
    if (!fp)
        return;
    for (unsigned int i = 0; i < count; ++i) {
        if (selected[i])
            fprintf(fp, "dl\t%s\t%s\t%s\n", feed ? feed : "", eps[i].title, eps[i].url);
    }
    fclose(fp);
    rename(APP_IPC_DIR "/download_cmd.tmp", APP_IPC_DIR "/download_cmd");
}

void backend_request_delete_download(const char *feed, const char *title, const char *url, const char *local_path)
{
    char buf[1200];
    snprintf(buf, sizeof(buf), "del\t%s\t%s\t%s\t%s\n",
             feed ? feed : "",
             title ? title : "",
             url ? url : "",
             local_path ? local_path : "");
    write_cmd_atomic("download_cmd", buf);
}

void backend_request_refresh(void)
{
    write_cmd_atomic("refresh_requested", "1\n");
}
