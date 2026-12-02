#include "http.h"
#include "log.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define MAX_HOPS    10
#define USER_AGENT  "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"
#define HDR_MAX     (64 * 1024)

/* ---------------------------------------------------------------- parsing (both builds) */

int http_header(const char *headers, size_t len, const char *name, char *out, size_t n)
{
    size_t nlen = strlen(name), i = 0;
    if (n == 0) return 0;
    out[0] = 0;
    while (i < len) {
        size_t end = i;
        while (end < len && headers[end] != '\n') end++;
        if (end - i > nlen && strncasecmp(headers + i, name, nlen) == 0 && headers[i + nlen] == ':') {
            size_t v = i + nlen + 1, e = end;
            while (v < e && (headers[v] == ' ' || headers[v] == '\t')) v++;
            while (e > v && (headers[e - 1] == '\r' || headers[e - 1] == ' ' || headers[e - 1] == '\t')) e--;
            size_t k = e - v < n - 1 ? e - v : n - 1;
            memcpy(out, headers + v, k);
            out[k] = 0;
            return 1;
        }
        i = end + 1;
    }
    return 0;
}

int http_content_range(const char *value, long long *start, long long *end, long long *total)
{
    const char *p = value;
    char *q;
    *start = *end = *total = -1;
    while (*p == ' ') p++;
    if (strncasecmp(p, "bytes", 5) != 0) return 0;
    p += 5;
    while (*p == ' ') p++;
    if (*p == '*') {
        p++;
    } else {
        if (!isdigit((unsigned char)*p)) return 0;
        *start = strtoll(p, &q, 10);
        if (*q != '-' || !isdigit((unsigned char)q[1])) return 0;
        *end = strtoll(q + 1, &q, 10);
        p = q;
        if (*end < *start) return 0;
    }
    if (*p != '/') return 0;
    p++;
    if (*p == '*') return *start >= 0;
    if (!isdigit((unsigned char)*p)) return 0;
    *total = strtoll(p, &q, 10);
    return 1;
}

/* Length of "scheme://host[:port]", or 0 when url has no scheme */
static size_t origin_len(const char *url)
{
    const char *s = strstr(url, "://");
    if (!s || s == url) return 0;
    for (const char *c = url; c < s; c++)
        if (!isalpha((unsigned char)*c)) return 0;
    s += 3;
    return (size_t)(s - url) + strcspn(s, "/?#");
}

int http_url_resolve(const char *base, const char *location, char *out, size_t n)
{
    size_t olen = origin_len(base);
    int k;
    if (origin_len(location) > 0) {
        k = snprintf(out, n, "%s", location);
    } else if (olen == 0) {
        return 0;
    } else if (location[0] == '/' && location[1] == '/') {
        k = snprintf(out, n, "%.*s%s", (int)(strstr(base, "://") - base + 1), base, location);
    } else if (location[0] == '/') {
        k = snprintf(out, n, "%.*s%s", (int)olen, base, location);
    } else {
        size_t path_end = olen + strcspn(base + olen, "?#"), dir_end = olen;
        for (size_t i = olen; i < path_end; i++)
            if (base[i] == '/') dir_end = i + 1;
        if (dir_end == olen) k = snprintf(out, n, "%.*s/%s", (int)olen, base, location);
        else k = snprintf(out, n, "%.*s%s", (int)dir_end, base, location);
    }
    return k > 0 && (size_t)k < n;
}

void http_url_for_log(const char *url, char *out, size_t n)
{
    size_t k = strcspn(url, "?#");
    if (n) snprintf(out, n, "%.*s%s", (int)k, url, url[k] ? " (+query)" : "");
}

/* strcasestr, which is not in every libc */
static const char *find_ci(const char *s, const char *word)
{
    size_t n = strlen(word);
    for (; *s; s++)
        if (strncasecmp(s, word, n) == 0) return s;
    return NULL;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decodes in[0..len) into out */
static void pct_decode(const char *in, size_t len, char *out, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < n; i++) {
        if (in[i] == '%' && i + 2 < len && hexval(in[i + 1]) >= 0 && hexval(in[i + 2]) >= 0) {
            out[o++] = (char)(hexval(in[i + 1]) * 16 + hexval(in[i + 2]));
            i += 2;
        } else {
            out[o++] = in[i];
        }
    }
    if (n) out[o] = 0;
}

