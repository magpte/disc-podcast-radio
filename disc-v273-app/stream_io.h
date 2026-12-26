#ifndef DISC_PR_STREAM_IO_H
#define DISC_PR_STREAM_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STREAM_OK          0
#define STREAM_EOF         1
#define STREAM_ABORTED     2
#define STREAM_UNSUPPORTED 3
#define STREAM_ERR_IO     -1
#define STREAM_ERR_TIMEOUT -2
#define STREAM_ERR_HTTP   -3

typedef bool (*stream_abort_fn)(void *ctx);
typedef int (*stream_custom_read_fn)(void *ctx, uint8_t *buf, size_t len, size_t *got);
typedef void (*stream_custom_close_fn)(void *ctx);

typedef struct {
    uint64_t connect_ms;
    uint64_t first_byte_ms;
    uint64_t bytes_read;
    uint64_t io_time_us;
    uint32_t reopens;
    uint32_t io_stalls;
    int http_status;
    bool is_chunked;
    bool accept_ranges;
    bool is_https;
} stream_io_stats_t;

typedef struct stream_io stream_io_t;

int stream_io_open(stream_io_t **out, const char *url, bool is_live,
                   stream_abort_fn abort_cb, void *abort_ctx);
int stream_io_open_at(stream_io_t **out, const char *url, bool is_live,
                      uint64_t initial_offset, bool skip_mp3_sync,
                      stream_abort_fn abort_cb, void *abort_ctx);
int stream_io_open_custom(stream_io_t **out,
                          stream_custom_read_fn read_cb,
                          stream_custom_close_fn close_cb,
                          void *user_ctx,
                          const char *content_type,
                          bool is_live,
                          stream_abort_fn abort_cb, void *abort_ctx);
void stream_io_close(stream_io_t *io);

int stream_io_probe_head(const char *url, uint8_t *buf, size_t max_bytes,
                         size_t *got_out, int64_t *total_len_out,
                         char *ct_out, size_t ct_sz,
                         char *final_url_out, size_t final_url_sz,
                         stream_abort_fn abort_cb, void *abort_ctx);

/* Read up to len bytes; returns STREAM_OK (with *got > 0), STREAM_EOF, STREAM_ABORTED, or <0 on error. */
int stream_io_read(stream_io_t *io, uint8_t *buf, size_t len, size_t *got);
/* Read exactly len bytes unless EOF/abort/error. */
int stream_io_read_exact(stream_io_t *io, uint8_t *buf, size_t len, size_t *got);
/* Peek up to len bytes (clamped to internal buffer capacity) without consuming. */
int stream_io_peek(stream_io_t *io, const uint8_t **ptr, size_t want, size_t *avail);
/* Advance read position by n bytes (consumes buffer or drains/reads). */
int stream_io_skip(stream_io_t *io, uint64_t n);
/* Seek to absolute byte offset. */
int stream_io_seek(stream_io_t *io, uint64_t offset);

uint64_t stream_io_tell(const stream_io_t *io);
int64_t stream_io_size(const stream_io_t *io); /* -1 if unknown */
bool stream_io_is_seekable(const stream_io_t *io);
bool stream_io_is_http(const stream_io_t *io);
const char *stream_io_content_type(const stream_io_t *io);
const char *stream_io_final_url(const stream_io_t *io);
void stream_io_get_stats(const stream_io_t *io, stream_io_stats_t *stats);

#endif /* DISC_PR_STREAM_IO_H */
