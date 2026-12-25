#include "stream_io.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
        assert(rc == STREAM_OK);
    }
    assert(total == want);
    assert(memcmp(buf, expected, want) == 0);
    free(buf);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const char *local_path = argv[1];
    const char *base_url = argv[2];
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

    /* 2. HTTP Range seekable (simulating M4A tail-moov & resume seek) */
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

    /* 3. HTTP Accept-Ranges: none must be non-seekable */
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

    /* 6. Stalled TCP abort in <200ms (abort triggered after 60ms) */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/stall", base_url);
        abort_ctx_t actx = {.abort_after_ms = now_ms() + 60};
        uint64_t t0 = now_ms();
        stream_io_t *io = NULL;
        int rc = stream_io_open(&io, url, true, timed_abort, &actx);
        uint64_t dt = now_ms() - t0;
        assert(rc == STREAM_ABORTED);
        assert(io == NULL);
        assert(dt < 250);
        printf("PASS: stalled TCP abort in %llums\n", (unsigned long long)dt);
    }

    /* 7. Mid-stream stalled read abort in <200ms */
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
        assert(rc == STREAM_ABORTED);
        assert(dt < 250);
        stream_io_close(io);
        printf("PASS: mid-stream stalled read abort in %llums\n", (unsigned long long)dt);
    }

    printf("ALL stream_io tests PASSED!\n");
    return 0;
}
