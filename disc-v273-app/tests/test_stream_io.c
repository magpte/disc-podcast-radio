#include "stream_io.h"
#include "util.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

typedef struct {
    uint64_t abort_after_ms;
} abort_ctx_t;

static bool timed_abort(void *ctx)
{
    abort_ctx_t *c = ctx;
    return now_ms() >= c->abort_after_ms;
}

static void assert_read_all(stream_io_t *io, const char *expected)
{
    size_t want = strlen(expected);
    char *buf = calloc(1, want + 16);
    assert(buf);
    size_t total = 0;
    while (total < want + 16) {
        size_t got = 0;
        int rc = stream_io_read(io, (uint8_t *)buf + total, 17, &got);
        total += got;
        if (rc == STREAM_EOF)
            break;
        if (rc != STREAM_OK) {
            fprintf(stderr, "assert_read_all got rc=%d at total=%zu\n", rc, total);
            abort();
        }
    }
    assert(total == want);
    assert(memcmp(buf, expected, want) == 0);
    free(buf);
}

typedef struct {
    const char *data;
    size_t len;
    size_t pos;
    bool closed;
} custom_mem_t;

static int mem_read(void *ctx, uint8_t *buf, size_t len, size_t *got)
{
    custom_mem_t *m = ctx;
    if (m->pos >= m->len)
        return STREAM_EOF;
    size_t rem = m->len - m->pos;
    size_t n = rem < len ? rem : len;
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    *got = n;
    return STREAM_OK;
}

