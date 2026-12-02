#include "resolver.h"
#include "json.h"
#include "log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define PAGE_MAX (256 * 1024)

static const char *find_ci(const char *s, const char *word)
{
    size_t n = strlen(word);
    for (; *s; s++)
        if (strncasecmp(s, word, n) == 0) return s;
    return NULL;
}

static void url_host_only(const char *url, char *out, size_t n)
{
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    size_t len = strcspn(s, "/?#:");
    snprintf(out, n, "%.*s", (int)len, s);
}

static const char *url_path(const char *url)
{
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    const char *p = strchr(s, '/');
    return p ? p : "";
}

static int host_is(const char *host, const char *domain)
{
    size_t hl = strlen(host), dl = strlen(domain);
    if (hl == dl) return strcasecmp(host, domain) == 0;
    if (hl > dl && host[hl - dl - 1] == '.') return strcasecmp(host + hl - dl, domain) == 0;
    return 0;
}

static int extract_gdrive_id(const char *url, char *id, size_t n)
{
    const char *p = strstr(url, "/file/d/");
    if (p) {
        p += 8;
        size_t len = strcspn(p, "/?#&");
        if (len >= 10 && len < n) {
            snprintf(id, n, "%.*s", (int)len, p);
            return 1;
        }
    }
    p = strstr(url, "id=");
    if (p && (p == url || p[-1] == '?' || p[-1] == '&')) {
        p += 3;
        size_t len = strcspn(p, "&#");
        if (len >= 10 && len < n) {
            snprintf(id, n, "%.*s", (int)len, p);
            return 1;
        }
    }
    return 0;
}

/* Pure static rewrites (no network needed): Pixeldrain, Dropbox, GitHub blob */
int resolver_rewrite_static(const char *url, char *out_url, size_t out_n)
{
    char host[256];
    url_host_only(url, host, sizeof(host));
    const char *path = url_path(url);

    /* 1. Pixeldrain: https://pixeldrain.com/u/<ID> -> https://pixeldrain.com/api/file/<ID>?download */
    if (host_is(host, "pixeldrain.com") && strncmp(path, "/u/", 3) == 0) {
        const char *id = path + 3;
        size_t len = strcspn(id, "/?#");
        if (len > 0 && len < 64) {
            snprintf(out_url, out_n, "https://pixeldrain.com/api/file/%.*s?download", (int)len, id);
            return 1;
        }
    }

    /* 2. Dropbox: ensure dl=1 */
    if (host_is(host, "dropbox.com") && !strstr(url, "dl=1")) {
        const char *dl0 = strstr(url, "dl=0");
        if (dl0) {
            snprintf(out_url, out_n, "%.*sdl=1%s", (int)(dl0 - url), url, dl0 + 4);
            return 1;
        }
        snprintf(out_url, out_n, "%s%sdl=1", url, strchr(url, '?') ? "&" : "?");
        return 1;
    }

    /* 3. GitHub blob: https://github.com/owner/repo/blob/ref/path -> https://raw.githubusercontent.com/owner/repo/ref/path */
    if (strcasecmp(host, "github.com") == 0) {
        const char *blob = strstr(path, "/blob/");
        if (blob) {
            snprintf(out_url, out_n, "https://raw.githubusercontent.com%.*s/%s", (int)(blob - path), path, blob + 6);
            return 1;
        }
    }

    return 0;
}

/* Extracts href="https://download..." from MediaFire HTML */
int resolver_parse_mediafire_html(const char *html, char *out_url, size_t out_n)
{
    const char *p = find_ci(html, "id=\"downloadButton\"");
    if (!p) p = find_ci(html, "aria-label=\"Download file\"");
    if (p) {
        const char *start = p;
        while (start > html && *start != '<') start--;
        const char *href = find_ci(start, "href=\"");
        const char *end_tag = strchr(start, '>');
        if (href && (!end_tag || href < end_tag)) {
            href += 6;
            const char *q = strchr(href, '"');
            if (q && strncmp(href, "http", 4) == 0 && (size_t)(q - href) < out_n) {
                snprintf(out_url, out_n, "%.*s", (int)(q - href), href);
                return 1;
            }
        }
    }
    /* Fallback: direct https://downloadXXXX.mediafire.com/... link anywhere in HTML */
    p = html;
    while ((p = find_ci(p, "https://download")) != NULL) {
        const char *mf = strstr(p, ".mediafire.com/");
        const char *q = p + strcspn(p, "\"'<> \t\r\n");
        if (mf && mf < q && (size_t)(q - p) < out_n) {
            snprintf(out_url, out_n, "%.*s", (int)(q - p), p);
            return 1;
        }
        p += 16;
    }
    return 0;
}

