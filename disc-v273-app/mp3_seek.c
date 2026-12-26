#include "mp3_seek.h"

#include "util.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>

static const int k_mpeg_sample_rates[4][4] = {
    {11025, 12000, 8000, 0},   /* MPEG 2.5 */
    {0, 0, 0, 0},              /* reserved */
    {22050, 24000, 16000, 0},  /* MPEG 2 */
    {44100, 48000, 32000, 0},  /* MPEG 1 */
};

static const int k_mpeg1_l1_br[16] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0};
static const int k_mpeg1_l2_br[16] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
static const int k_mpeg1_l3_br[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
static const int k_mpeg2_l1_br[16] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0};
static const int k_mpeg2_l23_br[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};

bool mp3_frame_details(const uint8_t *b, size_t len, mp3_frame_info_t *out)
{
    if (!b || len < 4 || b[0] != 0xFF || (b[1] & 0xE0) != 0xE0)
        return false;
    int b1 = b[1];
    int ver = (b1 >> 3) & 0x03;
    int layer = (b1 >> 1) & 0x03;
    if (ver == 1 || layer == 0)
        return false;
    int b2 = b[2];
    int br_idx = (b2 >> 4) & 0x0F;
    int sr_idx = (b2 >> 2) & 0x03;
    if (br_idx == 0 || br_idx == 15 || sr_idx == 3)
        return false;
    int sr = k_mpeg_sample_rates[ver][sr_idx];
    if (sr == 0)
        return false;

    int kbps = 0;
    if (ver == 3) {
        if (layer == 3) kbps = k_mpeg1_l1_br[br_idx];
        else if (layer == 2) kbps = k_mpeg1_l2_br[br_idx];
        else if (layer == 1) kbps = k_mpeg1_l3_br[br_idx];
    } else {
        if (layer == 3) kbps = k_mpeg2_l1_br[br_idx];
        else kbps = k_mpeg2_l23_br[br_idx];
    }
    if (kbps == 0)
        return false;

    int bitrate = kbps * 1000;
    int pad = (b2 >> 1) & 0x01;
    int frame_len = 0;
    int spf = 0;
    int side_len = 0;

    if (layer == 3) {
        frame_len = (12 * bitrate / sr + pad) * 4;
        spf = 384;
    } else if (layer == 2) {
        frame_len = 144 * bitrate / sr + pad;
        spf = 1152;
    } else {
        if (ver == 3) {
            frame_len = 144 * bitrate / sr + pad;
            spf = 1152;
        } else {
            frame_len = 72 * bitrate / sr + pad;
            spf = 576;
        }
        bool is_mono = ((b[3] >> 6) & 0x03) == 3;
        if (ver == 3)
            side_len = is_mono ? 17 : 32;
        else
            side_len = is_mono ? 9 : 17;
    }
    if (frame_len < 24 || frame_len > 2880)
        return false;

    if (out) {
        out->frame_len = frame_len;
        out->bitrate_bps = bitrate;
        out->sample_rate = sr;
        out->samples_per_frame = spf;
        out->side_info_len = side_len;
        out->no_crc = (b1 & 0x01) != 0;
    }
    return true;
}

size_t mp3_find_frame_sync(const uint8_t *buf, size_t len)
{
    if (!buf || len < 4)
        return 0;
    if (len >= 3 && memcmp(buf, "ID3", 3) == 0)
        return 0;
    size_t limit = len - 4;
    if (limit > 4096)
        limit = 4096;
    for (size_t i = 0; i <= limit; ++i) {
        mp3_frame_info_t info;
        if (!mp3_frame_details(buf + i, len - i, &info))
            continue;
        if (i + (size_t)info.frame_len + 2 > len)
            continue;
        if (buf[i + info.frame_len] == 0xFF &&
            (buf[i + info.frame_len + 1] & 0xFE) == (buf[i + 1] & 0xFE)) {
            return i;
        }
    }
    return 0;
}

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int find_tag4(const uint8_t *buf, size_t len, const char tag[4])
{
    if (len < 4)
        return -1;
    for (size_t i = 0; i + 4 <= len; ++i) {
        if (memcmp(buf + i, tag, 4) == 0)
            return (int)i;
    }
    return -1;
}

