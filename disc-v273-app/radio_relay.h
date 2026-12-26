#ifndef DISC_PR_RADIO_RELAY_H
#define DISC_PR_RADIO_RELAY_H

#include "stream_io.h"

#include <stdbool.h>

typedef struct radio_relay radio_relay_t;

/* Opens live radio (Qingting HLS auto-upgrade, m3u8/pls, or direct HTTP/HTTPS stream)
 * and pre-buffers initial audio into an in-memory 256 KB ring buffer. */
int radio_relay_start(const char *raw_url,
                      stream_abort_fn abort_cb, void *abort_ctx,
                      radio_relay_t **out);

/* Wraps the relay ring buffer as a stream_io_t (takes ownership of relay!). */
int radio_relay_open_stream(radio_relay_t *relay,
                            stream_abort_fn abort_cb, void *abort_ctx,
                            stream_io_t **out_io);

/* Hint filename for FFmpeg demuxer probing ("relay.aac" or "relay.mp3"). */
const char *radio_relay_hint_filename(const radio_relay_t *relay);
const char *radio_relay_content_type(const radio_relay_t *relay);
void radio_relay_destroy(radio_relay_t *relay);

#endif /* DISC_PR_RADIO_RELAY_H */