static int html_input_val(const char *html, const char *name, char *out, size_t n)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "name=\"%s\"", name);
    const char *p = find_ci(html, needle);
    if (!p) return 0;
    const char *tag_end = strchr(p, '>');
    const char *v = find_ci(p, "value=\"");
    if (!v || (tag_end && v > tag_end)) return 0;
    v += 7;
    const char *q = strchr(v, '"');
    if (!q || (size_t)(q - v) >= n) return 0;
    snprintf(out, n, "%.*s", (int)(q - v), v);
    return 1;
}

/* Extracts confirmation form params (id, export, confirm, uuid, at) from Google Drive warning HTML */
int resolver_parse_gdrive_html(const char *html, const char *file_id, char *out_url, size_t out_n)
{
    char confirm[64] = "", uuid[128] = "", at[128] = "";
    html_input_val(html, "confirm", confirm, sizeof(confirm));
    html_input_val(html, "uuid", uuid, sizeof(uuid));
    html_input_val(html, "at", at, sizeof(at));
    if (!confirm[0] && !uuid[0]) return 0;
    int k = snprintf(out_url, out_n, "https://drive.usercontent.google.com/download?id=%s&export=download", file_id);
    if (confirm[0]) k += snprintf(out_url + k, out_n - (size_t)k, "&confirm=%s", confirm);
    if (uuid[0]) k += snprintf(out_url + k, out_n - (size_t)k, "&uuid=%s", uuid);
    if (at[0]) snprintf(out_url + k, out_n - (size_t)k, "&at=%s", at);
    return 1;
}

static int resolve_gdrive(const char *url, int insecure, const http_req_opts_t *opts, char *out_url, size_t out_n)
{
    char id[128];
    if (!extract_gdrive_id(url, id, sizeof(id))) return 0;
    char probe_url[512];
    snprintf(probe_url, sizeof(probe_url), "https://drive.usercontent.google.com/download?id=%s&export=download&confirm=t",
             id);

    http_info_t info;
    http_conn_t *c = http_get_ex(probe_url, 0, 0, insecure, opts, &info, NULL, 0);
    if (!c) {
        snprintf(out_url, out_n, "%s", probe_url);
        return 1;
    }
    int is_html = info.content_type[0] && find_ci(info.content_type, "text/html") != NULL;
    http_close(c);
    if (!is_html) {
        snprintf(out_url, out_n, "%s", probe_url);
        return 1;
    }
    /* Fetch the small warning HTML page and extract confirm + uuid */
    char *html = malloc(PAGE_MAX);
    if (!html) {
        snprintf(out_url, out_n, "%s", probe_url);
        return 1;
    }
    int got = http_fetch_small("GET", probe_url, NULL, NULL, insecure, opts, &info, html, PAGE_MAX, NULL, 0);
    int ok = got > 0 && resolver_parse_gdrive_html(html, id, out_url, out_n);
    free(html);
    if (!ok) snprintf(out_url, out_n, "%s", probe_url);
    return 1;
}

static int resolve_mediafire(const char *url, int insecure, const http_req_opts_t *opts, char *out_url, size_t out_n)
{
    char *html = malloc(PAGE_MAX);
    if (!html) return 0;
    http_info_t info;
    int got = http_fetch_small("GET", url, NULL, NULL, insecure, opts, &info, html, PAGE_MAX, NULL, 0);
    int ok = got > 0 && resolver_parse_mediafire_html(html, out_url, out_n);
    free(html);
    return ok;
}

static int resolve_buzzheavier(const char *url, int insecure, const http_req_opts_t *opts, char *out_url, size_t out_n)
{
    char *dl_url = malloc(HTTP_URL_MAX);
    http_req_opts_t *ro = malloc(sizeof(*ro));
    http_info_t *info = malloc(sizeof(*info));
    if (!dl_url || !ro || !info) {
        free(dl_url);
        free(ro);
        free(info);
        return 0;
    }
    size_t base_len = strcspn(url, "?#");
    while (base_len > 0 && url[base_len - 1] == '/') base_len--;
    snprintf(dl_url, HTTP_URL_MAX, "%.*s/download", (int)base_len, url);

    if (opts) *ro = *opts;
    else memset(ro, 0, sizeof(*ro));
    snprintf(ro->referer, sizeof(ro->referer), "%.*s", (int)base_len, url);
    snprintf(ro->extra_name, sizeof(ro->extra_name), "hx-request");
    snprintf(ro->extra_val, sizeof(ro->extra_val), "true");

    http_conn_t *c = http_get_ex(dl_url, -1, -1, insecure, ro, info, NULL, 0);
    int ok = 0;
    if (c) {
        http_close(c);
        if (info->hx_redirect[0]) ok = http_url_resolve(dl_url, info->hx_redirect, out_url, out_n);
    }
    free(dl_url);
    free(ro);
    free(info);
    return ok;
}

