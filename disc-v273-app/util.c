#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ======================== strbuf_t ======================== */

void sb_init(strbuf_t *sb)
{
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

bool sb_reserve(strbuf_t *sb, size_t extra)
{
    if (!sb)
        return false;
    if (extra > SIZE_MAX - sb->len - 1)
        return false;
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap)
        return true;
    size_t ncap = sb->cap ? sb->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *p = realloc(sb->data, ncap);
    if (!p)
        return false;
    sb->data = p;
    sb->cap = ncap;
    if (sb->len == 0)
        sb->data[0] = '\0';
    return true;
}

bool sb_append_len(strbuf_t *sb, const char *s, size_t len)
{
    if (!sb || (!s && len > 0))
        return false;
    if (len == 0)
        return sb_reserve(sb, 0);
    if (!sb_reserve(sb, len))
        return false;
    memcpy(sb->data + sb->len, s, len);
    sb->len += len;
    sb->data[sb->len] = '\0';
    return true;
}

bool sb_append(strbuf_t *sb, const char *s)
{
    if (!s)
        return true;
    return sb_append_len(sb, s, strlen(s));
}

bool sb_append_char(strbuf_t *sb, char c)
{
    return sb_append_len(sb, &c, 1);
}

bool sb_appendf(strbuf_t *sb, const char *fmt, ...)
{
    if (!sb || !fmt)
        return false;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return false;
    }
    if (!sb_reserve(sb, (size_t)need)) {
        va_end(ap2);
        return false;
    }
    vsnprintf(sb->data + sb->len, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)need;
    return true;
}

void sb_reset(strbuf_t *sb)
{
    if (!sb)
        return;
    sb->len = 0;
    if (sb->data)
        sb->data[0] = '\0';
}

