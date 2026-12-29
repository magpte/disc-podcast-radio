#ifndef DISC_PR_UTIL_H
#define DISC_PR_UTIL_H

#include <netinet/in.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Growable byte/string buffer ---- */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf_t;

void sb_init(strbuf_t *sb);
bool sb_reserve(strbuf_t *sb, size_t extra);
bool sb_append_len(strbuf_t *sb, const char *s, size_t len);
bool sb_append(strbuf_t *sb, const char *s);
bool sb_append_char(strbuf_t *sb, char c);
bool sb_appendf(strbuf_t *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_reset(strbuf_t *sb);
void sb_free(strbuf_t *sb);

/* ---- Thread-safe broken-TLS host cache ---- */
bool tls_host_is_broken(const char *host);
void tls_host_mark_broken(const char *host);
void tls_host_cache_clear(void);

/* ---- Thread-safe IPv4 DNS cache (Linux 4.4.94 has IPv6 disabled) ---- */
bool dns_cache_lookup(const char *host, struct in_addr *out);
void dns_cache_store(const char *host, struct in_addr addr);
int net_resolve_ipv4(const char *host, struct in_addr *out);

/* ---- Time & hash helpers ---- */
uint64_t util_mono_ms(void);
uint64_t util_mono_us(void);
uint64_t util_fnv1a_64(const void *data, size_t len);
void util_fnv1a_64_hex(const void *data, size_t len, char out_hex[17]);

/* ---- String / filename / duration helpers ---- */
void util_trim_ws(char *s);
char *util_skip_ws(char *s);
void util_copy_str(char *dst, size_t dst_sz, const char *src);
void util_sanitize_filename(const char *in, char *out, size_t out_sz);
int util_parse_duration_sec(const char *s);
void util_format_duration_sec(int sec, char *out, size_t out_sz);
void util_html_strip_unescape(const char *in, char *out, size_t out_sz);

/* ---- URL helpers ---- */
bool util_url_extract_host(const char *url, char *host, size_t host_sz, int *port_out, bool *is_https_out);
bool util_url_is_http(const char *url);
bool util_url_unwrap_redirect(const char *raw_url, char *out, size_t out_sz);
bool util_url_resolve(const char *base_url, const char *ref, char *out, size_t out_sz);
void util_url_ext(const char *url, char *out, size_t out_sz);
bool util_url_looks_like_hls(const char *url);
void util_url_decode(const char *in, size_t in_len, char *out, size_t out_sz);
bool util_url_encode(const char *in, char *out, size_t out_sz);
void util_canonical_media_key(const char *raw_url, char *out, size_t out_sz);
void util_episode_bp_key(const char *title, const char *subtitle, char *out, size_t out_sz);
bool util_str_contains_ci(const char *haystack, const char *needle);

/* ---- File helpers ---- */
bool util_mkdir_p(const char *path);
char *util_read_file_alloc(const char *path, size_t *out_len, size_t max_bytes);
bool util_write_file_atomic(const char *path, const void *data, size_t len);
bool util_tf_mounted(void);

/* ---- Minimal self-contained JSON parser (for Xiaoyuzhou __NEXT_DATA__ & v2.x migration) ---- */
typedef enum {
    MJSON_NULL = 0,
    MJSON_BOOL,
    MJSON_NUMBER,
    MJSON_STRING,
    MJSON_ARRAY,
    MJSON_OBJECT
} mjson_type_t;

typedef struct mjson_val mjson_val_t;

struct mjson_val {
    mjson_type_t type;
    bool bool_val;
    double num_val;
    char *str_val;
    char **keys;
    mjson_val_t *items;
    size_t count;
};

mjson_val_t *mjson_parse(const char *json, size_t len);
void mjson_free(mjson_val_t *root);
const mjson_val_t *mjson_get(const mjson_val_t *obj, const char *key);
const char *mjson_str(const mjson_val_t *v);
double mjson_num(const mjson_val_t *v, double defval);
size_t mjson_arr_len(const mjson_val_t *arr);
const mjson_val_t *mjson_arr_get(const mjson_val_t *arr, size_t idx);

#endif /* DISC_PR_UTIL_H */
