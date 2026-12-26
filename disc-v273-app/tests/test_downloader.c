#include "downloader.h"
#include "store.h"
#include "util.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool wait_for_offline(unsigned int want_count, int timeout_ms)
{
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        offline_list_t off = {0};
        dl_status_t st;
        bool has_o = false, has_s = false;
        downloader_take_snapshots(&off, &has_o, &st, &has_s);
        if (has_o) {
            unsigned int c = off.count;
            free(off.items);
            if (c >= want_count)
                return true;
        }
        usleep(20000);
        elapsed += 20;
    }
    return false;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const char *tmpdir = argv[1];
    const char *base_url = argv[2];

    char dbdir[512], dldir[512];
    snprintf(dbdir, sizeof(dbdir), "%s/dldb", tmpdir);
    snprintf(dldir, sizeof(dldir), "%s/downloads", tmpdir);
    mkdir(dbdir, 0755);
    mkdir(dldir, 0755);

    assert(store_init(dbdir) == 0);
    downloader_set_download_root(dldir);
    assert(downloader_start(dbdir, NULL) == 0);

    /* Create a partial .part file to verify HTTP 206 resume */
    char fdir[600], part[700];
    snprintf(fdir, sizeof(fdir), "%s/测试频道", dldir);
    util_mkdir_p(fdir);
    snprintf(part, sizeof(part), "%s/续传测试.mp3.part", fdir);
    FILE *fp = fopen(part, "wb");
    assert(fp);
    const char *prefix = "0123456789";
    fwrite(prefix, 1, 10, fp);
    fclose(fp);

    char url[256];
    snprintf(url, sizeof(url), "%s/range", base_url);
    downloader_enqueue("测试频道", "续传测试", url);

    assert(wait_for_offline(1, 5000));

    char local_path[PATH_MAX];
    assert(downloader_find_local_file("测试频道", "续传测试", url, local_path, sizeof(local_path)));
    size_t flen = 0;
    char *data = util_read_file_alloc(local_path, &flen, 1024);
    assert(data && flen == 80);
    assert(memcmp(data, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!@#$%^&*()_+-=[]{}", 80) == 0);
    free(data);
    printf("PASS: downloader Range 206 resume + local lookup\n");

    /* Limit setting persistence */
    downloader_set_limit_kbps(384);
    assert(downloader_get_limit_kbps() == 384);
    assert(store_get_dl_limit_kbps() == 384);

    /* Playback speed throttle test (256 KB body @ 128 KB/s should take >= ~1.0s) */
    downloader_set_playback_active(true);
    downloader_set_limit_kbps(128);
    char slow_url[256];
    snprintf(slow_url, sizeof(slow_url), "%s/big256k.mp3", base_url);
    uint64_t t0 = util_mono_ms();
    downloader_enqueue("测试频道", "限速测试", slow_url);
    assert(wait_for_offline(2, 8000));
    uint64_t dt = util_mono_ms() - t0;
    assert(dt >= 800);
    downloader_set_playback_active(false);
    printf("PASS: downloader playback throttling (%llums for 256KB @ 128KB/s)\n", (unsigned long long)dt);

    /* Delete offline file */
    downloader_delete_offline("测试频道", "续传测试", url, local_path);
    assert(!downloader_find_local_file("测试频道", "续传测试", url, local_path, sizeof(local_path)));

    downloader_stop();
    store_close();
    printf("ALL downloader tests PASSED!\n");
    return 0;
}