int http_disposition_name(const char *value, char *out, size_t n)
{
    const char *p;
    out[0] = 0;
    /* filename*=UTF-8''name%20here */
    for (p = value; (p = find_ci(p, "filename*=")) != NULL; p++) {
        const char *v = p + 10, *q = strstr(v, "''");
        if (!q) break;
        q += 2;
        size_t len = strcspn(q, "; \t");
        pct_decode(q, len, out, n);
        if (out[0]) return 1;
    }
    for (p = value; (p = find_ci(p, "filename=")) != NULL; p++) {
        if (p > value && p[-1] == '*') continue;
        const char *v = p + 9;
        size_t o = 0;
        if (*v == '"') {
            for (v++; *v && *v != '"' && o + 1 < n; v++) {
                if (*v == '\\' && v[1]) v++;
                out[o++] = *v;
            }
        } else {
            size_t len = strcspn(v, "; \t");
            for (size_t i = 0; i < len && o + 1 < n; i++) out[o++] = v[i];
        }
        out[o] = 0;
        if (out[0]) return 1;
    }
    return 0;
}

int http_url_name(const char *url, char *out, size_t n)
{
    size_t o = origin_len(url);
    size_t end = o + strcspn(url + o, "?#"), start = end;
    while (start > o && url[start - 1] != '/') start--;
    pct_decode(url + start, end - start, out, n);
    return out[0] != 0;
}

/* The host[:port] of a URL, for errors and logs */
static void url_host(const char *url, char *out, size_t n)
{
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    snprintf(out, n, "%.*s", (int)strcspn(s, "/?#"), s);
}

/* True if host_a and host_b share the same base domain (allows CDN subdomain redirects to keep cookies). */
static int same_site_host(const char *a, const char *b)
{
    if (strcasecmp(a, b) == 0) return 1;
    const char *da = strchr(a, '.');
    const char *db = strchr(b, '.');
    if (!da || !db) return 0;
    const char *ra = strrchr(a, '.');
    const char *rb = strrchr(b, '.');
    if (!ra || !rb) return 0;
    const char *pa = ra;
    while (pa > a && pa[-1] != '.') pa--;
    const char *pb = rb;
    while (pb > b && pb[-1] != '.') pb--;
    return strcasecmp(pa, pb) == 0;
}

/* Fills info from a 2xx response's headers */
static void read_info(const char *hdrs, size_t len, http_info_t *info)
{
    char v[512];
    if (http_header(hdrs, len, "Content-Length", v, sizeof(v))) info->length = strtoll(v, NULL, 10);
    if (http_header(hdrs, len, "Content-Range", v, sizeof(v))) {
        long long s, e, t;
        if (http_content_range(v, &s, &e, &t)) {
            info->range_start = s;
            info->range_total = t;
        }
    }
    http_header(hdrs, len, "ETag", info->etag, sizeof(info->etag));
    http_header(hdrs, len, "Last-Modified", info->last_modified, sizeof(info->last_modified));
    http_header(hdrs, len, "Content-Type", info->content_type, sizeof(info->content_type));
    http_header(hdrs, len, "hx-redirect", info->hx_redirect, sizeof(info->hx_redirect));
    if (http_header(hdrs, len, "Content-Disposition", v, sizeof(v)))
        http_disposition_name(v, info->filename, sizeof(info->filename));
}

/* ---------------------------------------------------------------- PS5: libSceHttp */

#ifdef __PROSPERO__

#include "certs_pem.h"  /* generated from certs/mozilla-roots.pem by tools/embed_web.py */

