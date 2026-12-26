#ifndef DISC_PR_MP3_SEEK_H
#define DISC_PR_MP3_SEEK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int frame_len;
    int bitrate_bps;
    int sample_rate;
    int samples_per_frame;
    int side_info_len;
    bool no_crc;
} mp3_frame_info_t;

typedef struct {
    int64_t content_length;
    int64_t data_start;
    int bitrate_bps;
    int sample_rate;
    double duration_sec;
    bool has_toc;
    uint8_t toc[100];
} mp3_seek_meta_t;

bool mp3_frame_details(const uint8_t *b, size_t len, mp3_frame_info_t *out);
size_t mp3_find_frame_sync(const uint8_t *buf, size_t len);
bool mp3_parse_head_meta(const uint8_t *head, size_t head_len, int64_t total_len,
                         mp3_seek_meta_t *meta, int64_t *id3_end_out);
int64_t mp3_calc_seek_offset(const mp3_seek_meta_t *meta, int seek_sec,
                               int hint_dur_sec, const char **method_out);
size_t mp3_build_silent_frame(const uint8_t *sample_buf, size_t sample_len,
                              uint8_t *out_frame, size_t out_cap);
int mp3_mute_frames_keep_main(uint8_t *buf, size_t len, int max_frames);

/* Thread-safe 8-entry LRU cache keyed by stream URL */
bool mp3_meta_cache_get(const char *url, mp3_seek_meta_t *out);
void mp3_meta_cache_put(const char *url, const mp3_seek_meta_t *meta);
void mp3_meta_cache_clear(void);

#endif /* DISC_PR_MP3_SEEK_H */