bool mp3_parse_head_meta(const uint8_t *head, size_t head_len, int64_t total_len,
                         mp3_seek_meta_t *meta, int64_t *id3_end_out)
{
    if (!meta)
        return false;
    memset(meta, 0, sizeof(*meta));
    meta->content_length = total_len;
    int64_t id3_end = 0;
    if (id3_end_out)
        *id3_end_out = 0;
    if (!head || head_len < 4)
        return false;

    if (head_len >= 10 && memcmp(head, "ID3", 3) == 0) {
        int64_t tag_sz = ((int64_t)(head[6] & 0x7F) << 21) |
                         ((int64_t)(head[7] & 0x7F) << 14) |
                         ((int64_t)(head[8] & 0x7F) << 7) |
                         (int64_t)(head[9] & 0x7F);
        id3_end = 10 + tag_sz;
        if (head[5] & 0x10)
            id3_end += 10;
    }
    if (id3_end_out)
        *id3_end_out = id3_end;
    if ((size_t)id3_end >= head_len || id3_end < 0)
        return false;

    const uint8_t *sub = head + id3_end;
    size_t sub_len = head_len - (size_t)id3_end;
    size_t sync_off = mp3_find_frame_sync(sub, sub_len);
    size_t frame_off = (size_t)id3_end + sync_off;

    mp3_frame_info_t fi;
    if (frame_off + 4 > head_len || !mp3_frame_details(head + frame_off, head_len - frame_off, &fi)) {
        bool found = false;
        size_t limit = (sub_len >= 4) ? sub_len - 4 : 0;
        if (limit > 2048)
            limit = 2048;
        for (size_t i = 0; i <= limit; ++i) {
            if (mp3_frame_details(sub + i, sub_len - i, &fi)) {
                frame_off = (size_t)id3_end + i;
                found = true;
                break;
            }
        }
        if (!found)
            return false;
    }

    meta->bitrate_bps = fi.bitrate_bps;
    meta->sample_rate = fi.sample_rate;
    meta->data_start = (int64_t)frame_off;

    size_t frame_end = frame_off + (size_t)fi.frame_len;
    if (frame_end > head_len)
        frame_end = head_len;
    const uint8_t *fdata = head + frame_off;
    size_t flen = frame_end - frame_off;

    int tag_pos = -1;
    size_t std_off = (size_t)(4 + fi.side_info_len);
    if (std_off + 4 <= flen &&
        (memcmp(fdata + std_off, "Xing", 4) == 0 || memcmp(fdata + std_off, "Info", 4) == 0)) {
        tag_pos = (int)std_off;
    }
    if (tag_pos < 0) {
        tag_pos = find_tag4(fdata, flen, "Xing");
        if (tag_pos < 0)
            tag_pos = find_tag4(fdata, flen, "Info");
    }

    if (tag_pos >= 0 && (size_t)tag_pos + 8 <= flen) {
        uint32_t flags = read_be32(fdata + tag_pos + 4);
        size_t p = (size_t)tag_pos + 8;
        if ((flags & 0x01) != 0 && p + 4 <= flen) {
            uint32_t frames = read_be32(fdata + p);
            p += 4;
            if (frames > 0 && fi.sample_rate > 0 && fi.samples_per_frame > 0) {
                meta->duration_sec = (double)((uint64_t)frames * (uint64_t)fi.samples_per_frame) /
                                     (double)fi.sample_rate;
            }
        }
        if ((flags & 0x02) != 0 && p + 4 <= flen)
            p += 4;
        if ((flags & 0x04) != 0 && p + 100 <= flen) {
            memcpy(meta->toc, fdata + p, 100);
            meta->has_toc = true;
        }
        meta->data_start = (int64_t)frame_off + (int64_t)fi.frame_len;
    }

    if (meta->duration_sec <= 0.0 && total_len > meta->data_start && fi.bitrate_bps > 0) {
        meta->duration_sec = (double)(total_len - meta->data_start) * 8.0 / (double)fi.bitrate_bps;
    }
    return true;
}