int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
int sceSslInit(size_t pool_size);
int sceHttpInit(int net_pool, int ssl_ctx, size_t pool_size);
int sceHttpCreateTemplate(int http_ctx, const char *user_agent, int http_ver, int auto_proxy);
int sceHttpDeleteTemplate(int tmpl);
int sceHttpCreateConnectionWithURL(int tmpl, const char *url, int keepalive);
int sceHttpDeleteConnection(int conn);
int sceHttpCreateRequestWithURL2(int conn, const char *method, const char *url, uint64_t content_length);
int sceHttpDeleteRequest(int req);
int sceHttpAbortRequest(int req);
int sceHttpAddRequestHeader(int id, const char *name, const char *value, uint32_t mode);
int sceHttpSendRequest(int req, const void *data, size_t size);
int sceHttpGetStatusCode(int req, int *status);
int sceHttpGetAllResponseHeaders(int req, char **headers, size_t *size);
int sceHttpReadData(int req, void *data, size_t size);
int sceHttpSetAutoRedirect(int id, int enable);
int sceHttpSetConnectTimeOut(int id, uint32_t usec);
int sceHttpSetRecvTimeOut(int id, uint32_t usec);
int sceHttpSetSendTimeOut(int id, uint32_t usec);
int sceHttpSetResolveTimeOut(int id, uint32_t usec);
int sceHttpSetResponseHeaderMaxSize(int id, size_t size);
int sceHttpsGetSslError(int req, int *err, uint32_t *detail);
typedef int (*https_cb_t)(int ssl_ctx, unsigned int verify_err, void *const certs[], int cert_num, void *arg);
int sceHttpsSetSslCallback(int id, https_cb_t cb, void *arg);
typedef struct {
    const char *ptr;
    size_t size;
} ssl_data_t;
int sceHttpsLoadCert(int http_ctx, int ca_num, const ssl_data_t **ca_list, const ssl_data_t *cert,
                     const ssl_data_t *key);
typedef struct {
    void **certs;
    int num;
    char pad[32];
} ca_list_t;
int sceHttpsGetCaList(int http_ctx, ca_list_t *list);
typedef struct {
    size_t pool_size, max_inuse, cur_inuse;
    int32_t reserved;
    char pad[64];
} pool_stats_t;
int sceHttpGetMemoryPoolStats(int http_ctx, pool_stats_t *st);
int sceSslGetMemoryPoolStats(int ssl_ctx, pool_stats_t *st);
int sceHttpsFreeCaList(int http_ctx, ca_list_t *list);

#include <sys/socket.h>

#define HTTP_VER_1_1      2
#define HEADER_OVERWRITE  0
#define NET_POOL   (256 * 1024)
#define SSL_POOL   (16 * 1024 * 1024)
#define HTTP_POOL  (8 * 1024 * 1024)

struct http_conn {
    int tmpl, conn, req;
    int status;
    const char *hdrs;
    size_t hdr_len;
};

static int g_http_ctx = -1;
static int g_ssl_ctx = -1;
static int g_roots = -1;
static int g_roots_der_tried;
static pthread_mutex_t g_roots_lock = PTHREAD_MUTEX_INITIALIZER;

/* Ask for 1 MB receive buffer; if the kernel caps at 512 KB it grants the max it allows. */
#define RCVBUF_WANT  (1024 * 1024)

static int g_rcvbuf_logs;

static void raise_rcvbuf(void)
{
    int found = 0, raised = 0, before = 0, after = 0;
    for (int fd = 3; fd < 1024; fd++) {
        int type = 0, cur = 0;
        socklen_t len = sizeof(type);
        struct sockaddr_storage peer;
        socklen_t plen = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_STREAM) continue;
        if (getpeername(fd, (struct sockaddr *)&peer, &plen) != 0) continue;
        found++;
        len = sizeof(cur);
        if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &cur, &len) != 0 || cur >= RCVBUF_WANT) continue;
        int want = RCVBUF_WANT;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want)) != 0) {
            want = 512 * 1024;
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want));
        }
        int now = 0;
        len = sizeof(now);
        getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &now, &len);
        if (now > cur) raised++;
        before = cur;
        after = now;
    }
    if (g_rcvbuf_logs < 4) {
        g_rcvbuf_logs++;
        log_line("http: receive buffers: %d connected socket(s), %d raised (last %d KB -> %d KB)", found, raised,
                 before / 1024, after / 1024);
    }
}

static int accept_any(int ssl_ctx, unsigned int verify_err, void *const certs[], int cert_num, void *arg)
{
    (void)ssl_ctx;
    (void)verify_err;
    (void)certs;
    (void)cert_num;
    (void)arg;
    return 0;
}

typedef struct {
    ssl_data_t *items;
    const ssl_data_t **ptrs;
    char *pool;
    int count;
} cert_set_t;

