#include "stream_io.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define STREAM_BUF_CAP       (64U * 1024U)
#define STREAM_HDR_CAP       (16U * 1024U)
#define STREAM_URL_CAP       2048U
#define STREAM_POLL_SLICE_MS 50
#define STREAM_CONNECT_MS    5000ULL
#define STREAM_STALL_VOD_MS  10000ULL
#define STREAM_STALL_LIVE_MS 12000ULL
#define STREAM_MAX_REDIRECTS 3
#define STREAM_HTTP_DRAIN_MAX (32U * 1024U)

struct stream_io {
    bool is_http;
    bool is_live;
    bool seekable;
    bool accept_ranges;
    bool is_chunked;
    bool got_eof;
    bool first_byte_seen;

    int fd;
    char url[STREAM_URL_CAP];
    char host[256];
    char path[1536];
    int port;
    char content_type[128];

    int64_t total_size;     /* -1 if unknown */
    uint64_t cur_pos;       /* logical byte position returned to caller */
    uint64_t buf_base_pos;  /* logical byte position corresponding to buf[0] */
    uint64_t raw_body_read; /* decoded body bytes read from fd/chunker into buf */

    /* Chunked decoding state */
    bool chunk_need_crlf;
    bool chunk_done;
    uint64_t chunk_rem;
    uint8_t raw_buf[8192];
    size_t raw_pos;
    size_t raw_len;

    /* Logical read-ahead buffer */
    uint8_t buf[STREAM_BUF_CAP];
    size_t buf_pos;
    size_t buf_len;

    uint64_t open_t0_ms;
    stream_abort_fn abort_cb;
    void *abort_ctx;
    stream_io_stats_t stats;
};

static uint64_t sio_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static uint64_t sio_mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static inline bool sio_aborted(const stream_io_t *io)
{
    return io && io->abort_cb && io->abort_cb(io->abort_ctx);
}

static void sio_close_fd(stream_io_t *io)
{
    if (io->fd >= 0) {
        close(io->fd);
        io->fd = -1;
    }
}

static int parse_http_url(const char *url, char *host, size_t host_sz,
                          int *port_out, char *path, size_t path_sz)
{
    if (!url || strncasecmp(url, "http://", 7) != 0)
        return STREAM_UNSUPPORTED;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *q = strchr(p, '?');
    const char *host_end = NULL;
    if (slash && q)
        host_end = (slash < q) ? slash : q;
    else if (slash)
        host_end = slash;
    else if (q)
        host_end = q;
    else
        host_end = p + strlen(p);

    if (host_end <= p)
        return STREAM_ERR_HTTP;

    const char *colon = NULL;
    if (*p == '[') {
        const char *rb = memchr(p, ']', (size_t)(host_end - p));
        if (!rb)
            return STREAM_ERR_HTTP;
        size_t hlen = (size_t)(rb - p - 1);
        if (hlen == 0 || hlen >= host_sz)
            return STREAM_ERR_HTTP;
        memcpy(host, p + 1, hlen);
        host[hlen] = '\0';
        if (rb + 1 < host_end && rb[1] == ':')
            colon = rb + 1;
    } else {
        colon = memchr(p, ':', (size_t)(host_end - p));
        size_t hlen = (size_t)((colon ? colon : host_end) - p);
        if (hlen == 0 || hlen >= host_sz)
            return STREAM_ERR_HTTP;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
    }

    int port = 80;
    if (colon) {
        char pbuf[16];
        size_t plen = (size_t)(host_end - (colon + 1));
        if (plen == 0 || plen >= sizeof(pbuf))
            return STREAM_ERR_HTTP;
        memcpy(pbuf, colon + 1, plen);
        pbuf[plen] = '\0';
        char *endp = NULL;
        long pv = strtol(pbuf, &endp, 10);
        if (!endp || *endp != '\0' || pv <= 0 || pv > 65535)
            return STREAM_ERR_HTTP;
        port = (int)pv;
    }
    *port_out = port;

    if (*host_end == '\0') {
        snprintf(path, path_sz, "/");
    } else if (*host_end == '?') {
        snprintf(path, path_sz, "/%s", host_end);
    } else {
        /* Strip fragment if present */
        const char *hash = strchr(host_end, '#');
        size_t plen = hash ? (size_t)(hash - host_end) : strlen(host_end);
        if (plen >= path_sz)
            return STREAM_ERR_HTTP;
        memcpy(path, host_end, plen);
        path[plen] = '\0';
    }
    return STREAM_OK;
}