static void mem_close(void *ctx)
{
    custom_mem_t *m = ctx;
    m->closed = true;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(argc == 4);
    const char *local_path = argv[1];
    const char *base_url = argv[2];
    const char *https_url = argv[3];
    const char *payload = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!@#$%^&*()_+-=[]{}";
    size_t plen = strlen(payload);

    /* 1. Local file read, peek, backward/forward seek, exact EOF seek */
    {
        stream_io_t *io = NULL;
        assert(stream_io_open(&io, local_path, false, NULL, NULL) == STREAM_OK);
        assert(stream_io_is_seekable(io));
        assert(stream_io_size(io) == (int64_t)plen);
        const uint8_t *pk = NULL;
        size_t av = 0;
        assert(stream_io_peek(io, &pk, 10, &av) == STREAM_OK && av >= 10);
        assert(memcmp(pk, payload, 10) == 0);
        assert(stream_io_seek(io, 36) == STREAM_OK);
        uint8_t tmp[10];
        size_t got = 0;
        assert(stream_io_read_exact(io, tmp, 10, &got) == STREAM_OK && got == 10);
        assert(memcmp(tmp, payload + 36, 10) == 0);
        assert(stream_io_seek(io, 0) == STREAM_OK);
        assert_read_all(io, payload);
        assert(stream_io_seek(io, plen) == STREAM_OK);
        assert(stream_io_read(io, tmp, 1, &got) == STREAM_EOF);
        stream_io_close(io);
        printf("PASS: local file\n");
    }

    /* 2. HTTP Range seekable */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/range", base_url);
        stream_io_t *io = NULL;
        assert(stream_io_open(&io, url, false, NULL, NULL) == STREAM_OK);
        assert(stream_io_is_seekable(io));
        assert(stream_io_size(io) == (int64_t)plen);
        assert(stream_io_seek(io, plen - 12) == STREAM_OK);
        uint8_t tmp[12];
        size_t got = 0;
        assert(stream_io_read_exact(io, tmp, 12, &got) == STREAM_OK && got == 12);
        assert(memcmp(tmp, payload + plen - 12, 12) == 0);
        assert(stream_io_seek(io, 5) == STREAM_OK);
        assert(stream_io_read_exact(io, tmp, 10, &got) == STREAM_OK && got == 10);
        assert(memcmp(tmp, payload + 5, 10) == 0);
        assert(stream_io_seek(io, plen) == STREAM_OK);
        assert(stream_io_read(io, tmp, 1, &got) == STREAM_EOF);
        stream_io_close(io);
        printf("PASS: http range seek + EOF seek\n");
    }

    /* 3. HTTP Accept-Ranges: none */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/noranges", base_url);
        stream_io_t *io = NULL;
        assert(stream_io_open(&io, url, false, NULL, NULL) == STREAM_OK);
        assert(!stream_io_is_seekable(io));
        assert_read_all(io, payload);
        stream_io_close(io);
        printf("PASS: http Accept-Ranges: none -> non-seekable\n");
    }

    /* 4. HTTP Transfer-Encoding: chunked */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/chunked", base_url);
        stream_io_t *io = NULL;
        assert(stream_io_open(&io, url, true, NULL, NULL) == STREAM_OK);
        assert(!stream_io_is_seekable(io));
        assert_read_all(io, payload);
        stream_io_stats_t st;
        stream_io_get_stats(io, &st);
        assert(st.is_chunked);
        stream_io_close(io);
        printf("PASS: http chunked\n");
    }

    /* 5. HTTP 302 redirect */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/redir", base_url);
        stream_io_t *io = NULL;
        assert(stream_io_open(&io, url, false, NULL, NULL) == STREAM_OK);
        assert_read_all(io, payload);
        stream_io_close(io);
        printf("PASS: http 302 redirect\n");
    }

    /* 6. Stalled TCP abort in <250ms */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/stall", base_url);
        abort_ctx_t actx = {.abort_after_ms = now_ms() + 60};
        uint64_t t0 = now_ms();
        stream_io_t *io = NULL;
        int rc = stream_io_open(&io, url, true, timed_abort, &actx);
        uint64_t dt = now_ms() - t0;
        assert(rc == STREAM_ABORTED && io == NULL && dt < 250);
        printf("PASS: stalled TCP abort in %llums\n", (unsigned long long)dt);
    }

    /* 7. Mid-stream stalled read abort in <250ms */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/midstall", base_url);
        abort_ctx_t actx = {.abort_after_ms = now_ms() + 10000};
        stream_io_t *io = NULL;
        assert(stream_io_open(&io, url, true, timed_abort, &actx) == STREAM_OK);
        uint8_t tmp[10];
        size_t got = 0;
        assert(stream_io_read_exact(io, tmp, 5, &got) == STREAM_OK && got == 5);
        assert(memcmp(tmp, "HELLO", 5) == 0);
        uint64_t t0 = now_ms();
        actx.abort_after_ms = t0 + 60;
        int rc = stream_io_read(io, tmp, sizeof(tmp), &got);
        uint64_t dt = now_ms() - t0;
        assert(rc == STREAM_ABORTED && dt < 250);
        stream_io_close(io);
        printf("PASS: mid-stream stalled read abort in %llums\n", (unsigned long long)dt);
    }

    /* 8. HTTPS self-signed cert fallback + Range + non-blocking mid-stream abort */
    {
        tls_host_cache_clear();
        char url[256];
        snprintf(url, sizeof(url), "%s/range", https_url);
        stream_io_t *io = NULL;
        assert(stream_io_open(&io, url, false, NULL, NULL) == STREAM_OK);
        assert(stream_io_is_seekable(io));
        stream_io_stats_t st;
        stream_io_get_stats(io, &st);
        assert(st.is_https);
        assert_read_all(io, payload);
        stream_io_close(io);

        snprintf(url, sizeof(url), "%s/midstall", https_url);
        abort_ctx_t actx = {.abort_after_ms = now_ms() + 10000};
        assert(stream_io_open(&io, url, true, timed_abort, &actx) == STREAM_OK);
        uint8_t tmp[10];
        size_t got = 0;
        assert(stream_io_read_exact(io, tmp, 5, &got) == STREAM_OK && memcmp(tmp, "HELLO", 5) == 0);
        uint64_t t0 = now_ms();
        actx.abort_after_ms = t0 + 60;
        assert(stream_io_read(io, tmp, sizeof(tmp), &got) == STREAM_ABORTED);
        assert(now_ms() - t0 < 250);
        stream_io_close(io);
        printf("PASS: HTTPS self-signed fallback + abort\n");
    }

    /* 9. stream_io_open_at + MP3 sync skip */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/noisy.mp3", base_url);
        stream_io_t *io = NULL;
        assert(stream_io_open_at(&io, url, false, 10, true, NULL, NULL) == STREAM_OK);
        assert(!stream_io_is_seekable(io));
        uint8_t hdr[4];
        size_t got = 0;
        assert(stream_io_read_exact(io, hdr, 4, &got) == STREAM_OK);
        assert(hdr[0] == 0xFF && hdr[1] == 0xFB && hdr[2] == 0x90);
        stream_io_close(io);
        printf("PASS: stream_io_open_at + MP3 sync skip\n");
    }

    /* 10. stream_io_open_custom */
    {
        custom_mem_t mem = {.data = payload, .len = plen, .pos = 0, .closed = false};
        stream_io_t *io = NULL;
        assert(stream_io_open_custom(&io, mem_read, mem_close, &mem, "audio/mpeg", true, NULL, NULL) == STREAM_OK);
        assert(!stream_io_is_seekable(io));
        assert_read_all(io, payload);
        stream_io_close(io);
        assert(mem.closed);
        printf("PASS: stream_io_open_custom\n");
    }

    /* 11. Local stream_io_open_at + MP3 sync skip */
    {
        char tmp_mp3[512];
        snprintf(tmp_mp3, sizeof(tmp_mp3), "%s.mp3", local_path);
        uint8_t sample[10 + 3 * 417];
        memset(sample, 0x12, 10);
        for (size_t i = 0; i < 3; ++i) {
            uint8_t *f = sample + 10 + i * 417;
            memset(f, 0, 417);
            f[0] = 0xFF;
            f[1] = 0xFB;
            f[2] = 0x90;
            f[3] = 0x00;
        }
        FILE *fp = fopen(tmp_mp3, "wb");
        assert(fp);
        assert(fwrite(sample, 1, sizeof(sample), fp) == sizeof(sample));
        fclose(fp);

        stream_io_t *io = NULL;
        assert(stream_io_open_at(&io, tmp_mp3, false, 4, true, NULL, NULL) == STREAM_OK);
        assert(!stream_io_is_seekable(io));
        uint8_t hdr[4];
        size_t got = 0;
        assert(stream_io_read_exact(io, hdr, 4, &got) == STREAM_OK && got == 4);
        assert(hdr[0] == 0xFF && hdr[1] == 0xFB && hdr[2] == 0x90);
        stream_io_close(io);
        unlink(tmp_mp3);
        printf("PASS: local stream_io_open_at + MP3 sync skip\n");
    }

    printf("ALL stream_io tests PASSED!\n");
    return 0;
}
