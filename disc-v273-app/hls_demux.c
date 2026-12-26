#include "hls_demux.h"

#include "mp3_seek.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool append_bytes(uint8_t **buf, size_t *len, size_t *cap,
                         const uint8_t *data, size_t n)
{
    if (n == 0)
        return true;
    if (*len + n > *cap) {
        size_t ncap = *cap ? *cap : 4096;
        while (ncap < *len + n)
            ncap *= 2;
        uint8_t *p = realloc(*buf, ncap);
        if (!p)
            return false;
        *buf = p;
        *cap = ncap;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    return true;
}

bool hls_qingting_url(const char *raw_url, char *out, size_t out_sz)
{
    if (!raw_url || !out || out_sz == 0)
        return false;
    char host[192];
    if (!util_url_extract_host(raw_url, host, sizeof(host), NULL, NULL))
        return false;
    if (strcasecmp(host, "lhttp.qtfm.cn") != 0 && strcasecmp(host, "lhttp.qingting.fm") != 0)
        return false;
    const char *p = strstr(raw_url, "://");
    if (!p)
        return false;
    const char *path = strchr(p + 3, '/');
    if (!path || strncmp(path, "/live/", 6) != 0)
        return false;
    const char *id_start = path + 6;
    const char *slash2 = strchr(id_start, '/');
    if (!slash2 || slash2 == id_start)
        return false;
    for (const char *c = id_start; c < slash2; ++c) {
        if (!isdigit((unsigned char)*c))
            return false;
    }
    const char *file = slash2 + 1;
    const char *q = strchr(file, '?');
    size_t flen = q ? (size_t)(q - file) : strlen(file);
    if (flen <= 4 || strncasecmp(file + flen - 4, ".mp3", 4) != 0)
        return false;
    char id[64], qual[32];
    size_t idlen = (size_t)(slash2 - id_start);
    size_t qlen = flen - 4;
    if (idlen >= sizeof(id) || qlen >= sizeof(qual))
        return false;
    memcpy(id, id_start, idlen);
    id[idlen] = '\0';
    memcpy(qual, file, qlen);
    qual[qlen] = '\0';
    return snprintf(out, out_sz, "http://ls.qingting.fm/live/%s/%s.m3u8", id, qual) < (int)out_sz;
}

bool hls_body_is_playlist(const uint8_t *buf, size_t len, const char *ct)
{
    if (ct && (util_str_contains_ci(ct, "mpegurl") || util_str_contains_ci(ct, "x-scpls")))
        return true;
    if (!buf || len == 0)
        return false;
    size_t i = 0;
    while (i < len && ((unsigned char)buf[i] <= ' '))
        ++i;
    size_t rem = len - i;
    if (rem >= 7 && memcmp(buf + i, "#EXTM3U", 7) == 0)
        return true;
    if (rem >= 10 && strncasecmp((const char *)buf + i, "[playlist]", 10) == 0)
        return true;
    return false;
}

const char *hls_detect_segment_format(const uint8_t *data, size_t len)
{
    if (!data || len < 4)
        return "unknown";
    if (len >= 188 && data[0] == 0x47)
        return "ts";
    /* Scan first 4KB for two 0x47 bytes 188 apart */
    size_t lim = len < 4096 ? len : 4096;
    for (size_t i = 0; i + 188 < lim; ++i) {
        if (data[i] == 0x47 && data[i + 188] == 0x47)
            return "ts";
    }
    if (len >= 8 && (memcmp(data + 4, "ftyp", 4) == 0 || memcmp(data + 4, "moof", 4) == 0))
        return "mp4";
    if (len >= 2 && data[0] == 0xFF && (data[1] & 0xF6) == 0xF0)
        return "aac";
    if (len >= 3 && memcmp(data, "ID3", 3) == 0)
        return "mp3";
    mp3_frame_info_t fi;
    if (mp3_frame_details(data, len, &fi))
        return "mp3";
    return "unknown";
}

bool hls_first_playlist_url(const char *text, size_t len, const char *base_url,
                            char *out, size_t out_sz)
{
    if (!text || len == 0 || !out || out_sz == 0)
        return false;
    char *dup = malloc(len + 1);
    if (!dup)
        return false;
    memcpy(dup, text, len);
    dup[len] = '\0';
    bool found = false;
    char *line = dup;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        util_trim_ws(line);
        if (line[0] != '\0' && line[0] != '#') {
            if (strncasecmp(line, "File", 4) == 0) {
                char *eq = strchr(line, '=');
                if (eq) {
                    char *u = eq + 1;
                    util_trim_ws(u);
                    if (util_url_resolve(base_url, u, out, out_sz)) {
                        found = true;
                        break;
                    }
                }
            } else if (util_url_resolve(base_url, line, out, out_sz)) {
                found = true;
                break;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(dup);
    return found;
}

static bool hls_attr(const char *line, const char *key, char *out, size_t out_sz)
{
    const char *s = strchr(line, ':');
    s = s ? s + 1 : line;
    size_t klen = strlen(key);
    while (*s) {
        while (*s == ' ' || *s == '\t') ++s;
        if (!*s) break;
        const char *eq = strchr(s, '=');
        if (!eq) break;
        const char *ke = eq;
        while (ke > s && (ke[-1] == ' ' || ke[-1] == '\t')) --ke;
        size_t cur_klen = (size_t)(ke - s);
        const char *rest = eq + 1;
        while (*rest == ' ' || *rest == '\t') ++rest;
        const char *vstart = rest;
        const char *vend = rest;
        if (*rest == '"') {
            vstart = rest + 1;
            const char *endq = strchr(vstart, '"');
            if (endq) {
                vend = endq;
                const char *comma = strchr(endq + 1, ',');
                s = comma ? comma + 1 : "";
            } else {
                vend = vstart + strlen(vstart);
                s = "";
            }
        } else {
            const char *comma = strchr(rest, ',');
            if (comma) {
                vend = comma;
                s = comma + 1;
            } else {
                vend = rest + strlen(rest);
                s = "";
            }
            while (vend > vstart && (vend[-1] == ' ' || vend[-1] == '\t')) --vend;
        }
        if (cur_klen == klen && strncasecmp(ke - cur_klen, key, klen) == 0) {
            size_t vlen = (size_t)(vend - vstart);
            if (vlen >= out_sz) vlen = out_sz - 1;
            memcpy(out, vstart, vlen);
            out[vlen] = '\0';
            return true;
        }
    }
    return false;
}

int hls_parse_playlist(const char *text, size_t len, const char *base_url, hls_playlist_t *out)
{
    if (!text || len == 0 || !out)
        return -1;
    memset(out, 0, sizeof(*out));
    util_copy_str(out->url, sizeof(out->url), base_url ? base_url : "");

    char *dup = malloc(len + 1);
    if (!dup)
        return -1;
    memcpy(dup, text, len);
    dup[len] = '\0';

    unsigned int seg_cap = 0, var_cap = 0;
    double pending_dur = 0.0;
    int pending_bw = -1;
    bool pending_disc = false;

    char *line = dup;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        util_trim_ws(line);
        if (line[0] == '\0') {
            line = nl ? nl + 1 : NULL;
            continue;
        }
        if (strncmp(line, "#EXT-X-MEDIA-SEQUENCE:", 22) == 0) {
            out->media_sequence = strtoll(line + 22, NULL, 10);
        } else if (strncmp(line, "#EXT-X-TARGETDURATION:", 22) == 0) {
            out->target_duration = strtod(line + 22, NULL);
        } else if (strcmp(line, "#EXT-X-ENDLIST") == 0) {
            out->end_list = true;
        } else if (strncmp(line, "#EXT-X-KEY:", 11) == 0) {
            char method[32] = {0};
            if (hls_attr(line, "METHOD", method, sizeof(method)) &&
                method[0] && strcasecmp(method, "NONE") != 0) {
                out->encrypted = true;
            }
        } else if (strcmp(line, "#EXT-X-DISCONTINUITY") == 0) {
            pending_disc = true;
        } else if (strncmp(line, "#EXTINF:", 8) == 0) {
            pending_dur = strtod(line + 8, NULL);
        } else if (strncmp(line, "#EXT-X-STREAM-INF:", 18) == 0) {
            char bw[32] = {0};
            pending_bw = hls_attr(line, "BANDWIDTH", bw, sizeof(bw)) ? atoi(bw) : 0;
        } else if (line[0] != '#') {
            char abs_url[1024];
            if (util_url_resolve(base_url, line, abs_url, sizeof(abs_url))) {
                if (pending_bw >= 0) {
                    if (out->var_count == var_cap) {
                        unsigned int ncap = var_cap ? var_cap * 2 : 4;
                        hls_variant_t *nv = realloc(out->variants, ncap * sizeof(*nv));
                        if (!nv) { free(dup); hls_playlist_free(out); return -1; }
                        out->variants = nv;
                        var_cap = ncap;
                    }
                    hls_variant_t *v = &out->variants[out->var_count++];
                    util_copy_str(v->url, sizeof(v->url), abs_url);
                    v->bandwidth = pending_bw;
                    pending_bw = -1;
                } else {
                    if (out->seg_count == seg_cap) {
                        unsigned int ncap = seg_cap ? seg_cap * 2 : 16;
                        hls_segment_t *ns = realloc(out->segments, ncap * sizeof(*ns));
                        if (!ns) { free(dup); hls_playlist_free(out); return -1; }
                        out->segments = ns;
                        seg_cap = ncap;
                    }
                    hls_segment_t *seg = &out->segments[out->seg_count];
                    seg->seq = out->media_sequence + (int64_t)out->seg_count;
                    util_copy_str(seg->url, sizeof(seg->url), abs_url);
                    seg->duration = pending_dur;
                    seg->discontinuity = pending_disc;
                    out->seg_count++;
                    pending_dur = 0.0;
                    pending_disc = false;
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }

    free(dup);
    out->master = (out->var_count > 0 && out->seg_count == 0);
    return 0;
}

void hls_playlist_free(hls_playlist_t *pl)
{
    if (!pl)
        return;
    free(pl->segments);
    free(pl->variants);
    memset(pl, 0, sizeof(*pl));
}

/* ======================== MPEG-TS audio demux ======================== */

void ts_demux_init(ts_demux_t *d)
{
    memset(d, 0, sizeof(*d));
    d->pmt_pid = -1;
    d->audio_pid = -1;
}

void ts_demux_reset(ts_demux_t *d)
{
    d->pmt_pid = -1;
    d->audio_pid = -1;
    d->audio_format[0] = '\0';
    d->pes_pending = false;
    d->es_active = false;
    d->pes_len = 0;
}

void ts_demux_free(ts_demux_t *d)
{
    if (!d)
        return;
    free(d->pes_hdr);
    memset(d, 0, sizeof(*d));
    d->pmt_pid = -1;
    d->audio_pid = -1;
}

static int parse_pat(const uint8_t *payload, size_t len)
{
    if (len < 8)
        return -1;
    size_t ptr = payload[0];
    if (1 + ptr >= len)
        return -1;
    const uint8_t *sec = payload + 1 + ptr;
    size_t slen = len - (1 + ptr);
    if (slen < 8 || sec[0] != 0x00)
        return -1;
    size_t sec_len = ((size_t)(sec[1] & 0x0F) << 8) | sec[2];
    size_t end = (3 + sec_len >= 4) ? (3 + sec_len - 4) : 0;
    if (end > slen)
        end = slen;
    for (size_t pos = 8; pos + 4 <= end; pos += 4) {
        int program = ((int)sec[pos] << 8) | sec[pos + 1];
        int pid = ((int)(sec[pos + 2] & 0x1F) << 8) | sec[pos + 3];
        if (program != 0)
            return pid;
    }
    return -1;
}

static int parse_pmt(const uint8_t *payload, size_t len, char *fmt_out, size_t fmt_sz)
{
    if (len < 12)
        return -1;
    size_t ptr = payload[0];
    if (1 + ptr >= len)
        return -1;
    const uint8_t *sec = payload + 1 + ptr;
    size_t slen = len - (1 + ptr);
    if (slen < 12 || sec[0] != 0x02)
        return -1;
    size_t sec_len = ((size_t)(sec[1] & 0x0F) << 8) | sec[2];
    size_t info_len = ((size_t)(sec[10] & 0x0F) << 8) | sec[11];
    size_t pos = 12 + info_len;
    size_t end = (3 + sec_len >= 4) ? (3 + sec_len - 4) : 0;
    if (end > slen)
        end = slen;

    int best_pid = -1, best_rank = 99;
    const char *best_fmt = "";
    while (pos + 5 <= end) {
        uint8_t stype = sec[pos];
        int pid = ((int)(sec[pos + 1] & 0x1F) << 8) | sec[pos + 2];
        size_t es_len = ((size_t)(sec[pos + 3] & 0x0F) << 8) | sec[pos + 4];
        const char *fmt = "";
        int rank = 99;
        if (stype == 0x0F) { fmt = "aac"; rank = 1; }
        else if (stype == 0x03 || stype == 0x04) { fmt = "mp3"; rank = 2; }
        else if (stype == 0x11) { fmt = "aac-latm"; rank = 3; }
        else if (stype == 0x81 || stype == 0x87) { fmt = "ac3"; rank = 4; }
        if (rank < best_rank) {
            best_pid = pid;
            best_fmt = fmt;
            best_rank = rank;
        }
        pos += 5 + es_len;
    }
    if (best_pid >= 0 && fmt_out && fmt_sz > 0)
        util_copy_str(fmt_out, fmt_sz, best_fmt);
    return best_pid;
}

static bool feed_pes(ts_demux_t *d, const uint8_t *payload, size_t len, bool pusi,
                     uint8_t **out_buf, size_t *out_len, size_t *out_cap)
{
    if (pusi) {
        d->pes_pending = true;
        d->es_active = false;
        d->pes_len = 0;
    }
    if (d->pes_pending) {
        if (d->pes_len < 128 * 1024) {
            if (!append_bytes(&d->pes_hdr, &d->pes_len, &d->pes_cap, payload, len))
                return false;
        }
        if (d->pes_len >= 9 && d->pes_hdr[0] == 0x00 && d->pes_hdr[1] == 0x00 && d->pes_hdr[2] == 0x01) {
            size_t total = 9 + (size_t)d->pes_hdr[8];
            if (d->pes_len >= total) {
                bool ok = append_bytes(out_buf, out_len, out_cap,
                                       d->pes_hdr + total, d->pes_len - total);
                d->pes_len = 0;
                d->pes_pending = false;
                d->es_active = true;
                return ok;
            }
            return true;
        }
        if (d->pes_len > 256 * 1024) {
            bool ok = append_bytes(out_buf, out_len, out_cap, d->pes_hdr, d->pes_len);
            d->pes_len = 0;
            d->pes_pending = false;
            d->es_active = true;
            return ok;
        }
        return true;
    }
    if (d->es_active)
        return append_bytes(out_buf, out_len, out_cap, payload, len);
    return true;
}

int ts_demux_feed(ts_demux_t *d, const uint8_t *data, size_t len,
                  uint8_t **out_buf, size_t *out_len, size_t *out_cap)
{
    if (!d || !data || len < 188)
        return 0;
    size_t offset = 0;
    if (data[0] != 0x47) {
        size_t lim = len < 4096 ? len : 4096;
        for (size_t i = 0; i + 188 <= len && i < lim; ++i) {
            if (data[i] == 0x47 && (i + 188 >= len || data[i + 188] == 0x47)) {
                offset = i;
                break;
            }
        }
    }
    size_t before = *out_len;
    for (size_t i = offset; i + 188 <= len; i += 188) {
        const uint8_t *pkt = data + i;
        if (pkt[0] != 0x47)
            continue;
        int pid = ((int)(pkt[1] & 0x1F) << 8) | pkt[2];
        bool pusi = (pkt[1] & 0x40) != 0;
        int afc = (pkt[3] >> 4) & 0x03;
        size_t off = 4;
        if (afc & 0x02) {
            if (off >= 188)
                continue;
            off += 1 + (size_t)pkt[4];
        }
        if ((afc & 0x01) == 0 || off >= 188)
            continue;
        const uint8_t *payload = pkt + off;
        size_t plen = 188 - off;

        if (pid == 0 && pusi) {
            int p = parse_pat(payload, plen);
            if (p > 0)
                d->pmt_pid = p;
        } else if (pid == d->pmt_pid && pusi) {
            char fmt[16] = {0};
            int apid = parse_pmt(payload, plen, fmt, sizeof(fmt));
            if (apid > 0) {
                if (d->audio_pid != apid) {
                    d->audio_pid = apid;
                    d->pes_pending = false;
                    d->es_active = false;
                    d->pes_len = 0;
                }
                util_copy_str(d->audio_format, sizeof(d->audio_format), fmt);
            }
        } else if (pid == d->audio_pid) {
            if (!feed_pes(d, payload, plen, pusi, out_buf, out_len, out_cap))
                return -1;
        }
    }
    return (int)(*out_len - before);
}

/* ======================== ADTS / MP3 frame assemblers ======================== */

void frame_asm_init(frame_asm_t *a)
{
    memset(a, 0, sizeof(*a));
}

void frame_asm_reset(frame_asm_t *a)
{
    a->len = 0;
    a->dropped_bytes = 0;
}

void frame_asm_free(frame_asm_t *a)
{
    if (!a)
        return;
    free(a->pending);
    memset(a, 0, sizeof(*a));
}

void adts_asm_push(frame_asm_t *a, const uint8_t *in, size_t in_len,
                   uint8_t **out_buf, size_t *out_len, size_t *out_cap)
{
    if (in_len > 0)
        append_bytes(&a->pending, &a->len, &a->cap, in, in_len);

    size_t off = 0;
    while (off < a->len) {
        const uint8_t *rem = a->pending + off;
        size_t rlen = a->len - off;
        if (rlen < 7)
            break;
        if (rem[0] == 0xFF && (rem[1] & 0xF6) == 0xF0) {
            size_t flen = ((size_t)(rem[3] & 0x03) << 11) |
                          ((size_t)rem[4] << 3) |
                          (size_t)(rem[5] >> 5);
            if (flen >= 7 && flen <= 8192) {
                if (rlen < flen)
                    break;
                append_bytes(out_buf, out_len, out_cap, rem, flen);
                off += flen;
                continue;
            }
        }
        size_t found = SIZE_MAX;
        for (size_t j = 1; j + 6 < rlen; ++j) {
            if (rem[j] == 0xFF && (rem[j + 1] & 0xF6) == 0xF0) {
                size_t flen = ((size_t)(rem[j + 3] & 0x03) << 11) |
                              ((size_t)rem[j + 4] << 3) |
                              (size_t)(rem[j + 5] >> 5);
                if (flen >= 7 && flen <= 8192) {
                    found = j;
                    break;
                }
            }
        }
        if (found != SIZE_MAX) {
            a->dropped_bytes += (int64_t)found;
            off += found;
            continue;
        }
        if (rlen > 8192) {
            append_bytes(out_buf, out_len, out_cap, rem, rlen);
            off = a->len;
        }
        break;
    }
    if (off > 0) {
        size_t left = a->len - off;
        if (left > 0)
            memmove(a->pending, a->pending + off, left);
        a->len = left;
    }
}

void mp3_asm_push(frame_asm_t *a, const uint8_t *in, size_t in_len,
                  uint8_t **out_buf, size_t *out_len, size_t *out_cap)
{
    if (in_len > 0)
        append_bytes(&a->pending, &a->len, &a->cap, in, in_len);

    size_t off = 0;
    while (off < a->len) {
        const uint8_t *rem = a->pending + off;
        size_t rlen = a->len - off;
        if (rlen >= 3 && memcmp(rem, "ID3", 3) == 0) {
            if (rlen < 10)
                break;
            size_t tag_sz = ((size_t)(rem[6] & 0x7F) << 21) |
                            ((size_t)(rem[7] & 0x7F) << 14) |
                            ((size_t)(rem[8] & 0x7F) << 7) |
                            (size_t)(rem[9] & 0x7F);
            size_t total = 10 + tag_sz + ((rem[5] & 0x10) ? 10 : 0);
            if (total > 2 * 1024 * 1024) {
                off += 3;
                continue;
            }
            if (rlen < total)
                break;
            off += total;
            continue;
        }
        if (rlen < 4)
            break;
        mp3_frame_info_t fi;
        if (mp3_frame_details(rem, rlen, &fi)) {
            if (rlen < (size_t)fi.frame_len)
                break;
            append_bytes(out_buf, out_len, out_cap, rem, (size_t)fi.frame_len);
            off += (size_t)fi.frame_len;
            continue;
        }
        size_t found = SIZE_MAX;
        for (size_t j = 1; j + 4 <= rlen; ++j) {
            if (mp3_frame_details(rem + j, rlen - j, &fi)) {
                found = j;
                break;
            }
        }
        if (found != SIZE_MAX) {
            a->dropped_bytes += (int64_t)found;
            off += found;
            continue;
        }
        if (rlen > 4096) {
            off = a->len - 3;
        }
        break;
    }
    if (off > 0) {
        size_t left = a->len - off;
        if (left > 0)
            memmove(a->pending, a->pending + off, left);
        a->len = left;
    }
}
