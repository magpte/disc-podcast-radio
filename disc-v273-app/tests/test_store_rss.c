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

        /* Fetch feed + verify HTTP 304 */
        char furl[512];
        snprintf(furl, sizeof(furl), "%s/feed.xml", base_url);
        rss_fetch_result_t r1, r2;
        assert(rss_fetch_url(furl, NULL, NULL, NULL, 1024 * 1024, 10, &r1, NULL) == RSS_OK);
        assert(r1.etag[0] != '\0');
        assert(rss_fetch_url(furl, r1.etag, r1.last_modified, NULL, 1024 * 1024, 10, &r2, NULL) == RSS_NOT_MODIFIED);
        rss_fetch_result_free(&r1);
        rss_fetch_result_free(&r2);

        store_close();
        printf("PASS: TF sync + HTTP 304 conditional fetch\n");
    }

    printf("ALL store_rss tests PASSED!\n");
    return 0;
}