int64_t mp3_calc_seek_offset(const mp3_seek_meta_t *meta, int seek_sec,
                             int hint_dur_sec, const char **method_out)
{
    if (!meta) {
        if (method_out) *method_out = "none";
        return 0;
    }
    double dur = meta->duration_sec;
    if (dur <= 0.0 && hint_dur_sec > 0)
        dur = (double)hint_dur_sec;
    if (dur <= 0.0 && meta->content_length > meta->data_start && meta->bitrate_bps > 0)
        dur = (double)(meta->content_length - meta->data_start) * 8.0 / (double)meta->bitrate_bps;

    double target_sec = (double)seek_sec;
    if (dur > 2.0 && target_sec > dur - 2.0)
        target_sec = dur - 2.0;
    if (target_sec < 0.0)
        target_sec = 0.0;

    int64_t audio_bytes = meta->content_length - meta->data_start;
    int64_t start_byte = meta->data_start;
    const char *method = "fallback";

    if (meta->has_toc && dur > 0.0 && audio_bytes > 0) {
        double pct = target_sec * 100.0 / dur;
        if (pct < 0.0) pct = 0.0;
        else if (pct > 99.999) pct = 99.999;
        int idx = (int)pct;
        if (idx < 0) idx = 0;
        else if (idx > 99) idx = 99;
        double fa = (double)meta->toc[idx];
        double fb = (idx < 99) ? (double)meta->toc[idx + 1] : 256.0;
        double fx = fa + (fb - fa) * (pct - (double)idx);
        start_byte = meta->data_start + (int64_t)(fx / 256.0 * (double)audio_bytes);
        method = "toc";
    } else if (dur > 0.0 && audio_bytes > 0) {
        start_byte = meta->data_start + (int64_t)(target_sec / dur * (double)audio_bytes);
        method = "linear";
    } else if (meta->bitrate_bps > 0) {
        start_byte = meta->data_start + (int64_t)(target_sec * (double)meta->bitrate_bps / 8.0);
        method = "bitrate";
    }

    if (start_byte < meta->data_start)
        start_byte = meta->data_start;
    if (meta->content_length > meta->data_start + 4096 &&
        start_byte > meta->content_length - 4096) {
        start_byte = meta->content_length - 4096;
    }
    if (method_out)
        *method_out = method;
    return start_byte;
}

size_t mp3_build_silent_frame(const uint8_t *sample_buf, size_t sample_len,
                              uint8_t *out_frame, size_t out_cap)
{
    if (!out_frame || out_cap < 192)
        return 0;

    if (sample_buf && sample_len >= 4) {
        size_t start = mp3_find_frame_sync(sample_buf, sample_len);
        if (start + 4 <= sample_len && sample_buf[start] == 0xFF &&
            (sample_buf[start + 1] & 0xE0) == 0xE0) {
            uint8_t b1 = sample_buf[start + 1];
            uint8_t b2 = sample_buf[start + 2];
            uint8_t b3 = sample_buf[start + 3];
            int ver = (b1 >> 3) & 0x03;
            int layer = (b1 >> 1) & 0x03;
            int br_idx = (b2 >> 4) & 0x0F;
            int sr_idx = (b2 >> 2) & 0x03;
            if (ver != 1 && layer == 1 && br_idx >= 1 && br_idx <= 14 && sr_idx <= 2) {
                int sr = k_mpeg_sample_rates[ver][sr_idx];
                int kbps = (ver == 3) ? k_mpeg1_l3_br[br_idx] : k_mpeg2_l23_br[br_idx];
                if (sr > 0 && kbps > 0) {
                    int bitrate = kbps * 1000;
                    int flen = (ver == 3) ? (144 * bitrate / sr) : (72 * bitrate / sr);
                    if (flen >= 24 && flen <= 1440 && (size_t)flen <= out_cap) {
                        memset(out_frame, 0, (size_t)flen);
                        out_frame[0] = 0xFF;
                        out_frame[1] = (uint8_t)(b1 | 0x01); /* no CRC */
                        out_frame[2] = (uint8_t)(b2 & ~0x02); /* no padding */
                        out_frame[3] = b3;
                        bool is_mono = ((b3 >> 6) & 0x03) == 3;
                        int side_len = (ver == 3) ? (is_mono ? 17 : 32) : (is_mono ? 9 : 17);
                        for (int i = 4 + side_len; i < flen; ++i)
                            out_frame[i] = 0xFF;
                        return (size_t)flen;
                    }
                }
            }
        }
    }

    /* Fallback: MPEG1 Layer3 64kbps 48kHz stereo silent frame (192 bytes) */
    memset(out_frame, 0, 192);
    out_frame[0] = 0xFF;
    out_frame[1] = 0xFB;
    out_frame[2] = 0x54;
    out_frame[3] = 0x64;
    memset(out_frame + 36, 0xFF, 192 - 36);
    return 192;
}

