#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#define HTTP_URL_MAX    4096
#define HTTP_HDR_VAL    1024

typedef struct http_conn http_conn_t;

/* Optional custom request headers for sites needing Referer, Cookie, Authorization or User-Agent. */
typedef struct {
    char referer[512];
    char cookie[HTTP_HDR_VAL];
    char auth[512];
    char user_agent[256];
    char extra_name[64];
    char extra_val[256];
} http_req_opts_t;

/* What a GET/POST answered */
typedef struct {
    int status;              /* the final HTTP status, 0 when there was no answer */
    long long length;        /* Content-Length, -1 when not sent */
    long long range_start;   /* from Content-Range, -1 when not sent */
    long long range_total;   /* from Content-Range, -1 when not sent or "*" */
    char etag[128];
    char last_modified[64];
    char filename[256];      /* from Content-Disposition, "" when not sent */
    char content_type[128];  /* from Content-Type, "" when not sent */
    char hx_redirect[1024];  /* from hx-redirect (Buzzheavier), "" when not sent */
    int cert_error;          /* the server's certificate was not trusted */
    char error[192];         /* why it failed, without the URL */
} http_info_t;

/* Starts the HTTP library and loads the embedded root certificates (PS5). Returns 1 on success. */
int http_init(void);

/* How many root certificates were loaded, or -1 when loading them failed. */
int http_roots_loaded(void);

/* Sends a GET to url, following redirects; final_url gets where it ended. start < 0 sends no Range
 * header; end < 0 asks from start to the end. insecure accepts any certificate. Returns an open
 * response when the status is 2xx, otherwise NULL with info->status and info->error set. */
http_conn_t *http_get(const char *url, long long start, long long end, int insecure, http_info_t *info,
                      char *final_url, size_t final_n);

/* Like http_get, with optional custom headers (opts may be NULL). */
http_conn_t *http_get_ex(const char *url, long long start, long long end, int insecure, const http_req_opts_t *opts,
                         http_info_t *info, char *final_url, size_t final_n);

/* Small GET/POST helper for resolvers: reads up to out_cap - 1 body bytes into out_buf (NUL-terminated).
 * Returns bytes read (>= 0) on 2xx, or -1 on error. */
int http_fetch_small(const char *method, const char *url, const char *post_body, const char *post_ctype,
                     int insecure, const http_req_opts_t *opts, http_info_t *info, char *out_buf, size_t out_cap,
                     char *final_url, size_t final_n);

/* Reads body bytes. Returns how many, 0 at the end of the body, or -1 on an error. */
int http_read(http_conn_t *c, void *buf, size_t n);

/* From another thread: makes a blocked http_read return. */
void http_abort(http_conn_t *c);

/* Closes the response. */
void http_close(http_conn_t *c);

/* Logs how much of the library's memory pools has been used at most (PS5). */
void http_log_pools(void);

/* Copies header `name` (case-insensitive) from a raw header block. Returns 1 if found. */
int http_header(const char *headers, size_t len, const char *name, char *out, size_t n);

/* Parses "bytes a-b/total" (a star for the range or the total). Unknown parts are -1. Returns 1 on success. */
int http_content_range(const char *value, long long *start, long long *end, long long *total);

/* Resolves a Location header against the URL that sent it. Returns 1 on success. */
int http_url_resolve(const char *base, const char *location, char *out, size_t n);

/* The URL without its query and fragment, safe to log. */
void http_url_for_log(const char *url, char *out, size_t n);

/* The file name in a Content-Disposition value (filename* first). Returns 1 if there is one. */
int http_disposition_name(const char *value, char *out, size_t n);

/* The last path segment of url, percent-decoded. Returns 1 if it is not empty. */
int http_url_name(const char *url, char *out, size_t n);

#endif /* HTTP_H */