void sb_free(strbuf_t *sb)
{
    if (!sb)
        return;
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

/* ======================== Time & hash ======================== */

uint64_t util_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

uint64_t util_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

uint64_t util_fnv1a_64(const void *data, size_t len)
{
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void util_fnv1a_64_hex(const void *data, size_t len, char out_hex[17])
{
    uint64_t h = util_fnv1a_64(data, len);
    snprintf(out_hex, 17, "%016llx", (unsigned long long)h);
}

/* ======================== Broken-TLS host cache ======================== */

#define TLS_BROKEN_CAP 32
static pthread_mutex_t g_tls_broken_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_tls_broken_hosts[TLS_BROKEN_CAP][192];
static unsigned int g_tls_broken_next;

bool tls_host_is_broken(const char *host)
{
    if (!host || !host[0])
        return false;
    bool found = false;
    pthread_mutex_lock(&g_tls_broken_lock);
    for (unsigned int i = 0; i < TLS_BROKEN_CAP; ++i) {
        if (g_tls_broken_hosts[i][0] && strcasecmp(g_tls_broken_hosts[i], host) == 0) {
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_tls_broken_lock);
    return found;
}

void tls_host_mark_broken(const char *host)
{
    if (!host || !host[0])
        return;
    pthread_mutex_lock(&g_tls_broken_lock);
    for (unsigned int i = 0; i < TLS_BROKEN_CAP; ++i) {
        if (g_tls_broken_hosts[i][0] && strcasecmp(g_tls_broken_hosts[i], host) == 0) {
            pthread_mutex_unlock(&g_tls_broken_lock);
            return;
        }
    }
    snprintf(g_tls_broken_hosts[g_tls_broken_next % TLS_BROKEN_CAP],
             sizeof(g_tls_broken_hosts[0]), "%s", host);
    g_tls_broken_next = (g_tls_broken_next + 1) % TLS_BROKEN_CAP;
    pthread_mutex_unlock(&g_tls_broken_lock);
}

void tls_host_cache_clear(void)
{
    pthread_mutex_lock(&g_tls_broken_lock);
    memset(g_tls_broken_hosts, 0, sizeof(g_tls_broken_hosts));
    g_tls_broken_next = 0;
    pthread_mutex_unlock(&g_tls_broken_lock);
}

/* ======================== IPv4 DNS cache ======================== */

#define DNS_CACHE_CAP 16
#define DNS_CACHE_TTL_MS (300ULL * 1000ULL)

typedef struct {
    char host[192];
    struct in_addr addr;
    uint64_t stored_ms;
} dns_entry_t;

static pthread_mutex_t g_dns_lock = PTHREAD_MUTEX_INITIALIZER;
static dns_entry_t g_dns_cache[DNS_CACHE_CAP];
static unsigned int g_dns_next;

bool dns_cache_lookup(const char *host, struct in_addr *out)
{
    if (!host || !host[0] || !out)
        return false;
    uint64_t now = util_mono_ms();
    bool ok = false;
    pthread_mutex_lock(&g_dns_lock);
    for (unsigned int i = 0; i < DNS_CACHE_CAP; ++i) {
        if (g_dns_cache[i].host[0] && strcasecmp(g_dns_cache[i].host, host) == 0) {
            if (now >= g_dns_cache[i].stored_ms && (now - g_dns_cache[i].stored_ms) < DNS_CACHE_TTL_MS) {
                *out = g_dns_cache[i].addr;
                ok = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_dns_lock);
    return ok;
}

void dns_cache_store(const char *host, struct in_addr addr)
{
    if (!host || !host[0])
        return;
    uint64_t now = util_mono_ms();
    pthread_mutex_lock(&g_dns_lock);
    for (unsigned int i = 0; i < DNS_CACHE_CAP; ++i) {
        if (g_dns_cache[i].host[0] && strcasecmp(g_dns_cache[i].host, host) == 0) {
            g_dns_cache[i].addr = addr;
            g_dns_cache[i].stored_ms = now;
            pthread_mutex_unlock(&g_dns_lock);
            return;
        }
    }
    unsigned int idx = g_dns_next % DNS_CACHE_CAP;
    snprintf(g_dns_cache[idx].host, sizeof(g_dns_cache[idx].host), "%s", host);
    g_dns_cache[idx].addr = addr;
    g_dns_cache[idx].stored_ms = now;
    g_dns_next = (g_dns_next + 1) % DNS_CACHE_CAP;
    pthread_mutex_unlock(&g_dns_lock);
}

int net_resolve_ipv4(const char *host, struct in_addr *out)
{
    if (!host || !host[0] || !out)
        return -1;
    if (inet_pton(AF_INET, host, out) == 1)
        return 0;
    if (dns_cache_lookup(host, out))
        return 0;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
        return -1;
    struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
    *out = sin->sin_addr;
    freeaddrinfo(res);
    dns_cache_store(host, *out);
    return 0;
}

/* ======================== Strings / filenames / duration ======================== */

void util_trim_ws(char *s)
{
    if (!s)
        return;
    size_t len = strlen(s);
    while (len > 0 && ((unsigned char)s[len - 1] <= ' ' || s[len - 1] == '\r' || s[len - 1] == '\n'))
        s[--len] = '\0';
    char *start = s;
    while (*start && (unsigned char)*start <= ' ')
        ++start;
    if (start != s)
        memmove(s, start, strlen(start) + 1);
}

char *util_skip_ws(char *s)
{
    while (s && (*s == ' ' || *s == '\t'))
        ++s;
    return s;
}

void util_copy_str(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_sz, "%s", src);
}

bool util_str_contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0])
        return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        if (strncasecmp(p, needle, nlen) == 0)
            return true;
    }
    return false;
}

void util_sanitize_filename(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    if (!in || !in[0]) {
        snprintf(out, out_sz, "未命名");
        return;
    }
    size_t max_bytes = out_sz - 1;
    if (max_bytes > 150)
        max_bytes = 150;
    size_t wi = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && wi < max_bytes) {
        unsigned char c = *p;
        if (c < 0x80) {
            if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == ':' ||
                c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
                c == '|' || c == '#' || c == '%') {
                out[wi++] = '_';
            } else {
                out[wi++] = (char)c;
            }
            ++p;
        } else {
            /* Keep complete UTF-8 sequence */
            size_t seq = 1;
            if ((c & 0xE0) == 0xC0) seq = 2;
            else if ((c & 0xF0) == 0xE0) seq = 3;
            else if ((c & 0xF8) == 0xF0) seq = 4;
            bool valid = true;
            for (size_t k = 1; k < seq; ++k) {
                if ((p[k] & 0xC0) != 0x80) {
                    valid = false;
                    break;
                }
            }
            if (!valid) {
                ++p;
                continue;
            }
            if (wi + seq > max_bytes)
                break;
            memcpy(out + wi, p, seq);
            wi += seq;
            p += seq;
        }
    }
    out[wi] = '\0';

    /* Trim leading/trailing spaces and dots */
    size_t start = 0;
    while (start < wi && (out[start] == ' ' || out[start] == '.'))
        ++start;
    if (start > 0) {
        memmove(out, out + start, wi - start + 1);
        wi -= start;
    }
    while (wi > 0 && (out[wi - 1] == ' ' || out[wi - 1] == '.'))
        out[--wi] = '\0';
    if (wi == 0)
        snprintf(out, out_sz, "未命名");
}