static int b64(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int cert_set_build(cert_set_t *s, int der)
{
    static const char begin[] = "-----BEGIN CERTIFICATE-----", end_mark[] = "-----END CERTIFICATE-----";
    const char *p = CERTS_PEM;
    int count = 0;
    for (const char *q = p; (q = strstr(q, begin)) != NULL; q++) count++;
    memset(s, 0, sizeof(*s));
    s->items = calloc((size_t)count, sizeof(*s->items));
    s->ptrs = calloc((size_t)count, sizeof(*s->ptrs));
    s->pool = malloc(CERTS_PEM_LEN + (size_t)count + 1);
    if (!s->items || !s->ptrs || !s->pool) return 0;
    char *o = s->pool;
    for (const char *b; (b = strstr(p, begin)) != NULL && s->count < count;) {
        const char *e = strstr(b, end_mark);
        if (!e) break;
        e += sizeof(end_mark) - 1;
        ssl_data_t *it = &s->items[s->count];
        it->ptr = o;
        if (!der) {
            memcpy(o, b, (size_t)(e - b));
            o += e - b;
            *o++ = '\n';
            it->size = (size_t)(o - it->ptr);
            *o++ = 0;
        } else {
            unsigned acc = 0;
            int bits = 0;
            for (const char *c = b + sizeof(begin) - 1; c < e - (sizeof(end_mark) - 1); c++) {
                int v = b64(*c);
                if (v < 0) continue;
                acc = (acc << 6) | (unsigned)v;
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    *o++ = (char)((acc >> bits) & 0xFF);
                }
            }
            it->size = (size_t)(o - it->ptr);
        }
        s->ptrs[s->count] = it;
        s->count++;
        p = e;
    }
    return s->count > 0;
}

static void cert_set_free(cert_set_t *s)
{
    free(s->items);
    free(s->ptrs);
    free(s->pool);
}

static int ca_list_count(void)
{
    ca_list_t list;
    memset(&list, 0, sizeof(list));
    if (sceHttpsGetCaList(g_http_ctx, &list) != 0) return -1;
    int n = list.num;
    sceHttpsFreeCaList(g_http_ctx, &list);
    return n;
}

static int load_roots(int der)
{
    cert_set_t s;
    const char *fmt = der ? "DER" : "PEM";
    if (!cert_set_build(&s, der)) {
        log_line("http: could not prepare the %s roots", fmt);
        cert_set_free(&s);
        return 0;
    }
    int r = sceHttpsLoadCert(g_http_ctx, s.count, s.ptrs, NULL, NULL);
    int loaded = 0;
    if (r == 0) {
        loaded = s.count;
        log_line("http: %d roots loaded as %s in one call", s.count, fmt);
    } else {
        int first_err = 0;
        for (int i = 0; i < s.count; i++) {
            int ri = sceHttpsLoadCert(g_http_ctx, 1, &s.ptrs[i], NULL, NULL);
            if (ri == 0) loaded++;
            else if (!first_err) first_err = ri;
        }
        log_line("http: loading the %d %s roots in one call failed (0x%08x); one by one: %d loaded, first error 0x%08x",
                 s.count, fmt, (unsigned)r, loaded, (unsigned)first_err);
    }
    log_line("http: the library now lists %d CA certificate(s)", ca_list_count());
    cert_set_free(&s);
    return loaded;
}

int http_init(void)
{
    int r = sceNetInit();
    if (r < 0) log_line("http: sceNetInit 0x%08x", (unsigned)r);
    int net = sceNetPoolCreate("ps5dm", NET_POOL, 0);
    if (net < 0) {
        log_line("http: sceNetPoolCreate failed 0x%08x", (unsigned)net);
        return 0;
    }
    g_ssl_ctx = sceSslInit(SSL_POOL);
    if (g_ssl_ctx < 0) {
        log_line("http: sceSslInit(%d MB) failed 0x%08x, trying 4 MB", SSL_POOL >> 20, (unsigned)g_ssl_ctx);
        g_ssl_ctx = sceSslInit(4 * 1024 * 1024);
    }
    if (g_ssl_ctx < 0) {
        log_line("http: sceSslInit failed 0x%08x", (unsigned)g_ssl_ctx);
        return 0;
    }
    g_http_ctx = sceHttpInit(net, g_ssl_ctx, HTTP_POOL);
    if (g_http_ctx < 0) {
        log_line("http: sceHttpInit failed 0x%08x", (unsigned)g_http_ctx);
        return 0;
    }
    log_line("http: library ready (context %d); system CA list: %d", g_http_ctx, ca_list_count());
    int n = load_roots(0);
    if (n == 0) {
        n = load_roots(1);
        g_roots_der_tried = 1;
    }
    g_roots = n > 0 ? n : -1;
    return 1;
}

