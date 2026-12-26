#ifndef DISC_PR_DYN_LIBS_H
#define DISC_PR_DYN_LIBS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- libcurl.so.4 ABI constants (verified on V2.73 libcurl 7.68.0 & host 8.5.0) ---- */
#define DYN_CURL_GLOBAL_DEFAULT        3L
#define DYN_CURL_IPRESOLVE_V4          1L

#define DYN_CURLE_OK                   0
#define DYN_CURLE_SSL_CONNECT_ERROR    35
#define DYN_CURLE_ABORTED_BY_CALLBACK  42
#define DYN_CURLE_SSL_CACERT_OLD       51
#define DYN_CURLE_SSL_CERTPROBLEM      58
#define DYN_CURLE_PEER_FAILED_VERIFY   60
#define DYN_CURLE_SSL_CACERT_BADFILE   77
#define DYN_CURLE_SSL_ISSUER_ERROR     83

/* LONG options (must cast arg to long) */
#define DYN_CURLOPT_TIMEOUT            13
#define DYN_CURLOPT_LOW_SPEED_LIMIT    19
#define DYN_CURLOPT_LOW_SPEED_TIME     20
#define DYN_CURLOPT_NOPROGRESS         43
#define DYN_CURLOPT_FAILONERROR        45
#define DYN_CURLOPT_FOLLOWLOCATION     52
#define DYN_CURLOPT_SSL_VERIFYPEER     64
#define DYN_CURLOPT_MAXREDIRS          68
#define DYN_CURLOPT_CONNECTTIMEOUT     78
#define DYN_CURLOPT_SSL_VERIFYHOST     81
#define DYN_CURLOPT_NOSIGNAL           99
#define DYN_CURLOPT_IPRESOLVE          113

/* PTR options */
#define DYN_CURLOPT_WRITEDATA          10001
#define DYN_CURLOPT_URL                10002
#define DYN_CURLOPT_RANGE              10007
#define DYN_CURLOPT_USERAGENT          10018
#define DYN_CURLOPT_HTTPHEADER         10023
#define DYN_CURLOPT_HEADERDATA         10029
#define DYN_CURLOPT_XFERINFODATA       10057
#define DYN_CURLOPT_CAPATH             10097
#define DYN_CURLOPT_ACCEPT_ENCODING    10102

/* FUNCTIONPOINT options */
#define DYN_CURLOPT_WRITEFUNCTION      20011
#define DYN_CURLOPT_HEADERFUNCTION     20079
#define DYN_CURLOPT_XFERINFOFUNCTION   20219

/* OFF_T options (must cast arg to int64_t on 32-bit MIPS o32!) */
#define DYN_CURLOPT_RESUME_FROM_LARGE  30116
#define DYN_CURLOPT_MAX_RECV_SPEED_LARGE 30146

/* CURLINFO codes */
#define DYN_CURLINFO_EFFECTIVE_URL     0x100001
#define DYN_CURLINFO_CONTENT_TYPE      0x100012
#define DYN_CURLINFO_RESPONSE_CODE     0x200002

typedef size_t (*dyn_curl_write_cb)(char *ptr, size_t size, size_t nmemb, void *userdata);
typedef size_t (*dyn_curl_header_cb)(char *buf, size_t size, size_t nitems, void *userdata);
typedef int (*dyn_curl_xferinfo_cb)(void *clientp, int64_t dltotal, int64_t dlnow,
                                    int64_t ultotal, int64_t ulnow);

typedef struct {
    void *lib;
    bool loaded;
    int (*global_init)(long flags);
    void *(*easy_init)(void);
    int (*easy_setopt)(void *curl, int option, ...);
    int (*easy_perform)(void *curl);
    void (*easy_cleanup)(void *curl);
    int (*easy_getinfo)(void *curl, int info, ...);
    void *(*slist_append)(void *list, const char *str);
    void (*slist_free_all)(void *list);
    const char *(*easy_strerror)(int code);
} dyn_curl_api_t;

static inline int dyn_curl_setopt_long(const dyn_curl_api_t *c, void *h, int opt, long val)
{
    return c->easy_setopt(h, opt, val);
}

static inline int dyn_curl_setopt_off(const dyn_curl_api_t *c, void *h, int opt, int64_t val)
{
    return c->easy_setopt(h, opt, val);
}

static inline int dyn_curl_setopt_ptr(const dyn_curl_api_t *c, void *h, int opt, const void *val)
{
    return c->easy_setopt(h, opt, val);
}

static inline int dyn_curl_setopt_fn(const dyn_curl_api_t *c, void *h, int opt, void *fn)
{
    return c->easy_setopt(h, opt, fn);
}

static inline bool dyn_curl_is_ssl_error(int code)
{
    return code == DYN_CURLE_SSL_CONNECT_ERROR ||
           code == DYN_CURLE_SSL_CACERT_OLD ||
           code == DYN_CURLE_SSL_CERTPROBLEM ||
           code == DYN_CURLE_PEER_FAILED_VERIFY ||
           code == DYN_CURLE_SSL_CACERT_BADFILE ||
           code == DYN_CURLE_SSL_ISSUER_ERROR;
}

/* ---- libssl ABI constants (verified on V2.73 libssl.so.1.1 & host libssl.so.3) ---- */
#define DYN_SSL_VERIFY_NONE            0
#define DYN_SSL_VERIFY_PEER            1
#define DYN_SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define DYN_TLSEXT_NAMETYPE_host_name  0
#define DYN_SSL_CTRL_SET_MIN_PROTO_VERSION 123
#define DYN_TLS1_VERSION               0x0301
#define DYN_SSL_ERROR_NONE             0
#define DYN_SSL_ERROR_SSL              1
#define DYN_SSL_ERROR_WANT_READ        2
#define DYN_SSL_ERROR_WANT_WRITE       3
#define DYN_SSL_ERROR_SYSCALL          5
#define DYN_SSL_ERROR_ZERO_RETURN      6

