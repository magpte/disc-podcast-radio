#include "app.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define APP_LOG_MAX_BYTES (256U * 1024U)
#define MAX_BT_VOL_ENTRIES 32U
#define SYSCONFIG_DB_PATH "/usr/data/fiio/db/sysconfig.db"
#define SQLITE_OK 0
#define SQLITE_ROW 100
#define SQLITE_OPEN_READONLY 1
#define SQLITE_OPEN_READWRITE 2

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;

typedef struct {
    void *lib;
    int (*open_v2)(const char *filename, sqlite3 **ppDb, int flags, const char *zVfs);
    int (*close)(sqlite3 *db);
    int (*busy_timeout)(sqlite3 *db, int ms);
    int (*prepare_v2)(sqlite3 *db, const char *zSql, int nByte, sqlite3_stmt **ppStmt, const char **pzTail);
    int (*step)(sqlite3_stmt *stmt);
    int (*column_int)(sqlite3_stmt *stmt, int iCol);
    int (*finalize)(sqlite3_stmt *stmt);
    int (*exec)(sqlite3 *db, const char *sql, int (*cb)(void *, int, char **, char **), void *arg, char **errmsg);
} sqlite_api_t;

typedef struct {
    char mac[18];
    unsigned int vol;
} bt_vol_entry_t;

app_state app = {
    .audio_enabled = true,
    .volume = APP_VOLUME_DEFAULT,
};

static volatile sig_atomic_t exit_requested;
static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t dac_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static bool dac_powered;
static unsigned int dac_cur_rate = APP_AUDIO_RATE;
static atomic_uint active_vol = APP_VOLUME_DEFAULT;
static atomic_bool active_vol_is_bt = false;
static unsigned int local_vol = APP_VOLUME_DEFAULT;
static bool local_vol_dirty;
static unsigned int bt_vol = APP_BT_VOLUME_DEFAULT;
static unsigned int bt_default_vol = APP_BT_VOLUME_DEFAULT;
static bool bt_vol_dirty;
static char bt_vol_mac[18];
static bt_vol_entry_t bt_vol_entries[MAX_BT_VOL_ENTRIES];
static unsigned int bt_vol_count;
static FILE *log_fp;
static size_t log_bytes;
static char log_path[PATH_MAX + 32];
static char log_bak_path[PATH_MAX + 32];
static sqlite_api_t sql;
static bool sql_attempted;
static bool sys_vol_db_ok;

static void open_log_locked(void)
{
    if (!log_path[0])
        return;
    int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    struct stat st;
    log_bytes = (fstat(fd, &st) == 0 && st.st_size > 0) ? (size_t)st.st_size : 0;
    log_fp = fdopen(fd, "a");
    if (!log_fp) {
        close(fd);
        log_bytes = 0;
    }
}

void app_log_init(void)
{
    pthread_mutex_lock(&log_lock);
    if (app.data_dir[0]) {
        snprintf(log_path, sizeof(log_path), "%s/native-player.log", app.data_dir);
        snprintf(log_bak_path, sizeof(log_bak_path), "%s/native-player.log.1", app.data_dir);
        if (log_fp) {
            fclose(log_fp);
            log_fp = NULL;
        }
        open_log_locked();
    }
    pthread_mutex_unlock(&log_lock);
}

void app_log_close(void)
{
    pthread_mutex_lock(&log_lock);
    if (log_fp) {
        fflush(log_fp);
        fclose(log_fp);
        log_fp = NULL;
    }
    pthread_mutex_unlock(&log_lock);
}

static void app_log_write_line(const char *tag, const char *fmt, va_list ap, bool do_fsync)
{
    char msg[512];
    vsnprintf(msg, sizeof(msg), fmt ? fmt : "", ap);

    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm_buf;
    localtime_r(&tv.tv_sec, &tm_buf);

    char line[640];
    int n = snprintf(line, sizeof(line), "[%04d-%02d-%02d %02d:%02d:%02d.%03d] [%s] %s\n",
                     tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                     tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
                     (int)(tv.tv_usec / 1000),
                     tag ? tag : "app", msg);
    if (n <= 0)
        return;
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;

    fputs(line, stderr);

    pthread_mutex_lock(&log_lock);
    if (!log_fp && log_path[0])
        open_log_locked();
    if (log_fp) {
        if (log_bytes + len > APP_LOG_MAX_BYTES) {
            fclose(log_fp);
            log_fp = NULL;
            rename(log_path, log_bak_path);
            open_log_locked();
        }
        if (log_fp) {
            (void)fwrite(line, 1, len, log_fp);
            fflush(log_fp);
            if (do_fsync)
                (void)fsync(fileno(log_fp));
            log_bytes += len;
        }
    }
    pthread_mutex_unlock(&log_lock);
}