int http_roots_loaded(void)
{
    return g_roots;
}

void http_log_pools(void)
{
    pool_stats_t h, s;
    memset(&h, 0, sizeof(h));
    memset(&s, 0, sizeof(s));
    sceHttpGetMemoryPoolStats(g_http_ctx, &h);
    sceSslGetMemoryPoolStats(g_ssl_ctx, &s);
    log_line("http: pools used at most: http %zu of %zu KB, ssl %zu of %zu KB", h.max_inuse / 1024, h.pool_size / 1024,
             s.max_inuse / 1024, s.pool_size / 1024);
}

static void conn_free(http_conn_t *c)
{
    if (c->req >= 0) sceHttpDeleteRequest(c->req);
    if (c->conn >= 0) sceHttpDeleteConnection(c->conn);
    if (c->tmpl >= 0) sceHttpDeleteTemplate(c->tmpl);
    free(c);
}

static http_conn_t *open_once(const char *method, const char *url, const char *range, const char *post_body,
                              const char *post_ctype, int insecure, const http_req_opts_t *opts, int send_creds,
                              http_info_t *info)
{
    http_conn_t *c = calloc(1, sizeof(*c));
    char host[256];
    int r;
    if (!c) {
        snprintf(info->error, sizeof(info->error), "out of memory");
        return NULL;
    }
    url_host(url, host, sizeof(host));
    c->conn = c->req = -1;
    const char *ua = (opts && opts->user_agent[0]) ? opts->user_agent : USER_AGENT;
    c->tmpl = sceHttpCreateTemplate(g_http_ctx, ua, HTTP_VER_1_1, 0);
    if (c->tmpl < 0) {
        snprintf(info->error, sizeof(info->error), "the HTTP library refused a new request (0x%08x)", (unsigned)c->tmpl);
        free(c);
        return NULL;
    }
    sceHttpSetResolveTimeOut(c->tmpl, 15 * 1000000);
    sceHttpSetConnectTimeOut(c->tmpl, 20 * 1000000);
    sceHttpSetSendTimeOut(c->tmpl, 20 * 1000000);
    sceHttpSetRecvTimeOut(c->tmpl, 30 * 1000000);
    sceHttpSetAutoRedirect(c->tmpl, 0);
    sceHttpSetResponseHeaderMaxSize(c->tmpl, HDR_MAX);
    if (insecure) sceHttpsSetSslCallback(c->tmpl, accept_any, NULL);
    c->conn = sceHttpCreateConnectionWithURL(c->tmpl, url, 1);
    if (c->conn < 0) {
        snprintf(info->error, sizeof(info->error), "bad URL or no connection slot (0x%08x)", (unsigned)c->conn);
        conn_free(c);
        return NULL;
    }
    size_t body_len = post_body ? strlen(post_body) : 0;
    c->req = sceHttpCreateRequestWithURL2(c->conn, method, url, (uint64_t)body_len);
    if (c->req < 0) {
        snprintf(info->error, sizeof(info->error), "the HTTP library refused the request (0x%08x)", (unsigned)c->req);
        conn_free(c);
        return NULL;
    }
    sceHttpAddRequestHeader(c->req, "Accept", "*/*", HEADER_OVERWRITE);
    if (range) sceHttpAddRequestHeader(c->req, "Range", range, HEADER_OVERWRITE);
    if (post_ctype && post_ctype[0]) sceHttpAddRequestHeader(c->req, "Content-Type", post_ctype, HEADER_OVERWRITE);
    if (opts) {
        if (opts->referer[0]) sceHttpAddRequestHeader(c->req, "Referer", opts->referer, HEADER_OVERWRITE);
        if (send_creds && opts->cookie[0]) sceHttpAddRequestHeader(c->req, "Cookie", opts->cookie, HEADER_OVERWRITE);
        if (send_creds && opts->auth[0]) sceHttpAddRequestHeader(c->req, "Authorization", opts->auth, HEADER_OVERWRITE);
        if (opts->extra_name[0] && opts->extra_val[0])
            sceHttpAddRequestHeader(c->req, opts->extra_name, opts->extra_val, HEADER_OVERWRITE);
    }
    r = sceHttpSendRequest(c->req, body_len ? post_body : NULL, body_len);
    if (r < 0) {
        int ssl_err = 0;
        uint32_t detail = 0;
        if (sceHttpsGetSslError(c->req, &ssl_err, &detail) == 0 && (ssl_err || detail)) {
            info->cert_error = (detail & 0x3E) != 0;
            snprintf(info->error, sizeof(info->error), "%s: %s (ssl 0x%08x, detail 0x%x)", host,
                     info->cert_error ? "certificate not trusted" : "secure connection failed", (unsigned)ssl_err,
                     (unsigned)detail);
        } else {
            snprintf(info->error, sizeof(info->error), "%s: no answer (0x%08x)", host, (unsigned)r);
        }
        conn_free(c);
        return NULL;
    }
    raise_rcvbuf();
    r = sceHttpGetStatusCode(c->req, &c->status);
    if (r < 0) {
        snprintf(info->error, sizeof(info->error), "%s: bad answer (0x%08x)", host, (unsigned)r);
        conn_free(c);
        return NULL;
    }
    char *h = NULL;
    size_t hl = 0;
    if (sceHttpGetAllResponseHeaders(c->req, &h, &hl) == 0 && h) {
        c->hdrs = h;
        c->hdr_len = hl;
    } else {
        c->hdrs = "";
        c->hdr_len = 0;
    }
    return c;
}

