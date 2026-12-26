#include "stream_io.h"

#include "app.h"
#include "dyn_libs.h"
#include "mp3_seek.h"
#include "util.h"
#include "version.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define STREAM_BUF_CAP_LIVE   (64U * 1024U)
#define STREAM_BUF_CAP_VOD    (256U * 1024U)
#define STREAM_HDR_CAP        (16U * 1024U)
#define STREAM_URL_CAP        2048U
#define STREAM_POLL_SLICE_MS  50
#define STREAM_CONNECT_MS     6000ULL
#define STREAM_TLS_HS_MS      8000ULL
#define STREAM_STALL_VOD_MS   10000ULL
#define STREAM_STALL_LIVE_MS  12000ULL
#define STREAM_MAX_REDIRECTS  6
#define STREAM_HTTP_DRAIN_MAX (32U * 1024U)

struct stream_io {
    bool is_http;
    bool is_https;
    bool is_custom;
    bool is_live;
    bool is_sliced;
    bool seekable;
    bool accept_ranges;
    bool is_chunked;
    bool got_eof;
    bool first_byte_seen;

    int fd;
    void *ssl;
    const dyn_ssl_api_t *ssl_api;

    stream_custom_read_fn custom_read;
    stream_custom_close_fn custom_close;
    void *custom_ctx;

    char url[STREAM_URL_CAP];
    char host[256];
    char path[1536];
    int port;
    char content_type[128];

    int64_t total_size;        /* -1 if unknown */
    int64_t expected_body_len; /* -1 if unknown or chunked */
    uint64_t cur_pos;          /* logical byte position returned to caller */
    uint64_t buf_base_pos;  /* logical byte position corresponding to buf[0] */
    uint64_t raw_body_read; /* decoded body bytes read into buf */

    /* Chunked decoding state */
    bool chunk_need_crlf;
    bool chunk_done;
    uint64_t chunk_rem;
    uint8_t raw_buf[8192];
    size_t raw_pos;
    size_t raw_len;

    /* Logical read-ahead buffer */
    uint8_t *buf;
    size_t buf_cap;
    size_t buf_pos;
    size_t buf_len;

    uint64_t open_t0_ms;
    stream_abort_fn abort_cb;
    void *abort_ctx;
    stream_io_stats_t stats;
};

static pthread_mutex_t g_ssl_ctx_lock = PTHREAD_MUTEX_INITIALIZER;
static void *g_ssl_ctx_verify;
static void *g_ssl_ctx_insecure;

static void *get_ssl_ctx(const dyn_ssl_api_t *api, bool verify)
{
    pthread_mutex_lock(&g_ssl_ctx_lock);
    void **slot = verify ? &g_ssl_ctx_verify : &g_ssl_ctx_insecure;
    if (!*slot) {
        void *ctx = api->SSL_CTX_new(api->TLS_client_method());
        if (ctx) {
            api->SSL_CTX_ctrl(ctx, DYN_SSL_CTRL_SET_MIN_PROTO_VERSION, DYN_TLS1_VERSION, NULL);
            if (verify) {
                api->SSL_CTX_set_default_verify_paths(ctx);
                api->SSL_CTX_set_verify(ctx, DYN_SSL_VERIFY_PEER, NULL);
            } else {
                api->SSL_CTX_set_verify(ctx, DYN_SSL_VERIFY_NONE, NULL);
            }
            *slot = ctx;
        }
    }
    void *ret = *slot;
    pthread_mutex_unlock(&g_ssl_ctx_lock);
    return ret;
}

static inline bool sio_aborted(const stream_io_t *io)
{
    return io && io->abort_cb && io->abort_cb(io->abort_ctx);
}

static void sio_close_transport(stream_io_t *io)
{
    if (io->ssl && io->ssl_api) {
        (void)io->ssl_api->SSL_shutdown(io->ssl);
        io->ssl_api->SSL_free(io->ssl);
        io->ssl = NULL;
    }
    if (io->fd >= 0) {
        close(io->fd);
        io->fd = -1;
    }
}