static int resolve_redirect_url(const char *base_host, int base_port,
                                const char *location, char *out, size_t out_sz)
{
    while (*location == ' ' || *location == '\t')
        location++;
    if (strncasecmp(location, "https://", 8) == 0)
        return STREAM_UNSUPPORTED;
    if (strncasecmp(location, "http://", 7) == 0) {
        if (strlen(location) >= out_sz)
            return STREAM_ERR_HTTP;
        snprintf(out, out_sz, "%s", location);
        return STREAM_OK;
    }
    if (location[0] == '/') {
        if (base_port == 80)
            return snprintf(out, out_sz, "http://%s%s", base_host, location) < (int)out_sz ? STREAM_OK : STREAM_ERR_HTTP;
        return snprintf(out, out_sz, "http://%s:%d%s", base_host, base_port, location) < (int)out_sz ? STREAM_OK : STREAM_ERR_HTTP;
    }
    return STREAM_ERR_HTTP;
}

static int wait_fd(stream_io_t *io, int fd, short events, uint64_t timeout_ms)
{
    uint64_t start = sio_mono_ms();
    for (;;) {
        if (sio_aborted(io))
            return STREAM_ABORTED;
        uint64_t elapsed = sio_mono_ms() - start;
        if (elapsed >= timeout_ms) {
            io->stats.io_stalls++;
            return STREAM_ERR_TIMEOUT;
        }
        uint64_t rem = timeout_ms - elapsed;
        int wait_ms = rem > (uint64_t)STREAM_POLL_SLICE_MS ? STREAM_POLL_SLICE_MS : (int)rem;
        struct pollfd pfd = {.fd = fd, .events = events, .revents = 0};
        int pr = poll(&pfd, 1, wait_ms);
        if (pr > 0)
            return STREAM_OK;
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return STREAM_ERR_IO;
        }
    }
}

static int connect_tcp(stream_io_t *io, const char *host, int port)
{
    uint64_t t0 = sio_mono_ms();
    struct in_addr v4;
    int fd = -1;

    if (inet_pton(AF_INET, host, &v4) == 1) {
        fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0)
            return STREAM_ERR_IO;
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        sa.sin_addr = v4;
        int cr = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
        if (cr < 0 && errno != EINPROGRESS) {
            close(fd);
            return STREAM_ERR_IO;
        }
        if (cr < 0) {
            int wr = wait_fd(io, fd, POLLOUT, STREAM_CONNECT_MS);
            if (wr != STREAM_OK) {
                close(fd);
                return wr;
            }
            int so_err = 0;
            socklen_t elen = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) < 0 || so_err != 0) {
                close(fd);
                return STREAM_ERR_IO;
            }
        }
    } else {
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char port_s[16];
        snprintf(port_s, sizeof(port_s), "%d", port);
        struct addrinfo *res = NULL;
        int gr = getaddrinfo(host, port_s, &hints, &res);
        if (gr != 0 || !res)
            return STREAM_ERR_IO;
        for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
            if (sio_aborted(io)) {
                freeaddrinfo(res);
                return STREAM_ABORTED;
            }
            fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, ai->ai_protocol);
            if (fd < 0)
                continue;
            int cr = connect(fd, ai->ai_addr, ai->ai_addrlen);
            if (cr == 0)
                break;
            if (errno == EINPROGRESS) {
                int wr = wait_fd(io, fd, POLLOUT, STREAM_CONNECT_MS);
                if (wr == STREAM_ABORTED) {
                    close(fd);
                    freeaddrinfo(res);
                    return STREAM_ABORTED;
                }
                if (wr == STREAM_OK) {
                    int so_err = 0;
                    socklen_t elen = sizeof(so_err);
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) == 0 && so_err == 0)
                        break;
                }
            }
            close(fd);
            fd = -1;
        }
        freeaddrinfo(res);
        if (fd < 0)
            return STREAM_ERR_IO;
    }

    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int rcvbuf = 131072;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    io->fd = fd;
    if (io->stats.connect_ms == 0)
        io->stats.connect_ms = sio_mono_ms() - t0;
    return STREAM_OK;
}