int http_read(http_conn_t *c, void *buf, size_t n)
{
    int r = sceHttpReadData(c->req, buf, n);
    return r < 0 ? -1 : r;
}

void http_abort(http_conn_t *c)
{
    if (c && c->req >= 0) sceHttpAbortRequest(c->req);
}

void http_close(http_conn_t *c)
{
    if (c) conn_free(c);
}

static int retry_with_der(void)
{
    int again = 0;
    pthread_mutex_lock(&g_roots_lock);
    if (!g_roots_der_tried) {
        g_roots_der_tried = 1;
        log_line("http: a certificate was not trusted with the PEM roots; loading them as DER too");
        int n = load_roots(1);
        if (n > 0 && g_roots < 0) g_roots = n;
        again = n > 0;
    }
    pthread_mutex_unlock(&g_roots_lock);
    return again;
}

#else /* ---------------------------------------------------------------- host: plain sockets, HTTP only */

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

struct http_conn {
    int fd;
    int status;
    char *buf;
    size_t hdr_len;
    const char *hdrs;
    size_t body_off, body_len;
    long long remaining;
};

int http_init(void)
{
    return 1;
}

int http_roots_loaded(void)
{
    return 0;
}

void http_log_pools(void)
{
}

static void conn_free(http_conn_t *c)
{
    if (c->fd >= 0) close(c->fd);
    free(c->buf);
    free(c);
}