int mp3_mute_frames_keep_main(uint8_t *buf, size_t len, int max_frames)
{
    if (!buf || max_frames <= 0 || len < 4)
        return 0;
    int muted = 0;
    size_t off = 0;
    while (muted < max_frames && off + 4 <= len) {
        mp3_frame_info_t fi;
        if (!mp3_frame_details(buf + off, len - off, &fi))
            break;
        if (off + (size_t)fi.frame_len > len)
            break;
        if (fi.no_crc && fi.side_info_len > 0 && 4 + fi.side_info_len <= fi.frame_len)
            memset(buf + off + 4, 0, (size_t)fi.side_info_len);
        ++muted;
        off += (size_t)fi.frame_len;
    }
    return muted;
}

/* ======================== 8-entry URL LRU cache ======================== */

#define MP3_CACHE_CAP 8

typedef struct {
    char url[1024];
    mp3_seek_meta_t meta;
    uint64_t used_seq;
} mp3_cache_entry_t;

static pthread_mutex_t g_mp3_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static mp3_cache_entry_t g_mp3_cache[MP3_CACHE_CAP];
static uint64_t g_mp3_cache_seq;

bool mp3_meta_cache_get(const char *url, mp3_seek_meta_t *out)
{
    if (!url || !url[0] || !out)
        return false;
    bool found = false;
    pthread_mutex_lock(&g_mp3_cache_lock);
    for (int i = 0; i < MP3_CACHE_CAP; ++i) {
        if (g_mp3_cache[i].url[0] && strcmp(g_mp3_cache[i].url, url) == 0) {
            *out = g_mp3_cache[i].meta;
            g_mp3_cache[i].used_seq = ++g_mp3_cache_seq;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_mp3_cache_lock);
    return found;
}

void mp3_meta_cache_put(const char *url, const mp3_seek_meta_t *meta)
{
    if (!url || !url[0] || !meta)
        return;
    pthread_mutex_lock(&g_mp3_cache_lock);
    int target = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < MP3_CACHE_CAP; ++i) {
        if (g_mp3_cache[i].url[0] && strcmp(g_mp3_cache[i].url, url) == 0) {
            target = i;
            break;
        }
        if (g_mp3_cache[i].url[0] == '\0') {
            target = i;
            oldest = 0;
            break;
        }
        if (g_mp3_cache[i].used_seq < oldest) {
            oldest = g_mp3_cache[i].used_seq;
            target = i;
        }
    }
    util_copy_str(g_mp3_cache[target].url, sizeof(g_mp3_cache[target].url), url);
    g_mp3_cache[target].meta = *meta;
    g_mp3_cache[target].used_seq = ++g_mp3_cache_seq;
    pthread_mutex_unlock(&g_mp3_cache_lock);
}

void mp3_meta_cache_clear(void)
{
    pthread_mutex_lock(&g_mp3_cache_lock);
    memset(g_mp3_cache, 0, sizeof(g_mp3_cache));
    g_mp3_cache_seq = 0;
    pthread_mutex_unlock(&g_mp3_cache_lock);
}