int util_parse_duration_sec(const char *s)
{
    if (!s)
        return 0;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        ++s;
    if (!*s)
        return 0;
    if (strchr(s, ':')) {
        int a = 0, b = 0, c = 0;
        int parts = sscanf(s, "%d:%d:%d", &a, &b, &c);
        if (parts == 3 && a >= 0 && b >= 0 && c >= 0)
            return a * 3600 + b * 60 + c;
        parts = sscanf(s, "%d:%d", &a, &b);
        if (parts == 2 && a >= 0 && b >= 0)
            return a * 60 + b;
        return 0;
    }
    char *endp = NULL;
    double v = strtod(s, &endp);
    if (endp == s || v <= 0.0)
        return 0;
    if (v > 864000.0)
        return 864000;
    return (int)v;
}

void util_format_duration_sec(int sec, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    if (sec < 0)
        sec = 0;
    int h = sec / 3600;
    int m = (sec % 3600) / 60;
    int s = sec % 60;
    if (h > 0)
        snprintf(out, out_sz, "%d:%02d:%02d", h, m, s);
    else
        snprintf(out, out_sz, "%02d:%02d", m, s);
}

void util_html_strip_unescape(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!in || !in[0])
        return;
    size_t wi = 0;
    bool in_tag = false;
    bool last_space = true;
    for (const char *p = in; *p && wi + 1 < out_sz; ) {
        if (*p == '<') {
            in_tag = true;
            ++p;
            continue;
        }
        if (in_tag) {
            if (*p == '>') {
                in_tag = false;
                if (!last_space && wi + 1 < out_sz) {
                    out[wi++] = ' ';
                    last_space = true;
                }
            }
            ++p;
            continue;
        }
        if (*p == '&') {
            if (strncmp(p, "&amp;", 5) == 0) { out[wi++] = '&'; p += 5; last_space = false; continue; }
            if (strncmp(p, "&lt;", 4) == 0) { out[wi++] = '<'; p += 4; last_space = false; continue; }
            if (strncmp(p, "&gt;", 4) == 0) { out[wi++] = '>'; p += 4; last_space = false; continue; }
            if (strncmp(p, "&quot;", 6) == 0) { out[wi++] = '"'; p += 6; last_space = false; continue; }
            if (strncmp(p, "&#39;", 5) == 0 || strncmp(p, "&apos;", 6) == 0) {
                out[wi++] = '\'';
                p += (p[1] == '#') ? 5 : 6;
                last_space = false;
                continue;
            }
            if (strncmp(p, "&nbsp;", 6) == 0) {
                if (!last_space) { out[wi++] = ' '; last_space = true; }
                p += 6;
                continue;
            }
        }
        unsigned char c = (unsigned char)*p++;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!last_space) {
                out[wi++] = ' ';
                last_space = true;
            }
        } else {
            out[wi++] = (char)c;
            last_space = false;
        }
    }
    while (wi > 0 && out[wi - 1] == ' ')
        --wi;
    out[wi] = '\0';
}

/* ======================== URL helpers ======================== */

bool util_url_is_http(const char *url)
{
    if (!url)
        return false;
    return strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0;
}

