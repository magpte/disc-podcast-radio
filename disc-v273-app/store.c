#include "store.h"

#include "app.h"
#include "dyn_libs.h"
#include "util.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define STORE_DEFAULTS_VERSION "3"
#define STORE_DEFAULT_DL_LIMIT 512

static const store_station_t k_default_stations[] = {
    {"国家台", "中国之声 CNR-1", "https://lhttp.qtfm.cn/live/15318317/64k.mp3"},
    {"国家台", "经济之声 CNR-2", "http://ngcdn002.cnr.cn/live/jjzs/index.m3u8"},
    {"国家台", "音乐之声 CNR-3", "http://ngcdn003.cnr.cn/live/yyzs/index.m3u8"},
    {"流行音乐", "广东音乐之声", "https://lhttp.qtfm.cn/live/1260/64k.mp3"},
    {"新闻资讯", "广东新闻广播", "https://lhttp.qtfm.cn/live/1254/64k.mp3"},
    {"新闻资讯", "广东珠江经济台", "https://lhttp.qtfm.cn/live/1259/64k.mp3"},
    {"新闻资讯", "北京新闻广播", "https://lhttp.qtfm.cn/live/339/64k.mp3"},
    {"新闻资讯", "上海新闻广播", "http://lhttp.qingting.fm/live/270/64k.mp3"},
    {"财经", "第一财经广播", "http://lhttp.qingting.fm/live/276/64k.mp3"},
    {"轻音乐/爵士", "清晨音乐台", "http://lhttp.qingting.fm/live/4915/64k.mp3"},
    {"轻音乐/爵士", "怀旧金曲", "http://lhttp.qingting.fm/live/4917/64k.mp3"},
    {"轻音乐/爵士", "Radio Paradise", "https://stream.radioparadise.com/mp3-128"},
    {"轻音乐/爵士", "SomaFM Groove Salad", "https://ice1.somafm.com/groovesalad-128-mp3"},
    {"古典世界", "NPO Radio 4 古典", "https://icecast.omroep.nl/radio4-bb-mp3"},
    {"国际新闻", "BBC World Service", "https://stream.live.vc.bbcmedia.co.uk/bbc_world_service"},
    {"国际新闻", "CRI 中文环球广播", "http://sk.cri.cn/hyhq.m3u8"},
};

static const store_podcast_meta_t k_default_podcasts[] = {
    {"buhsy", "不合时宜", "https://feed.xyzfm.space/ww7cqnybekty", "", "", 0},
    {"gcores", "机核网 GCORES", "https://alioss.gcores.com/feeds/apple_podcast_v1.xml", "", "", 0},
    {"leftright", "忽左忽右", "https://feed.xyzfm.space/cv4bkgpuglwp", "", "", 0},
    {"ritan", "日谈公园", "https://www.ximalaya.com/album/5574153.xml", "", "", 0},
};

unsigned int store_default_podcast_count(void)
{
    return (unsigned int)(sizeof(k_default_podcasts) / sizeof(k_default_podcasts[0]));
}

const store_podcast_meta_t *store_default_podcasts(void)
{
    return k_default_podcasts;
}

unsigned int store_default_station_count(void)
{
    return (unsigned int)(sizeof(k_default_stations) / sizeof(k_default_stations[0]));
}

const store_station_t *store_default_stations(void)
{
    return k_default_stations;
}

static pthread_mutex_t g_store_lock = PTHREAD_MUTEX_INITIALIZER;
static dyn_sqlite3_t *g_db;
static const dyn_sqlite_api_t *g_sq;
static char g_data_dir[PATH_MAX];

static bool sql_exec_locked(const char *sql)
{
    int rc = g_sq->exec(g_db, sql, NULL, NULL, NULL);
    if (rc != DYN_SQLITE_OK) {
        app_logf("store", "SQL error (%d): %s", rc, g_sq->errmsg(g_db));
        return false;
    }
    return true;
}

static int sql_count_locked(const char *table_sql)
{
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db, table_sql, -1, &st, NULL) != DYN_SQLITE_OK)
        return -1;
    int cnt = 0;
    if (g_sq->step(st) == DYN_SQLITE_ROW)
        cnt = g_sq->column_int(st, 0);
    g_sq->finalize(st);
    return cnt;
}

static bool kv_get_locked(const char *key, char *out, size_t out_sz)
{
    if (!g_db || !key || !out || out_sz == 0)
        return false;
    out[0] = '\0';
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db, "SELECT val FROM kv WHERE key = ?1;", -1, &st, NULL) != DYN_SQLITE_OK)
        return false;
    g_sq->bind_text(st, 1, key, -1, DYN_SQLITE_TRANSIENT);
    bool found = false;
    if (g_sq->step(st) == DYN_SQLITE_ROW) {
        const unsigned char *v = g_sq->column_text(st, 0);
        if (v) {
            snprintf(out, out_sz, "%s", (const char *)v);
            found = true;
        }
    }
    g_sq->finalize(st);
    return found;
}

static bool kv_set_locked(const char *key, const char *val)
{
    if (!g_db || !key || !val)
        return false;
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db,
                         "INSERT INTO kv(key, val) VALUES(?1, ?2) "
                         "ON CONFLICT(key) DO UPDATE SET val = excluded.val;",
                         -1, &st, NULL) != DYN_SQLITE_OK)
        return false;
    g_sq->bind_text(st, 1, key, -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_text(st, 2, val, -1, DYN_SQLITE_TRANSIENT);
    int rc = g_sq->step(st);
    g_sq->finalize(st);
    return rc == DYN_SQLITE_DONE;
}

static bool replace_stations_locked(const store_station_t *items, unsigned int count)
{
    if (!sql_exec_locked("BEGIN IMMEDIATE;"))
        return false;
    if (!sql_exec_locked("DELETE FROM stations;")) {
        sql_exec_locked("ROLLBACK;");
        return false;
    }
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db,
                         "INSERT INTO stations(ord, category, name, url) VALUES(?1, ?2, ?3, ?4);",
                         -1, &st, NULL) != DYN_SQLITE_OK) {
        sql_exec_locked("ROLLBACK;");
        return false;
    }
    bool ok = true;
    for (unsigned int i = 0; i < count; ++i) {
        if (!items[i].name[0] || !items[i].url[0])
            continue;
        g_sq->reset(st);
        g_sq->clear_bindings(st);
        g_sq->bind_int(st, 1, (int)i);
        g_sq->bind_text(st, 2, items[i].category[0] ? items[i].category : "网络电台", -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 3, items[i].name, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 4, items[i].url, -1, DYN_SQLITE_TRANSIENT);
        if (g_sq->step(st) != DYN_SQLITE_DONE) {
            ok = false;
            break;
        }
    }
    g_sq->finalize(st);
    return sql_exec_locked(ok ? "COMMIT;" : "ROLLBACK;") && ok;
}

static void migrate_legacy_podcast_url(const char *in_url, char *out_url, size_t out_sz,
                                       char *out_id, size_t id_sz, char *out_title, size_t title_sz)
{
    if (strcmp(in_url, "https://feeds.fireside.fm/storyfm/rss") == 0 ||
        strcmp(in_url, "https://feeds.storyfm.cn/storyfm.xml") == 0) {
        util_copy_str(out_id, id_sz, k_default_podcasts[0].id);
        util_copy_str(out_title, title_sz, k_default_podcasts[0].title);
        util_copy_str(out_url, out_sz, k_default_podcasts[0].url);
    } else if (strcmp(in_url, "https://feed.xyzfm.space/8y7m5n04y8w9") == 0) {
        util_copy_str(out_id, id_sz, k_default_podcasts[1].id);
        util_copy_str(out_title, title_sz, k_default_podcasts[1].title);
        util_copy_str(out_url, out_sz, k_default_podcasts[1].url);
    } else if (strcmp(in_url, "https://feed.xyzfm.space/42y25528z392") == 0) {
        util_copy_str(out_id, id_sz, k_default_podcasts[2].id);
        util_copy_str(out_title, title_sz, k_default_podcasts[2].title);
        util_copy_str(out_url, out_sz, k_default_podcasts[2].url);
    } else if (strcmp(in_url, "https://feed.xyzfm.space/6q9x5z4y1m89") == 0) {
        util_copy_str(out_id, id_sz, k_default_podcasts[3].id);
        util_copy_str(out_title, title_sz, k_default_podcasts[3].title);
        util_copy_str(out_url, out_sz, k_default_podcasts[3].url);
    } else {
        util_copy_str(out_url, out_sz, in_url);
    }
}