static http_conn_t *open_once(const char *method, const char *url, const char *range, const char *post_body,
                              const char *post_ctype, int insecure, const http_req_opts_t *opts, int send_creds,
                              http_info_t *info)
{
    char host[256], port[8] = "80";
    (void)insecure;
    if (strncmp(url, "http://", 7) != 0) {
        snprintf(info->error, sizeof(info->error), "the PC build speaks plain HTTP only");
        return NULL;
    }
    const char *h = url + 7;
    size_t hl = strcspn(h, "/?#");
    const char *path = h + hl;
    snprintf(host, sizeof(host), "%.*s", (int)hl, h);
    char *colon = strchr(host, ':');
    if (colon) {
        snprintf(port, sizeof(port), "%s", colon + 1);
        *colon = 0;
    }
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &ai) != 0 || !ai) {
        snprintf(info->error, sizeof(info->error), "%s: name not found", host);
        return NULL;
    }
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    struct timeval tv = { 10, 0 };
    if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (fd < 0 || connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
        snprintf(info->error, sizeof(info->error), "%s: no connection (%s)", host, strerror(errno));
        if (fd >= 0) close(fd);
        freeaddrinfo(ai);
        return NULL;
    }
    freeaddrinfo(ai);

    size_t body_len = post_body ? strlen(post_body) : 0;
    size_t req_cap = HTTP_URL_MAX + 3072 + body_len;
    char *req = malloc(req_cap);
    if (!req) {
        close(fd);
        snprintf(info->error, sizeof(info->error), "out of memory");
        return NULL;
    }
    const char *ua = (opts && opts->user_agent[0]) ? opts->user_agent : USER_AGENT;
    int n = snprintf(req, req_cap, "%s %s%s HTTP/1.1\r\nHost: %.*s\r\nUser-Agent: %s\r\nAccept: */*\r\n", method,
                     *path == '/' ? "" : "/", path, (int)hl, h, ua);
    if (range) n += snprintf(req + n, req_cap - (size_t)n, "Range: %s\r\n", range);
    if (post_ctype && post_ctype[0])
        n += snprintf(req + n, req_cap - (size_t)n, "Content-Type: %s\r\n", post_ctype);
    if (body_len > 0) n += snprintf(req + n, req_cap - (size_t)n, "Content-Length: %zu\r\n", body_len);
    if (opts) {
        if (opts->referer[0]) n += snprintf(req + n, req_cap - (size_t)n, "Referer: %s\r\n", opts->referer);
        if (send_creds && opts->cookie[0]) n += snprintf(req + n, req_cap - (size_t)n, "Cookie: %s\r\n", opts->cookie);
        if (send_creds && opts->auth[0])
            n += snprintf(req + n, req_cap - (size_t)n, "Authorization: %s\r\n", opts->auth);
        if (opts->extra_name[0] && opts->extra_val[0])
            n += snprintf(req + n, req_cap - (size_t)n, "%s: %s\r\n", opts->extra_name, opts->extra_val);
    }
    n += snprintf(req + n, req_cap - (size_t)n, "Connection: close\r\n\r\n");
    if (body_len > 0) {
        memcpy(req + n, post_body, body_len);
        n += (int)body_len;
    }
    ssize_t sent = send(fd, req, (size_t)n, 0);
    free(req);
    if (sent != n) {
        snprintf(info->error, sizeof(info->error), "%s: send failed", host);
        close(fd);
        return NULL;
    }
    http_conn_t *c = calloc(1, sizeof(*c));
    if (c) c->buf = malloc(HDR_MAX + 1);
    if (!c || !c->buf) {
        free(c);
        close(fd);
        snprintf(info->error, sizeof(info->error), "out of memory");
        return NULL;
    }
    c->fd = fd;
    size_t got = 0;
    char *end = NULL;
    while (got < HDR_MAX) {
        ssize_t r = recv(fd, c->buf + got, HDR_MAX - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
        c->buf[got] = 0;
        if ((end = strstr(c->buf, "\r\n\r\n")) != NULL) break;
    }
    if (!end || sscanf(c->buf, "HTTP/%*s %d", &c->status) != 1) {
        snprintf(info->error, sizeof(info->error), "%s: %s", host, got ? "bad answer" : "connection closed");
        conn_free(c);
        return NULL;
    }
    c->hdrs = c->buf;
    c->hdr_len = (size_t)(end - c->buf) + 2;
    c->body_off = (size_t)(end - c->buf) + 4;
    c->body_len = got - c->body_off;
    char v[64];
    c->remaining = http_header(c->hdrs, c->hdr_len, "Content-Length", v, sizeof(v)) ? strtoll(v, NULL, 10) : -1;
    return c;
}

int http_read(http_conn_t *c, void *buf, size_t n)
{
    if (c->remaining == 0) return 0;
    if (c->remaining > 0 && (long long)n > c->remaining) n = (size_t)c->remaining;
    size_t k;
    if (c->body_len > 0) {
        k = c->body_len < n ? c->body_len : n;
        memcpy(buf, c->buf + c->body_off, k);
        c->body_off += k;
        c->body_len -= k;
    } else {
        ssize_t r = recv(c->fd, buf, n, 0);
        if (r < 0) return -1;
        if (r == 0) return c->remaining > 0 ? -1 : 0;
        k = (size_t)r;
    }
    if (c->remaining > 0) c->remaining -= (long long)k;
    return (int)k;
}

void http_abort(http_conn_t *c)
{
    if (c && c->fd >= 0) shutdown(c->fd, SHUT_RDWR);
}

void http_close(http_conn_t *c)
{
    if (c) conn_free(c);
}

static int retry_with_der(void)
{
    return 0;
}

#endif

/* ---------------------------------------------------------------- redirects (both builds) */