bool util_url_extract_host(const char *url, char *host, size_t host_sz, int *port_out, bool *is_https_out)
{
    if (!url || !host || host_sz == 0)
        return false;
    bool is_https = false;
    const char *p = NULL;
    if (strncasecmp(url, "https://", 8) == 0) {
        is_https = true;
        p = url + 8;
    } else if (strncasecmp(url, "http://", 7) == 0) {
        p = url + 7;
    } else {
        return false;
    }
    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#')
        ++end;
    if (end <= p)
        return false;
    const char *colon = NULL;
    const char *hstart = p;
    const char *hend = end;
    if (*p == '[') {
        const char *rb = memchr(p, ']', (size_t)(end - p));
        if (!rb)
            return false;
        hstart = p + 1;
        hend = rb;
        if (rb + 1 < end && rb[1] == ':')
            colon = rb + 1;
    } else {
        colon = memchr(p, ':', (size_t)(end - p));
        if (colon)
            hend = colon;
    }
    size_t hlen = (size_t)(hend - hstart);
    if (hlen == 0 || hlen >= host_sz)
        return false;
    memcpy(host, hstart, hlen);
    host[hlen] = '\0';
    int port = is_https ? 443 : 80;
    if (colon) {
        char pbuf[16];
        size_t plen = (size_t)(end - (colon + 1));
        if (plen == 0 || plen >= sizeof(pbuf))
            return false;
        memcpy(pbuf, colon + 1, plen);
        pbuf[plen] = '\0';
        char *ep = NULL;
        long pv = strtol(pbuf, &ep, 10);
        if (!ep || *ep != '\0' || pv <= 0 || pv > 65535)
            return false;
        port = (int)pv;
    }
    if (port_out)
        *port_out = port;
    if (is_https_out)
        *is_https_out = is_https;
    return true;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void util_url_decode(const char *in, size_t in_len, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    size_t wi = 0;
    for (size_t i = 0; i < in_len && wi + 1 < out_sz; ++i) {
        if (in[i] == '%' && i + 2 < in_len) {
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out[wi++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out[wi++] = in[i];
    }
    out[wi] = '\0';
}

bool util_url_encode(const char *in, char *out, size_t out_sz)
{
    static const char k_hex[] = "0123456789ABCDEF";
    if (!in || !out || out_sz == 0)
        return false;
    size_t wi = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; ++p) {
        unsigned char c = *p;
        bool unreserved = (c >= 'A' && c <= 'Z') ||
                          (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') ||
                          c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            if (wi + 1 >= out_sz) {
                out[wi] = '\0';
                return false;
            }
            out[wi++] = (char)c;
        } else {
            if (wi + 3 >= out_sz) {
                out[wi] = '\0';
                return false;
            }
            out[wi++] = '%';
            out[wi++] = k_hex[(c >> 4) & 0x0F];
            out[wi++] = k_hex[c & 0x0F];
        }
    }
    out[wi] = '\0';
    return true;
}

bool util_url_unwrap_redirect(const char *raw_url, char *out, size_t out_sz)
{
    if (!raw_url || !out || out_sz == 0)
        return false;
    char host[192];
    if (!util_url_extract_host(raw_url, host, sizeof(host), NULL, NULL))
        return false;
    if (strcasecmp(host, "jt.ximalaya.com") != 0)
        return false;
    const char *q = strchr(raw_url, '?');
    if (!q)
        return false;
    const char *p = q + 1;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t plen = amp ? (size_t)(amp - p) : strlen(p);
        if (plen > 3 && strncmp(p, "jt=", 3) == 0) {
            char decoded[2048];
            util_url_decode(p + 3, plen - 3, decoded, sizeof(decoded));
            util_trim_ws(decoded);
            if (util_url_is_http(decoded) && strlen(decoded) < out_sz) {
                snprintf(out, out_sz, "%s", decoded);
                return true;
            }
        }
        if (!amp)
            break;
        p = amp + 1;
    }
    return false;
}

bool util_url_resolve(const char *base_url, const char *ref, char *out, size_t out_sz)
{
    if (!ref || !ref[0] || !out || out_sz == 0)
        return false;
    while (*ref == ' ' || *ref == '\t')
        ++ref;
    if (util_url_is_http(ref)) {
        if (strlen(ref) >= out_sz)
            return false;
        snprintf(out, out_sz, "%s", ref);
        return true;
    }
    if (!base_url || !base_url[0])
        return false;
    char host[192];
    int port = 80;
    bool is_https = false;
    if (!util_url_extract_host(base_url, host, sizeof(host), &port, &is_https))
        return false;
    const char *scheme = is_https ? "https" : "http";
    if (strncmp(ref, "//", 2) == 0)
        return snprintf(out, out_sz, "%s:%s", scheme, ref) < (int)out_sz;
    char origin[256];
    if ((is_https && port == 443) || (!is_https && port == 80))
        snprintf(origin, sizeof(origin), "%s://%s", scheme, host);
    else
        snprintf(origin, sizeof(origin), "%s://%s:%d", scheme, host, port);
    if (ref[0] == '/')
        return snprintf(out, out_sz, "%s%s", origin, ref) < (int)out_sz;

    /* Relative path */
    const char *path_start = base_url + (is_https ? 8 : 7);
    const char *slash = strchr(path_start, '/');
    if (!slash)
        return snprintf(out, out_sz, "%s/%s", origin, ref) < (int)out_sz;
    const char *q = strchr(slash, '?');
    size_t path_len = q ? (size_t)(q - slash) : strlen(slash);
    const char *last_slash = NULL;
    for (size_t i = 0; i < path_len; ++i) {
        if (slash[i] == '/')
            last_slash = slash + i;
    }
    size_t dir_len = last_slash ? (size_t)(last_slash - slash + 1) : 1;
    char dir[1024];
    if (dir_len >= sizeof(dir))
        dir_len = sizeof(dir) - 1;
    memcpy(dir, slash, dir_len);
    dir[dir_len] = '\0';
    return snprintf(out, out_sz, "%s%s%s", origin, dir, ref) < (int)out_sz;
}

void util_url_ext(const char *url, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!url || !url[0])
        return;
    const char *start = url;
    if (strncasecmp(url, "https://", 8) == 0) start = url + 8;
    else if (strncasecmp(url, "http://", 7) == 0) start = url + 7;
    const char *path = strchr(start, '/');
    if (!path)
        return;
    const char *end = path;
    while (*end && *end != '?' && *end != '#')
        ++end;
    const char *last_slash = path;
    const char *last_dot = NULL;
    for (const char *p = path; p < end; ++p) {
        if (*p == '/') {
            last_slash = p;
            last_dot = NULL;
        } else if (*p == '.') {
            last_dot = p;
        }
    }
    if (!last_dot || last_dot <= last_slash || last_dot + 1 >= end)
        return;
    size_t elen = (size_t)(end - (last_dot + 1));
    if (elen == 0 || elen > 8 || elen >= out_sz)
        return;
    for (size_t i = 0; i < elen; ++i)
        out[i] = (char)tolower((unsigned char)last_dot[1 + i]);
    out[elen] = '\0';
}