static int send_all(stream_io_t *io, const char *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        if (sio_aborted(io))
            return STREAM_ABORTED;
        ssize_t n = send(io->fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            int wr = wait_fd(io, io->fd, POLLOUT, STREAM_CONNECT_MS);
            if (wr != STREAM_OK)
                return wr;
            continue;
        }
        return STREAM_ERR_IO;
    }
    return STREAM_OK;
}

static int raw_recv(stream_io_t *io, uint8_t *dst, size_t cap, size_t *got)
{
    *got = 0;
    uint64_t timeout_ms = io->is_live ? STREAM_STALL_LIVE_MS : STREAM_STALL_VOD_MS;
    uint64_t t_io0 = sio_mono_us();
    for (;;) {
        if (sio_aborted(io)) {
            io->stats.io_time_us += sio_mono_us() - t_io0;
            return STREAM_ABORTED;
        }
        ssize_t n = recv(io->fd, dst, cap, 0);
        if (n > 0) {
            if (!io->first_byte_seen) {
                io->first_byte_seen = true;
                io->stats.first_byte_ms = sio_mono_ms() - io->open_t0_ms;
            }
            *got = (size_t)n;
            io->stats.bytes_read += (uint64_t)n;
            io->stats.io_time_us += sio_mono_us() - t_io0;
            return STREAM_OK;
        }
        if (n == 0) {
            io->stats.io_time_us += sio_mono_us() - t_io0;
            return STREAM_EOF;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int wr = wait_fd(io, io->fd, POLLIN, timeout_ms);
            if (wr != STREAM_OK) {
                io->stats.io_time_us += sio_mono_us() - t_io0;
                return wr;
            }
            continue;
        }
        io->stats.io_time_us += sio_mono_us() - t_io0;
        return STREAM_ERR_IO;
    }
}

static int chunk_raw_byte(stream_io_t *io, uint8_t *b)
{
    if (io->raw_pos < io->raw_len) {
        *b = io->raw_buf[io->raw_pos++];
        return STREAM_OK;
    }
    size_t got = 0;
    int rc = raw_recv(io, io->raw_buf, sizeof(io->raw_buf), &got);
    if (rc != STREAM_OK)
        return rc;
    io->raw_pos = 1;
    io->raw_len = got;
    *b = io->raw_buf[0];
    return STREAM_OK;
}

static int chunk_read_line(stream_io_t *io, char *line, size_t cap)
{
    size_t pos = 0;
    for (;;) {
        uint8_t c = 0;
        int rc = chunk_raw_byte(io, &c);
        if (rc != STREAM_OK)
            return rc;
        if (c == '\n') {
            if (pos > 0 && line[pos - 1] == '\r')
                pos--;
            line[pos] = '\0';
            return STREAM_OK;
        }
        if (pos + 1 < cap)
            line[pos++] = (char)c;
    }
}

static int read_chunked_bytes(stream_io_t *io, uint8_t *dst, size_t cap, size_t *got)
{
    *got = 0;
    if (io->chunk_done)
        return STREAM_EOF;

    while (io->chunk_rem == 0) {
        char line[128];
        if (io->chunk_need_crlf) {
            int rc = chunk_read_line(io, line, sizeof(line));
            if (rc != STREAM_OK)
                return rc;
            io->chunk_need_crlf = false;
        }
        int rc = chunk_read_line(io, line, sizeof(line));
        if (rc != STREAM_OK)
            return rc;
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0')
            continue;
        char *endp = NULL;
        unsigned long long csz = strtoull(p, &endp, 16);
        if (endp == p)
            return STREAM_ERR_HTTP;
        if (csz == 0) {
            /* Drain trailing headers until empty line */
            while (chunk_read_line(io, line, sizeof(line)) == STREAM_OK && line[0] != '\0')
                ;
            io->chunk_done = true;
            return STREAM_EOF;
        }
        io->chunk_rem = (uint64_t)csz;
    }

    size_t want = (io->chunk_rem < (uint64_t)cap) ? (size_t)io->chunk_rem : cap;
    size_t n = 0;
    if (io->raw_pos < io->raw_len) {
        size_t avail = io->raw_len - io->raw_pos;
        n = avail < want ? avail : want;
        memcpy(dst, io->raw_buf + io->raw_pos, n);
        io->raw_pos += n;
    } else {
        int rc = raw_recv(io, dst, want, &n);
        if (rc != STREAM_OK)
            return rc;
    }
    io->chunk_rem -= (uint64_t)n;
    if (io->chunk_rem == 0)
        io->chunk_need_crlf = true;
    *got = n;
    return STREAM_OK;
}