static http_conn_t *request_follow(const char *method, const char *url, long long start, long long end,
                                   const char *post_body, const char *post_ctype, int insecure,
                                   const http_req_opts_t *opts, http_info_t *info, char *final_url, size_t final_n)
{
    char range[64], where[256], orig_host[256], cur_host[256];
    char *cur = malloc(3 * HTTP_URL_MAX), *next = cur + HTTP_URL_MAX, *loc = next + HTTP_URL_MAX;
    http_conn_t *c = NULL;
    memset(info, 0, sizeof(*info));
    if (!cur) {
        snprintf(info->error, sizeof(info->error), "out of memory");
        return NULL;
    }
    info->length = info->range_start = info->range_total = -1;
    if (start >= 0) {
        if (end >= 0) snprintf(range, sizeof(range), "bytes=%lld-%lld", start, end);
        else snprintf(range, sizeof(range), "bytes=%lld-", start);
    }
    snprintf(cur, HTTP_URL_MAX, "%s", url);
    url_host(url, orig_host, sizeof(orig_host));
    const char *cur_method = method;
    const char *cur_body = post_body;
    const char *cur_ctype = post_ctype;
    int retried = 0, hop = 0;
    for (;;) {
        if (hop++ > MAX_HOPS) {
            snprintf(info->error, sizeof(info->error), "more than %d redirects", MAX_HOPS);
            break;
        }
        url_host(cur, cur_host, sizeof(cur_host));
        int send_creds = same_site_host(orig_host, cur_host);
        c = open_once(cur_method, cur, start >= 0 ? range : NULL, cur_body, cur_ctype, insecure, opts, send_creds,
                      info);
        if (!c) {
            if (info->cert_error && !insecure && !retried && retry_with_der()) {
                retried = 1;
                hop--;
                memset(info->error, 0, sizeof(info->error));
                info->cert_error = 0;
                continue;
            }
            break;
        }
        info->status = c->status;
        if (c->status >= 300 && c->status < 400 && http_header(c->hdrs, c->hdr_len, "Location", loc, HTTP_URL_MAX)) {
            http_close(c);
            c = NULL;
            if (!http_url_resolve(cur, loc, next, HTTP_URL_MAX)) {
                snprintf(info->error, sizeof(info->error), "redirect to an unusable address");
                break;
            }
            http_url_for_log(next, where, sizeof(where));
            log_line("http: %d redirect to %s", info->status, where);
            snprintf(cur, HTTP_URL_MAX, "%s", next);
            if (info->status == 301 || info->status == 302 || info->status == 303) {
                cur_method = "GET";
                cur_body = NULL;
                cur_ctype = NULL;
            }
            continue;
        }
        if (c->status >= 200 && c->status < 300) {
            read_info(c->hdrs, c->hdr_len, info);
            if (final_url && final_n) snprintf(final_url, final_n, "%s", cur);
            free(cur);
            return c;
        }
        char host[256];
        url_host(cur, host, sizeof(host));
        snprintf(info->error, sizeof(info->error), "%s answered HTTP %d", host, c->status);
        http_close(c);
        c = NULL;
        break;
    }
    free(cur);
    return NULL;
}

http_conn_t *http_get_ex(const char *url, long long start, long long end, int insecure, const http_req_opts_t *opts,
                         http_info_t *info, char *final_url, size_t final_n)
{
    return request_follow("GET", url, start, end, NULL, NULL, insecure, opts, info, final_url, final_n);
}

http_conn_t *http_get(const char *url, long long start, long long end, int insecure, http_info_t *info,
                      char *final_url, size_t final_n)
{
    return http_get_ex(url, start, end, insecure, NULL, info, final_url, final_n);
}

int http_fetch_small(const char *method, const char *url, const char *post_body, const char *post_ctype,
                     int insecure, const http_req_opts_t *opts, http_info_t *info, char *out_buf, size_t out_cap,
                     char *final_url, size_t final_n)
{
    if (!out_buf || out_cap == 0) return -1;
    out_buf[0] = 0;
    http_conn_t *c = request_follow(method, url, -1, -1, post_body, post_ctype, insecure, opts, info, final_url,
                                    final_n);
    if (!c) return -1;
    size_t got = 0;
    while (got + 1 < out_cap) {
        int r = http_read(c, out_buf + got, out_cap - 1 - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    out_buf[got] = 0;
    http_close(c);
    return (int)got;
}
