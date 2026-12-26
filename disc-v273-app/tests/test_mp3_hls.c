#include "mp3_seek.h"
#include "hls_demux.h"
#include "radio_relay.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void build_mp3_frames(uint8_t *buf, size_t nframes, bool with_xing)
{
    /* MPEG1 Layer3, 128kbps (br_idx=9), 44100Hz (sr_idx=0), no CRC, stereo -> frameLen=417 */
    for (size_t i = 0; i < nframes; ++i) {
        uint8_t *f = buf + i * 417;
        memset(f, 0, 417);
        f[0] = 0xFF;
        f[1] = 0xFB;
        f[2] = 0x90;
        f[3] = 0x00;
        if (with_xing && i == 0) {
            memcpy(f + 36, "Xing", 4);
            f[40] = 0; f[41] = 0; f[42] = 0; f[43] = 0x05; /* frames | toc */
            /* 10000 frames -> ~261.22s */
            f[44] = 0; f[45] = 0; f[46] = 0x27; f[47] = 0x10;
            for (int t = 0; t < 100; ++t)
                f[48 + t] = (uint8_t)((t * 256) / 100);
        }
    }
}

static void build_ts_aac_sample(uint8_t *out, size_t *out_len)
{
    /* 3 x 188-byte TS packets: PAT (PID 0), PMT (PID 0x100 -> audio PID 0x101 type 0x0F), PES+ADTS */
    memset(out, 0xFF, 3 * 188);

    /* Packet 0: PAT */
    uint8_t *p = out;
    p[0] = 0x47; p[1] = 0x40; p[2] = 0x00; p[3] = 0x10;
    p[4] = 0x00; /* pointer_field */
    p[5] = 0x00; p[6] = 0xB0; p[7] = 0x0D;
    p[8] = 0x00; p[9] = 0x01; p[10] = 0xC1; p[11] = 0x00; p[12] = 0x00;
    p[13] = 0x00; p[14] = 0x01; p[15] = 0xE1; p[16] = 0x00; /* prog 1 -> PMT 0x0100 */

    /* Packet 1: PMT */
    p = out + 188;
    p[0] = 0x47; p[1] = 0x41; p[2] = 0x00; p[3] = 0x10;
    p[4] = 0x00; /* pointer_field */
    p[5] = 0x02; p[6] = 0xB0; p[7] = 0x12;
    p[8] = 0x00; p[9] = 0x01; p[10] = 0xC1; p[11] = 0x00; p[12] = 0x00;
    p[13] = 0xE1; p[14] = 0x01; /* PCR PID */
    p[15] = 0xF0; p[16] = 0x00; /* info len 0 */
    p[17] = 0x0F; p[18] = 0xE1; p[19] = 0x01; p[20] = 0xF0; p[21] = 0x00; /* AAC PID 0x101 */

    /* Packet 2: Audio PES carrying a 16-byte ADTS frame */
    p = out + 376;
    p[0] = 0x47; p[1] = 0x41; p[2] = 0x01; p[3] = 0x10;
    /* PES header: 00 00 01 C0 00 00 80 00 00 (9 bytes) */
    p[4] = 0x00; p[5] = 0x00; p[6] = 0x01; p[7] = 0xC0;
    p[8] = 0x00; p[9] = 0x00; p[10] = 0x80; p[11] = 0x00; p[12] = 0x00;
    /* Fake ADTS frame of length 16 */
    uint8_t adts[16] = {0xFF, 0xF1, 0x50, 0x80, 0x02, 0x1F, 0xFC, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    memcpy(p + 13, adts, sizeof(adts));
    *out_len = 3 * 188;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *base_url = argv[1];

    /* 1. MP3 frame details, ID3 + Xing TOC, seek offset, silent frame */
    {
        uint8_t buf[10 + 10 + 4 * 417];
        memset(buf, 0, sizeof(buf));
        memcpy(buf, "ID3", 3);
        buf[3] = 3;
        buf[9] = 10; /* 10-byte tag body -> id3End = 20 */
        build_mp3_frames(buf + 20, 4, true);

        mp3_seek_meta_t meta;
        int64_t id3_end = 0;
        assert(mp3_parse_head_meta(buf, sizeof(buf), 10000LL * 417 + 20, &meta, &id3_end));
        assert(id3_end == 20);
        assert(meta.has_toc);
        assert(meta.bitrate_bps == 128000);
        assert(meta.sample_rate == 44100);
        assert(meta.data_start == 20 + 417);
        const char *method = NULL;
        int64_t off = mp3_calc_seek_offset(&meta, 130, 0, &method);
        assert(strcmp(method, "toc") == 0);
        assert(off > meta.content_length / 3 && off < (meta.content_length * 2) / 3);

        /* Sync skip test */
        uint8_t noisy[100 + 3 * 417];
        memset(noisy, 0x12, 100);
        build_mp3_frames(noisy + 100, 3, false);
        assert(mp3_find_frame_sync(noisy, sizeof(noisy)) == 100);

        /* Silent frame synthesis */
        uint8_t silent[1440];
        size_t slen = mp3_build_silent_frame(noisy + 100, 3 * 417, silent, sizeof(silent));
        assert(slen == 417);
        mp3_frame_info_t sfi;
        assert(mp3_frame_details(silent, slen, &sfi) && sfi.no_crc);

        /* LRU cache */
        mp3_meta_cache_clear();
        mp3_meta_cache_put("https://test/a.mp3", &meta);
        mp3_seek_meta_t got;
        assert(mp3_meta_cache_get("https://test/a.mp3", &got) && got.has_toc);
        assert(!mp3_meta_cache_get("https://test/missing.mp3", &got));
        printf("PASS: mp3_seek TOC + sync + silent frame + LRU cache\n");
    }

    /* 2. Qingting HLS URL upgrade + playlist parsing + MPEG-TS demux */
    {
        char out[256];
        assert(hls_qingting_url("https://lhttp.qtfm.cn/live/15318317/64k.mp3", out, sizeof(out)));
        assert(strcmp(out, "http://ls.qingting.fm/live/15318317/64k.m3u8") == 0);
        assert(!hls_qingting_url("https://example.com/live/123/64k.mp3", out, sizeof(out)));

        const char *m3u8 =
            "#EXTM3U\n"
            "#EXT-X-TARGETDURATION:6\n"
            "#EXT-X-MEDIA-SEQUENCE:100\n"
            "#EXTINF:6.0,\n"
            "seg100.ts\n"
            "#EXTINF:6.0,\n"
            "seg101.ts\n";
        hls_playlist_t pl;
        assert(hls_parse_playlist(m3u8, strlen(m3u8), "http://ls.test/live/ch/64k.m3u8", &pl) == 0);
        assert(!pl.master && pl.seg_count == 2 && pl.media_sequence == 100);
        assert(strcmp(pl.segments[1].url, "http://ls.test/live/ch/seg101.ts") == 0);
        assert(pl.segments[1].seq == 101);
        hls_playlist_free(&pl);

        uint8_t ts[3 * 188];
        size_t ts_len = 0;
        build_ts_aac_sample(ts, &ts_len);
        assert(strcmp(hls_detect_segment_format(ts, ts_len), "ts") == 0);

        ts_demux_t d;
        ts_demux_init(&d);
        uint8_t *es = NULL;
        size_t es_len = 0, es_cap = 0;
        int n = ts_demux_feed(&d, ts, ts_len, &es, &es_len, &es_cap);
        assert(n > 0 && strcmp(d.audio_format, "aac") == 0);
        assert(es[0] == 0xFF && (es[1] & 0xF6) == 0xF0);

        frame_asm_t fa;
        frame_asm_init(&fa);
        uint8_t *adts_out = NULL;
        size_t ao_len = 0, ao_cap = 0;
        adts_asm_push(&fa, es, es_len, &adts_out, &ao_len, &ao_cap);
        assert(ao_len == 16);
        frame_asm_free(&fa);
        free(adts_out);
        free(es);
        ts_demux_free(&d);
        printf("PASS: Qingting upgrade + HLS playlist + MPEG-TS demux + ADTS asm\n");
    }

    /* 3. radio_relay end-to-end against local HLS endpoint */
    {
        char url[256];
        snprintf(url, sizeof(url), "%s/radio.m3u8", base_url);
        radio_relay_t *relay = NULL;
        assert(radio_relay_start(url, NULL, NULL, &relay) == STREAM_OK);
        assert(strcmp(radio_relay_hint_filename(relay), "relay.aac") == 0);
        stream_io_t *io = NULL;
        assert(radio_relay_open_stream(relay, NULL, NULL, &io) == STREAM_OK);
        uint8_t rbuf[64];
        size_t got = 0;
        assert(stream_io_read(io, rbuf, sizeof(rbuf), &got) == STREAM_OK && got >= 16);
        assert(rbuf[0] == 0xFF && (rbuf[1] & 0xF6) == 0xF0);
        stream_io_close(io); /* stops & joins relay thread cleanly */
        printf("PASS: radio_relay HLS end-to-end + clean shutdown\n");
    }

    printf("ALL mp3_hls tests PASSED!\n");
    return 0;
}