static int parse_content_range(const char *val, int64_t *total_out)
{
    /* bytes start-end/total */
    const char *slash = strchr(val, '/');
    if (!slash)
        return -1;
    slash++;
    while (*slash == ' ' || *slash == '\t')
        slash++;
    if (*slash == '*')
        return -1;
    char *endp = NULL;
    long long total = strtoll(slash, &endp, 10);
    if (endp == slash || total < 0)
        return -1;
    *total_out = (int64_t)total;
    return 0;
}

static void trim_right(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

static int open_http_at(stream_io_t *io, uint64_t start_offset, bool initial)
{
    char cur_url[STREAM_URL_CAP];
    snprintf(cur_url, sizeof(cur_url), "%s", io->url);

    for (int hop = 0; hop <= STREAM_MAX_REDIRECTS; ++hop) {
        sio_close_fd(io);
        io->raw_pos = 0;
        io->raw_len = 0;
        io->chunk_rem = 0;
        io->chunk_need_crlf = false;
        io->chunk_done = false;
        io->is_chunked = false;
        io->got_eof = false;
        io->buf_pos = 0;
        io->buf_len = 0;

        int pr = parse_http_url(cur_url, io->host, sizeof(io->host), &io->port, io->path, sizeof(io->path));
        if (pr != STREAM_OK)
            return pr;

        int cr = connect_tcp(io, io->host, io->port);
        if (cr != STREAM_OK)
            return cr;

        char req[2200];
        int rlen;
        char host_hdr[300];
        if (io->port == 80)
            snprintf(host_hdr, sizeof(host_hdr), "%s", io->host);
        else
            snprintf(host_hdr, sizeof(host_hdr), "%s:%d", io->host, io->port);

        if (start_offset > 0) {
            rlen = snprintf(req, sizeof(req),
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: DiscNativePlayer/2.0\r\n"
                            "Accept: */*\r\n"
                            "Range: bytes=%llu-\r\n"
                            "Connection: close\r\n\r\n",
                            io->path, host_hdr, (unsigned long long)start_offset);
        } else {
            rlen = snprintf(req, sizeof(req),
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: DiscNativePlayer/2.0\r\n"
                            "Accept: */*\r\n"
                            "Connection: close\r\n\r\n",
                            io->path, host_hdr);
        }
        if (rlen <= 0 || (size_t)rlen >= sizeof(req))
            return STREAM_ERR_HTTP;

        int sr = send_all(io, req, (size_t)rlen);
        if (sr != STREAM_OK)
            return sr;

        /* Read headers until \r\n\r\n */
        char hdr[STREAM_HDR_CAP];
        size_t hlen = 0;
        size_t hdr_end = 0;
        while (hdr_end == 0) {
            if (hlen + 1 >= sizeof(hdr))
                return STREAM_ERR_HTTP;
            size_t got = 0;
            int rc = raw_recv(io, (uint8_t *)hdr + hlen, sizeof(hdr) - 1 - hlen, &got);
            if (rc != STREAM_OK)
                return rc;
            hlen += got;
            hdr[hlen] = '\0';
            char *sep = strstr(hdr, "\r\n\r\n");
            if (sep) {
                hdr_end = (size_t)((sep + 4) - hdr);
                break;
            }
            char *sep2 = strstr(hdr, "\n\n");
            if (sep2) {
                hdr_end = (size_t)((sep2 + 2) - hdr);
                break;
            }
        }

        /* Status line */
        char *line = hdr;
        char *nl = strchr(line, '\n');
        if (!nl || (size_t)(nl - hdr) >= hdr_end)
            return STREAM_ERR_HTTP;
        *nl = '\0';
        int status = 0;
        if (sscanf(line, "HTTP/%*d.%*d %d", &status) != 1)
            return STREAM_ERR_HTTP;
        io->stats.http_status = status;

        int64_t content_len = -1;
        int64_t range_total = -1;
        bool accept_ranges = false;
        bool ranges_none = false;
        bool chunked = false;
        char location[STREAM_URL_CAP];
        location[0] = '\0';
        if (initial)
            io->content_type[0] = '\0';

        line = nl + 1;
        while (line < hdr + hdr_end) {
            char *next = strchr(line, '\n');
            if (!next || next >= hdr + hdr_end)
                break;
            *next = '\0';
            trim_right(line);
            if (line[0] == '\0')
                break;
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = '\0';
                char *val = colon + 1;
                while (*val == ' ' || *val == '\t')
                    val++;
                trim_right(val);
                if (strcasecmp(line, "Content-Type") == 0) {
                    if (initial)
                        snprintf(io->content_type, sizeof(io->content_type), "%s", val);
                } else if (strcasecmp(line, "Content-Length") == 0) {
                    char *ep = NULL;
                    long long cl = strtoll(val, &ep, 10);
                    if (ep != val && cl >= 0)
                        content_len = (int64_t)cl;
                } else if (strcasecmp(line, "Content-Range") == 0) {
                    (void)parse_content_range(val, &range_total);
                } else if (strcasecmp(line, "Accept-Ranges") == 0) {
                    if (strcasecmp(val, "bytes") == 0)
                        accept_ranges = true;
                    else if (strcasecmp(val, "none") == 0)
                        ranges_none = true;
                } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
                    if (strcasestr(val, "chunked") != NULL)
                        chunked = true;
                } else if (strcasecmp(line, "Location") == 0) {
                    snprintf(location, sizeof(location), "%s", val);
                }
            }
            line = next + 1;
        }

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            if (!location[0] || hop >= STREAM_MAX_REDIRECTS)
                return STREAM_ERR_HTTP;
            char next_url[STREAM_URL_CAP];
            int rr = resolve_redirect_url(io->host, io->port, location, next_url, sizeof(next_url));
            if (rr != STREAM_OK)
                return rr;
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            if (initial)
                snprintf(io->url, sizeof(io->url), "%s", next_url);
            continue;
        }

        if (start_offset > 0 && status != 206) {
            /* Server ignored Range header */
            sio_close_fd(io);
            return STREAM_ERR_HTTP;
        }
        if (status != 200 && status != 206) {
            sio_close_fd(io);
            return STREAM_ERR_HTTP;
        }

        io->is_chunked = chunked;
        io->stats.is_chunked = chunked;
        if (accept_ranges || status == 206) {
            io->accept_ranges = true;
            io->stats.accept_ranges = true;
        }
        if (range_total >= 0) {
            io->total_size = range_total;
        } else if (initial && status == 200 && content_len >= 0 && !chunked) {
            io->total_size = content_len;
        }
        io->seekable = !io->is_live && !ranges_none && (io->accept_ranges || io->total_size > 0);
        io->cur_pos = start_offset;
        io->buf_base_pos = start_offset;
        io->raw_body_read = 0;

        /* Preserve leftover body bytes read alongside headers */
        if (hlen > hdr_end) {
            size_t leftover = hlen - hdr_end;
            if (io->is_chunked) {
                size_t cp = leftover < sizeof(io->raw_buf) ? leftover : sizeof(io->raw_buf);
                memcpy(io->raw_buf, hdr + hdr_end, cp);
                io->raw_pos = 0;
                io->raw_len = cp;
            } else {
                size_t cp = leftover < STREAM_BUF_CAP ? leftover : STREAM_BUF_CAP;
                memcpy(io->buf, hdr + hdr_end, cp);
                io->buf_pos = 0;
                io->buf_len = cp;
                io->raw_body_read = cp;
            }
        }
        return STREAM_OK;
    }
    return STREAM_ERR_HTTP;
}