static int parse_http_url(const char *url, char *host, size_t host_sz,
                          int *port_out, char *path, size_t path_sz, bool *is_https_out)
{
    if (!url)
        return STREAM_UNSUPPORTED;
    bool is_https = false;
    const char *p = NULL;
    if (strncasecmp(url, "https://", 8) == 0) {
        is_https = true;
        p = url + 8;
    } else if (strncasecmp(url, "http://", 7) == 0) {
        p = url + 7;
    } else {
        return STREAM_UNSUPPORTED;
    }

    const char *slash = strchr(p, '/');
    const char *q = strchr(p, '?');
    const char *hash = strchr(p, '#');
    const char *host_end = p + strlen(p);
    if (slash && slash < host_end) host_end = slash;
    if (q && q < host_end) host_end = q;
    if (hash && hash < host_end) host_end = hash;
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

    int port = is_https ? 443 : 80;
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
    if (is_https_out)
        *is_https_out = is_https;

    if (*host_end == '\0' || *host_end == '#') {
        snprintf(path, path_sz, "/");
    } else if (*host_end == '?') {
        const char *h = strchr(host_end, '#');
        size_t plen = h ? (size_t)(h - host_end) : strlen(host_end);
        if (plen + 1 >= path_sz)
            return STREAM_ERR_HTTP;
        path[0] = '/';
        memcpy(path + 1, host_end, plen);
        path[plen + 1] = '\0';
    } else {
        const char *h = strchr(host_end, '#');
        size_t plen = h ? (size_t)(h - host_end) : strlen(host_end);
        if (plen >= path_sz)
            return STREAM_ERR_HTTP;
        memcpy(path, host_end, plen);
        path[plen] = '\0';
    }
    return STREAM_OK;
}

static int wait_fd(stream_io_t *io, int fd, short events, uint64_t timeout_ms)
{
    uint64_t start = util_mono_ms();
    for (;;) {
        if (sio_aborted(io))
            return STREAM_ABORTED;
        uint64_t elapsed = util_mono_ms() - start;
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
    uint64_t t0 = util_mono_ms();
    struct in_addr v4;
    int fd = -1;
    bool cached = (inet_pton(AF_INET, host, &v4) == 1) || dns_cache_lookup(host, &v4);

    if (cached) {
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
            if (cr == 0) {
                dns_cache_store(host, ((struct sockaddr_in *)ai->ai_addr)->sin_addr);
                break;
            }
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
                    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) == 0 && so_err == 0) {
                        dns_cache_store(host, ((struct sockaddr_in *)ai->ai_addr)->sin_addr);
                        break;
                    }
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
        io->stats.connect_ms = util_mono_ms() - t0;
    return STREAM_OK;
}