bool util_url_looks_like_hls(const char *url)
{
    if (!url)
        return false;
    char ext[16];
    util_url_ext(url, ext, sizeof(ext));
    if (strcmp(ext, "m3u8") == 0 || strcmp(ext, "m3u") == 0)
        return true;
    return util_str_contains_ci(url, ".m3u8");
}

static bool is_volatile_query_key(const char *k, size_t klen)
{
    static const char *const keys[] = {
        "jt", "token", "sign", "signature", "expires", "expire",
        "timestamp", "ts", "auth", "key", "policy", "from", "spm", NULL
    };
    if (klen >= 4 && strncasecmp(k, "utm_", 4) == 0)
        return true;
    for (int i = 0; keys[i]; ++i) {
        if (strlen(keys[i]) == klen && strncasecmp(k, keys[i], klen) == 0)
            return true;
    }
    return false;
}

void util_canonical_media_key(const char *raw_url, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!raw_url || !raw_url[0])
        return;
    if (!util_url_is_http(raw_url)) {
        snprintf(out, out_sz, "%s", raw_url);
        util_trim_ws(out);
        return;
    }
    strbuf_t sb;
    sb_init(&sb);
    const char *hash = strchr(raw_url, '#');
    size_t ulen = hash ? (size_t)(hash - raw_url) : strlen(raw_url);
    const char *q = memchr(raw_url, '?', ulen);
    size_t base_len = q ? (size_t)(q - raw_url) : ulen;

    /* Lowercase scheme + host only, preserve path case */
    const char *sep = strstr(raw_url, "://");
    if (sep && (size_t)(sep - raw_url) < base_len) {
        const char *after_scheme = sep + 3;
        const char *path_start = memchr(after_scheme, '/', base_len - (size_t)(after_scheme - raw_url));
        size_t lower_len = path_start ? (size_t)(path_start - raw_url) : base_len;
        for (size_t i = 0; i < lower_len; ++i)
            sb_append_char(&sb, (char)tolower((unsigned char)raw_url[i]));
        if (base_len > lower_len)
            sb_append_len(&sb, raw_url + lower_len, base_len - lower_len);
    } else {
        sb_append_len(&sb, raw_url, base_len);
    }

    if (q) {
        bool first = true;
        const char *p = q + 1;
        const char *qend = raw_url + ulen;
        while (p < qend) {
            const char *amp = memchr(p, '&', (size_t)(qend - p));
            size_t plen = amp ? (size_t)(amp - p) : (size_t)(qend - p);
            if (plen > 0) {
                const char *eq = memchr(p, '=', plen);
                size_t klen = eq ? (size_t)(eq - p) : plen;
                if (!is_volatile_query_key(p, klen)) {
                    sb_append_char(&sb, first ? '?' : '&');
                    sb_append_len(&sb, p, plen);
                    first = false;
                }
            }
            if (!amp)
                break;
            p = amp + 1;
        }
    }
    snprintf(out, out_sz, "%s", sb.data ? sb.data : "");
    sb_free(&sb);
}