typedef struct {
    void *lib;
    bool loaded;
    const void *(*TLS_client_method)(void);
    void *(*SSL_CTX_new)(const void *method);
    void (*SSL_CTX_free)(void *ctx);
    void (*SSL_CTX_set_verify)(void *ctx, int mode, void *callback);
    int (*SSL_CTX_set_default_verify_paths)(void *ctx);
    long (*SSL_CTX_ctrl)(void *ctx, int cmd, long larg, void *parg);
    void *(*SSL_new)(void *ctx);
    void (*SSL_free)(void *ssl);
    int (*SSL_set_fd)(void *ssl, int fd);
    long (*SSL_ctrl)(void *ssl, int cmd, long larg, void *parg);
    int (*SSL_connect)(void *ssl);
    int (*SSL_read)(void *ssl, void *buf, int num);
    int (*SSL_write)(void *ssl, const void *buf, int num);
    int (*SSL_shutdown)(void *ssl);
    int (*SSL_get_error)(const void *ssl, int ret);
    int (*SSL_pending)(const void *ssl);
} dyn_ssl_api_t;

/* ---- libexpat.so.1 ABI ---- */
#define DYN_XML_STATUS_ERROR           0
#define DYN_XML_STATUS_OK              1

typedef struct {
    int map[256];
    void *data;
    int (*convert)(void *data, const char *s);
    void (*release)(void *data);
} dyn_xml_encoding_t;

typedef void (*dyn_xml_start_cb)(void *userData, const char *name, const char **atts);
typedef void (*dyn_xml_end_cb)(void *userData, const char *name);
typedef void (*dyn_xml_cdata_cb)(void *userData, const char *s, int len);
typedef int (*dyn_xml_unknown_enc_cb)(void *handlerData, const char *name, dyn_xml_encoding_t *info);

typedef struct {
    void *lib;
    bool loaded;
    void *(*XML_ParserCreate)(const char *encoding);
    void (*XML_ParserFree)(void *parser);
    void (*XML_SetElementHandler)(void *parser, dyn_xml_start_cb start, dyn_xml_end_cb end);
    void (*XML_SetCharacterDataHandler)(void *parser, dyn_xml_cdata_cb handler);
    void (*XML_SetUserData)(void *parser, void *userData);
    int (*XML_Parse)(void *parser, const char *s, int len, int isFinal);
    void (*XML_SetUnknownEncodingHandler)(void *parser, dyn_xml_unknown_enc_cb handler, void *data);
} dyn_expat_api_t;

/* ---- libsqlite3.so.0 ABI ---- */
#define DYN_SQLITE_OK                  0
#define DYN_SQLITE_ROW                 100
#define DYN_SQLITE_DONE                101
#define DYN_SQLITE_OPEN_READWRITE      0x00000002
#define DYN_SQLITE_OPEN_CREATE         0x00000004
#define DYN_SQLITE_OPEN_FULLMUTEX      0x00010000
#define DYN_SQLITE_TRANSIENT           ((void (*)(void *))-1)

typedef struct sqlite3 dyn_sqlite3_t;
typedef struct sqlite3_stmt dyn_sqlite3_stmt_t;

typedef struct {
    void *lib;
    bool loaded;
    int (*open_v2)(const char *filename, dyn_sqlite3_t **ppDb, int flags, const char *zVfs);
    int (*close)(dyn_sqlite3_t *db);
    int (*busy_timeout)(dyn_sqlite3_t *db, int ms);
    int (*prepare_v2)(dyn_sqlite3_t *db, const char *zSql, int nByte,
                      dyn_sqlite3_stmt_t **ppStmt, const char **pzTail);
    int (*step)(dyn_sqlite3_stmt_t *stmt);
    int (*finalize)(dyn_sqlite3_stmt_t *stmt);
    int (*exec)(dyn_sqlite3_t *db, const char *sql,
                int (*callback)(void *, int, char **, char **), void *arg, char **errmsg);
    int (*bind_text)(dyn_sqlite3_stmt_t *stmt, int idx, const char *val, int n, void (*destructor)(void *));
    int (*bind_int)(dyn_sqlite3_stmt_t *stmt, int idx, int val);
    int (*bind_int64)(dyn_sqlite3_stmt_t *stmt, int idx, int64_t val);
    const unsigned char *(*column_text)(dyn_sqlite3_stmt_t *stmt, int col);
    int (*column_int)(dyn_sqlite3_stmt_t *stmt, int col);
    int64_t (*column_int64)(dyn_sqlite3_stmt_t *stmt, int col);
    int (*reset)(dyn_sqlite3_stmt_t *stmt);
    int (*clear_bindings)(dyn_sqlite3_stmt_t *stmt);
    const char *(*errmsg)(dyn_sqlite3_t *db);
    int (*changes)(dyn_sqlite3_t *db);
} dyn_sqlite_api_t;

/* Lazy accessors (thread-safe, dlopen once on first call). */
const dyn_curl_api_t *dyn_curl_get(void);
const dyn_ssl_api_t *dyn_ssl_get(void);
const dyn_expat_api_t *dyn_expat_get(void);
const dyn_sqlite_api_t *dyn_sqlite_get(void);

/* One-shot charset transcode via lazily loaded & immediately closed libicuuc.so.65.
 * Returns malloc'd UTF-8 NUL-terminated buffer or NULL if unavailable/failed. */
char *dyn_icu_convert_to_utf8(const char *from_charset, const char *src, size_t src_len, size_t *out_len);

#endif /* DISC_PR_DYN_LIBS_H */