static int fill_buffer(stream_io_t *io)
{
    if (io->got_eof)
        return STREAM_EOF;

    size_t avail = io->buf_len - io->buf_pos;
    if (avail > 0 && io->buf_pos > 0) {
        memmove(io->buf, io->buf + io->buf_pos, avail);
        io->buf_base_pos += io->buf_pos;
        io->buf_pos = 0;
        io->buf_len = avail;
    } else if (avail == 0) {
        io->buf_base_pos = io->cur_pos;
        io->buf_pos = 0;
        io->buf_len = 0;
    }

    size_t space = STREAM_BUF_CAP - io->buf_len;
    if (space == 0)
        return STREAM_OK;

    size_t got = 0;
    int rc;
    if (!io->is_http) {
        uint64_t t_io0 = sio_mono_us();
        for (;;) {
            if (sio_aborted(io)) {
                io->stats.io_time_us += sio_mono_us() - t_io0;
                return STREAM_ABORTED;
            }
            ssize_t n = read(io->fd, io->buf + io->buf_len, space);
            if (n > 0) {
                got = (size_t)n;
                io->stats.bytes_read += (uint64_t)n;
                io->stats.io_time_us += sio_mono_us() - t_io0;
                rc = STREAM_OK;
                break;
            }
            if (n == 0) {
                io->stats.io_time_us += sio_mono_us() - t_io0;
                rc = STREAM_EOF;
                break;
            }
            if (errno == EINTR)
                continue;
            io->stats.io_time_us += sio_mono_us() - t_io0;
            return STREAM_ERR_IO;
        }
    } else if (io->is_chunked) {
        rc = read_chunked_bytes(io, io->buf + io->buf_len, space, &got);
    } else {
        rc = raw_recv(io, io->buf + io->buf_len, space, &got);
    }

    if (rc == STREAM_EOF) {
        io->got_eof = true;
        return io->buf_len > io->buf_pos ? STREAM_OK : STREAM_EOF;
    }
    if (rc != STREAM_OK)
        return rc;

    io->buf_len += got;
    io->raw_body_read += got;
    return STREAM_OK;
}