void app_logf(const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    app_log_write_line(tag, fmt, ap, false);
    va_end(ap);
}

void app_logf_sync(const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    app_log_write_line(tag, fmt, ap, true);
    va_end(ap);
}

static bool load_sqlite(void)
{
    if (sql.lib)
        return true;
    if (sql_attempted)
        return false;
    sql_attempted = true;

    void *lib = dlopen("libsqlite3.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        app_logf("app", "dlopen libsqlite3.so.0 failed: %s", dlerror());
        return false;
    }

    sql.open_v2 = dlsym(lib, "sqlite3_open_v2");
    sql.close = dlsym(lib, "sqlite3_close");
    sql.busy_timeout = dlsym(lib, "sqlite3_busy_timeout");
    sql.prepare_v2 = dlsym(lib, "sqlite3_prepare_v2");
    sql.step = dlsym(lib, "sqlite3_step");
    sql.column_int = dlsym(lib, "sqlite3_column_int");
    sql.finalize = dlsym(lib, "sqlite3_finalize");
    sql.exec = dlsym(lib, "sqlite3_exec");
    if (!sql.open_v2 || !sql.close || !sql.busy_timeout || !sql.prepare_v2 ||
        !sql.step || !sql.column_int || !sql.finalize || !sql.exec) {
        app_logf("app", "libsqlite3.so.0 missing required symbols");
        dlclose(lib);
        memset(&sql, 0, sizeof(sql));
        return false;
    }
    sql.lib = lib;
    return true;
}

static unsigned int clamp_volume(unsigned int vol)
{
    return vol > APP_VOLUME_MAX ? APP_VOLUME_MAX : vol;
}

static unsigned int lookup_bt_vol_locked(const char *mac)
{
    if (mac && mac[0]) {
        for (unsigned int i = 0; i < bt_vol_count; ++i) {
            if (strcasecmp(bt_vol_entries[i].mac, mac) == 0)
                return bt_vol_entries[i].vol;
        }
    }
    return bt_default_vol;
}

static void upsert_bt_vol_locked(const char *mac, unsigned int vol)
{
    if (!mac || !mac[0])
        return;
    vol = clamp_volume(vol);
    for (unsigned int i = 0; i < bt_vol_count; ++i) {
        if (strcasecmp(bt_vol_entries[i].mac, mac) == 0) {
            bt_vol_entries[i].vol = vol;
            return;
        }
    }
    if (bt_vol_count >= MAX_BT_VOL_ENTRIES) {
        memmove(&bt_vol_entries[0], &bt_vol_entries[1],
                (MAX_BT_VOL_ENTRIES - 1U) * sizeof(bt_vol_entries[0]));
        bt_vol_count = MAX_BT_VOL_ENTRIES - 1U;
    }
    snprintf(bt_vol_entries[bt_vol_count].mac, sizeof(bt_vol_entries[bt_vol_count].mac), "%s", mac);
    bt_vol_entries[bt_vol_count].vol = vol;
    bt_vol_count++;
}

static void load_bt_volumes(void)
{
    if (!app.data_dir[0])
        return;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/bt_volume.conf", app.data_dir);
    FILE *fp = fopen(path, "r");
    if (!fp)
        return;

    unsigned int def = APP_BT_VOLUME_DEFAULT;
    bt_vol_entry_t loaded[MAX_BT_VOL_ENTRIES];
    unsigned int count = 0;
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        char *tab = strchr(line, '\t');
        if (!tab)
            continue;
        *tab = '\0';
        const char *key = line;
        char *end = NULL;
        unsigned long v = strtoul(tab + 1, &end, 10);
        if (end == tab + 1 || v > APP_VOLUME_MAX)
            continue;
        if (strcmp(key, "DEFAULT") == 0) {
            def = (unsigned int)v;
        } else if (strlen(key) == 17 && count < MAX_BT_VOL_ENTRIES) {
            snprintf(loaded[count].mac, sizeof(loaded[count].mac), "%s", key);
            loaded[count].vol = (unsigned int)v;
            count++;
        }
    }
    fclose(fp);

    pthread_mutex_lock(&state_lock);
    bt_default_vol = def;
    bt_vol = def;
    memcpy(bt_vol_entries, loaded, count * sizeof(bt_vol_entry_t));
    bt_vol_count = count;
    bt_vol_dirty = false;
    pthread_mutex_unlock(&state_lock);
    app_logf("app", "Loaded BT volume defaults: default=%u/%u entries=%u", def, APP_VOLUME_MAX, count);
}

