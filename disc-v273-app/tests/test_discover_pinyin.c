#include "pinyin_ime.h"
#include "pod_discover.h"
#include "store.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool has_cand(const pinyin_cand_t *cands, unsigned int cnt, const char *text, int expected_consumed)
{
    for (unsigned int i = 0; i < cnt; ++i) {
        if (strcmp(cands[i].text, text) == 0 &&
            (expected_consumed < 0 || cands[i].consumed == (uint8_t)expected_consumed))
            return true;
    }
    return false;
}

static bool wait_list_done(unsigned int seq, pod_discover_list_t *out)
{
    for (int i = 0; i < 100; ++i) {
        pod_discover_free_list(out);
        pod_discover_copy_list(out);
        if (out->seq == seq && (out->state == POD_DISC_READY || out->state == POD_DISC_ERROR))
            return true;
        usleep(50000);
    }
    return false;
}

static bool wait_preview_done(unsigned int seq, pod_preview_t *out)
{
    for (int i = 0; i < 100; ++i) {
        pod_discover_free_preview(out);
        pod_discover_copy_preview(out);
        if (out->seq == seq && (out->state == POD_DISC_READY || out->state == POD_DISC_ERROR))
            return true;
        usleep(50000);
    }
    return false;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const char *tmpdir = argv[1];
    const char *base_url = argv[2];

    /* 1. Pinyin IME engine */
    {
        pinyin_cand_t cands[32];
        unsigned int n;

        n = pinyin_ime_lookup("gushi", cands, 32);
        assert(n > 0);
        assert(strcmp(cands[0].text, "故事") == 0 && cands[0].consumed == 5);

        n = pinyin_ime_lookup("boke", cands, 32);
        assert(n > 0 && has_cand(cands, n, "播客", 4));

        n = pinyin_ime_lookup("keji", cands, 32);
        assert(n > 0 && has_cand(cands, n, "科技", 4));

        n = pinyin_ime_lookup("huzuohuyou", cands, 32);
        assert(n > 0 && has_cand(cands, n, "忽左忽右", 10));

        /* Prefix phrase + partial syllable consumption */
        n = pinyin_ime_lookup("gush", cands, 32);
        assert(n > 0);
        assert(has_cand(cands, n, "故事", 4));
        assert(has_cand(cands, n, "故", 2));

        /* Single-syllable Simplified Hanzi including ü -> v */
        n = pinyin_ime_lookup("shi", cands, 32);
        assert(n > 0 && has_cand(cands, n, "是", 3));
        n = pinyin_ime_lookup("gu", cands, 32);
        assert(n > 0 && has_cand(cands, n, "故", 2));
        n = pinyin_ime_lookup("lv", cands, 32);
        assert(n > 0 && (has_cand(cands, n, "绿", 2) || has_cand(cands, n, "旅", 2)));
        n = pinyin_ime_lookup("nv", cands, 32);
        assert(n > 0 && has_cand(cands, n, "女", 2));

        /* Invalid / edge inputs */
        assert(pinyin_ime_lookup("", cands, 32) == 0);
        assert(pinyin_ime_lookup(NULL, cands, 32) == 0);
        assert(pinyin_ime_lookup("ABC", cands, 32) == 0);
        assert(pinyin_ime_lookup("a1", cands, 32) == 0);
        assert(pinyin_ime_lookup("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", cands, 32) == 0);
        assert(pinyin_ime_lookup("shi", cands, 0) == 0);
        printf("PASS: pinyin IME lookup\n");
    }

    /* 2. Pure JSON parsers */
    {
        const char *search_json =
            "{\"resultCount\":3,\"results\":["
            "{\"collectionId\":11,\"collectionName\":\"A\",\"artistName\":\"AuthA\","
            "\"primaryGenreName\":\"科技\",\"trackCount\":10,\"feedUrl\":\"https://a.test/rss.xml\"},"
            "{\"collectionId\":12,\"collectionName\":\"NoFeed\",\"artistName\":\"AuthB\"},"
            "{\"collectionId\":13,\"collectionName\":\"DupA\",\"feedUrl\":\"https://a.test/rss.xml\"}"
            "]}";
        pod_discover_item_t *items = NULL;
        unsigned int cnt = 0;
        assert(pod_discover_parse_search_json(search_json, strlen(search_json), &items, &cnt) == 0);
        assert(cnt == 1);
        assert(strcmp(items[0].itunes_id, "11") == 0);
        assert(strcmp(items[0].title, "A") == 0);
        assert(strcmp(items[0].feed_url, "https://a.test/rss.xml") == 0);
        assert(items[0].ep_count == 10);
        free(items);

        /* Array entry */
        const char *chart_arr =
            "{\"feed\":{\"entry\":["
            "{\"id\":{\"attributes\":{\"im:id\":\"101\"}},\"im:name\":{\"label\":\"榜1\"},"
            "\"im:artist\":{\"label\":\"作者1\"},\"category\":{\"attributes\":{\"label\":\"历史\"}}}"
            "]}}";
        assert(pod_discover_parse_chart_json(chart_arr, strlen(chart_arr), &items, &cnt) == 0);
        assert(cnt == 1 && strcmp(items[0].itunes_id, "101") == 0 && strcmp(items[0].title, "榜1") == 0);
        free(items);

        /* Single object entry */
        const char *chart_obj =
            "{\"feed\":{\"entry\":"
            "{\"id\":{\"attributes\":{\"im:id\":\"202\"}},\"im:name\":{\"label\":\"单条\"},"
            "\"im:artist\":{\"label\":\"作者2\"},\"category\":{\"attributes\":{\"label\":\"艺术\"}}}"
            "}}";
        assert(pod_discover_parse_chart_json(chart_obj, strlen(chart_obj), &items, &cnt) == 0);
        assert(cnt == 1 && strcmp(items[0].itunes_id, "202") == 0 && strcmp(items[0].title, "单条") == 0);
        free(items);
        printf("PASS: discover JSON parsers\n");
    }

    /* 3. End-to-end async discovery worker (chart + cache + search + lookup + preview) */
    {
        char dbdir[512];
        snprintf(dbdir, sizeof(dbdir), "%s/disc_db", tmpdir);
        mkdir(dbdir, 0755);
        assert(store_init(dbdir) == 0);

        pod_discover_set_api_base(base_url);
        assert(pod_discover_start() == 0);

        /* Chart fetch */
        pod_discover_list_t list = {0};
        unsigned int seq = pod_discover_request_chart("1318", "科技");
        assert(wait_list_done(seq, &list));
        assert(list.state == POD_DISC_READY && list.is_chart && list.count == 2);
        assert(strcmp(list.items[0].itunes_id, "1498541229") == 0);
        assert(list.items[0].feed_url[0] == '\0');
        pod_discover_item_t good_item = list.items[0];
        pod_discover_item_t bad_item = list.items[1];
        pod_discover_free_list(&list);

        /* Chart cache hit should immediately populate READY */
        unsigned int cseq = pod_discover_request_chart("1318", "科技");
        pod_discover_copy_list(&list);
        assert(list.seq == cseq && list.state == POD_DISC_READY && list.count == 2);
        pod_discover_free_list(&list);

        /* Search with UTF-8 Chinese query */
        unsigned int sseq = pod_discover_request_search("故事");
        assert(wait_list_done(sseq, &list));
        assert(list.state == POD_DISC_READY && !list.is_chart && list.count == 1);
        assert(strcmp(list.items[0].title, "搜索:故事") == 0);
        assert(strstr(list.items[0].feed_url, "/feed.xml") != NULL);
        pod_discover_free_list(&list);

        /* Preview chart item (single-shot iTunes entity=podcastEpisode lookup) */
        pod_preview_t pv = {0};
        unsigned int pseq = pod_discover_request_preview(&good_item);
        assert(wait_preview_done(pseq, &pv));
        assert(pv.state == POD_DISC_READY && pv.ep_count == 1);
        assert(strstr(pv.meta.feed_url, "/feed.xml") != NULL);
        assert(strcmp(pv.eps[0].title, "硅谷Ep1") == 0);
        assert(pv.eps[0].duration_sec == 2400);
        pod_discover_free_preview(&pv);

        /* Preview feed.xyzfm.space item -> bypassed directly to iTunes episode lookup */
        pod_discover_item_t xyz_item;
        memset(&xyz_item, 0, sizeof(xyz_item));
        strcpy(xyz_item.itunes_id, "1668626930");
        strcpy(xyz_item.title, "霓达播客");
        strcpy(xyz_item.feed_url, "https://feed.xyzfm.space/xlgejk3wbj8q");
        unsigned int xseq = pod_discover_request_preview(&xyz_item);
        assert(wait_preview_done(xseq, &pv));
        assert(pv.state == POD_DISC_READY && pv.ep_count == 1);
        assert(strcmp(pv.eps[0].title, "霓达测试单集") == 0);
        pod_discover_free_preview(&pv);

        /* Preview broken/blocked RSS item -> automatic fallback to iTunes episode lookup */
        pod_discover_item_t fb_item;
        memset(&fb_item, 0, sizeof(fb_item));
        strcpy(fb_item.itunes_id, "420929545");
        strcpy(fb_item.title, "Money Talks");
        snprintf(fb_item.feed_url, sizeof(fb_item.feed_url), "%s/xyz_403", base_url);
        unsigned int fseq = pod_discover_request_preview(&fb_item);
        assert(wait_preview_done(fseq, &pv));
        assert(pv.state == POD_DISC_READY && pv.ep_count == 1);
        assert(strcmp(pv.eps[0].title, "Fallback Ep") == 0);
        pod_discover_free_preview(&pv);

        /* Preview item with no feedUrl in Lookup -> POD_DISC_ERROR */
        unsigned int bseq = pod_discover_request_preview(&bad_item);
        assert(wait_preview_done(bseq, &pv));
        assert(pv.state == POD_DISC_ERROR);
        assert(pv.error_msg[0] != '\0');
        pod_discover_free_preview(&pv);

        pod_discover_stop();
        store_close();
        printf("PASS: discover async worker e2e\n");
    }

    printf("ALL discover_pinyin tests PASSED!\n");
    return 0;
}