static int resolve_gofile(const char *url, int insecure, http_req_opts_t *opts, char *out_url, size_t out_n,
                          char *out_name, size_t name_n)
{
    const char *path = url_path(url);
    if (strncmp(path, "/d/", 3) != 0) return 0;
    const char *code = path + 3;
    size_t clen = strcspn(code, "/?#");
    if (clen == 0 || clen >= 64) return 0;

    char *buf = malloc(PAGE_MAX);
    if (!buf) return 0;
    http_info_t info;
    int got = http_fetch_small("POST", "https://api.gofile.io/accounts", "{}", "application/json", insecure, NULL,
                               &info, buf, PAGE_MAX, NULL, 0);
    if (got <= 0) {
        free(buf);
        return 0;
    }
    const char *data = json_get(buf, "data");
    char token[256] = "";
    if (!data || !json_str(data, "token", token, sizeof(token)) || !token[0]) {
        free(buf);
        return 0;
    }

    char api_url[256];
    snprintf(api_url, sizeof(api_url), "https://api.gofile.io/contents/%.*s?wt=4fd6sg89d7s6", (int)clen, code);
    http_req_opts_t ro;
    memset(&ro, 0, sizeof(ro));
    snprintf(ro.auth, sizeof(ro.auth), "Bearer %s", token);

    got = http_fetch_small("GET", api_url, NULL, NULL, insecure, &ro, &info, buf, PAGE_MAX, NULL, 0);
    if (got <= 0) {
        free(buf);
        return 0;
    }
    /* Find the first "link":"https://..." inside the JSON response */
    const char *lk = strstr(buf, "\"link\"");
    int ok = 0;
    if (lk) {
        const char *colon = strchr(lk + 6, ':');
        if (colon) {
            const char *q = colon + 1;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '"' && json_str_at(q, out_url, out_n) && strncmp(out_url, "http", 4) == 0) {
                ok = 1;
                if (opts) snprintf(opts->cookie, sizeof(opts->cookie), "accountToken=%s", token);
                /* Also try to read the file's "name" near "link" */
                if (out_name && name_n && !out_name[0]) {
                    const char *nm = lk;
                    while (nm > buf && *nm != '{') nm--;
                    json_str(nm, "name", out_name, name_n);
                }
            }
        }
    }
    free(buf);
    return ok;
}

int resolver_resolve(const char *url, int insecure, http_req_opts_t *opts, char *out_url, size_t out_n,
                     char *out_name, size_t name_n)
{
    snprintf(out_url, out_n, "%s", url);
    char host[256], safe_in[256], safe_out[256];
    url_host_only(url, host, sizeof(host));

    int changed = resolver_rewrite_static(url, out_url, out_n);
    if (!changed && host_is(host, "drive.google.com")) {
        changed = resolve_gdrive(url, insecure, opts, out_url, out_n);
    } else if (!changed && host_is(host, "mediafire.com") && strncmp(url_path(url), "/file/", 6) == 0) {
        changed = resolve_mediafire(url, insecure, opts, out_url, out_n);
    } else if (!changed && (host_is(host, "buzzheavier.com") || host_is(host, "bzzhr.co")) &&
               !strstr(url_path(url), "/download")) {
        changed = resolve_buzzheavier(url, insecure, opts, out_url, out_n);
    } else if (!changed && host_is(host, "gofile.io") && strncmp(url_path(url), "/d/", 3) == 0) {
        changed = resolve_gofile(url, insecure, opts, out_url, out_n, out_name, name_n);
    }

    if (changed) {
        http_url_for_log(url, safe_in, sizeof(safe_in));
        http_url_for_log(out_url, safe_out, sizeof(safe_out));
        log_line("resolver: %s -> %s", safe_in, safe_out);
    }
    return changed;
}