static int tls_connect_nb(stream_io_t *io, bool verify_tls)
{
    const dyn_ssl_api_t *api = dyn_ssl_get();
    if (!api)
        return STREAM_ERR_IO;
    void *ctx = get_ssl_ctx(api, verify_tls);
    if (!ctx)
        return STREAM_ERR_IO;
    void *ssl = api->SSL_new(ctx);
    if (!ssl)
        return STREAM_ERR_IO;

    /* Set SNI for non-IP hostnames */
    struct in_addr dummy;
    if (inet_pton(AF_INET, io->host, &dummy) != 1)
        api->SSL_ctrl(ssl, DYN_SSL_CTRL_SET_TLSEXT_HOSTNAME, DYN_TLSEXT_NAMETYPE_host_name, io->host);

    if (api->SSL_set_fd(ssl, io->fd) != 1) {
        api->SSL_free(ssl);
        return STREAM_ERR_IO;
    }

    uint64_t t0 = util_mono_ms();
    for (;;) {
        if (sio_aborted(io)) {
            api->SSL_free(ssl);
            return STREAM_ABORTED;
        }
        if ((util_mono_ms() - t0) >= STREAM_TLS_HS_MS) {
            api->SSL_free(ssl);
            return STREAM_ERR_TIMEOUT;
        }
        int r = api->SSL_connect(ssl);
        if (r == 1) {
            io->ssl = ssl;
            io->ssl_api = api;
            return STREAM_OK;
        }
        int err = api->SSL_get_error(ssl, r);
        if (err == DYN_SSL_ERROR_WANT_READ || err == DYN_SSL_ERROR_WANT_WRITE) {
            short ev = (err == DYN_SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
            uint64_t rem = STREAM_TLS_HS_MS - (util_mono_ms() - t0);
            int wr = wait_fd(io, io->fd, ev, rem > 0 ? rem : 1);
            if (wr != STREAM_OK) {
                api->SSL_free(ssl);
                return wr;
            }
            continue;
        }
        api->SSL_free(ssl);
        return STREAM_ERR_IO;
    }
}

static int send_all(stream_io_t *io, const char *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        if (sio_aborted(io))
            return STREAM_ABORTED;
        if (io->ssl && io->ssl_api) {
            int n = io->ssl_api->SSL_write(io->ssl, data + sent, (int)(len - sent));
            if (n > 0) {
                sent += (size_t)n;
                continue;
            }
            int err = io->ssl_api->SSL_get_error(io->ssl, n);
            if (err == DYN_SSL_ERROR_WANT_READ || err == DYN_SSL_ERROR_WANT_WRITE) {
                short ev = (err == DYN_SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
                int wr = wait_fd(io, io->fd, ev, STREAM_CONNECT_MS);
                if (wr != STREAM_OK)
                    return wr;
                continue;
            }
            return STREAM_ERR_IO;
        }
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
    uint64_t t_io0 = util_mono_us();
    for (;;) {
        if (sio_aborted(io)) {
            io->stats.io_time_us += util_mono_us() - t_io0;
            return STREAM_ABORTED;
        }
        if (io->ssl && io->ssl_api) {
            int n = io->ssl_api->SSL_read(io->ssl, dst, (int)cap);
            if (n > 0) {
                if (!io->first_byte_seen) {
                    io->first_byte_seen = true;
                    io->stats.first_byte_ms = util_mono_ms() - io->open_t0_ms;
                }
                *got = (size_t)n;
                io->stats.bytes_read += (uint64_t)n;
                io->stats.io_time_us += util_mono_us() - t_io0;
                return STREAM_OK;
            }
            int err = io->ssl_api->SSL_get_error(io->ssl, n);
            if (err == DYN_SSL_ERROR_ZERO_RETURN) {
                io->stats.io_time_us += util_mono_us() - t_io0;
                return STREAM_EOF;
            }
            if (err == DYN_SSL_ERROR_WANT_READ || err == DYN_SSL_ERROR_WANT_WRITE) {
                if (err == DYN_SSL_ERROR_WANT_READ && io->ssl_api->SSL_pending(io->ssl) > 0)
                    continue;
                short ev = (err == DYN_SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
                int wr = wait_fd(io, io->fd, ev, timeout_ms);
                if (wr != STREAM_OK) {
                    io->stats.io_time_us += util_mono_us() - t_io0;
                    return wr;
                }
                continue;
            }
            if (n <= 0 && (err == DYN_SSL_ERROR_SYSCALL || err == DYN_SSL_ERROR_SSL) && io->first_byte_seen) {
                io->stats.io_time_us += util_mono_us() - t_io0;
                return STREAM_EOF;
            }
            if (err == DYN_SSL_ERROR_SYSCALL && n == 0) {
                io->stats.io_time_us += util_mono_us() - t_io0;
                return STREAM_EOF;
            }
            io->stats.io_time_us += util_mono_us() - t_io0;
            return STREAM_ERR_IO;
        }

        ssize_t n = recv(io->fd, dst, cap, 0);
        if (n > 0) {
            if (!io->first_byte_seen) {
                io->first_byte_seen = true;
                io->stats.first_byte_ms = util_mono_ms() - io->open_t0_ms;
            }
            *got = (size_t)n;
            io->stats.bytes_read += (uint64_t)n;
            io->stats.io_time_us += util_mono_us() - t_io0;
            return STREAM_OK;
        }
        if (n == 0) {
            io->stats.io_time_us += util_mono_us() - t_io0;
            return STREAM_EOF;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            int wr = wait_fd(io, io->fd, POLLIN, timeout_ms);
            if (wr != STREAM_OK) {
                io->stats.io_time_us += util_mono_us() - t_io0;
                return wr;
            }
            continue;
        }
        io->stats.io_time_us += util_mono_us() - t_io0;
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

static int open_http_at(stream_io_t *io, uint64_t start_offset, bool initial)
{
    char cur_url[STREAM_URL_CAP];
    snprintf(cur_url, sizeof(cur_url), "%s", io->url);

    for (int hop = 0; hop <= STREAM_MAX_REDIRECTS; ++hop) {
        sio_close_transport(io);
        io->raw_pos = 0;
        io->raw_len = 0;
        io->chunk_rem = 0;
        io->chunk_need_crlf = false;
        io->chunk_done = false;
        io->is_chunked = false;
        io->expected_body_len = -1;
        io->got_eof = false;
        io->buf_pos = 0;
        io->buf_len = 0;

        bool is_https = false;
        int pr = parse_http_url(cur_url, io->host, sizeof(io->host), &io->port,
                                io->path, sizeof(io->path), &is_https);
        if (pr != STREAM_OK)
            return pr;
        io->is_https = is_https;
        io->stats.is_https = is_https;

        bool verify_tls = is_https && !tls_host_is_broken(io->host);
        int cr = connect_tcp(io, io->host, io->port);
        if (cr != STREAM_OK)
            return cr;

        if (is_https) {
            int tr = tls_connect_nb(io, verify_tls);
            if (tr == STREAM_ERR_IO && verify_tls) {
                app_logf("stream_io", "TLS verify failed for %s, retrying insecure", io->host);
                tls_host_mark_broken(io->host);
                sio_close_transport(io);
                cr = connect_tcp(io, io->host, io->port);
                if (cr != STREAM_OK)
                    return cr;
                tr = tls_connect_nb(io, false);
            }
            if (tr != STREAM_OK) {
                sio_close_transport(io);
                return tr;
            }
        }

        char req[2200];
        char host_hdr[300];
        int def_port = is_https ? 443 : 80;
        if (io->port == def_port)
            snprintf(host_hdr, sizeof(host_hdr), "%s", io->host);
        else
            snprintf(host_hdr, sizeof(host_hdr), "%s:%d", io->host, io->port);

        int rlen;
        if (start_offset > 0) {
            rlen = snprintf(req, sizeof(req),
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: %s\r\n"
                            "Accept: */*\r\n"
                            "Range: bytes=%llu-\r\n"
                            "Connection: close\r\n\r\n",
                            io->path, host_hdr, APP_USER_AGENT,
                            (unsigned long long)start_offset);
        } else {
            rlen = snprintf(req, sizeof(req),
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: %s\r\n"
                            "Accept: */*\r\n"
                            "Connection: close\r\n\r\n",
                            io->path, host_hdr, APP_USER_AGENT);
        }
        if (rlen <= 0 || (size_t)rlen >= sizeof(req))
            return STREAM_ERR_HTTP;

        int sr = send_all(io, req, (size_t)rlen);
        if (sr != STREAM_OK)
            return sr;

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
            util_trim_ws(line);
            if (line[0] == '\0')
                break;
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = '\0';
                char *val = colon + 1;
                while (*val == ' ' || *val == '\t')
                    val++;
                util_trim_ws(val);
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
            if (!util_url_resolve(cur_url, location, next_url, sizeof(next_url)))
                return STREAM_ERR_HTTP;
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            if (initial)
                snprintf(io->url, sizeof(io->url), "%s", next_url);
            continue;
        }

        if (start_offset > 0 && status != 206) {
            sio_close_transport(io);
            return STREAM_ERR_HTTP;
        }
        if (status != 200 && status != 206) {
            sio_close_transport(io);
            return STREAM_ERR_HTTP;
        }

        io->is_chunked = chunked;
        io->expected_body_len = (!chunked && content_len >= 0) ? content_len : -1;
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
        io->seekable = !io->is_live && !io->is_sliced && !ranges_none &&
                       (io->accept_ranges || io->total_size > 0);
        if (io->is_sliced)
            io->total_size = -1;
        io->cur_pos = io->is_sliced ? 0 : start_offset;
        io->buf_base_pos = io->cur_pos;
        io->raw_body_read = 0;

        if (hlen > hdr_end) {
            size_t leftover = hlen - hdr_end;
            if (io->is_chunked) {
                size_t cp = leftover < sizeof(io->raw_buf) ? leftover : sizeof(io->raw_buf);
                memcpy(io->raw_buf, hdr + hdr_end, cp);
                io->raw_pos = 0;
                io->raw_len = cp;
            } else {
                size_t cp = leftover < io->buf_cap ? leftover : io->buf_cap;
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

    size_t space = io->buf_cap - io->buf_len;
    if (space == 0)
        return STREAM_OK;

    size_t got = 0;
    int rc;
    if (io->is_custom) {
        uint64_t t_io0 = util_mono_us();
        rc = io->custom_read(io->custom_ctx, io->buf + io->buf_len, space, &got);
        io->stats.io_time_us += util_mono_us() - t_io0;
        if (rc == STREAM_OK && got > 0) {
            if (!io->first_byte_seen) {
                io->first_byte_seen = true;
                io->stats.first_byte_ms = util_mono_ms() - io->open_t0_ms;
            }
            io->stats.bytes_read += (uint64_t)got;
        }
    } else if (!io->is_http) {
        uint64_t t_io0 = util_mono_us();
        for (;;) {
            if (sio_aborted(io)) {
                io->stats.io_time_us += util_mono_us() - t_io0;
                return STREAM_ABORTED;
            }
            ssize_t n = read(io->fd, io->buf + io->buf_len, space);
            if (n > 0) {
                got = (size_t)n;
                io->stats.bytes_read += (uint64_t)n;
                io->stats.io_time_us += util_mono_us() - t_io0;
                rc = STREAM_OK;
                break;
            }
            if (n == 0) {
                io->stats.io_time_us += util_mono_us() - t_io0;
                rc = STREAM_EOF;
                break;
            }
            if (errno == EINTR)
                continue;
            io->stats.io_time_us += util_mono_us() - t_io0;
            return STREAM_ERR_IO;
        }
    } else if (io->is_chunked) {
        rc = read_chunked_bytes(io, io->buf + io->buf_len, space, &got);
    } else {
        if (io->expected_body_len >= 0) {
            if (io->raw_body_read >= (uint64_t)io->expected_body_len) {
                io->got_eof = true;
                return io->buf_len > io->buf_pos ? STREAM_OK : STREAM_EOF;
            }
            uint64_t rem = (uint64_t)io->expected_body_len - io->raw_body_read;
            if (rem < (uint64_t)space)
                space = (size_t)rem;
        }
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

int stream_io_open_at(stream_io_t **out, const char *url, bool is_live,
                      uint64_t initial_offset, bool skip_mp3_sync,
                      stream_abort_fn abort_cb, void *abort_ctx)
{
    if (!out || !url || !url[0])
        return STREAM_ERR_IO;
    *out = NULL;

    bool is_http = util_url_is_http(url);
    if (!is_http && url[0] != '/')
        return STREAM_UNSUPPORTED;

    stream_io_t *io = calloc(1, sizeof(*io));
    if (!io)
        return STREAM_ERR_IO;

    io->fd = -1;
    io->is_http = is_http;
    io->is_live = is_live;
    io->is_sliced = (initial_offset > 0);
    io->total_size = -1;
    io->buf_cap = (is_http && !is_live) ? STREAM_BUF_CAP_VOD : STREAM_BUF_CAP_LIVE;
    io->buf = malloc(io->buf_cap);
    if (!io->buf) {
        free(io);
        return STREAM_ERR_IO;
    }
    io->abort_cb = abort_cb;
    io->abort_ctx = abort_ctx;
    io->open_t0_ms = util_mono_ms();
    snprintf(io->url, sizeof(io->url), "%s", url);

    int rc;
    if (!is_http) {
        int fd = open(url, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            free(io->buf);
            free(io);
            return STREAM_ERR_IO;
        }
        struct stat st;
        if (fstat(fd, &st) < 0 || S_ISDIR(st.st_mode)) {
            close(fd);
            free(io->buf);
            free(io);
            return STREAM_ERR_IO;
        }
        io->fd = fd;
        io->total_size = (int64_t)st.st_size;
        io->seekable = true;
        if (initial_offset > 0) {
            if (lseek(fd, (off_t)initial_offset, SEEK_SET) < 0) {
                close(fd);
                free(io->buf);
                free(io);
                return STREAM_ERR_IO;
            }
            io->total_size = -1;
            io->seekable = false;
            io->cur_pos = 0;
            io->buf_base_pos = 0;
        }
        rc = STREAM_OK;
    } else {
        rc = open_http_at(io, initial_offset, true);
    }

    if (rc == STREAM_OK && skip_mp3_sync) {
        const uint8_t *pk = NULL;
        size_t avail = 0;
        if (stream_io_peek(io, &pk, 8192, &avail) == STREAM_OK && avail >= 8) {
            size_t sync = mp3_find_frame_sync(pk, avail);
            if (sync > 0 && sync < avail) {
                io->buf_pos += sync;
                io->cur_pos += sync;
            }
        }
    }

    if (rc != STREAM_OK) {
        sio_close_transport(io);
        free(io->buf);
        free(io);
        return rc;
    }
    *out = io;
    return STREAM_OK;
}

int stream_io_open(stream_io_t **out, const char *url, bool is_live,
                   stream_abort_fn abort_cb, void *abort_ctx)
{
    return stream_io_open_at(out, url, is_live, 0, false, abort_cb, abort_ctx);
}

int stream_io_open_custom(stream_io_t **out,
                          stream_custom_read_fn read_cb,
                          stream_custom_close_fn close_cb,
                          void *user_ctx,
                          const char *content_type,
                          bool is_live,
                          stream_abort_fn abort_cb, void *abort_ctx)
{
    if (!out || !read_cb)
        return STREAM_ERR_IO;
    *out = NULL;
    stream_io_t *io = calloc(1, sizeof(*io));
    if (!io)
        return STREAM_ERR_IO;
    io->fd = -1;
    io->is_custom = true;
    io->is_live = is_live;
    io->seekable = false;
    io->total_size = -1;
    io->buf_cap = STREAM_BUF_CAP_LIVE;
    io->buf = malloc(io->buf_cap);
    if (!io->buf) {
        free(io);
        return STREAM_ERR_IO;
    }
    io->custom_read = read_cb;
    io->custom_close = close_cb;
    io->custom_ctx = user_ctx;
    io->abort_cb = abort_cb;
    io->abort_ctx = abort_ctx;
    io->open_t0_ms = util_mono_ms();
    if (content_type)
        snprintf(io->content_type, sizeof(io->content_type), "%s", content_type);
    *out = io;
    return STREAM_OK;
}

void stream_io_close(stream_io_t *io)
{
    if (!io)
        return;
    if (io->is_custom && io->custom_close)
        io->custom_close(io->custom_ctx);
    sio_close_transport(io);
    free(io->buf);
    free(io);
}

int stream_io_probe_head(const char *url, uint8_t *buf, size_t max_bytes,
                         size_t *got_out, int64_t *total_len_out,
                         char *ct_out, size_t ct_sz,
                         char *final_url_out, size_t final_url_sz,
                         stream_abort_fn abort_cb, void *abort_ctx)
{
    if (got_out) *got_out = 0;
    if (total_len_out) *total_len_out = -1;
    if (ct_out && ct_sz > 0) ct_out[0] = '\0';
    if (final_url_out && final_url_sz > 0) final_url_out[0] = '\0';
    if (!url || !buf || max_bytes == 0)
        return STREAM_ERR_IO;

    stream_io_t *io = NULL;
    int rc = stream_io_open(&io, url, false, abort_cb, abort_ctx);
    if (rc != STREAM_OK)
        return rc;
    size_t got = 0;
    while (got < max_bytes) {
        size_t chunk = 0;
        int r = stream_io_read(io, buf + got, max_bytes - got, &chunk);
        got += chunk;
        if (r == STREAM_EOF)
            break;
        if (r != STREAM_OK) {
            rc = r;
            break;
        }
    }
    if (got_out) *got_out = got;
    if (total_len_out) *total_len_out = stream_io_size(io);
    if (ct_out && ct_sz > 0) util_copy_str(ct_out, ct_sz, stream_io_content_type(io));
    if (final_url_out && final_url_sz > 0) util_copy_str(final_url_out, final_url_sz, stream_io_final_url(io));
    stream_io_close(io);
    return got > 0 ? STREAM_OK : rc;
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
    if (ptr) *ptr = NULL;
    if (avail_out) *avail_out = 0;
    if (!io || !ptr || !avail_out)
        return STREAM_ERR_IO;
    if (want > io->buf_cap)
        want = io->buf_cap;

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

    uint64_t buf_end = io->buf_base_pos + io->buf_len;
    if (offset >= io->buf_base_pos && offset <= buf_end) {
        io->buf_pos = (size_t)(offset - io->buf_base_pos);
        io->cur_pos = offset;
        return STREAM_OK;
    }

    if (io->is_custom)
        return STREAM_ERR_HTTP;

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
    sio_close_transport(io);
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

const char *stream_io_final_url(const stream_io_t *io)
{
    return io ? io->url : "";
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
