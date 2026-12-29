#include "store.h"
#include "rss_sync.h"
#include "util.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void write_text(const char *path, const char *text)
{
    FILE *fp = fopen(path, "wb");
    assert(fp);
    assert(fwrite(text, 1, strlen(text), fp) == strlen(text));
    fclose(fp);
}

static void test_reorder_podcast(const char *tmpdir)
{
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/reorder_test", tmpdir);
    mkdir(dir, 0755);
    assert(store_init(dir) == 0);

    pod_ep_t ep_a = {0}, ep_b = {0}, ep_c = {0};
    util_copy_str(ep_a.title, sizeof(ep_a.title), "Ep A");
    util_copy_str(ep_a.url, sizeof(ep_a.url), "https://cdn.test/ep_a.mp3");
    ep_a.duration_sec = 111;
    util_copy_str(ep_b.title, sizeof(ep_b.title), "Ep B");
    util_copy_str(ep_b.url, sizeof(ep_b.url), "https://cdn.test/ep_b.mp3");
    ep_b.duration_sec = 222;
    util_copy_str(ep_c.title, sizeof(ep_c.title), "Ep C");
    util_copy_str(ep_c.url, sizeof(ep_c.url), "https://cdn.test/ep_c.mp3");
    ep_c.duration_sec = 333;

    store_podcast_meta_t seed[3] = {0};
    util_copy_str(seed[0].id, sizeof(seed[0].id), "p0");
    util_copy_str(seed[0].title, sizeof(seed[0].title), "Pod 0");
    util_copy_str(seed[0].url, sizeof(seed[0].url), "https://cdn.test/p0.xml");
    util_copy_str(seed[1].id, sizeof(seed[1].id), "p1");
    util_copy_str(seed[1].title, sizeof(seed[1].title), "Pod 1");
    util_copy_str(seed[1].url, sizeof(seed[1].url), "https://cdn.test/p1.xml");
    util_copy_str(seed[2].id, sizeof(seed[2].id), "p2");
    util_copy_str(seed[2].title, sizeof(seed[2].title), "Pod 2");
    util_copy_str(seed[2].url, sizeof(seed[2].url), "https://cdn.test/p2.xml");
    assert(store_replace_podcasts_preserve_cache(seed, 3));
    assert(store_save_feed_episodes(seed[0].url, seed[0].title, "", "", 1, &ep_a, 1));
    assert(store_save_feed_episodes(seed[1].url, seed[1].title, "", "", 1, &ep_b, 1));
    assert(store_save_feed_episodes(seed[2].url, seed[2].title, "", "", 1, &ep_c, 1));

    /* Out-of-bounds rejected */
    assert(!store_reorder_podcast(0, 3));
    assert(!store_reorder_podcast(3, 0));

    /* Same-index no-op succeeds */
    assert(store_reorder_podcast(1, 1));

    /* Move last (2) -> first (0): order becomes [p2, p0, p1] */
    assert(store_reorder_podcast(2, 0));
    pod_feed_list_t fl = {0};
    assert(store_load_feeds_snapshot(&fl));
    assert(fl.count == 3);
    assert(strcmp(fl.feeds[0].url, "https://cdn.test/p2.xml") == 0);
    assert(strcmp(fl.feeds[1].url, "https://cdn.test/p0.xml") == 0);
    assert(strcmp(fl.feeds[2].url, "https://cdn.test/p1.xml") == 0);
    assert(fl.feeds[0].ep_count == 1 && strcmp(fl.feeds[0].eps[0].title, "Ep C") == 0);
    assert(fl.feeds[1].ep_count == 1 && strcmp(fl.feeds[1].eps[0].title, "Ep A") == 0);
    assert(fl.feeds[2].ep_count == 1 && strcmp(fl.feeds[2].eps[0].title, "Ep B") == 0);
    backend_free_feed_list(&fl);

    /* Move first (0) -> middle (1): order becomes [p0, p2, p1] */
    assert(store_reorder_podcast(0, 1));

    /* Verify persistence across DB reopen */
    store_close();
    assert(store_init(dir) == 0);
    assert(store_load_feeds_snapshot(&fl));
    assert(fl.count == 3);
    assert(strcmp(fl.feeds[0].url, "https://cdn.test/p0.xml") == 0);
    assert(strcmp(fl.feeds[1].url, "https://cdn.test/p2.xml") == 0);
    assert(strcmp(fl.feeds[2].url, "https://cdn.test/p1.xml") == 0);
    assert(fl.feeds[1].ep_count == 1 && fl.feeds[1].eps[0].duration_sec == 333);
    backend_free_feed_list(&fl);
    store_close();
    printf("PASS: store_reorder_podcast + persistence\n");
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const char *tmpdir = argv[1];
    const char *base_url = argv[2];

    /* 1. Utility unit checks */
    {
        char out[512];
        assert(util_url_unwrap_redirect(
            "https://jt.ximalaya.com//GKwRIMAPAarCA6BDjQUSIvNT.m4a?channel=rss&album_id=5574153&jt=https%3A%2F%2Fpodcast.xmcdn.com%2Fa.m4a",
            out, sizeof(out)));
        assert(strcmp(out, "https://podcast.xmcdn.com/a.m4a") == 0);
        assert(!util_url_unwrap_redirect("https://example.com/a.mp3?jt=https://evil.com/b.mp3", out, sizeof(out)));

        util_sanitize_filename("a/b:c*d?e\"f<g>h|i#j%k...", out, sizeof(out));
        assert(strchr(out, '/') == NULL && strchr(out, ':') == NULL && strchr(out, '?') == NULL);
        assert(util_parse_duration_sec("01:02:03") == 3723);
        assert(util_parse_duration_sec("15:30") == 930);
        assert(util_parse_duration_sec("420") == 420);

        char k1[256], k2[256];
        util_canonical_media_key("https://cdn.example.com/ep.mp3?track_id=99&sign=abc&utm_source=x", k1, sizeof(k1));
        util_canonical_media_key("https://cdn.example.com/ep.mp3?track_id=99&sign=xyz&token=123", k2, sizeof(k2));
        assert(strcmp(k1, k2) == 0);

        char enc[128];
        assert(util_url_encode("故事FM", enc, sizeof(enc)));
        assert(strcmp(enc, "%E6%95%85%E4%BA%8BFM") == 0);
        assert(util_url_encode("a b/c~d-e_f.g", enc, sizeof(enc)));
        assert(strcmp(enc, "a%20b%2Fc~d-e_f.g") == 0);
        assert(!util_url_encode("故事", enc, 4));
        printf("PASS: util helpers\n");
    }

    /* 2. Legacy v2.x JSON migration into SQLite */
    {
        char migdir[512];
        snprintf(migdir, sizeof(migdir), "%s/mig", tmpdir);
        mkdir(migdir, 0755);
        char p[600];
        snprintf(p, sizeof(p), "%s/settings.json", migdir);
        write_text(p, "{\"play_download_limit_kbps\": 256}");
        snprintf(p, sizeof(p), "%s/stations.json", migdir);
        write_text(p, "[{\"name\":\"旧央广\",\"url\":\"http://ngcdn001.cnr.cn/live/zgzs/index.m3u8\",\"category\":\"国家台\"}]");
        snprintf(p, sizeof(p), "%s/podcasts.json", migdir);
        write_text(p, "[{\"id\":\"old\",\"title\":\"故事FM\",\"url\":\"https://feeds.storyfm.cn/storyfm.xml\","
                      "\"episodes\":[{\"title\":\"第一期\",\"audio_url\":\"https://cdn.test/1.mp3\",\"duration\":\"10:05\"}]}]");
        snprintf(p, sizeof(p), "%s/breakpoints.json", migdir);
        write_text(p, "{\"k\":{\"stream_url\":\"https://cdn.test/1.mp3?sign=1\",\"title\":\"第一期\",\"subtitle\":\"不合时宜\",\"position\":125,\"duration\":605}}");

        assert(store_init(migdir) == 0);
        assert(store_get_dl_limit_kbps() == 256);

        assert(store_get_auto_sleep_sec() == 60);
        assert(store_set_auto_sleep_sec(30) && store_get_auto_sleep_sec() == 30);
        assert(store_set_auto_sleep_sec(0) && store_get_auto_sleep_sec() == 0);
        assert(store_set_auto_sleep_sec(999) && store_get_auto_sleep_sec() == 60);

        char codec[16];
        store_get_bt_codec(codec, sizeof(codec));
        assert(strcmp(codec, "sbc") == 0);

        assert(store_get_dsee_mode() == 0);
        assert(store_set_dsee_mode(1) && store_get_dsee_mode() == 1);
        assert(store_set_dsee_mode(2) && store_get_dsee_mode() == 2);
        assert(store_set_dsee_mode(3) && store_get_dsee_mode() == 3);
        assert(store_set_dsee_mode(4) && store_get_dsee_mode() == 0);
        assert(store_set_dsee_mode(99) && store_get_dsee_mode() == 0);
        assert(store_set_dsee_mode(-3) && store_get_dsee_mode() == 0);
        assert(store_get_dsee_upsample() == 0);
        assert(store_set_dsee_upsample(1) && store_get_dsee_upsample() == 1);
        assert(store_set_dsee_upsample(2) && store_get_dsee_upsample() == 2);
        assert(store_set_dsee_upsample(9) && store_get_dsee_upsample() == 0);
        assert(store_set_dsee_upsample(-1) && store_get_dsee_upsample() == 0);
        assert(store_set_bt_codec("AAC"));
        store_get_bt_codec(codec, sizeof(codec));
        assert(strcmp(codec, "aac") == 0);
        assert(store_set_bt_codec("ldac"));
        store_get_bt_codec(codec, sizeof(codec));
        assert(strcmp(codec, "sbc") == 0);

        pod_feed_list_t fl = {0};
        assert(store_load_feeds_snapshot(&fl) && fl.count == 1);
        assert(strcmp(fl.feeds[0].url, "https://feed.xyzfm.space/ww7cqnybekty") == 0);
        assert(fl.feeds[0].ep_count == 1 && fl.feeds[0].eps[0].duration_sec == 605);
        backend_free_feed_list(&fl);

        radio_cat_list_t rl = {0};
        assert(store_load_radios_snapshot(&rl) && rl.count == 1 && rl.cats[0].station_count == 1);
        assert(strstr(rl.cats[0].stations[0].url, "15318317") != NULL);
        backend_free_radio_cat_list(&rl);

        int bpos = 0, bdur = 0;
        assert(store_get_breakpoint("https://cdn.test/1.mp3?sign=2", "第一期", "不合时宜", &bpos, &bdur));
        assert(bpos == 125 && bdur == 605);

        /* Saving near end clears breakpoint */
        assert(store_save_breakpoint("https://cdn.test/1.mp3?sign=2", "第一期", "不合时宜", 595, 605));
        assert(!store_get_breakpoint("https://cdn.test/1.mp3?sign=2", "第一期", "不合时宜", &bpos, &bdur));

        assert(store_find_episode_duration("https://cdn.test/1.mp3", "第一期") == 605);
        store_close();
        printf("PASS: sqlite migration + CRUD + breakpoints\n");
    }

    /* 3. RSS 2.0 + Atom + Xiaoyuzhou HTML parsing */
    {
        const char *rss =
            "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<rss version=\"2.0\" xmlns:itunes=\"http://www.itunes.com/dtds/podcast-1.0.dtd\" "
            "xmlns:content=\"http://purl.org/rss/1.0/modules/content/\">"
            "<channel><title>测试播客</title>"
            "<item><title><![CDATA[第 1 集：你好]]></title>"
            "<content:encoded><![CDATA[<p>巨大HTML正文忽略</p>]]></content:encoded>"
            "<enclosure url=\"/audio/ep1.mp3\" type=\"audio/mpeg\" />"
            "<itunes:duration>1:02:03</itunes:duration></item>"
            "</channel></rss>";
        char title[64];
        pod_ep_t *eps = NULL;
        unsigned int cnt = 0;
        assert(rss_parse_xml(rss, strlen(rss), "https://example.com/feed/rss.xml",
                             title, sizeof(title), &eps, &cnt) == RSS_OK);
        assert(strcmp(title, "测试播客") == 0);
        assert(cnt == 1);
        assert(strcmp(eps[0].title, "第 1 集：你好") == 0);
        assert(strcmp(eps[0].url, "https://example.com/audio/ep1.mp3") == 0);
        assert(eps[0].duration_sec == 3723);
        free(eps);

        const char *atom =
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
            "<feed xmlns=\"http://www.w3.org/2005/Atom\"><title>Atom节目</title>"
            "<entry><title>Atom第一集</title>"
            "<link rel=\"enclosure\" type=\"audio/mp4\" href=\"https://cdn.example.com/a1.m4a\" /></entry>"
            "</feed>";
        assert(rss_parse_xml(atom, strlen(atom), "https://example.com/atom.xml",
                             title, sizeof(title), &eps, &cnt) == RSS_OK);
        assert(strcmp(title, "Atom节目") == 0 && cnt == 1);
        assert(strcmp(eps[0].url, "https://cdn.example.com/a1.m4a") == 0);
        free(eps);

        const char *xyz =
            "<!DOCTYPE html><html><head></head><body>"
            "<script id=\"__NEXT_DATA__\" type=\"application/json\">"
            "{\"props\":{\"pageProps\":{\"podcast\":{\"title\":\"小宇宙测试\","
            "\"episodes\":[{\"title\":\"回退单集\",\"duration\":1800,\"mediaKey\":\"5e/abc.m4a\"}]}}}}"
            "</script></body></html>";
        assert(rss_parse_xml(xyz, strlen(xyz), "https://www.xiaoyuzhoufm.com/podcast/1",
                             title, sizeof(title), &eps, &cnt) == RSS_OK);
        assert(strcmp(title, "小宇宙测试") == 0 && cnt == 1);
        assert(strcmp(eps[0].url, "https://media.xyzcdn.net/5e/abc.m4a") == 0);
        assert(eps[0].duration_sec == 1800);
        free(eps);
        printf("PASS: RSS 2.0 + Atom + Xiaoyuzhou HTML parsing\n");
    }

    /* 4. TF card sync + HTTP 304 conditional fetch */
    {
        char dbdir[512], tfdir[512];
        snprintf(dbdir, sizeof(dbdir), "%s/db2", tmpdir);
        snprintf(tfdir, sizeof(tfdir), "%s/tf", tmpdir);
        mkdir(dbdir, 0755);
        mkdir(tfdir, 0755);
        assert(store_init(dbdir) == 0);

        bool fc = false, rc = false;
        assert(rss_sync_tf_once(tfdir, true, &fc, &rc));
        char ppath[600], rpath[600];
        snprintf(ppath, sizeof(ppath), "%s/podcasts.txt", tfdir);
        snprintf(rpath, sizeof(rpath), "%s/radios.txt", tfdir);
        struct stat st;
        assert(stat(ppath, &st) == 0 && st.st_size > 100);
        assert(stat(rpath, &st) == 0 && st.st_size > 100);

        /* Edit podcasts.txt & radios.txt with Chinese comma & section syntax */
        char custom_pod[768];
        snprintf(custom_pod, sizeof(custom_pod), "# comment\n自定义播客，%s/feed.xml\n", base_url);
        write_text(ppath, custom_pod);
        write_text(rpath, "[测试分类]\n测试台，http://example.com/live.mp3\n");
        assert(rss_sync_tf_once(tfdir, false, &fc, &rc));
        assert(fc && rc);

        /* Second sync with unchanged hash should skip */
        assert(rss_sync_tf_once(tfdir, false, &fc, &rc));
        assert(!fc && !rc);

        /* Large radios.txt: 19 categories, one category with 330 stations, total > 1180 */
        {
            char *big = malloc(256 * 1024);
            assert(big != NULL);
            size_t pos = 0;
            unsigned int expected_total = 0;
            for (unsigned int c = 0; c < 19; ++c) {
                int nw = snprintf(big + pos, 256 * 1024 - pos, "[Cat_%u]\n", c);
                assert(nw > 0);
                pos += (size_t)nw;
                unsigned int nst = (c == 10) ? 330U : 48U;
                for (unsigned int s = 0; s < nst; ++s) {
                    /* Duplicate Station_10_200 URL inside Cat_1 to verify cross-category isolation */
                    unsigned int uid = (c == 1 && s == 0) ? (10000U + 10U * 1000U + 200U)
                                                          : (10000U + c * 1000U + s);
                    nw = snprintf(big + pos, 256 * 1024 - pos,
                                  "Station_%u_%u,https://lhttp.qtfm.cn/live/%u/64k.mp3\n",
                                  c, s, uid);
                    assert(nw > 0);
                    pos += (size_t)nw;
                    ++expected_total;
                }
            }
            assert(expected_total > 1180U);
            write_text(rpath, big);

            assert(rss_sync_tf_once(tfdir, false, &fc, &rc));
            assert(rc == true);
            radio_cat_list_t rl = {0};
            assert(store_load_radios_snapshot(&rl));
            assert(rl.count == 19);
            assert(rl.cats[10].station_count == 330);
            unsigned int got_total = 0;
            for (unsigned int c = 0; c < rl.count; ++c)
                got_total += rl.cats[c].station_count;
            assert(got_total == expected_total);
            backend_free_radio_cat_list(&rl);

            /* 1. Toggle favorite ON for Station_10_200 -> top of Cat_10, category order preserved, Cat_1 copy untouched */
            bool is_fav = false;
            const char *url_200 = "https://lhttp.qtfm.cn/live/20200/64k.mp3";
            const char *url_329 = "https://lhttp.qtfm.cn/live/20329/64k.mp3";
            assert(store_toggle_station_favorite("Cat_10", url_200, &is_fav) && is_fav);
            assert(store_load_radios_snapshot(&rl));
            assert(rl.count == 19);
            assert(strcmp(rl.cats[0].name, "Cat_0") == 0);
            assert(strcmp(rl.cats[1].stations[0].name, "Station_1_0") == 0);
            assert(!rl.cats[1].stations[0].favorite);
            assert(strcmp(rl.cats[10].stations[0].name, "Station_10_200") == 0 && rl.cats[10].stations[0].favorite);
            assert(strcmp(rl.cats[10].stations[1].name, "Station_10_0") == 0 && !rl.cats[10].stations[1].favorite);
            backend_free_radio_cat_list(&rl);

            /* 2. Toggle favorite ON for Station_10_329 -> newest favorite sorts first */
            assert(store_toggle_station_favorite("Cat_10", url_329, &is_fav) && is_fav);
            assert(store_load_radios_snapshot(&rl));
            assert(strcmp(rl.cats[10].stations[0].name, "Station_10_329") == 0 && rl.cats[10].stations[0].favorite);
            assert(strcmp(rl.cats[10].stations[1].name, "Station_10_200") == 0 && rl.cats[10].stations[1].favorite);
            assert(strcmp(rl.cats[10].stations[2].name, "Station_10_0") == 0 && !rl.cats[10].stations[2].favorite);
            backend_free_radio_cat_list(&rl);

            /* 3. Re-import radios.txt (hash change triggers store_replace_stations) -> favorites survive */
            int nw = snprintf(big + pos, 256 * 1024 - pos, "# reimport\n");
            assert(nw > 0);
            write_text(rpath, big);
            free(big);
            assert(rss_sync_tf_once(tfdir, false, &fc, &rc));
            assert(rc == true);
            assert(store_load_radios_snapshot(&rl));
            assert(strcmp(rl.cats[10].stations[0].name, "Station_10_329") == 0 && rl.cats[10].stations[0].favorite);
            assert(strcmp(rl.cats[10].stations[1].name, "Station_10_200") == 0 && rl.cats[10].stations[1].favorite);
            assert(!rl.cats[1].stations[0].favorite);
            backend_free_radio_cat_list(&rl);

            /* 4. Restart persistence (close + re-open SQLite) -> favorites & order survive */
            store_close();
            assert(store_init(dbdir) == 0);
            assert(store_load_radios_snapshot(&rl));
            assert(strcmp(rl.cats[10].stations[0].name, "Station_10_329") == 0 && rl.cats[10].stations[0].favorite);
            assert(strcmp(rl.cats[10].stations[1].name, "Station_10_200") == 0 && rl.cats[10].stations[1].favorite);
            backend_free_radio_cat_list(&rl);

            /* 5. Toggle favorite OFF for Station_10_329 -> returns to end, Station_10_200 stays on top */
            assert(store_toggle_station_favorite("Cat_10", url_329, &is_fav) && !is_fav);
            assert(store_load_radios_snapshot(&rl));
            assert(strcmp(rl.cats[10].stations[0].name, "Station_10_200") == 0 && rl.cats[10].stations[0].favorite);
            assert(strcmp(rl.cats[10].stations[329].name, "Station_10_329") == 0 && !rl.cats[10].stations[329].favorite);
            backend_free_radio_cat_list(&rl);
        }

        /* Fetch feed + verify HTTP 304 */
        char furl[512];
        snprintf(furl, sizeof(furl), "%s/feed.xml", base_url);
        rss_fetch_result_t r1, r2;
        assert(rss_fetch_url(furl, NULL, NULL, NULL, 1024 * 1024, 10, &r1, NULL) == RSS_OK);
        assert(r1.etag[0] != '\0');
        assert(rss_fetch_url(furl, r1.etag, r1.last_modified, NULL, 1024 * 1024, 10, &r2, NULL) == RSS_NOT_MODIFIED);
        rss_fetch_result_free(&r1);
        rss_fetch_result_free(&r2);

        /* Streaming Expat early-stop on >9MB RSS feed (simulates 10.89MB Ximalaya XML) */
        {
            char hurl[512], htitle[64], hetag[128], hlm[128];
            snprintf(hurl, sizeof(hurl), "%s/huge_feed.xml", base_url);
            pod_ep_t *heps = NULL;
            unsigned int hcnt = 0;
            bool xyz = false;
            assert(rss_fetch_and_parse_feed(hurl, htitle, sizeof(htitle),
                                            &heps, &hcnt, hetag, sizeof(hetag),
                                            hlm, sizeof(hlm), &xyz, 15L,
                                            NULL, NULL, NULL) == RSS_OK);
            assert(strcmp(htitle, "HugeFeed") == 0);
            assert(hcnt == MAX_POD_EPS);
            assert(strcmp(heps[0].title, "HugeEp0") == 0);
            assert(strcmp(heps[MAX_POD_EPS - 1].title, "HugeEp199") == 0);
            assert(!xyz);
            free(heps);
            printf("PASS: streaming Expat early-stop on >9MB RSS\n");
        }

        /* Official Apple iTunes entity=podcastEpisode lookup parser & fetcher */
        {
            rss_sync_set_itunes_base(base_url);
            rss_itunes_meta_t imeta;
            pod_ep_t *ieps = NULL;
            unsigned int icnt = 0;
            assert(rss_fetch_itunes_episodes("1668626930", &imeta, &ieps, &icnt,
                                             10L, NULL, NULL, NULL) == RSS_OK);
            assert(strcmp(imeta.itunes_id, "1668626930") == 0);
            assert(strcmp(imeta.title, "霓达播客") == 0);
            assert(icnt == 1);
            assert(strcmp(ieps[0].title, "霓达测试单集") == 0);
            assert(ieps[0].duration_sec == 3360);
            free(ieps);
            printf("PASS: iTunes entity=podcastEpisode lookup\n");
        }

        /* 6. Playlist SQLite persistence */
        {
            playlist_list_t pl = {0};
            bool in_pl = false;
            assert(store_load_playlist_snapshot(&pl) && pl.count == 0);

            assert(store_playlist_toggle("Feed A", "Ep 1", "https://cdn.test/pl1.mp3", 120, &in_pl) && in_pl);
            assert(store_playlist_toggle("Feed B", "Ep 2", "https://cdn.test/pl2.mp3", 240, &in_pl) && in_pl);
            assert(store_load_playlist_snapshot(&pl) && pl.count == 2);
            assert(strcmp(pl.items[0].title, "Ep 1") == 0 && strcmp(pl.items[0].feed, "Feed A") == 0);
            assert(strcmp(pl.items[1].title, "Ep 2") == 0 && pl.items[1].duration_sec == 240);
            backend_free_playlist_list(&pl);

            /* Toggle existing removes it, re-toggle re-adds at end */
            assert(store_playlist_toggle("Feed A", "Ep 1", "https://cdn.test/pl1.mp3", 120, &in_pl) && !in_pl);
            assert(store_load_playlist_snapshot(&pl) && pl.count == 1);
            assert(strcmp(pl.items[0].title, "Ep 2") == 0);
            backend_free_playlist_list(&pl);

            assert(store_playlist_toggle("Feed A", "Ep 1", "https://cdn.test/pl1.mp3", 120, &in_pl) && in_pl);
            assert(store_load_playlist_snapshot(&pl) && pl.count == 2);
            assert(strcmp(pl.items[0].title, "Ep 2") == 0 && strcmp(pl.items[1].title, "Ep 1") == 0);
            backend_free_playlist_list(&pl);

            /* Remove by (feed, title) with empty URL */
            assert(store_playlist_remove("Feed B", "Ep 2", ""));
            assert(store_load_playlist_snapshot(&pl) && pl.count == 1 && strcmp(pl.items[0].title, "Ep 1") == 0);
            backend_free_playlist_list(&pl);

            /* Remove by URL */
            assert(store_playlist_remove("", "", "https://cdn.test/pl1.mp3"));
            assert(store_load_playlist_snapshot(&pl) && pl.count == 0);

            /* Clear empties table */
            assert(store_playlist_toggle("Feed C", "Ep 3", "https://cdn.test/pl3.mp3", 300, &in_pl) && in_pl);
            assert(store_playlist_clear());
            assert(store_load_playlist_snapshot(&pl) && pl.count == 0);
            printf("PASS: sqlite playlist persistence\n");
        }

        /* 7. Incremental podcast subscribe/unsubscribe + TF export round-trip + MAX_POD_FEEDS=64 */
        {
            pod_ep_t ieps[2];
            memset(ieps, 0, sizeof(ieps));
            util_copy_str(ieps[0].title, sizeof(ieps[0].title), "试听第1集");
            util_copy_str(ieps[0].url, sizeof(ieps[0].url), "https://cdn.test/sub1.mp3");
            ieps[0].duration_sec = 900;
            util_copy_str(ieps[1].title, sizeof(ieps[1].title), "试听第2集");
            util_copy_str(ieps[1].url, sizeof(ieps[1].url), "https://cdn.test/sub2.mp3");
            ieps[1].duration_sec = 600;

            assert(!store_has_podcast_url("https://cdn.test/newpod.xml"));
            assert(store_add_podcast("np1", "新订阅播客", "https://cdn.test/newpod.xml", ieps, 2));
            assert(store_has_podcast_url("https://cdn.test/newpod.xml"));
            /* Duplicate add is idempotent */
            assert(store_add_podcast("np1", "新订阅播客", "https://cdn.test/newpod.xml", ieps, 2));

            /* TF export updates hash so subsequent rss_sync_tf_once does NOT revert subscription */
            assert(rss_sync_export_podcasts_tf_now(tfdir));
            assert(rss_sync_tf_once(tfdir, false, &fc, &rc));
            assert(!fc);
            assert(store_has_podcast_url("https://cdn.test/newpod.xml"));

            /* Fill up to MAX_POD_FEEDS (64) and verify 65th is rejected */
            pod_feed_list_t fl = {0};
            assert(store_load_feeds_snapshot(&fl));
            unsigned int base_cnt = fl.count;
            backend_free_feed_list(&fl);
            for (unsigned int i = base_cnt; i < MAX_POD_FEEDS; ++i) {
                char u[128], t[64];
                snprintf(u, sizeof(u), "https://cdn.test/fill_%u.xml", i);
                snprintf(t, sizeof(t), "Fill %u", i);
                assert(store_add_podcast("", t, u, NULL, 0));
            }
            assert(!store_add_podcast("", "Overflow", "https://cdn.test/overflow.xml", NULL, 0));

            /* Remove subscribed podcast and verify episodes deleted & slot freed */
            assert(store_remove_podcast("https://cdn.test/newpod.xml"));
            assert(!store_has_podcast_url("https://cdn.test/newpod.xml"));
            assert(store_find_episode_duration("https://cdn.test/sub1.mp3", "试听第1集") == 0);
            assert(store_add_podcast("", "Reclaimed", "https://cdn.test/reclaimed.xml", NULL, 0));
            assert(store_load_feeds_snapshot(&fl));
            assert(fl.count == MAX_POD_FEEDS);
            backend_free_feed_list(&fl);
            printf("PASS: incremental podcast subscribe/unsubscribe + TF export + cap=64\n");
        }

        store_close();
        printf("PASS: TF sync + HTTP 304 conditional fetch\n");
    }

    test_reorder_podcast(tmpdir);

    printf("ALL store_rss tests PASSED!\n");
    return 0;
}