void util_episode_bp_key(const char *title, const char *subtitle, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!title || !title[0])
        return;
    char tbuf[256], sbuf[160];
    snprintf(tbuf, sizeof(tbuf), "%s", title);
    snprintf(sbuf, sizeof(sbuf), "%s", subtitle ? subtitle : "");
    util_trim_ws(tbuf);
    util_trim_ws(sbuf);
    if (!tbuf[0])
        return;
    for (char *p = tbuf; *p; ++p)
        *p = (char)tolower((unsigned char)*p);
    for (char *p = sbuf; *p; ++p)
        *p = (char)tolower((unsigned char)*p);
    snprintf(out, out_sz, "ep|%s|%s", tbuf, sbuf);
}

/* ======================== File helpers ======================== */

bool util_mkdir_p(const char *path)
{
    if (!path || !path[0])
        return false;
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp))
        return false;
    size_t len = (size_t)n;
    while (len > 1 && tmp[len - 1] == '/')
        tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return false;
            *p = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

char *util_read_file_alloc(const char *path, size_t *out_len, size_t max_bytes)
{
    if (out_len)
        *out_len = 0;
    if (!path || !path[0])
        return NULL;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 0 || (size_t)st.st_size > max_bytes) {
        close(fd);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t got = 0;
    while (got < sz) {
        ssize_t n = read(fd, buf + got, sz - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    if (out_len)
        *out_len = got;
    return buf;
}

bool util_write_file_atomic(const char *path, const void *data, size_t len)
{
    if (!path || !path[0] || (!data && len > 0))
        return false;
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return false;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return false;
    const unsigned char *p = (const unsigned char *)data;
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, p + written, len - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        written += (size_t)n;
    }
    if (close(fd) != 0) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

bool util_tf_mounted(void)
{
    struct stat st;
    if (stat("/tmp/sdcard", &st) != 0 || !S_ISDIR(st.st_mode))
        return false;
    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp)
        return true;
    char line[512];
    bool mounted = false;
    while (fgets(line, sizeof(line), fp)) {
        if (strstr(line, " /tmp/sdcard ") || strstr(line, " /mnt/sdcard ")) {
            mounted = true;
            break;
        }
    }
    fclose(fp);
    return mounted;
}

/* ======================== Minimal JSON parser ======================== */

typedef struct {
    const char *p;
    const char *end;
    int depth;
} mj_ctx_t;

static void mj_skip_ws(mj_ctx_t *c)
{
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            ++c->p;
        else
            break;
    }
}

static bool mj_parse_hex4(const char *p, const char *end, uint32_t *out)
{
    if (end - p < 4)
        return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        int d = hex_val(p[i]);
        if (d < 0)
            return false;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return true;
}