int stream_io_open(stream_io_t **out, const char *url, bool is_live,
                   stream_abort_fn abort_cb, void *abort_ctx)
{
    if (!out || !url || !url[0])
        return STREAM_ERR_IO;
    *out = NULL;

    if (strncasecmp(url, "https://", 8) == 0)
        return STREAM_UNSUPPORTED;

    bool is_http = (strncasecmp(url, "http://", 7) == 0);
    if (!is_http && url[0] != '/')
        return STREAM_UNSUPPORTED;

    stream_io_t *io = calloc(1, sizeof(*io));
    if (!io)
        return STREAM_ERR_IO;

    io->fd = -1;
    io->is_http = is_http;
    io->is_live = is_live;
    io->total_size = -1;
    io->abort_cb = abort_cb;
    io->abort_ctx = abort_ctx;
    io->open_t0_ms = sio_mono_ms();
    snprintf(io->url, sizeof(io->url), "%s", url);

    int rc;
    if (!is_http) {
        int fd = open(url, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            free(io);
            return STREAM_ERR_IO;
        }
        struct stat st;
        if (fstat(fd, &st) < 0 || S_ISDIR(st.st_mode)) {
            close(fd);
            free(io);
            return STREAM_ERR_IO;
        }
        io->fd = fd;
        io->total_size = (int64_t)st.st_size;
        io->seekable = true;
        io->stats.connect_ms = 0;
        rc = STREAM_OK;
    } else {
        rc = open_http_at(io, 0, true);
    }

    if (rc != STREAM_OK) {
        sio_close_fd(io);
        free(io);
        return rc;
    }
    *out = io;
    return STREAM_OK;
}

void stream_io_close(stream_io_t *io)
{
    if (!io)
        return;
    sio_close_fd(io);
    free(io);
}

int stream_io_read(stream_io_t *io, uint8_t *buf, size_t len, size_t *got)
{
    if (got)
        *got = 0;
    if (!io || !buf)
        return STREAM_ERR_IO;
    if (len == 0)
        return STREAM_OK;

    if (io->buf_pos == io->buf_len) {
        int rc = fill_buffer(io);
        if (rc != STREAM_OK)
            return rc;
    }
    size_t avail = io->buf_len - io->buf_pos;
    size_t n = avail < len ? avail : len;
    memcpy(buf, io->buf + io->buf_pos, n);
    io->buf_pos += n;
    io->cur_pos += n;
    if (got)
        *got = n;
    return STREAM_OK;
}

int stream_io_read_exact(stream_io_t *io, uint8_t *buf, size_t len, size_t *got)
{
    size_t total = 0;
    while (total < len) {
        size_t chunk = 0;
        int rc = stream_io_read(io, buf + total, len - total, &chunk);
        total += chunk;
        if (rc == STREAM_EOF) {
            if (got)
                *got = total;
            return total == len ? STREAM_OK : STREAM_EOF;
        }
        if (rc != STREAM_OK) {
            if (got)
                *got = total;
            return rc;
        }
    }
    if (got)
        *got = total;
    return STREAM_OK;
}