static void save_bt_volumes_snapshot(unsigned int def, const bt_vol_entry_t *entries, unsigned int count)
{
    if (!app.data_dir[0])
        return;
    char tmp_path[PATH_MAX];
    char dst_path[PATH_MAX];
    snprintf(tmp_path, sizeof(tmp_path), "%s/bt_volume.conf.tmp", app.data_dir);
    snprintf(dst_path, sizeof(dst_path), "%s/bt_volume.conf", app.data_dir);
    FILE *fp = fopen(tmp_path, "w");
    if (!fp)
        return;
    bool ok = fprintf(fp, "DEFAULT\t%u\n", clamp_volume(def)) > 0;
    for (unsigned int i = 0; ok && i < count; ++i) {
        if (entries[i].mac[0])
            ok = fprintf(fp, "%s\t%u\n", entries[i].mac, clamp_volume(entries[i].vol)) > 0;
    }
    if (ok && fclose(fp) == 0)
        rename(tmp_path, dst_path);
    else if (ok)
        remove(tmp_path);
    else {
        fclose(fp);
        remove(tmp_path);
    }
}

void app_init_volume(void)
{
    unsigned int loaded = APP_VOLUME_DEFAULT;
    bool got = false;

    if (load_sqlite()) {
        sqlite3 *db = NULL;
        if (sql.open_v2(SYSCONFIG_DB_PATH, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK && db) {
            sql.busy_timeout(db, 200);
            sqlite3_stmt *stmt = NULL;
            if (sql.prepare_v2(db, "SELECT VOLUME FROM SYSCONFIG WHERE ID = 1", -1, &stmt, NULL) == SQLITE_OK && stmt) {
                if (sql.step(stmt) == SQLITE_ROW) {
                    int vol = sql.column_int(stmt, 0);
                    if (vol >= 0 && vol <= (int)APP_VOLUME_MAX) {
                        loaded = (unsigned int)vol;
                        got = true;
                        sys_vol_db_ok = true;
                        app_logf("app", "Loaded system volume: %u/%u", loaded, APP_VOLUME_MAX);
                    }
                }
                sql.finalize(stmt);
            }
            sql.close(db);
        }
    }

    if (!got && app.data_dir[0]) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/volume.conf", app.data_dir);
        FILE *fp = fopen(path, "r");
        if (fp) {
            unsigned int v = 0;
            if (fscanf(fp, "%u", &v) == 1 && v <= APP_VOLUME_MAX) {
                loaded = v;
                got = true;
                app_logf("app", "Loaded saved volume: %u/%u", loaded, APP_VOLUME_MAX);
            }
            fclose(fp);
        }
    }

    load_bt_volumes();

    pthread_mutex_lock(&state_lock);
    local_vol = loaded;
    local_vol_dirty = false;
    bt_vol = bt_default_vol;
    bt_vol_mac[0] = '\0';
    app.volume = loaded;
    atomic_store(&active_vol, loaded);
    atomic_store(&active_vol_is_bt, false);
    pthread_mutex_unlock(&state_lock);
}