static void mj_append_utf8(strbuf_t *sb, uint32_t cp)
{
    if (cp <= 0x7F) {
        sb_append_char(sb, (char)cp);
    } else if (cp <= 0x7FF) {
        char b[2] = {(char)(0xC0 | (cp >> 6)), (char)(0x80 | (cp & 0x3F))};
        sb_append_len(sb, b, 2);
    } else if (cp <= 0xFFFF) {
        char b[3] = {
            (char)(0xE0 | (cp >> 12)),
            (char)(0x80 | ((cp >> 6) & 0x3F)),
            (char)(0x80 | (cp & 0x3F))
        };
        sb_append_len(sb, b, 3);
    } else if (cp <= 0x10FFFF) {
        char b[4] = {
            (char)(0xF0 | (cp >> 18)),
            (char)(0x80 | ((cp >> 12) & 0x3F)),
            (char)(0x80 | ((cp >> 6) & 0x3F)),
            (char)(0x80 | (cp & 0x3F))
        };
        sb_append_len(sb, b, 4);
    }
}

static char *mj_parse_string(mj_ctx_t *c)
{
    if (c->p >= c->end || *c->p != '"')
        return NULL;
    ++c->p;
    strbuf_t sb;
    sb_init(&sb);
    sb_reserve(&sb, 32);
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (!sb.data) {
                sb_free(&sb);
                return strdup("");
            }
            return sb.data;
        }
        if (ch == '\\') {
            if (c->p >= c->end)
                break;
            char esc = *c->p++;
            switch (esc) {
            case '"': case '\\': case '/': sb_append_char(&sb, esc); break;
            case 'b': sb_append_char(&sb, '\b'); break;
            case 'f': sb_append_char(&sb, '\f'); break;
            case 'n': sb_append_char(&sb, '\n'); break;
            case 'r': sb_append_char(&sb, '\r'); break;
            case 't': sb_append_char(&sb, '\t'); break;
            case 'u': {
                uint32_t cp = 0;
                if (!mj_parse_hex4(c->p, c->end, &cp)) {
                    sb_free(&sb);
                    return NULL;
                }
                c->p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && (c->end - c->p) >= 6 &&
                    c->p[0] == '\\' && c->p[1] == 'u') {
                    uint32_t lo = 0;
                    if (mj_parse_hex4(c->p + 2, c->end, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                        c->p += 6;
                        cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                    }
                }
                mj_append_utf8(&sb, cp);
                break;
            }
            default:
                sb_append_char(&sb, esc);
                break;
            }
        } else {
            sb_append_char(&sb, ch);
        }
    }
    sb_free(&sb);
    return NULL;
}

static void mj_free_val_contents(mjson_val_t *v)
{
    if (!v)
        return;
    if (v->type == MJSON_STRING) {
        free(v->str_val);
    } else if (v->type == MJSON_ARRAY) {
        for (size_t i = 0; i < v->count; ++i)
            mj_free_val_contents(&v->items[i]);
        free(v->items);
    } else if (v->type == MJSON_OBJECT) {
        for (size_t i = 0; i < v->count; ++i) {
            free(v->keys[i]);
            mj_free_val_contents(&v->items[i]);
        }
        free(v->keys);
        free(v->items);
    }
    memset(v, 0, sizeof(*v));
}