static void migrate_legacy_station_url(const char *in_url, char *out_url, size_t out_sz)
{
    if (strcmp(in_url, "http://ngcdn001.cnr.cn/live/zgzs/index.m3u8") == 0)
        util_copy_str(out_url, out_sz, k_default_stations[0].url);
    else if (strcmp(in_url, "http://stream.live.vc.bbcmedia.co.uk/bbc_world_service") == 0)
        util_copy_str(out_url, out_sz, k_default_stations[14].url);
    else if (strcmp(in_url, "http://stream.zeno.fm/f3wvbbqmdg8uv") == 0 ||
             strcmp(in_url, "https://stream.zeno.fm/f3wvbbqmdg8uv") == 0)
        util_copy_str(out_url, out_sz, k_default_stations[10].url);
    else
        util_copy_str(out_url, out_sz, in_url);
}

static bool save_feed_episodes_locked(const char *feed_url, const char *feed_title,
                                      const char *etag, const char *last_modified,
                                      int64_t refreshed_at,
                                      const pod_ep_t *eps, unsigned int ep_count)
{
    if (!feed_url || !feed_url[0])
        return false;
    if (ep_count > MAX_POD_EPS)
        ep_count = MAX_POD_EPS;

    if (!sql_exec_locked("BEGIN IMMEDIATE;"))
        return false;

    bool ok = true;
    dyn_sqlite3_stmt_t *up = NULL;
    if (g_sq->prepare_v2(g_db,
                         "UPDATE podcasts SET "
                         "title = CASE WHEN ?2 != '' THEN ?2 ELSE title END, "
                         "etag = ?3, last_modified = ?4, refreshed_at = ?5 "
                         "WHERE url = ?1;",
                         -1, &up, NULL) != DYN_SQLITE_OK) {
        sql_exec_locked("ROLLBACK;");
        return false;
    }
    g_sq->bind_text(up, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_text(up, 2, feed_title ? feed_title : "", -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_text(up, 3, etag ? etag : "", -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_text(up, 4, last_modified ? last_modified : "", -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_int64(up, 5, refreshed_at);
    if (g_sq->step(up) != DYN_SQLITE_DONE)
        ok = false;
    g_sq->finalize(up);

    if (ok) {
        dyn_sqlite3_stmt_t *del = NULL;
        if (g_sq->prepare_v2(g_db, "DELETE FROM episodes WHERE feed_url = ?1;", -1, &del, NULL) == DYN_SQLITE_OK) {
            g_sq->bind_text(del, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(del) != DYN_SQLITE_DONE)
                ok = false;
            g_sq->finalize(del);
        } else {
            ok = false;
        }
    }

    if (ok && eps && ep_count > 0) {
        dyn_sqlite3_stmt_t *ins = NULL;
        if (g_sq->prepare_v2(g_db,
                             "INSERT INTO episodes(feed_url, ord, title, audio_url, duration_sec) "
                             "VALUES(?1, ?2, ?3, ?4, ?5);",
                             -1, &ins, NULL) == DYN_SQLITE_OK) {
            for (unsigned int i = 0; i < ep_count; ++i) {
                if (!eps[i].title[0] || !eps[i].url[0])
                    continue;
                g_sq->reset(ins);
                g_sq->clear_bindings(ins);
                g_sq->bind_text(ins, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_int(ins, 2, (int)i);
                g_sq->bind_text(ins, 3, eps[i].title, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_text(ins, 4, eps[i].url, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_int(ins, 5, eps[i].duration_sec > 0 ? eps[i].duration_sec : 0);
                if (g_sq->step(ins) != DYN_SQLITE_DONE) {
                    ok = false;
                    break;
                }
            }
            g_sq->finalize(ins);
        } else {
            ok = false;
        }
    }

    return sql_exec_locked(ok ? "COMMIT;" : "ROLLBACK;") && ok;
}

static bool replace_podcasts_locked(const store_podcast_meta_t *items, unsigned int count)
{
    if (count > MAX_POD_FEEDS)
        count = MAX_POD_FEEDS;
    if (!sql_exec_locked("BEGIN IMMEDIATE;"))
        return false;

    /* Remove stale podcasts and orphaned episodes, preserve cached metadata for kept URLs */
    if (!sql_exec_locked("DELETE FROM podcasts;")) {
        sql_exec_locked("ROLLBACK;");
        return false;
    }

    dyn_sqlite3_stmt_t *ins = NULL;
    if (g_sq->prepare_v2(g_db,
                         "INSERT OR IGNORE INTO podcasts(ord, id, title, url, etag, last_modified, refreshed_at) "
                         "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
                         -1, &ins, NULL) != DYN_SQLITE_OK) {
        sql_exec_locked("ROLLBACK;");
        return false;
    }
    bool ok = true;
    for (unsigned int i = 0; i < count; ++i) {
        if (!items[i].url[0])
            continue;
        g_sq->reset(ins);
        g_sq->clear_bindings(ins);
        g_sq->bind_int(ins, 1, (int)i);
        g_sq->bind_text(ins, 2, items[i].id, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(ins, 3, items[i].title[0] ? items[i].title : "未命名播客", -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(ins, 4, items[i].url, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(ins, 5, items[i].etag, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(ins, 6, items[i].last_modified, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_int64(ins, 7, items[i].refreshed_at);
        if (g_sq->step(ins) != DYN_SQLITE_DONE) {
            ok = false;
            break;
        }
    }
    g_sq->finalize(ins);

    if (ok)
        ok = sql_exec_locked("DELETE FROM episodes WHERE feed_url NOT IN (SELECT url FROM podcasts);");

    return sql_exec_locked(ok ? "COMMIT;" : "ROLLBACK;") && ok;
}

static bool save_breakpoint_locked(const char *url, const char *title, const char *subtitle,
                                   int pos_sec, int dur_sec)
{
    char key[768];
    key[0] = '\0';
    if (url && url[0] && strncasecmp(url, "http", 4) == 0)
        util_canonical_media_key(url, key, sizeof(key));
    if (!key[0])
        util_episode_bp_key(title, subtitle, key, sizeof(key));
    if (!key[0])
        return false;

    bool finished = (dur_sec > 30 && pos_sec >= dur_sec - 15);
    if (finished || pos_sec < 5) {
        dyn_sqlite3_stmt_t *del = NULL;
        if (g_sq->prepare_v2(g_db, "DELETE FROM breakpoints WHERE bp_key = ?1;", -1, &del, NULL) != DYN_SQLITE_OK)
            return false;
        g_sq->bind_text(del, 1, key, -1, DYN_SQLITE_TRANSIENT);
        g_sq->step(del);
        g_sq->finalize(del);

        char epk[512];
        util_episode_bp_key(title, subtitle, epk, sizeof(epk));
        if (epk[0] && strcmp(epk, key) != 0) {
            if (g_sq->prepare_v2(g_db, "DELETE FROM breakpoints WHERE bp_key = ?1;", -1, &del, NULL) == DYN_SQLITE_OK) {
                g_sq->bind_text(del, 1, epk, -1, DYN_SQLITE_TRANSIENT);
                g_sq->step(del);
                g_sq->finalize(del);
            }
        }
        return true;
    }

    int64_t now = (int64_t)time(NULL);
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db,
                         "INSERT INTO breakpoints(bp_key, url, title, subtitle, pos_sec, dur_sec, updated_at) "
                         "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7) "
                         "ON CONFLICT(bp_key) DO UPDATE SET "
                         "url = excluded.url, title = excluded.title, subtitle = excluded.subtitle, "
                         "pos_sec = excluded.pos_sec, dur_sec = excluded.dur_sec, updated_at = excluded.updated_at;",
                         -1, &st, NULL) != DYN_SQLITE_OK)
        return false;
    g_sq->bind_text(st, 1, key, -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_text(st, 2, url ? url : "", -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_text(st, 3, title ? title : "", -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_text(st, 4, subtitle ? subtitle : "", -1, DYN_SQLITE_TRANSIENT);
    g_sq->bind_int(st, 5, pos_sec);
    g_sq->bind_int(st, 6, dur_sec > 0 ? dur_sec : 0);
    g_sq->bind_int64(st, 7, now);
    int rc = g_sq->step(st);
    g_sq->finalize(st);
    return rc == DYN_SQLITE_DONE;
}

/* One-time migration from v2.x JSON files when DB is brand new. */
static void migrate_v2_json_locked(void)
{
    char path[PATH_MAX + 64];
    size_t len = 0;

    /* settings.json */
    snprintf(path, sizeof(path), "%s/settings.json", g_data_dir);
    char *raw = util_read_file_alloc(path, &len, 256 * 1024);
    if (raw) {
        mjson_val_t *root = mjson_parse(raw, len);
        if (root) {
            const mjson_val_t *lim = mjson_get(root, "play_download_limit_kbps");
            if (lim && lim->type == MJSON_NUMBER) {
                int v = (int)mjson_num(lim, STORE_DEFAULT_DL_LIMIT);
                if (v < 0) v = 0;
                if (v > 8192) v = 8192;
                char buf[32];
                snprintf(buf, sizeof(buf), "%d", v);
                kv_set_locked("play_dl_limit_kbps", buf);
            }
            mjson_free(root);
        }
        free(raw);
    }

    /* stations.json */
    snprintf(path, sizeof(path), "%s/stations.json", g_data_dir);
    raw = util_read_file_alloc(path, &len, 1024 * 1024);
    if (raw) {
        mjson_val_t *root = mjson_parse(raw, len);
        size_t n = mjson_arr_len(root);
        if (n > 0) {
            store_station_t *arr = calloc(n, sizeof(*arr));
            unsigned int cnt = 0;
            if (arr) {
                for (size_t i = 0; i < n; ++i) {
                    const mjson_val_t *it = mjson_arr_get(root, i);
                    const char *name = mjson_str(mjson_get(it, "name"));
                    const char *url = mjson_str(mjson_get(it, "url"));
                    const char *cat = mjson_str(mjson_get(it, "category"));
                    if (!name || !name[0] || !url || !url[0])
                        continue;
                    util_copy_str(arr[cnt].name, sizeof(arr[cnt].name), name);
                    util_copy_str(arr[cnt].category, sizeof(arr[cnt].category), (cat && cat[0]) ? cat : "网络电台");
                    migrate_legacy_station_url(url, arr[cnt].url, sizeof(arr[cnt].url));
                    ++cnt;
                }
                if (cnt > 0) {
                    replace_stations_locked(arr, cnt);
                    app_logf("store", "Migrated %u radio stations from v2.x stations.json", cnt);
                }
                free(arr);
            }
        }
        mjson_free(root);
        free(raw);
    }

    /* podcasts.json */
    snprintf(path, sizeof(path), "%s/podcasts.json", g_data_dir);
    raw = util_read_file_alloc(path, &len, 8 * 1024 * 1024);
    if (raw) {
        mjson_val_t *root = mjson_parse(raw, len);
        size_t n = mjson_arr_len(root);
        if (n > 0) {
            if (n > MAX_POD_FEEDS)
                n = MAX_POD_FEEDS;
            store_podcast_meta_t *metas = calloc(n, sizeof(*metas));
            if (metas) {
                unsigned int mcnt = 0;
                for (size_t i = 0; i < n; ++i) {
                    const mjson_val_t *it = mjson_arr_get(root, i);
                    const char *url = mjson_str(mjson_get(it, "url"));
                    if (!url || !url[0])
                        continue;
                    const char *id = mjson_str(mjson_get(it, "id"));
                    const char *title = mjson_str(mjson_get(it, "title"));
                    const char *etag = mjson_str(mjson_get(it, "etag"));
                    const char *lm = mjson_str(mjson_get(it, "last_modified"));
                    util_copy_str(metas[mcnt].id, sizeof(metas[mcnt].id), id ? id : "");
                    util_copy_str(metas[mcnt].title, sizeof(metas[mcnt].title), title ? title : "");
                    util_copy_str(metas[mcnt].etag, sizeof(metas[mcnt].etag), etag ? etag : "");
                    util_copy_str(metas[mcnt].last_modified, sizeof(metas[mcnt].last_modified), lm ? lm : "");
                    metas[mcnt].refreshed_at = (int64_t)mjson_num(mjson_get(it, "refreshed_at"), 0);
                    migrate_legacy_podcast_url(url,
                                               metas[mcnt].url, sizeof(metas[mcnt].url),
                                               metas[mcnt].id, sizeof(metas[mcnt].id),
                                               metas[mcnt].title, sizeof(metas[mcnt].title));
                    ++mcnt;
                }
                if (mcnt > 0 && replace_podcasts_locked(metas, mcnt)) {
                    for (size_t i = 0; i < n && i < mcnt; ++i) {
                        const mjson_val_t *it = mjson_arr_get(root, i);
                        const mjson_val_t *eps_arr = mjson_get(it, "episodes");
                        size_t en = mjson_arr_len(eps_arr);
                        if (en == 0)
                            continue;
                        if (en > MAX_POD_EPS)
                            en = MAX_POD_EPS;
                        pod_ep_t *eps = calloc(en, sizeof(*eps));
                        if (!eps)
                            continue;
                        unsigned int ec = 0;
                        for (size_t j = 0; j < en; ++j) {
                            const mjson_val_t *ep = mjson_arr_get(eps_arr, j);
                            const char *et = mjson_str(mjson_get(ep, "title"));
                            const char *eu = mjson_str(mjson_get(ep, "audio_url"));
                            const char *ed = mjson_str(mjson_get(ep, "duration"));
                            if (!et || !et[0] || !eu || !eu[0])
                                continue;
                            util_copy_str(eps[ec].title, sizeof(eps[ec].title), et);
                            util_copy_str(eps[ec].url, sizeof(eps[ec].url), eu);
                            eps[ec].duration_sec = util_parse_duration_sec(ed);
                            ++ec;
                        }
                        if (ec > 0)
                            save_feed_episodes_locked(metas[i].url, metas[i].title,
                                                      metas[i].etag, metas[i].last_modified,
                                                      metas[i].refreshed_at, eps, ec);
                        free(eps);
                    }
                    app_logf("store", "Migrated %u podcasts from v2.x podcasts.json", mcnt);
                }
                free(metas);
            }
        }
        mjson_free(root);
        free(raw);
    }

    /* breakpoints.json (map of key -> Breakpoint object) */
    snprintf(path, sizeof(path), "%s/breakpoints.json", g_data_dir);
    raw = util_read_file_alloc(path, &len, 2 * 1024 * 1024);
    if (raw) {
        mjson_val_t *root = mjson_parse(raw, len);
        if (root && root->type == MJSON_OBJECT) {
            unsigned int bcnt = 0;
            for (size_t i = 0; i < root->count; ++i) {
                const mjson_val_t *bp = &root->items[i];
                const char *u = mjson_str(mjson_get(bp, "stream_url"));
                const char *t = mjson_str(mjson_get(bp, "title"));
                const char *sub = mjson_str(mjson_get(bp, "subtitle"));
                int pos = (int)mjson_num(mjson_get(bp, "position"), 0);
                int dur = (int)mjson_num(mjson_get(bp, "duration"), 0);
                if (pos >= 5) {
                    save_breakpoint_locked(u, t, sub, pos, dur);
                    ++bcnt;
                }
            }
            if (bcnt > 0)
                app_logf("store", "Migrated %u breakpoints from v2.x breakpoints.json", bcnt);
        }
        mjson_free(root);
        free(raw);
    }
}

int store_init(const char *data_dir)
{
    if (!data_dir || !data_dir[0])
        return -1;
    pthread_mutex_lock(&g_store_lock);
    if (g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return 0;
    }
    g_sq = dyn_sqlite_get();
    if (!g_sq) {
        pthread_mutex_unlock(&g_store_lock);
        return -1;
    }
    util_mkdir_p(data_dir);
    util_copy_str(g_data_dir, sizeof(g_data_dir), data_dir);

    char db_path[PATH_MAX + 64];
    snprintf(db_path, sizeof(db_path), "%s/podcast_v3.db", data_dir);
    int rc = g_sq->open_v2(db_path, &g_db,
                           DYN_SQLITE_OPEN_READWRITE | DYN_SQLITE_OPEN_CREATE | DYN_SQLITE_OPEN_FULLMUTEX,
                           NULL);
    if (rc != DYN_SQLITE_OK || !g_db) {
        app_logf("store", "sqlite3_open_v2(%s) failed: %d", db_path, rc);
        g_db = NULL;
        pthread_mutex_unlock(&g_store_lock);
        return -1;
    }
    g_sq->busy_timeout(g_db, 3000);
    sql_exec_locked("PRAGMA journal_mode=WAL;");
    sql_exec_locked("PRAGMA synchronous=NORMAL;");

    const char *schema =
        "CREATE TABLE IF NOT EXISTS kv ("
        "  key TEXT PRIMARY KEY,"
        "  val TEXT NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS podcasts ("
        "  ord INTEGER PRIMARY KEY,"
        "  id TEXT NOT NULL DEFAULT '',"
        "  title TEXT NOT NULL DEFAULT '',"
        "  url TEXT UNIQUE NOT NULL,"
        "  etag TEXT NOT NULL DEFAULT '',"
        "  last_modified TEXT NOT NULL DEFAULT '',"
        "  refreshed_at INTEGER NOT NULL DEFAULT 0"
        ");"
        "CREATE TABLE IF NOT EXISTS episodes ("
        "  feed_url TEXT NOT NULL,"
        "  ord INTEGER NOT NULL,"
        "  title TEXT NOT NULL,"
        "  audio_url TEXT NOT NULL,"
        "  duration_sec INTEGER NOT NULL DEFAULT 0,"
        "  PRIMARY KEY(feed_url, ord)"
        ");"
        "CREATE TABLE IF NOT EXISTS stations ("
        "  ord INTEGER PRIMARY KEY,"
        "  category TEXT NOT NULL DEFAULT '网络电台',"
        "  name TEXT NOT NULL,"
        "  url TEXT NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS station_favorites ("
        "  category TEXT NOT NULL,"
        "  url TEXT NOT NULL,"
        "  favorited_at INTEGER NOT NULL DEFAULT 0,"
        "  PRIMARY KEY(category, url)"
        ");"
        "CREATE TABLE IF NOT EXISTS breakpoints ("
        "  bp_key TEXT PRIMARY KEY,"
        "  url TEXT NOT NULL DEFAULT '',"
        "  title TEXT NOT NULL DEFAULT '',"
        "  subtitle TEXT NOT NULL DEFAULT '',"
        "  pos_sec INTEGER NOT NULL DEFAULT 0,"
        "  dur_sec INTEGER NOT NULL DEFAULT 0,"
        "  updated_at INTEGER NOT NULL DEFAULT 0"
        ");"
        "CREATE TABLE IF NOT EXISTS podcast_playlist ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  feed_title TEXT NOT NULL DEFAULT '',"
        "  title TEXT NOT NULL,"
        "  audio_url TEXT UNIQUE NOT NULL,"
        "  duration_sec INTEGER NOT NULL DEFAULT 0,"
        "  added_at INTEGER NOT NULL DEFAULT 0"
        ");";

    if (!sql_exec_locked(schema)) {
        g_sq->close(g_db);
        g_db = NULL;
        pthread_mutex_unlock(&g_store_lock);
        return -1;
    }

    int pcnt = sql_count_locked("SELECT COUNT(*) FROM podcasts;");
    int scnt = sql_count_locked("SELECT COUNT(*) FROM stations;");
    if (pcnt == 0 && scnt == 0) {
        migrate_v2_json_locked();
        pcnt = sql_count_locked("SELECT COUNT(*) FROM podcasts;");
        scnt = sql_count_locked("SELECT COUNT(*) FROM stations;");
    }

    if (pcnt == 0)
        replace_podcasts_locked(k_default_podcasts, store_default_podcast_count());
    if (scnt == 0)
        replace_stations_locked(k_default_stations, store_default_station_count());

    char dv[32];
    if (!kv_get_locked("defaults_version", dv, sizeof(dv)))
        kv_set_locked("defaults_version", STORE_DEFAULTS_VERSION);

    pthread_mutex_unlock(&g_store_lock);
    return 0;
}

void store_close(void)
{
    pthread_mutex_lock(&g_store_lock);
    if (g_db && g_sq) {
        g_sq->close(g_db);
        g_db = NULL;
    }
    pthread_mutex_unlock(&g_store_lock);
}

bool store_is_ready(void)
{
    pthread_mutex_lock(&g_store_lock);
    bool r = g_db != NULL;
    pthread_mutex_unlock(&g_store_lock);
    return r;
}

bool store_kv_get(const char *key, char *out, size_t out_sz)
{
    pthread_mutex_lock(&g_store_lock);
    bool ok = g_db ? kv_get_locked(key, out, out_sz) : false;
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_kv_set(const char *key, const char *val)
{
    pthread_mutex_lock(&g_store_lock);
    bool ok = g_db ? kv_set_locked(key, val) : false;
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

int store_get_dl_limit_kbps(void)
{
    char buf[32];
    if (!store_kv_get("play_dl_limit_kbps", buf, sizeof(buf)) || !buf[0])
        return STORE_DEFAULT_DL_LIMIT;
    char *ep = NULL;
    long v = strtol(buf, &ep, 10);
    if (ep == buf || v < 0 || v > 8192)
        return STORE_DEFAULT_DL_LIMIT;
    return (int)v;
}

bool store_set_dl_limit_kbps(int kbps)
{
    if (kbps < 0) kbps = 0;
    if (kbps > 8192) kbps = 8192;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", kbps);
    return store_kv_set("play_dl_limit_kbps", buf);
}

int store_get_auto_sleep_sec(void)
{
    char buf[32];
    if (!store_kv_get("auto_sleep_sec", buf, sizeof(buf)) || !buf[0])
        return 60;
    char *ep = NULL;
    long v = strtol(buf, &ep, 10);
    if (ep == buf)
        return 60;
    if (v <= 0)
        return 0;
    if (v == 30)
        return 30;
    return 60;
}

bool store_set_auto_sleep_sec(int sec)
{
    int norm = (sec <= 0) ? 0 : ((sec == 30) ? 30 : 60);
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", norm);
    return store_kv_set("auto_sleep_sec", buf);
}

void store_get_bt_codec(char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    char buf[32];
    if (store_kv_get("bt_codec", buf, sizeof(buf)) && strcasecmp(buf, "aac") == 0)
        util_copy_str(out, out_sz, "aac");
    else
        util_copy_str(out, out_sz, "sbc");
}

bool store_set_bt_codec(const char *codec)
{
    const char *norm = (codec && strcasecmp(codec, "aac") == 0) ? "aac" : "sbc";
    return store_kv_set("bt_codec", norm);
}

int store_get_dsee_mode(void)
{
    char buf[32];
    if (!store_kv_get("dsee_mode", buf, sizeof(buf)) || !buf[0])
        return 0;
    char *ep = NULL;
    long v = strtol(buf, &ep, 10);
    if (ep == buf || v < 0 || v > 3)
        return 0;
    return (int)v;
}

bool store_set_dsee_mode(int mode)
{
    int norm = (mode >= 0 && mode <= 3) ? mode : 0;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", norm);
    return store_kv_set("dsee_mode", buf);
}

int store_get_dsee_upsample(void)
{
    char buf[32];
    if (!store_kv_get("dsee_upsample", buf, sizeof(buf)) || !buf[0])
        return 0;
    char *ep = NULL;
    long v = strtol(buf, &ep, 10);
    if (ep == buf || v < 0 || v > 2)
        return 0;
    return (int)v;
}

bool store_set_dsee_upsample(int upsample)
{
    int norm = (upsample >= 0 && upsample <= 2) ? upsample : 0;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", norm);
    return store_kv_set("dsee_upsample", buf);
}

bool store_list_podcast_meta(store_podcast_meta_t **out_arr, unsigned int *out_count)
{
    if (!out_arr || !out_count)
        return false;
    *out_arr = NULL;
    *out_count = 0;

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    int cnt = sql_count_locked("SELECT COUNT(*) FROM podcasts;");
    if (cnt <= 0) {
        pthread_mutex_unlock(&g_store_lock);
        return true;
    }
    if (cnt > MAX_POD_FEEDS)
        cnt = MAX_POD_FEEDS;
    store_podcast_meta_t *arr = calloc((size_t)cnt, sizeof(*arr));
    if (!arr) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    dyn_sqlite3_stmt_t *st = NULL;
    unsigned int n = 0;
    if (g_sq->prepare_v2(g_db,
                         "SELECT id, title, url, etag, last_modified, refreshed_at "
                         "FROM podcasts ORDER BY ord ASC;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        while (g_sq->step(st) == DYN_SQLITE_ROW && n < (unsigned int)cnt) {
            const unsigned char *s;
            s = g_sq->column_text(st, 0);
            util_copy_str(arr[n].id, sizeof(arr[n].id), s ? (const char *)s : "");
            s = g_sq->column_text(st, 1);
            util_copy_str(arr[n].title, sizeof(arr[n].title), s ? (const char *)s : "");
            s = g_sq->column_text(st, 2);
            util_copy_str(arr[n].url, sizeof(arr[n].url), s ? (const char *)s : "");
            s = g_sq->column_text(st, 3);
            util_copy_str(arr[n].etag, sizeof(arr[n].etag), s ? (const char *)s : "");
            s = g_sq->column_text(st, 4);
            util_copy_str(arr[n].last_modified, sizeof(arr[n].last_modified), s ? (const char *)s : "");
            arr[n].refreshed_at = g_sq->column_int64(st, 5);
            ++n;
        }
        g_sq->finalize(st);
    }
    pthread_mutex_unlock(&g_store_lock);
    *out_arr = arr;
    *out_count = n;
    return true;
}

bool store_replace_podcasts_preserve_cache(const store_podcast_meta_t *items, unsigned int count)
{
    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    /* Preserve existing etag/last_modified/refreshed_at for matching URLs */
    store_podcast_meta_t *merged = NULL;
    if (count > 0) {
        merged = calloc(count, sizeof(*merged));
        if (!merged) {
            pthread_mutex_unlock(&g_store_lock);
            return false;
        }
        memcpy(merged, items, count * sizeof(*merged));
        dyn_sqlite3_stmt_t *q = NULL;
        if (g_sq->prepare_v2(g_db,
                             "SELECT id, etag, last_modified, refreshed_at FROM podcasts WHERE url = ?1;",
                             -1, &q, NULL) == DYN_SQLITE_OK) {
            for (unsigned int i = 0; i < count; ++i) {
                g_sq->reset(q);
                g_sq->clear_bindings(q);
                g_sq->bind_text(q, 1, merged[i].url, -1, DYN_SQLITE_TRANSIENT);
                if (g_sq->step(q) == DYN_SQLITE_ROW) {
                    const unsigned char *s;
                    if (!merged[i].id[0] && (s = g_sq->column_text(q, 0)))
                        util_copy_str(merged[i].id, sizeof(merged[i].id), (const char *)s);
                    if (!merged[i].etag[0] && (s = g_sq->column_text(q, 1)))
                        util_copy_str(merged[i].etag, sizeof(merged[i].etag), (const char *)s);
                    if (!merged[i].last_modified[0] && (s = g_sq->column_text(q, 2)))
                        util_copy_str(merged[i].last_modified, sizeof(merged[i].last_modified), (const char *)s);
                    if (merged[i].refreshed_at == 0)
                        merged[i].refreshed_at = g_sq->column_int64(q, 3);
                }
            }
            g_sq->finalize(q);
        }
    }
    bool ok = replace_podcasts_locked(merged, count);
    free(merged);
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_has_podcast_url(const char *feed_url)
{
    if (!feed_url || !feed_url[0])
        return false;
    bool found = false;
    pthread_mutex_lock(&g_store_lock);
    if (g_db) {
        dyn_sqlite3_stmt_t *st = NULL;
        if (g_sq->prepare_v2(g_db, "SELECT 1 FROM podcasts WHERE url = ?1 LIMIT 1;",
                             -1, &st, NULL) == DYN_SQLITE_OK) {
            g_sq->bind_text(st, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(st) == DYN_SQLITE_ROW)
                found = true;
            g_sq->finalize(st);
        }
    }
    pthread_mutex_unlock(&g_store_lock);
    return found;
}

bool store_add_podcast(const char *id, const char *title, const char *feed_url,
                       const pod_ep_t *initial_eps, unsigned int initial_ep_count)
{
    if (!feed_url || !feed_url[0])
        return false;
    if (initial_ep_count > MAX_POD_EPS)
        initial_ep_count = MAX_POD_EPS;

    const char *safe_title = (title && title[0]) ? title : "未命名播客";
    char gen_id[64];
    if (id && id[0]) {
        util_copy_str(gen_id, sizeof(gen_id), id);
    } else {
        char hex[17];
        util_fnv1a_64_hex(feed_url, strlen(feed_url), hex);
        snprintf(gen_id, sizeof(gen_id), "p_%s", hex);
    }

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    bool exists = false;
    dyn_sqlite3_stmt_t *q = NULL;
    if (g_sq->prepare_v2(g_db, "SELECT 1 FROM podcasts WHERE url = ?1 LIMIT 1;",
                         -1, &q, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_text(q, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
        if (g_sq->step(q) == DYN_SQLITE_ROW)
            exists = true;
        g_sq->finalize(q);
    }

    bool ok = false;
    if (exists) {
        if (initial_eps && initial_ep_count > 0) {
            ok = save_feed_episodes_locked(feed_url, safe_title, "", "",
                                           (int64_t)time(NULL), initial_eps, initial_ep_count);
        } else {
            ok = true;
        }
        pthread_mutex_unlock(&g_store_lock);
        return ok;
    }

    int cur_cnt = sql_count_locked("SELECT COUNT(*) FROM podcasts;");
    if (cur_cnt < 0 || cur_cnt >= MAX_POD_FEEDS) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    if (!sql_exec_locked("BEGIN IMMEDIATE;")) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    int next_ord = 0;
    if (g_sq->prepare_v2(g_db, "SELECT COALESCE(MAX(ord) + 1, 0) FROM podcasts;",
                         -1, &q, NULL) == DYN_SQLITE_OK) {
        if (g_sq->step(q) == DYN_SQLITE_ROW)
            next_ord = g_sq->column_int(q, 0);
        g_sq->finalize(q);
    }

    ok = true;
    int64_t ref_at = (initial_eps && initial_ep_count > 0) ? (int64_t)time(NULL) : 0;
    dyn_sqlite3_stmt_t *ins = NULL;
    if (g_sq->prepare_v2(g_db,
                         "INSERT INTO podcasts(ord, id, title, url, etag, last_modified, refreshed_at) "
                         "VALUES(?1, ?2, ?3, ?4, '', '', ?5);",
                         -1, &ins, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_int(ins, 1, next_ord);
        g_sq->bind_text(ins, 2, gen_id, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(ins, 3, safe_title, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(ins, 4, feed_url, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_int64(ins, 5, ref_at);
        if (g_sq->step(ins) != DYN_SQLITE_DONE)
            ok = false;
        g_sq->finalize(ins);
    } else {
        ok = false;
    }

    if (ok && initial_eps && initial_ep_count > 0) {
        dyn_sqlite3_stmt_t *eins = NULL;
        if (g_sq->prepare_v2(g_db,
                             "INSERT OR REPLACE INTO episodes(feed_url, ord, title, audio_url, duration_sec) "
                             "VALUES(?1, ?2, ?3, ?4, ?5);",
                             -1, &eins, NULL) == DYN_SQLITE_OK) {
            for (unsigned int i = 0; i < initial_ep_count; ++i) {
                if (!initial_eps[i].title[0] || !initial_eps[i].url[0])
                    continue;
                g_sq->reset(eins);
                g_sq->clear_bindings(eins);
                g_sq->bind_text(eins, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_int(eins, 2, (int)i);
                g_sq->bind_text(eins, 3, initial_eps[i].title, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_text(eins, 4, initial_eps[i].url, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_int(eins, 5, initial_eps[i].duration_sec > 0 ? initial_eps[i].duration_sec : 0);
                if (g_sq->step(eins) != DYN_SQLITE_DONE) {
                    ok = false;
                    break;
                }
            }
            g_sq->finalize(eins);
        } else {
            ok = false;
        }
    }

    ok = sql_exec_locked(ok ? "COMMIT;" : "ROLLBACK;") && ok;
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_remove_podcast(const char *feed_url)
{
    if (!feed_url || !feed_url[0])
        return false;
    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    if (!sql_exec_locked("BEGIN IMMEDIATE;")) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    bool ok = true;
    int removed = 0;
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db, "DELETE FROM episodes WHERE feed_url = ?1;", -1, &st, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_text(st, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
        if (g_sq->step(st) != DYN_SQLITE_DONE)
            ok = false;
        g_sq->finalize(st);
    } else {
        ok = false;
    }

    if (ok) {
        if (g_sq->prepare_v2(g_db, "DELETE FROM podcasts WHERE url = ?1;", -1, &st, NULL) == DYN_SQLITE_OK) {
            g_sq->bind_text(st, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(st) != DYN_SQLITE_DONE)
                ok = false;
            else
                removed = g_sq->changes(g_db);
            g_sq->finalize(st);
        } else {
            ok = false;
        }
    }

    if (ok && removed > 0) {
        /* Shift ord to avoid UNIQUE/PK collision, then compact 0..N-1 in order */
        if (!sql_exec_locked("UPDATE podcasts SET ord = ord + 10000;")) {
            ok = false;
        } else {
            char **urls = NULL;
            unsigned int ucnt = 0;
            int total = sql_count_locked("SELECT COUNT(*) FROM podcasts;");
            if (total > 0) {
                urls = calloc((size_t)total, sizeof(char *));
                if (!urls) {
                    ok = false;
                } else if (g_sq->prepare_v2(g_db, "SELECT url FROM podcasts ORDER BY ord ASC;",
                                            -1, &st, NULL) == DYN_SQLITE_OK) {
                    while (g_sq->step(st) == DYN_SQLITE_ROW && ucnt < (unsigned int)total) {
                        const unsigned char *u = g_sq->column_text(st, 0);
                        if (u)
                            urls[ucnt++] = strdup((const char *)u);
                    }
                    g_sq->finalize(st);
                } else {
                    ok = false;
                }
            }
            if (ok && ucnt > 0) {
                if (g_sq->prepare_v2(g_db, "UPDATE podcasts SET ord = ?1 WHERE url = ?2;",
                                     -1, &st, NULL) == DYN_SQLITE_OK) {
                    for (unsigned int i = 0; i < ucnt; ++i) {
                        if (!urls[i])
                            continue;
                        g_sq->reset(st);
                        g_sq->clear_bindings(st);
                        g_sq->bind_int(st, 1, (int)i);
                        g_sq->bind_text(st, 2, urls[i], -1, DYN_SQLITE_TRANSIENT);
                        if (g_sq->step(st) != DYN_SQLITE_DONE) {
                            ok = false;
                            break;
                        }
                    }
                    g_sq->finalize(st);
                } else {
                    ok = false;
                }
            }
            if (urls) {
                for (unsigned int i = 0; i < ucnt; ++i)
                    free(urls[i]);
                free(urls);
            }
        }
    }

    ok = sql_exec_locked(ok ? "COMMIT;" : "ROLLBACK;") && ok;
    pthread_mutex_unlock(&g_store_lock);
    return ok && (removed > 0);
}

bool store_reorder_podcast(unsigned int from_idx, unsigned int to_idx)
{
    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    char *urls[MAX_POD_FEEDS] = {0};
    unsigned int n = 0;
    bool ok = true;
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db, "SELECT url FROM podcasts ORDER BY ord ASC;", -1, &st, NULL) == DYN_SQLITE_OK) {
        while (g_sq->step(st) == DYN_SQLITE_ROW && n < MAX_POD_FEEDS) {
            const unsigned char *u = g_sq->column_text(st, 0);
            if (!u)
                continue;
            urls[n] = strdup((const char *)u);
            if (!urls[n]) {
                ok = false;
                break;
            }
            ++n;
        }
        g_sq->finalize(st);
    } else {
        ok = false;
    }

    if (!ok || from_idx >= n || to_idx >= n) {
        for (unsigned int i = 0; i < n; ++i)
            free(urls[i]);
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    if (from_idx == to_idx) {
        for (unsigned int i = 0; i < n; ++i)
            free(urls[i]);
        pthread_mutex_unlock(&g_store_lock);
        return true;
    }

    char *moved = urls[from_idx];
    if (from_idx < to_idx) {
        for (unsigned int i = from_idx; i < to_idx; ++i)
            urls[i] = urls[i + 1];
    } else {
        for (unsigned int i = from_idx; i > to_idx; --i)
            urls[i] = urls[i - 1];
    }
    urls[to_idx] = moved;

    if (!sql_exec_locked("BEGIN IMMEDIATE;")) {
        ok = false;
    } else {
        if (!sql_exec_locked("UPDATE podcasts SET ord = ord + 10000;")) {
            ok = false;
        } else if (g_sq->prepare_v2(g_db, "UPDATE podcasts SET ord = ?1 WHERE url = ?2;",
                                    -1, &st, NULL) == DYN_SQLITE_OK) {
            for (unsigned int i = 0; i < n; ++i) {
                g_sq->reset(st);
                g_sq->clear_bindings(st);
                g_sq->bind_int(st, 1, (int)i);
                g_sq->bind_text(st, 2, urls[i], -1, DYN_SQLITE_TRANSIENT);
                if (g_sq->step(st) != DYN_SQLITE_DONE) {
                    ok = false;
                    break;
                }
            }
            g_sq->finalize(st);
        } else {
            ok = false;
        }
        ok = sql_exec_locked(ok ? "COMMIT;" : "ROLLBACK;") && ok;
    }

    for (unsigned int i = 0; i < n; ++i)
        free(urls[i]);
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_save_feed_episodes(const char *feed_url, const char *feed_title,
                              const char *etag, const char *last_modified,
                              int64_t refreshed_at,
                              const pod_ep_t *eps, unsigned int ep_count)
{
    pthread_mutex_lock(&g_store_lock);
    bool ok = g_db ? save_feed_episodes_locked(feed_url, feed_title, etag, last_modified, refreshed_at, eps, ep_count) : false;
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_update_feed_validated(const char *feed_url, const char *etag,
                                 const char *last_modified, int64_t refreshed_at)
{
    pthread_mutex_lock(&g_store_lock);
    if (!g_db || !feed_url || !feed_url[0]) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    dyn_sqlite3_stmt_t *st = NULL;
    bool ok = false;
    if (g_sq->prepare_v2(g_db,
                         "UPDATE podcasts SET "
                         "etag = CASE WHEN ?2 != '' THEN ?2 ELSE etag END, "
                         "last_modified = CASE WHEN ?3 != '' THEN ?3 ELSE last_modified END, "
                         "refreshed_at = ?4 WHERE url = ?1;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_text(st, 1, feed_url, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 2, etag ? etag : "", -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 3, last_modified ? last_modified : "", -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_int64(st, 4, refreshed_at);
        ok = (g_sq->step(st) == DYN_SQLITE_DONE);
        g_sq->finalize(st);
    }
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_load_feeds_snapshot(pod_feed_list_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    int fcnt = sql_count_locked("SELECT COUNT(*) FROM podcasts;");
    if (fcnt <= 0) {
        pthread_mutex_unlock(&g_store_lock);
        return true;
    }
    if (fcnt > MAX_POD_FEEDS)
        fcnt = MAX_POD_FEEDS;
    pod_feed_t *feeds = calloc((size_t)fcnt, sizeof(*feeds));
    if (!feeds) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    dyn_sqlite3_stmt_t *st = NULL;
    unsigned int n = 0;
    if (g_sq->prepare_v2(g_db,
                         "SELECT id, title, url, etag, last_modified, refreshed_at "
                         "FROM podcasts ORDER BY ord ASC;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        while (g_sq->step(st) == DYN_SQLITE_ROW && n < (unsigned int)fcnt) {
            const unsigned char *s;
            s = g_sq->column_text(st, 0);
            util_copy_str(feeds[n].id, sizeof(feeds[n].id), s ? (const char *)s : "");
            s = g_sq->column_text(st, 1);
            util_copy_str(feeds[n].title, sizeof(feeds[n].title), s ? (const char *)s : "");
            s = g_sq->column_text(st, 2);
            util_copy_str(feeds[n].url, sizeof(feeds[n].url), s ? (const char *)s : "");
            s = g_sq->column_text(st, 3);
            util_copy_str(feeds[n].etag, sizeof(feeds[n].etag), s ? (const char *)s : "");
            s = g_sq->column_text(st, 4);
            util_copy_str(feeds[n].last_modified, sizeof(feeds[n].last_modified), s ? (const char *)s : "");
            feeds[n].refreshed_at = g_sq->column_int64(st, 5);
            ++n;
        }
        g_sq->finalize(st);
    }

    dyn_sqlite3_stmt_t *eq = NULL;
    dyn_sqlite3_stmt_t *ecq = NULL;
    if (g_sq->prepare_v2(g_db, "SELECT COUNT(*) FROM episodes WHERE feed_url = ?1;", -1, &ecq, NULL) == DYN_SQLITE_OK &&
        g_sq->prepare_v2(g_db, "SELECT title, audio_url, duration_sec FROM episodes WHERE feed_url = ?1 ORDER BY ord ASC;",
                         -1, &eq, NULL) == DYN_SQLITE_OK) {
        for (unsigned int i = 0; i < n; ++i) {
            g_sq->reset(ecq);
            g_sq->clear_bindings(ecq);
            g_sq->bind_text(ecq, 1, feeds[i].url, -1, DYN_SQLITE_TRANSIENT);
            int ecnt = 0;
            if (g_sq->step(ecq) == DYN_SQLITE_ROW)
                ecnt = g_sq->column_int(ecq, 0);
            if (ecnt <= 0)
                continue;
            if (ecnt > MAX_POD_EPS)
                ecnt = MAX_POD_EPS;
            feeds[i].eps = calloc((size_t)ecnt, sizeof(pod_ep_t));
            if (!feeds[i].eps)
                continue;
            g_sq->reset(eq);
            g_sq->clear_bindings(eq);
            g_sq->bind_text(eq, 1, feeds[i].url, -1, DYN_SQLITE_TRANSIENT);
            unsigned int ei = 0;
            while (g_sq->step(eq) == DYN_SQLITE_ROW && ei < (unsigned int)ecnt) {
                const unsigned char *s;
                s = g_sq->column_text(eq, 0);
                util_copy_str(feeds[i].eps[ei].title, sizeof(feeds[i].eps[ei].title), s ? (const char *)s : "");
                s = g_sq->column_text(eq, 1);
                util_copy_str(feeds[i].eps[ei].url, sizeof(feeds[i].eps[ei].url), s ? (const char *)s : "");
                feeds[i].eps[ei].duration_sec = g_sq->column_int(eq, 2);
                ++ei;
            }
            feeds[i].ep_count = ei;
        }
    }
    if (ecq) g_sq->finalize(ecq);
    if (eq) g_sq->finalize(eq);
    pthread_mutex_unlock(&g_store_lock);

    out->feeds = feeds;
    out->count = n;
    return true;
}

int store_find_episode_duration(const char *audio_url, const char *title)
{
    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return 0;
    }
    int dur = 0;
    dyn_sqlite3_stmt_t *st = NULL;
    if (audio_url && audio_url[0]) {
        if (g_sq->prepare_v2(g_db,
                             "SELECT duration_sec FROM episodes WHERE audio_url = ?1 AND duration_sec > 0 LIMIT 1;",
                             -1, &st, NULL) == DYN_SQLITE_OK) {
            g_sq->bind_text(st, 1, audio_url, -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(st) == DYN_SQLITE_ROW)
                dur = g_sq->column_int(st, 0);
            g_sq->finalize(st);
        }
    }
    if (dur <= 0 && title && title[0]) {
        if (g_sq->prepare_v2(g_db,
                             "SELECT duration_sec FROM episodes WHERE title = ?1 AND duration_sec > 0 LIMIT 1;",
                             -1, &st, NULL) == DYN_SQLITE_OK) {
            g_sq->bind_text(st, 1, title, -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(st) == DYN_SQLITE_ROW)
                dur = g_sq->column_int(st, 0);
            g_sq->finalize(st);
        }
    }
    pthread_mutex_unlock(&g_store_lock);
    return dur;
}

bool store_list_stations(store_station_t **out_arr, unsigned int *out_count)
{
    if (!out_arr || !out_count)
        return false;
    *out_arr = NULL;
    *out_count = 0;

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    int cnt = sql_count_locked("SELECT COUNT(*) FROM stations;");
    if (cnt <= 0) {
        pthread_mutex_unlock(&g_store_lock);
        return true;
    }
    store_station_t *arr = calloc((size_t)cnt, sizeof(*arr));
    if (!arr) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    dyn_sqlite3_stmt_t *st = NULL;
    unsigned int n = 0;
    if (g_sq->prepare_v2(g_db,
                         "SELECT category, name, url FROM stations ORDER BY ord ASC;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        while (g_sq->step(st) == DYN_SQLITE_ROW && n < (unsigned int)cnt) {
            const unsigned char *s;
            s = g_sq->column_text(st, 0);
            util_copy_str(arr[n].category, sizeof(arr[n].category), s ? (const char *)s : "网络电台");
            s = g_sq->column_text(st, 1);
            util_copy_str(arr[n].name, sizeof(arr[n].name), s ? (const char *)s : "");
            s = g_sq->column_text(st, 2);
            util_copy_str(arr[n].url, sizeof(arr[n].url), s ? (const char *)s : "");
            ++n;
        }
        g_sq->finalize(st);
    }
    pthread_mutex_unlock(&g_store_lock);
    *out_arr = arr;
    *out_count = n;
    return true;
}

bool store_replace_stations(const store_station_t *items, unsigned int count)
{
    pthread_mutex_lock(&g_store_lock);
    bool ok = g_db ? replace_stations_locked(items, count) : false;
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_toggle_station_favorite(const char *category, const char *url, bool *is_fav_out)
{
    if (!url || !url[0])
        return false;
    const char *cat = (category && category[0]) ? category : "网络电台";
    bool exists = false;
    bool ok = false;
    bool is_fav = false;

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db,
                         "SELECT 1 FROM station_favorites WHERE category = ?1 AND url = ?2 LIMIT 1;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_text(st, 1, cat, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 2, url, -1, DYN_SQLITE_TRANSIENT);
        if (g_sq->step(st) == DYN_SQLITE_ROW)
            exists = true;
        g_sq->finalize(st);
        st = NULL;

        if (exists) {
            if (g_sq->prepare_v2(g_db,
                                 "DELETE FROM station_favorites WHERE category = ?1 AND url = ?2;",
                                 -1, &st, NULL) == DYN_SQLITE_OK) {
                g_sq->bind_text(st, 1, cat, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_text(st, 2, url, -1, DYN_SQLITE_TRANSIENT);
                ok = (g_sq->step(st) == DYN_SQLITE_DONE);
                g_sq->finalize(st);
                is_fav = false;
            }
        } else {
            if (g_sq->prepare_v2(g_db,
                                 "INSERT INTO station_favorites(category, url, favorited_at) "
                                 "VALUES(?1, ?2, COALESCE((SELECT MAX(favorited_at) FROM station_favorites), 0) + 1);",
                                 -1, &st, NULL) == DYN_SQLITE_OK) {
                g_sq->bind_text(st, 1, cat, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_text(st, 2, url, -1, DYN_SQLITE_TRANSIENT);
                ok = (g_sq->step(st) == DYN_SQLITE_DONE);
                g_sq->finalize(st);
                is_fav = true;
            }
        }
    }
    pthread_mutex_unlock(&g_store_lock);

    if (ok && is_fav_out)
        *is_fav_out = is_fav;
    return ok;
}

bool store_load_radios_snapshot(radio_cat_list_t *out)
{
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    radio_cat_t *cats = calloc(MAX_RADIO_CATS, sizeof(*cats));
    if (!cats) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    unsigned int cat_count = 0;
    unsigned int cat_caps[MAX_RADIO_CATS] = {0};

    dyn_sqlite3_stmt_t *st = NULL;
    const char *sql =
        "SELECT s.category, s.name, s.url, "
        "       CASE WHEN f.favorited_at IS NOT NULL THEN 1 ELSE 0 END AS is_fav "
        "FROM stations s "
        "JOIN (SELECT category, MIN(ord) AS cat_ord FROM stations GROUP BY category) c "
        "  ON c.category = s.category "
        "LEFT JOIN station_favorites f "
        "  ON f.category = s.category AND f.url = s.url "
        "ORDER BY c.cat_ord ASC, "
        "         is_fav DESC, "
        "         COALESCE(f.favorited_at, 0) DESC, "
        "         s.ord ASC;";

    if (g_sq->prepare_v2(g_db, sql, -1, &st, NULL) == DYN_SQLITE_OK) {
        while (g_sq->step(st) == DYN_SQLITE_ROW) {
            const unsigned char *sc = g_sq->column_text(st, 0);
            const unsigned char *sn = g_sq->column_text(st, 1);
            const unsigned char *su = g_sq->column_text(st, 2);
            bool is_fav = (g_sq->column_int(st, 3) != 0);

            const char *cname = (sc && sc[0]) ? (const char *)sc : "网络电台";
            int idx = -1;
            for (unsigned int c = 0; c < cat_count; ++c) {
                if (strcmp(cats[c].name, cname) == 0) {
                    idx = (int)c;
                    break;
                }
            }
            if (idx < 0) {
                if (cat_count >= MAX_RADIO_CATS)
                    continue;
                idx = (int)cat_count++;
                util_copy_str(cats[idx].name, sizeof(cats[idx].name), cname);
            }
            radio_cat_t *cat = &cats[idx];
            if (cat->station_count >= MAX_RADIO_STATIONS)
                continue;
            if (cat->station_count == cat_caps[idx]) {
                unsigned int ncap = cat_caps[idx] ? cat_caps[idx] * 2 : 8;
                if (ncap > MAX_RADIO_STATIONS)
                    ncap = MAX_RADIO_STATIONS;
                radio_station_t *ns = realloc(cat->stations, ncap * sizeof(radio_station_t));
                if (!ns)
                    continue;
                cat->stations = ns;
                cat_caps[idx] = ncap;
            }
            radio_station_t *rs = &cat->stations[cat->station_count++];
            memset(rs, 0, sizeof(*rs));
            util_copy_str(rs->name, sizeof(rs->name), sn ? (const char *)sn : "");
            util_copy_str(rs->url, sizeof(rs->url), su ? (const char *)su : "");
            rs->favorite = is_fav;
        }
        g_sq->finalize(st);
    }
    pthread_mutex_unlock(&g_store_lock);

    for (unsigned int c = 0; c < cat_count; ++c) {
        if (cats[c].stations && cats[c].station_count > 0 &&
            cats[c].station_count < cat_caps[c]) {
            radio_station_t *s = realloc(cats[c].stations,
                                         cats[c].station_count * sizeof(radio_station_t));
            if (s)
                cats[c].stations = s;
        }
    }

    if (cat_count == 0) {
        free(cats);
        return true;
    }
    radio_cat_t *shrunk = realloc(cats, cat_count * sizeof(*cats));
    out->cats = shrunk ? shrunk : cats;
    out->count = cat_count;
    return true;
}

bool store_get_breakpoint(const char *url, const char *title, const char *subtitle,
                          int *pos_out, int *dur_out)
{
    if (pos_out) *pos_out = 0;
    if (dur_out) *dur_out = 0;

    char key1[768], key2[512];
    key1[0] = '\0';
    key2[0] = '\0';
    if (url && url[0] && strncasecmp(url, "http", 4) == 0)
        util_canonical_media_key(url, key1, sizeof(key1));
    util_episode_bp_key(title, subtitle, key2, sizeof(key2));
    if (!key1[0] && !key2[0])
        return false;

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    int pos = 0, dur = 0;
    bool found = false;
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db,
                         "SELECT pos_sec, dur_sec FROM breakpoints WHERE bp_key = ?1 LIMIT 1;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        if (key1[0]) {
            g_sq->bind_text(st, 1, key1, -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(st) == DYN_SQLITE_ROW) {
                pos = g_sq->column_int(st, 0);
                dur = g_sq->column_int(st, 1);
                found = true;
            }
        }
        if (!found && key2[0]) {
            g_sq->reset(st);
            g_sq->clear_bindings(st);
            g_sq->bind_text(st, 1, key2, -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(st) == DYN_SQLITE_ROW) {
                pos = g_sq->column_int(st, 0);
                dur = g_sq->column_int(st, 1);
                found = true;
            }
        }
        g_sq->finalize(st);
    }
    if (!found && title && title[0]) {
        dyn_sqlite3_stmt_t *st2 = NULL;
        if (g_sq->prepare_v2(g_db,
                             "SELECT pos_sec, dur_sec FROM breakpoints "
                             "WHERE LOWER(title) = LOWER(?1) AND LOWER(subtitle) = LOWER(?2) "
                             "ORDER BY updated_at DESC LIMIT 1;",
                             -1, &st2, NULL) == DYN_SQLITE_OK) {
            g_sq->bind_text(st2, 1, title, -1, DYN_SQLITE_TRANSIENT);
            g_sq->bind_text(st2, 2, subtitle ? subtitle : "", -1, DYN_SQLITE_TRANSIENT);
            if (g_sq->step(st2) == DYN_SQLITE_ROW) {
                pos = g_sq->column_int(st2, 0);
                dur = g_sq->column_int(st2, 1);
                found = true;
            }
            g_sq->finalize(st2);
        }
    }
    pthread_mutex_unlock(&g_store_lock);

    if (!found || pos < 5)
        return false;
    if (dur > 30 && pos >= dur - 15)
        return false;
    if (pos_out) *pos_out = pos;
    if (dur_out) *dur_out = dur;
    return true;
}

bool store_save_breakpoint(const char *url, const char *title, const char *subtitle,
                           int pos_sec, int dur_sec)
{
    pthread_mutex_lock(&g_store_lock);
    bool ok = g_db ? save_breakpoint_locked(url, title, subtitle, pos_sec, dur_sec) : false;
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_clear_breakpoint(const char *url, const char *title, const char *subtitle)
{
    return store_save_breakpoint(url, title, subtitle, 0, 0);
}

bool store_load_playlist_snapshot(playlist_list_t *out)
{
    if (!out)
        return false;
    out->items = NULL;
    out->count = 0;

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    int cnt = sql_count_locked("SELECT COUNT(*) FROM podcast_playlist;");
    if (cnt <= 0) {
        pthread_mutex_unlock(&g_store_lock);
        return true;
    }
    if (cnt > MAX_PLAYLIST_ITEMS)
        cnt = MAX_PLAYLIST_ITEMS;

    playlist_item_t *arr = calloc((size_t)cnt, sizeof(*arr));
    if (!arr) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    dyn_sqlite3_stmt_t *st = NULL;
    unsigned int n = 0;
    if (g_sq->prepare_v2(g_db,
                         "SELECT feed_title, title, audio_url, duration_sec "
                         "FROM podcast_playlist ORDER BY id ASC LIMIT ?1;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_int(st, 1, cnt);
        while (g_sq->step(st) == DYN_SQLITE_ROW && n < (unsigned int)cnt) {
            const unsigned char *s;
            s = g_sq->column_text(st, 0);
            util_copy_str(arr[n].feed, sizeof(arr[n].feed), s ? (const char *)s : "");
            s = g_sq->column_text(st, 1);
            util_copy_str(arr[n].title, sizeof(arr[n].title), s ? (const char *)s : "");
            s = g_sq->column_text(st, 2);
            util_copy_str(arr[n].url, sizeof(arr[n].url), s ? (const char *)s : "");
            arr[n].duration_sec = g_sq->column_int(st, 3);
            arr[n].downloaded = false;
            ++n;
        }
        g_sq->finalize(st);
    }
    pthread_mutex_unlock(&g_store_lock);

    if (n == 0) {
        free(arr);
        return true;
    }
    playlist_item_t *shrunk = realloc(arr, (size_t)n * sizeof(*arr));
    out->items = shrunk ? shrunk : arr;
    out->count = n;
    return true;
}

bool store_playlist_toggle(const char *feed_title, const char *title,
                           const char *audio_url, int duration_sec,
                           bool *in_playlist_out)
{
    if (in_playlist_out)
        *in_playlist_out = false;
    if (!title || !title[0] || !audio_url || !audio_url[0])
        return false;

    const char *feed = feed_title ? feed_title : "";
    bool ok = false;
    bool in_pl = false;

    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }

    int64_t existing_id = -1;
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db,
                         "SELECT id FROM podcast_playlist "
                         "WHERE audio_url = ?1 OR (?2 != '' AND ?3 != '' AND LOWER(feed_title) = LOWER(?2) AND LOWER(title) = LOWER(?3)) "
                         "LIMIT 1;",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_text(st, 1, audio_url, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 2, feed, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 3, title, -1, DYN_SQLITE_TRANSIENT);
        if (g_sq->step(st) == DYN_SQLITE_ROW)
            existing_id = g_sq->column_int64(st, 0);
        g_sq->finalize(st);
    }

    if (existing_id >= 0) {
        if (g_sq->prepare_v2(g_db,
                             "DELETE FROM podcast_playlist WHERE id = ?1;",
                             -1, &st, NULL) == DYN_SQLITE_OK) {
            g_sq->bind_int64(st, 1, existing_id);
            ok = (g_sq->step(st) == DYN_SQLITE_DONE);
            g_sq->finalize(st);
        }
        in_pl = false;
    } else {
        int cur_cnt = sql_count_locked("SELECT COUNT(*) FROM podcast_playlist;");
        if (cur_cnt >= 0 && cur_cnt < MAX_PLAYLIST_ITEMS) {
            if (g_sq->prepare_v2(g_db,
                                 "INSERT OR IGNORE INTO podcast_playlist(feed_title, title, audio_url, duration_sec, added_at) "
                                 "VALUES(?1, ?2, ?3, ?4, ?5);",
                                 -1, &st, NULL) == DYN_SQLITE_OK) {
                g_sq->bind_text(st, 1, feed, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_text(st, 2, title, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_text(st, 3, audio_url, -1, DYN_SQLITE_TRANSIENT);
                g_sq->bind_int(st, 4, duration_sec > 0 ? duration_sec : 0);
                g_sq->bind_int64(st, 5, (int64_t)time(NULL));
                ok = (g_sq->step(st) == DYN_SQLITE_DONE);
                g_sq->finalize(st);
                in_pl = ok;
            }
        } else {
            ok = false;
            in_pl = false;
        }
    }
    pthread_mutex_unlock(&g_store_lock);

    if (in_playlist_out)
        *in_playlist_out = in_pl;
    return ok;
}

bool store_playlist_remove(const char *feed_title, const char *title, const char *audio_url)
{
    const char *feed = feed_title ? feed_title : "";
    const char *t = title ? title : "";
    const char *url = audio_url ? audio_url : "";
    if (!url[0] && (!feed[0] || !t[0]))
        return false;

    bool ok = false;
    pthread_mutex_lock(&g_store_lock);
    if (!g_db) {
        pthread_mutex_unlock(&g_store_lock);
        return false;
    }
    dyn_sqlite3_stmt_t *st = NULL;
    if (g_sq->prepare_v2(g_db,
                         "DELETE FROM podcast_playlist "
                         "WHERE (?1 != '' AND audio_url = ?1) OR "
                         "(?2 != '' AND ?3 != '' AND LOWER(feed_title) = LOWER(?2) AND LOWER(title) = LOWER(?3));",
                         -1, &st, NULL) == DYN_SQLITE_OK) {
        g_sq->bind_text(st, 1, url, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 2, feed, -1, DYN_SQLITE_TRANSIENT);
        g_sq->bind_text(st, 3, t, -1, DYN_SQLITE_TRANSIENT);
        ok = (g_sq->step(st) == DYN_SQLITE_DONE);
        g_sq->finalize(st);
    }
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}

bool store_playlist_clear(void)
{
    pthread_mutex_lock(&g_store_lock);
    bool ok = g_db ? sql_exec_locked("DELETE FROM podcast_playlist;") : false;
    pthread_mutex_unlock(&g_store_lock);
    return ok;
}
