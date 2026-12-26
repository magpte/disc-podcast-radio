#include "dyn_libs.h"

#include "app.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t g_dyn_lock = PTHREAD_MUTEX_INITIALIZER;

static dyn_curl_api_t g_curl;
static int g_curl_state; /* 0=unloaded, 1=ok, -1=failed */

static dyn_ssl_api_t g_ssl;
static int g_ssl_state;

static dyn_expat_api_t g_expat;
static int g_expat_state;

static dyn_sqlite_api_t g_sqlite;
static int g_sqlite_state;

static bool load_sym(void *lib, void **dst, const char *name, const char *lib_tag)
{
    *dst = dlsym(lib, name);
    if (!*dst) {
        app_logf("dyn_libs", "%s missing symbol: %s", lib_tag, name);
        return false;
    }
    return true;
}

const dyn_curl_api_t *dyn_curl_get(void)
{
    pthread_mutex_lock(&g_dyn_lock);
    if (g_curl_state != 0) {
        const dyn_curl_api_t *ret = (g_curl_state == 1) ? &g_curl : NULL;
        pthread_mutex_unlock(&g_dyn_lock);
        return ret;
    }

    memset(&g_curl, 0, sizeof(g_curl));
    void *lib = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        app_logf("dyn_libs", "dlopen libcurl.so.4 failed: %s", dlerror());
        g_curl_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    bool ok = true;
    ok = ok && load_sym(lib, (void **)&g_curl.global_init, "curl_global_init", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.easy_init, "curl_easy_init", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.easy_setopt, "curl_easy_setopt", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.easy_perform, "curl_easy_perform", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.easy_cleanup, "curl_easy_cleanup", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.easy_getinfo, "curl_easy_getinfo", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.slist_append, "curl_slist_append", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.slist_free_all, "curl_slist_free_all", "libcurl");
    ok = ok && load_sym(lib, (void **)&g_curl.easy_strerror, "curl_easy_strerror", "libcurl");

    if (!ok) {
        dlclose(lib);
        memset(&g_curl, 0, sizeof(g_curl));
        g_curl_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    g_curl.global_init(DYN_CURL_GLOBAL_DEFAULT);
    g_curl.lib = lib;
    g_curl.loaded = true;
    g_curl_state = 1;
    pthread_mutex_unlock(&g_dyn_lock);
    app_logf("dyn_libs", "Loaded libcurl.so.4");
    return &g_curl;
}

const dyn_ssl_api_t *dyn_ssl_get(void)
{
    pthread_mutex_lock(&g_dyn_lock);
    if (g_ssl_state != 0) {
        const dyn_ssl_api_t *ret = (g_ssl_state == 1) ? &g_ssl : NULL;
        pthread_mutex_unlock(&g_dyn_lock);
        return ret;
    }

    memset(&g_ssl, 0, sizeof(g_ssl));
    const char *loaded_name = "libssl.so.1.1";
    void *lib = dlopen(loaded_name, RTLD_NOW | RTLD_LOCAL);
#ifndef __mips__
    if (!lib) {
        loaded_name = "libssl.so.3";
        lib = dlopen(loaded_name, RTLD_NOW | RTLD_LOCAL);
    }
#endif
    if (!lib) {
        app_logf("dyn_libs", "dlopen libssl failed: %s", dlerror());
        g_ssl_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    bool ok = true;
    ok = ok && load_sym(lib, (void **)&g_ssl.TLS_client_method, "TLS_client_method", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_CTX_new, "SSL_CTX_new", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_CTX_free, "SSL_CTX_free", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_CTX_set_verify, "SSL_CTX_set_verify", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_CTX_set_default_verify_paths, "SSL_CTX_set_default_verify_paths", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_CTX_ctrl, "SSL_CTX_ctrl", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_new, "SSL_new", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_free, "SSL_free", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_set_fd, "SSL_set_fd", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_ctrl, "SSL_ctrl", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_connect, "SSL_connect", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_read, "SSL_read", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_write, "SSL_write", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_shutdown, "SSL_shutdown", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_get_error, "SSL_get_error", loaded_name);
    ok = ok && load_sym(lib, (void **)&g_ssl.SSL_pending, "SSL_pending", loaded_name);

    if (!ok) {
        dlclose(lib);
        memset(&g_ssl, 0, sizeof(g_ssl));
        g_ssl_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    g_ssl.lib = lib;
    g_ssl.loaded = true;
    g_ssl_state = 1;
    pthread_mutex_unlock(&g_dyn_lock);
    app_logf("dyn_libs", "Loaded %s", loaded_name);
    return &g_ssl;
}

const dyn_expat_api_t *dyn_expat_get(void)
{
    pthread_mutex_lock(&g_dyn_lock);
    if (g_expat_state != 0) {
        const dyn_expat_api_t *ret = (g_expat_state == 1) ? &g_expat : NULL;
        pthread_mutex_unlock(&g_dyn_lock);
        return ret;
    }

    memset(&g_expat, 0, sizeof(g_expat));
    void *lib = dlopen("libexpat.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        app_logf("dyn_libs", "dlopen libexpat.so.1 failed: %s", dlerror());
        g_expat_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    bool ok = true;
    ok = ok && load_sym(lib, (void **)&g_expat.XML_ParserCreate, "XML_ParserCreate", "libexpat");
    ok = ok && load_sym(lib, (void **)&g_expat.XML_ParserFree, "XML_ParserFree", "libexpat");
    ok = ok && load_sym(lib, (void **)&g_expat.XML_SetElementHandler, "XML_SetElementHandler", "libexpat");
    ok = ok && load_sym(lib, (void **)&g_expat.XML_SetCharacterDataHandler, "XML_SetCharacterDataHandler", "libexpat");
    ok = ok && load_sym(lib, (void **)&g_expat.XML_SetUserData, "XML_SetUserData", "libexpat");
    ok = ok && load_sym(lib, (void **)&g_expat.XML_Parse, "XML_Parse", "libexpat");
    ok = ok && load_sym(lib, (void **)&g_expat.XML_SetUnknownEncodingHandler, "XML_SetUnknownEncodingHandler", "libexpat");

    if (!ok) {
        dlclose(lib);
        memset(&g_expat, 0, sizeof(g_expat));
        g_expat_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    g_expat.lib = lib;
    g_expat.loaded = true;
    g_expat_state = 1;
    pthread_mutex_unlock(&g_dyn_lock);
    app_logf("dyn_libs", "Loaded libexpat.so.1");
    return &g_expat;
}

const dyn_sqlite_api_t *dyn_sqlite_get(void)
{
    pthread_mutex_lock(&g_dyn_lock);
    if (g_sqlite_state != 0) {
        const dyn_sqlite_api_t *ret = (g_sqlite_state == 1) ? &g_sqlite : NULL;
        pthread_mutex_unlock(&g_dyn_lock);
        return ret;
    }

    memset(&g_sqlite, 0, sizeof(g_sqlite));
    void *lib = dlopen("libsqlite3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        app_logf("dyn_libs", "dlopen libsqlite3.so.0 failed: %s", dlerror());
        g_sqlite_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    bool ok = true;
    ok = ok && load_sym(lib, (void **)&g_sqlite.open_v2, "sqlite3_open_v2", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.close, "sqlite3_close", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.busy_timeout, "sqlite3_busy_timeout", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.prepare_v2, "sqlite3_prepare_v2", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.step, "sqlite3_step", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.finalize, "sqlite3_finalize", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.exec, "sqlite3_exec", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.bind_text, "sqlite3_bind_text", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.bind_int, "sqlite3_bind_int", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.bind_int64, "sqlite3_bind_int64", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.column_text, "sqlite3_column_text", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.column_int, "sqlite3_column_int", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.column_int64, "sqlite3_column_int64", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.reset, "sqlite3_reset", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.clear_bindings, "sqlite3_clear_bindings", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.errmsg, "sqlite3_errmsg", "libsqlite3");
    ok = ok && load_sym(lib, (void **)&g_sqlite.changes, "sqlite3_changes", "libsqlite3");

    if (!ok) {
        dlclose(lib);
        memset(&g_sqlite, 0, sizeof(g_sqlite));
        g_sqlite_state = -1;
        pthread_mutex_unlock(&g_dyn_lock);
        return NULL;
    }

    g_sqlite.lib = lib;
    g_sqlite.loaded = true;
    g_sqlite_state = 1;
    pthread_mutex_unlock(&g_dyn_lock);
    app_logf("dyn_libs", "Loaded libsqlite3.so.0");
    return &g_sqlite;
}

typedef int32_t (*ucnv_convert_fn)(const char *toConverterName,
                                   const char *fromConverterName,
                                   char *target, int32_t targetCapacity,
                                   const char *source, int32_t sourceLength,
                                   int32_t *pErrorCode);

char *dyn_icu_convert_to_utf8(const char *from_charset, const char *src, size_t src_len, size_t *out_len)
{
    if (!from_charset || !from_charset[0] || !src || src_len == 0)
        return NULL;
    if (out_len)
        *out_len = 0;

    void *lib = dlopen("libicuuc.so.65", RTLD_LAZY | RTLD_LOCAL);
    if (!lib)
        return NULL;

    ucnv_convert_fn conv = (ucnv_convert_fn)dlsym(lib, "ucnv_convert_65");
    if (!conv) {
        dlclose(lib);
        return NULL;
    }

    size_t cap = src_len * 3U + 16U;
    if (cap > (16U * 1024U * 1024U)) {
        dlclose(lib);
        return NULL;
    }
    char *dst = malloc(cap);
    if (!dst) {
        dlclose(lib);
        return NULL;
    }

    int32_t err = 0;
    int32_t n = conv("UTF-8", from_charset, dst, (int32_t)(cap - 1), src, (int32_t)src_len, &err);
    /* U_BUFFER_OVERFLOW_ERROR == 15 */
    if (err == 15 && n > 0 && (size_t)n < (16U * 1024U * 1024U)) {
        char *dst2 = realloc(dst, (size_t)n + 1U);
        if (!dst2) {
            free(dst);
            dlclose(lib);
            return NULL;
        }
        dst = dst2;
        err = 0;
        n = conv("UTF-8", from_charset, dst, n, src, (int32_t)src_len, &err);
    }

    dlclose(lib);
    if (err > 0 || n < 0) {
        free(dst);
        return NULL;
    }
    dst[n] = '\0';
    if (out_len)
        *out_len = (size_t)n;
    return dst;
}