void app_sync_system_volume(void)
{
    unsigned int lvol = 0;
    bool ldirty = false;
    unsigned int bdef = 0;
    bool bdirty = false;
    bt_vol_entry_t bsnap[MAX_BT_VOL_ENTRIES];
    unsigned int bcount = 0;

    pthread_mutex_lock(&state_lock);
    lvol = clamp_volume(local_vol);
    ldirty = local_vol_dirty;
    local_vol_dirty = false;
    bdef = clamp_volume(bt_default_vol);
    bdirty = bt_vol_dirty;
    bt_vol_dirty = false;
    bcount = bt_vol_count;
    if (bdirty && bcount > 0)
        memcpy(bsnap, bt_vol_entries, bcount * sizeof(bt_vol_entry_t));
    pthread_mutex_unlock(&state_lock);

    if (bdirty)
        save_bt_volumes_snapshot(bdef, bsnap, bcount);

    if (!ldirty)
        return;

    if (app.data_dir[0]) {
        char tmp_path[PATH_MAX];
        char dst_path[PATH_MAX];
        snprintf(tmp_path, sizeof(tmp_path), "%s/volume.conf.tmp", app.data_dir);
        snprintf(dst_path, sizeof(dst_path), "%s/volume.conf", app.data_dir);
        FILE *fp = fopen(tmp_path, "w");
        if (fp) {
            if (fprintf(fp, "%u\n", lvol) > 0 && fclose(fp) == 0)
                rename(tmp_path, dst_path);
            else
                fclose(fp);
        }
    }

    if (sys_vol_db_ok && load_sqlite()) {
        struct timespec ts0, ts1;
        clock_gettime(CLOCK_MONOTONIC, &ts0);
        sqlite3 *db = NULL;
        if (sql.open_v2(SYSCONFIG_DB_PATH, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK && db) {
            sql.busy_timeout(db, 200);
            char query[96];
            snprintf(query, sizeof(query), "UPDATE SYSCONFIG SET VOLUME = %u WHERE ID = 1;", lvol);
            if (sql.exec(db, query, NULL, NULL, NULL) != SQLITE_OK)
                app_logf("app", "Failed to update system volume");
            sql.close(db);
            clock_gettime(CLOCK_MONOTONIC, &ts1);
            unsigned long long elapsed_ms =
                ((unsigned long long)ts1.tv_sec * 1000ULL + (unsigned long long)ts1.tv_nsec / 1000000ULL) -
                ((unsigned long long)ts0.tv_sec * 1000ULL + (unsigned long long)ts0.tv_nsec / 1000000ULL);
            app_logf("app", "Synced system volume %u to sysconfig.db in %llums", lvol, elapsed_ms);
        }
    }
}

unsigned int app_volume_to_attenuation(unsigned int vol)
{
    if (vol == 0)
        return 255;
    if (vol >= APP_VOLUME_MAX)
        return 0;
    /* CS43131 0.5 dB/step hardware attenuation matching stock 0..120 scale */
    return APP_VOLUME_MAX - vol;
}

static int app_apply_volume_nolock(disc_hw_audio *session, unsigned int vol)
{
    if (!session)
        return -1;
    unsigned int att = app_volume_to_attenuation(vol);
    return disc_hw_audio_set_attenuation(session, att, att);
}

int app_apply_volume(disc_hw_audio *session, unsigned int vol)
{
    if (!session)
        return -1;
    pthread_mutex_lock(&dac_lock);
    if (!dac_powered) {
        pthread_mutex_unlock(&dac_lock);
        return 0;
    }
    int ret = app_apply_volume_nolock(session, vol);
    pthread_mutex_unlock(&dac_lock);
    return ret;
}

void app_dac_mark_ready(unsigned int initial_rate)
{
    pthread_mutex_lock(&dac_lock);
    dac_powered = (app.audio != NULL);
    dac_cur_rate = initial_rate ? initial_rate : APP_AUDIO_RATE;
    pthread_mutex_unlock(&dac_lock);
    if (app.audio && app_volume_is_bluetooth())
        (void)app_dac_set_power(false);
}

bool app_dac_is_powered(void)
{
    pthread_mutex_lock(&dac_lock);
    bool p = dac_powered;
    pthread_mutex_unlock(&dac_lock);
    return p;
}

int app_dac_set_power(bool powered)
{
    unsigned int lv = APP_VOLUME_DEFAULT;
    if (powered) {
        pthread_mutex_lock(&state_lock);
        lv = local_vol;
        pthread_mutex_unlock(&state_lock);
    }

    bool changed = false;
    unsigned int rate_log = APP_AUDIO_RATE;
    int r = 0;

    pthread_mutex_lock(&dac_lock);
    if (!app.audio || dac_powered == powered) {
        pthread_mutex_unlock(&dac_lock);
        return 0;
    }
    if (!powered) {
        (void)disc_hw_audio_set_mute(app.audio, 1);
        r = disc_hw_audio_set_power(app.audio, 0);
        if (r == 0) {
            dac_powered = false;
            changed = true;
        }
    } else {
        r = disc_hw_audio_set_power(app.audio, 1);
        if (r == 0) {
            dac_powered = true;
            (void)disc_hw_audio_set_mute(app.audio, 1);
            (void)app_apply_volume_nolock(app.audio, lv);
            if (dac_cur_rate != APP_AUDIO_RATE)
                (void)disc_hw_audio_set_rate(app.audio, dac_cur_rate);
            rate_log = dac_cur_rate;
            changed = true;
        }
    }
    pthread_mutex_unlock(&dac_lock);

    if (changed) {
        if (!powered)
            app_logf("app", "CS43131 DAC -> low-power");
        else
            app_logf("app", "CS43131 DAC -> active (vol=%u, rate=%uHz)", lv, rate_log);
    }
    return r;
}

int app_dac_set_rate(unsigned int rate_hz)
{
    if (rate_hz == 0)
        return -1;
    bool changed = false;
    int r = 0;
    pthread_mutex_lock(&dac_lock);
    if (!app.audio || !dac_powered) {
        pthread_mutex_unlock(&dac_lock);
        return -1;
    }
    if (dac_cur_rate == rate_hz) {
        pthread_mutex_unlock(&dac_lock);
        return 0;
    }
    r = disc_hw_audio_set_rate(app.audio, rate_hz);
    if (r == 0) {
        dac_cur_rate = rate_hz;
        changed = true;
    }
    pthread_mutex_unlock(&dac_lock);
    if (changed)
        app_logf("app", "CS43131 DAC rate -> %u Hz", rate_hz);
    return r;
}

int app_dac_set_mute(bool muted)
{
    pthread_mutex_lock(&dac_lock);
    if (!app.audio || !dac_powered) {
        pthread_mutex_unlock(&dac_lock);
        return 0;
    }
    int r = disc_hw_audio_set_mute(app.audio, muted ? 1 : 0);
    pthread_mutex_unlock(&dac_lock);
    return r;
}

void app_on_audio_route_changed(bool bt_active, const char *bt_mac)
{
    disc_hw_audio *dac = NULL;
    unsigned int lv = APP_VOLUME_DEFAULT;
    unsigned int bv = APP_BT_VOLUME_DEFAULT;
    unsigned int bdef = APP_BT_VOLUME_DEFAULT;
    bt_vol_entry_t bsnap[MAX_BT_VOL_ENTRIES];
    unsigned int bcount = 0;
    bool bdirty = false;
    char mac_copy[18] = {0};

    pthread_mutex_lock(&state_lock);
    if (bt_active) {
        if (bt_mac && bt_mac[0])
            snprintf(mac_copy, sizeof(mac_copy), "%s", bt_mac);
        bv = lookup_bt_vol_locked(mac_copy);
        bt_vol = bv;
        snprintf(bt_vol_mac, sizeof(bt_vol_mac), "%s", mac_copy);
        app.volume = bv;
        atomic_store(&active_vol, bv);
        atomic_store(&active_vol_is_bt, true);
        lv = local_vol;
        dac = app.audio;
    } else {
        if (!atomic_load(&active_vol_is_bt)) {
            pthread_mutex_unlock(&state_lock);
            return;
        }
        if (bt_vol_mac[0]) {
            upsert_bt_vol_locked(bt_vol_mac, bt_vol);
            bt_default_vol = bt_vol;
            bt_vol_dirty = true;
        }
        bt_vol_mac[0] = '\0';
        lv = local_vol;
        bv = bt_vol;
        bdef = bt_default_vol;
        bdirty = bt_vol_dirty;
        bt_vol_dirty = false;
        bcount = bt_vol_count;
        if (bdirty && bcount > 0)
            memcpy(bsnap, bt_vol_entries, bcount * sizeof(bt_vol_entry_t));
        app.volume = lv;
        atomic_store(&active_vol, lv);
        atomic_store(&active_vol_is_bt, false);
        dac = app.audio;
    }
    pthread_mutex_unlock(&state_lock);

    if (bt_active) {
        if (dac)
            (void)app_dac_set_power(false);
        app_logf("app", "Route -> BT (%s), volume=%u/%u (wired=%u)",
                 mac_copy[0] ? mac_copy : "unknown", bv, APP_VOLUME_MAX, lv);
    } else {
        if (bdirty)
            save_bt_volumes_snapshot(bdef, bsnap, bcount);
        if (dac && app_dac_is_powered()) {
            (void)app_dac_set_mute(true);
            (void)app_apply_volume(dac, lv);
        }
        app_logf("app", "Route -> Wired, volume=%u/%u (bt=%u)",
                 lv, APP_VOLUME_MAX, bv);
    }
}

int app_set_volume(unsigned int vol)
{
    vol = clamp_volume(vol);
    disc_hw_audio *dac = NULL;
    bool is_bt = false;

    pthread_mutex_lock(&state_lock);
    is_bt = atomic_load(&active_vol_is_bt);
    app.volume = vol;
    atomic_store(&active_vol, vol);
    if (is_bt) {
        bt_vol = vol;
        bt_default_vol = vol;
        if (bt_vol_mac[0])
            upsert_bt_vol_locked(bt_vol_mac, vol);
        bt_vol_dirty = true;
    } else {
        local_vol = vol;
        local_vol_dirty = true;
        dac = app.audio;
    }
    pthread_mutex_unlock(&state_lock);

    if (!is_bt && dac) {
        int result = app_apply_volume(dac, vol);
        if (result != 0)
            app_logf("app", "DAC attenuation set warning: %d", result);
    }
    return 0;
}

unsigned int app_get_volume(void)
{
    return atomic_load(&active_vol);
}

bool app_volume_is_bluetooth(void)
{
    return atomic_load(&active_vol_is_bt);
}

void app_set_wifi_state(bool ready, bool connected, const char *ip, const char *ssid, const char *bssid)
{
    pthread_mutex_lock(&state_lock);
    app.wifi_ready = ready;
    app.wifi_connected = connected;
    if (ip)
        snprintf(app.wifi_ip, sizeof(app.wifi_ip), "%s", ip);
    if (ssid)
        snprintf(app.wifi_ssid, sizeof(app.wifi_ssid), "%s", ssid);
    if (bssid)
        snprintf(app.wifi_bssid, sizeof(app.wifi_bssid), "%s", bssid);
    pthread_mutex_unlock(&state_lock);
}

void app_get_wifi_state(bool *ready, bool *connected, char *ip, size_t ip_sz, char *ssid, size_t ssid_sz)
{
    pthread_mutex_lock(&state_lock);
    if (ready)
        *ready = app.wifi_ready;
    if (connected)
        *connected = app.wifi_connected;
    if (ip && ip_sz > 0)
        snprintf(ip, ip_sz, "%s", app.wifi_ip);
    if (ssid && ssid_sz > 0)
        snprintf(ssid, ssid_sz, "%s", app.wifi_ssid);
    pthread_mutex_unlock(&state_lock);
}

void app_set_bt_state(bool enabled, bool ready, bool connected, const char *addr, const char *name)
{
    pthread_mutex_lock(&state_lock);
    app.bt_enabled = enabled;
    app.bt_ready = ready;
    app.bt_connected = connected;
    if (addr)
        snprintf(app.bt_addr, sizeof(app.bt_addr), "%s", addr);
    if (name)
        snprintf(app.bt_name, sizeof(app.bt_name), "%s", name);
    pthread_mutex_unlock(&state_lock);
}

void app_get_bt_state(bool *enabled, bool *ready, bool *connected, char *addr, size_t addr_sz, char *name, size_t name_sz)
{
    pthread_mutex_lock(&state_lock);
    if (enabled)
        *enabled = app.bt_enabled;
    if (ready)
        *ready = app.bt_ready;
    if (connected)
        *connected = app.bt_connected;
    if (addr && addr_sz > 0)
        snprintf(addr, addr_sz, "%s", app.bt_addr);
    if (name && name_sz > 0)
        snprintf(name, name_sz, "%s", app.bt_name);
    pthread_mutex_unlock(&state_lock);
}

void app_request_exit(void)
{
    exit_requested = 1;
}

bool app_exiting(void)
{
    return exit_requested != 0;
}