int stream_io_peek(stream_io_t *io, const uint8_t **ptr, size_t want, size_t *avail_out)
{
    if (ptr)
        *ptr = NULL;
    if (avail_out)
        *avail_out = 0;
    if (!io || !ptr || !avail_out)
        return STREAM_ERR_IO;
    if (want > STREAM_BUF_CAP)
        want = STREAM_BUF_CAP;

    while ((io->buf_len - io->buf_pos) < want && !io->got_eof) {
        size_t before = io->buf_len - io->buf_pos;
        int rc = fill_buffer(io);
        if (rc == STREAM_EOF)
            break;
        if (rc != STREAM_OK)
            return rc;
        if ((io->buf_len - io->buf_pos) == before)
            break;
    }

    size_t avail = io->buf_len - io->buf_pos;
    *ptr = io->buf + io->buf_pos;
    *avail_out = avail;
    return avail > 0 ? STREAM_OK : STREAM_EOF;
}

int stream_io_skip(stream_io_t *io, uint64_t n)
{
    if (!io)
        return STREAM_ERR_IO;
    if (n == 0)
        return STREAM_OK;
    return stream_io_seek(io, io->cur_pos + n);
}

int stream_io_seek(stream_io_t *io, uint64_t offset)
{
    if (!io)
        return STREAM_ERR_IO;
    if (offset == io->cur_pos)
        return STREAM_OK;

    /* Fast path: hit inside current read buffer */
    uint64_t buf_end = io->buf_base_pos + io->buf_len;
    if (offset >= io->buf_base_pos && offset <= buf_end) {
        io->buf_pos = (size_t)(offset - io->buf_base_pos);
        io->cur_pos = offset;
        return STREAM_OK;
    }

    if (!io->is_http) {
        if (io->total_size >= 0 && offset > (uint64_t)io->total_size)
            return STREAM_EOF;
        if (lseek(io->fd, (off_t)offset, SEEK_SET) < 0)
            return STREAM_ERR_IO;
        io->buf_pos = 0;
        io->buf_len = 0;
        io->buf_base_pos = offset;
        io->cur_pos = offset;
        io->got_eof = false;
        return STREAM_OK;
    }

    /* HTTP forward drain avoids socket teardown for small atom skips */
    if (offset > io->cur_pos && (offset - io->cur_pos) <= STREAM_HTTP_DRAIN_MAX) {
        uint64_t rem = offset - io->cur_pos;
        uint8_t sink[4096];
        while (rem > 0) {
            size_t want = rem < sizeof(sink) ? (size_t)rem : sizeof(sink);
            size_t got = 0;
            int rc = stream_io_read(io, sink, want, &got);
            if (rc != STREAM_OK)
                return rc;
            rem -= got;
        }
        return STREAM_OK;
    }

    if (!io->seekable)
        return STREAM_ERR_HTTP;
    if (io->total_size >= 0 && offset == (uint64_t)io->total_size) {
        io->cur_pos = offset;
        io->buf_pos = io->buf_len;
        io->got_eof = true;
        return STREAM_OK;
    }
    if (io->total_size >= 0 && offset > (uint64_t)io->total_size)
        return STREAM_EOF;

    io->stats.reopens++;
    /* Close old socket first so upstream/proxy never sees overlapping connections */
    sio_close_fd(io);
    return open_http_at(io, offset, false);
}

uint64_t stream_io_tell(const stream_io_t *io)
{
    return io ? io->cur_pos : 0;
}

int64_t stream_io_size(const stream_io_t *io)
{
    return io ? io->total_size : -1;
}

bool stream_io_is_seekable(const stream_io_t *io)
{
    return io && io->seekable;
}

bool stream_io_is_http(const stream_io_t *io)
{
    return io && io->is_http;
}

const char *stream_io_content_type(const stream_io_t *io)
{
    return io ? io->content_type : "";
}

void stream_io_get_stats(const stream_io_t *io, stream_io_stats_t *stats)
{
    if (!stats)
        return;
    if (!io) {
        memset(stats, 0, sizeof(*stats));
        return;
    }
    *stats = io->stats;
}