static bool mj_parse_val(mj_ctx_t *c, mjson_val_t *out)
{
    memset(out, 0, sizeof(*out));
    if (c->depth > 64)
        return false;
    mj_skip_ws(c);
    if (c->p >= c->end)
        return false;

    char ch = *c->p;
    if (ch == 'n' && (c->end - c->p) >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        out->type = MJSON_NULL;
        return true;
    }
    if (ch == 't' && (c->end - c->p) >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        out->type = MJSON_BOOL;
        out->bool_val = true;
        return true;
    }
    if (ch == 'f' && (c->end - c->p) >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        out->type = MJSON_BOOL;
        out->bool_val = false;
        return true;
    }
    if (ch == '"') {
        char *s = mj_parse_string(c);
        if (!s)
            return false;
        out->type = MJSON_STRING;
        out->str_val = s;
        return true;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        char nbuf[64];
        size_t ni = 0;
        while (c->p < c->end && ni + 1 < sizeof(nbuf)) {
            char d = *c->p;
            if ((d >= '0' && d <= '9') || d == '-' || d == '+' || d == '.' || d == 'e' || d == 'E') {
                nbuf[ni++] = d;
                ++c->p;
            } else {
                break;
            }
        }
        nbuf[ni] = '\0';
        char *ep = NULL;
        out->num_val = strtod(nbuf, &ep);
        if (ep == nbuf)
            return false;
        out->type = MJSON_NUMBER;
        return true;
    }
    if (ch == '[') {
        ++c->p;
        c->depth++;
        out->type = MJSON_ARRAY;
        size_t cap = 0;
        mj_skip_ws(c);
        if (c->p < c->end && *c->p == ']') {
            ++c->p;
            c->depth--;
            return true;
        }
        for (;;) {
            if (out->count == cap) {
                size_t ncap = cap ? cap * 2 : 8;
                mjson_val_t *ni = realloc(out->items, ncap * sizeof(mjson_val_t));
                if (!ni)
                    goto fail;
                out->items = ni;
                cap = ncap;
            }
            if (!mj_parse_val(c, &out->items[out->count]))
                goto fail;
            out->count++;
            mj_skip_ws(c);
            if (c->p >= c->end)
                goto fail;
            if (*c->p == ',') {
                ++c->p;
                continue;
            }
            if (*c->p == ']') {
                ++c->p;
                c->depth--;
                return true;
            }
            goto fail;
        }
    }
    if (ch == '{') {
        ++c->p;
        c->depth++;
        out->type = MJSON_OBJECT;
        size_t cap = 0;
        mj_skip_ws(c);
        if (c->p < c->end && *c->p == '}') {
            ++c->p;
            c->depth--;
            return true;
        }
        for (;;) {
            mj_skip_ws(c);
            char *k = mj_parse_string(c);
            if (!k)
                goto fail;
            mj_skip_ws(c);
            if (c->p >= c->end || *c->p != ':') {
                free(k);
                goto fail;
            }
            ++c->p;
            if (out->count == cap) {
                size_t ncap = cap ? cap * 2 : 8;
                char **nk = realloc(out->keys, ncap * sizeof(char *));
                mjson_val_t *ni = nk ? realloc(out->items, ncap * sizeof(mjson_val_t)) : NULL;
                if (!nk || !ni) {
                    if (nk) out->keys = nk;
                    free(k);
                    goto fail;
                }
                out->keys = nk;
                out->items = ni;
                cap = ncap;
            }
            mjson_val_t v;
            if (!mj_parse_val(c, &v)) {
                free(k);
                goto fail;
            }
            out->keys[out->count] = k;
            out->items[out->count] = v;
            out->count++;
            mj_skip_ws(c);
            if (c->p >= c->end)
                goto fail;
            if (*c->p == ',') {
                ++c->p;
                continue;
            }
            if (*c->p == '}') {
                ++c->p;
                c->depth--;
                return true;
            }
            goto fail;
        }
    }
    return false;

fail:
    c->depth--;
    mj_free_val_contents(out);
    return false;
}

mjson_val_t *mjson_parse(const char *json, size_t len)
{
    if (!json || len == 0)
        return NULL;
    mjson_val_t *root = calloc(1, sizeof(*root));
    if (!root)
        return NULL;
    mj_ctx_t ctx = {.p = json, .end = json + len, .depth = 0};
    if (!mj_parse_val(&ctx, root)) {
        free(root);
        return NULL;
    }
    return root;
}

void mjson_free(mjson_val_t *root)
{
    if (!root)
        return;
    mj_free_val_contents(root);
    free(root);
}

const mjson_val_t *mjson_get(const mjson_val_t *obj, const char *key)
{
    if (!obj || obj->type != MJSON_OBJECT || !key)
        return NULL;
    for (size_t i = 0; i < obj->count; ++i) {
        if (obj->keys[i] && strcmp(obj->keys[i], key) == 0)
            return &obj->items[i];
    }
    return NULL;
}

const char *mjson_str(const mjson_val_t *v)
{
    return (v && v->type == MJSON_STRING && v->str_val) ? v->str_val : NULL;
}

double mjson_num(const mjson_val_t *v, double defval)
{
    return (v && v->type == MJSON_NUMBER) ? v->num_val : defval;
}

size_t mjson_arr_len(const mjson_val_t *arr)
{
    return (arr && arr->type == MJSON_ARRAY) ? arr->count : 0;
}

const mjson_val_t *mjson_arr_get(const mjson_val_t *arr, size_t idx)
{
    if (!arr || arr->type != MJSON_ARRAY || idx >= arr->count)
        return NULL;
    return &arr->items[idx];
}
