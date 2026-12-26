#ifndef DISC_PR_HLS_DEMUX_H
#define DISC_PR_HLS_DEMUX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int64_t seq;
    char url[1024];
    double duration;
    bool discontinuity;
} hls_segment_t;

typedef struct {
    char url[1024];
    int bandwidth;
} hls_variant_t;

typedef struct {
    char url[1024];
    int64_t media_sequence;
    double target_duration;
    bool end_list;
    bool encrypted;
    bool master;
    hls_segment_t *segments;
    unsigned int seg_count;
    hls_variant_t *variants;
    unsigned int var_count;
} hls_playlist_t;

typedef struct {
    int pmt_pid;
    int audio_pid;
    char audio_format[16]; /* "aac", "mp3", "aac-latm", "ac3" */
    bool pes_pending;
    bool es_active;
    uint8_t *pes_hdr;
    size_t pes_len;
    size_t pes_cap;
} ts_demux_t;

typedef struct {
    uint8_t *pending;
    size_t len;
    size_t cap;
    int64_t dropped_bytes;
} frame_asm_t;

bool hls_qingting_url(const char *raw_url, char *out, size_t out_sz);
bool hls_body_is_playlist(const uint8_t *buf, size_t len, const char *ct);
const char *hls_detect_segment_format(const uint8_t *data, size_t len);
bool hls_first_playlist_url(const char *text, size_t len, const char *base_url,
                            char *out, size_t out_sz);

int hls_parse_playlist(const char *text, size_t len, const char *base_url, hls_playlist_t *out);
void hls_playlist_free(hls_playlist_t *pl);

void ts_demux_init(ts_demux_t *d);
void ts_demux_reset(ts_demux_t *d);
void ts_demux_free(ts_demux_t *d);
int ts_demux_feed(ts_demux_t *d, const uint8_t *data, size_t len,
                  uint8_t **out_buf, size_t *out_len, size_t *out_cap);

void frame_asm_init(frame_asm_t *a);
void frame_asm_reset(frame_asm_t *a);
void frame_asm_free(frame_asm_t *a);
void adts_asm_push(frame_asm_t *a, const uint8_t *in, size_t in_len,
                   uint8_t **out_buf, size_t *out_len, size_t *out_cap);
void mp3_asm_push(frame_asm_t *a, const uint8_t *in, size_t in_len,
                  uint8_t **out_buf, size_t *out_len, size_t *out_cap);

#endif /* DISC_PR_HLS_DEMUX_H */
