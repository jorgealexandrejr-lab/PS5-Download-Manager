#include "web.h"
#include "dl.h"
#include "fs.h"
#include "http.h"
#include "json.h"
#include "log.h"
#include "settings.h"
#include "ui_text.h"
#include "util.h"
#include "version.h"
#include "web_index.h"  /* generated from web/index.html by tools/embed_web.py */

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG_TAIL  32768
#define HEAD_MAX  16384
#define BODY_MAX  (1024 * 1024)
#define MAX_PATHS 256

static struct {
    int fd, port;
    pthread_t thread;
    volatile int running, exit_asked;
    long long started;
    char log_path[200];
} g_web = { .fd = -1 };

static void write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t w = write(fd, p, len);
        if (w <= 0) return;
        p += w;
        len -= (size_t)w;
    }
}

static void respond(int fd, int code, const char *type, const char *extra, const void *body, size_t len)
{
    char hdr[512];
    const char *text = code == 200 ? "OK" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 409 ? "Conflict" : "Bad Request";
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "%sConnection: close\r\n\r\n",
                     code, text, type, len, extra ? extra : "");
    write_all(fd, hdr, (size_t)n);
    if (len) write_all(fd, body, len);
}

static void respond_json(int fd, int code, jb_t *b)
{
    if (b->failed) respond(fd, 500, "text/plain", NULL, "out of memory", 13);
    else respond(fd, code, "application/json", NULL, b->buf, b->len);
}

static void respond_result(int fd, int ok, const char *err)
{
    jb_t b;
    jb_init(&b);
    if (ok) {
        jb_printf(&b, "{\"ok\":true}");
    } else {
        jb_printf(&b, "{\"ok\":false,\"error\":");
        jb_str(&b, err && err[0] ? err : "not possible now");
        jb_printf(&b, "}");
    }
    respond_json(fd, ok ? 200 : 409, &b);
    jb_free(&b);
}

static int query_get(const char *query, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    for (const char *p = query; p && *p;) {
        if (!strncmp(p, key, klen) && p[klen] == '=') {
            p += klen + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < cap) {
                if (*p == '%' && p[1] && p[2]) {
                    char hex[3] = { p[1], p[2], 0 };
                    out[o++] = (char)strtol(hex, NULL, 16);
                    p += 3;
                } else {
                    out[o++] = *p == '+' ? ' ' : *p;
                    p++;
                }
            }
            out[o] = 0;
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 0;
}

static void send_state(int fd)
{
    jb_t b;
    char ip[64] = "", address[96] = "";
    if (local_ipv4(ip, sizeof(ip))) snprintf(address, sizeof(address), "http://%s:%d", ip, g_web.port);
    jb_init(&b);
    jb_printf(&b, "{\"version\":\"%s\",\"build\":%d,\"lang\":\"%s\",\"uptime\":%lld,\"roots_loaded\":%d,\"address\":", PSDM_VERSION,
              PSDM_BUILD, ui_lang_code(), (now_ms() - g_web.started) / 1000, http_roots_loaded());
    jb_str(&b, address);
    jb_printf(&b, ",\"settings\":");
    settings_json(&b);
    jb_printf(&b, ",");
    dl_state_json(&b);
    jb_printf(&b, ",");
    fs_job_json(&b);
    jb_printf(&b, "}");
    respond_json(fd, 200, &b);
    jb_free(&b);
}

static void send_log(int fd, const char *query)
{
    static char buf[LOG_TAIL];
    char since_s[24];
    struct stat st;
    long size = stat(g_web.log_path, &st) == 0 ? (long)st.st_size : 0;
    long from = size > LOG_TAIL ? size - LOG_TAIL : 0;
    if (query_get(query, "since", since_s, sizeof(since_s))) {
        long since = atol(since_s);
        if (since >= 0 && since <= size) from = since;
        if (size - from > LOG_TAIL) from = size - LOG_TAIL;
    }
    size_t got = 0;
    FILE *f = fopen(g_web.log_path, "rb");
    if (f) {
        fseek(f, from, SEEK_SET);
        got = fread(buf, 1, sizeof(buf), f);
        fclose(f);
    }
    char extra[64];
    snprintf(extra, sizeof(extra), "X-Log-Offset: %ld\r\n", from + (long)got);
    respond(fd, 200, "text/plain; charset=utf-8", extra, buf, got);
}

static int string_list(const char *arr, char ***out)
{
    const char *p = arr, *item;
    int n = 0;
    char **list = calloc(MAX_PATHS, sizeof(char *));
    if (!list) return 0;
    while (p && n < MAX_PATHS && (p = json_next(p, &item)) != NULL) {
        list[n] = malloc(FS_PATH_MAX);
        if (!list[n] || !json_str_at(item, list[n], FS_PATH_MAX)) {
            free(list[n]);
            break;
        }
        n++;
    }
    *out = list;
    return n;
}

static void free_list(char **list, int n)
{
    for (int i = 0; i < n; i++) free(list[i]);
    free(list);
}

static void api_downloads(int fd, const char *method, const char *rest, const char *body)
{
    /* static: one request at a time on the single web thread */
    static char url[HTTP_URL_MAX];
    static char dir[FS_PATH_MAX];
    static http_req_opts_t opts;
    char err[192] = "", name[256] = "";
    if (!rest[0]) {
        if (strcmp(method, "POST") != 0) {
            respond(fd, 400, "text/plain", NULL, "use POST", 8);
            return;
        }
        if (!json_str(body, "dir", dir, sizeof(dir))) {
            respond_result(fd, 0, "dir is required");
            return;
        }
        memset(&opts, 0, sizeof(opts));
        json_str(body, "referer", opts.referer, sizeof(opts.referer));
        json_str(body, "cookie", opts.cookie, sizeof(opts.cookie));
        json_str(body, "auth", opts.auth, sizeof(opts.auth));
        json_str(body, "user_agent", opts.user_agent, sizeof(opts.user_agent));
        int conns = (int)json_num(body, "connections", 0);
        int insecure = json_bool(body, "insecure", 1);
        int auto_ex = json_bool(body, "auto_extract", 0);
        int del_arc = json_bool(body, "delete_after_extract", 0);
        int auto_pkg = json_bool(body, "auto_install_pkg", 0);

        const char *urls_arr = json_get(body, "urls");
        if (urls_arr && *urls_arr == '[') {
            int ids[64], added = 0;
            const char *p = urls_arr, *item;
            while (p && added < 64 && (p = json_next(p, &item)) != NULL) {
                if (!json_str_at(item, url, sizeof(url)) || !url[0]) continue;
                int id = dl_add_ex(url, dir, "", conns, insecure, &opts, auto_ex, del_arc, auto_pkg, err, sizeof(err));
                if (!id) {
                    if (added == 0) {
                        jb_t b;
                        jb_init(&b);
                        jb_printf(&b, "{\"ok\":false,\"error\":");
                        jb_str(&b, err);
                        jb_printf(&b, "}");
                        respond_json(fd, 400, &b);
                        jb_free(&b);
                        return;
                    }
                    continue;
                }
                ids[added++] = id;
            }
            if (added == 0) {
                respond_result(fd, 0, "no valid URLs provided");
                return;
            }
            jb_t b;
            jb_init(&b);
            jb_printf(&b, "{\"ok\":true,\"id\":%d,\"added\":%d,\"ids\":[", ids[0], added);
            for (int i = 0; i < added; i++) jb_printf(&b, "%s%d", i ? "," : "", ids[i]);
            jb_printf(&b, "]}");
            respond_json(fd, 200, &b);
            jb_free(&b);
            return;
        }

        if (!json_str(body, "url", url, sizeof(url))) {
            respond_result(fd, 0, "url and dir are required");
            return;
        }
        json_str(body, "name", name, sizeof(name));
        int id = dl_add_ex(url, dir, name, conns, insecure, &opts, auto_ex, del_arc, auto_pkg, err, sizeof(err));
        if (!id) {
            jb_t b;
            jb_init(&b);
            jb_printf(&b, "{\"ok\":false,\"error\":");
            jb_str(&b, err);
            jb_printf(&b, "}");
            respond_json(fd, 400, &b);
            jb_free(&b);
            return;
        }
        jb_t b;
        jb_init(&b);
        jb_printf(&b, "{\"ok\":true,\"id\":%d,\"added\":1}", id);
        respond_json(fd, 200, &b);
        jb_free(&b);
        return;
    }
    int id = atoi(rest);
    const char *action = strchr(rest, '/');
    if (!strcmp(method, "DELETE") && !action) {
        respond_result(fd, dl_remove(id), "no such download");
    } else if (strcmp(method, "POST") != 0 || !action) {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    } else if (!strcmp(action, "/pause")) {
        respond_result(fd, dl_pause(id), NULL);
    } else if (!strcmp(action, "/resume")) {
        respond_result(fd, dl_resume(id), NULL);
    } else if (!strcmp(action, "/retry")) {
        respond_result(fd, dl_retry(id, json_get(body, "insecure") ? json_bool(body, "insecure", 0) : -1), NULL);
    } else if (!strcmp(action, "/url")) {
        int ok = json_str(body, "url", url, sizeof(url)) && dl_set_url(id, url, err, sizeof(err));
        respond_result(fd, ok, err[0] ? err : "url is required");
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
}

static void api_fs(int fd, const char *method, const char *rest, const char *query, const char *body)
{
    static char path[FS_PATH_MAX], to[FS_PATH_MAX];
    char err[192] = "", name[256], op[16];
    jb_t b;
    jb_init(&b);
    if (!strcmp(rest, "roots")) {
        fs_roots_json(&b);
        respond_json(fd, 200, &b);
    } else if (!strcmp(rest, "list")) {
        if (!query_get(query, "path", path, sizeof(path)) || !fs_list_json(path, &b, err, sizeof(err)))
            respond_result(fd, 0, err[0] ? err : "path is required");
        else
            respond_json(fd, 200, &b);
    } else if (strcmp(method, "POST") != 0) {
        respond(fd, 400, "text/plain", NULL, "use POST", 8);
    } else if (!strcmp(rest, "mkdir")) {
        respond_result(fd, json_str(body, "path", path, sizeof(path)) && fs_mkdir(path, err, sizeof(err)), err);
    } else if (!strcmp(rest, "rename")) {
        int ok = json_str(body, "path", path, sizeof(path)) && json_str(body, "name", name, sizeof(name)) &&
                 fs_rename(path, name, err, sizeof(err));
        respond_result(fd, ok, err);
    } else if (!strcmp(rest, "paste")) {
        char **list = NULL;
        int n = string_list(json_get(body, "from"), &list);
        int ok = json_str(body, "op", op, sizeof(op)) && json_str(body, "to", to, sizeof(to)) &&
                 (!strcmp(op, "copy") || !strcmp(op, "move")) &&
                 fs_paste(!strcmp(op, "move"), (const char *const *)list, n, to, err, sizeof(err));
        free_list(list, n);
        respond_result(fd, ok, err[0] ? err : "op, from and to are required");
    } else if (!strcmp(rest, "delete")) {
        char **list = NULL;
        int n = string_list(json_get(body, "paths"), &list);
        int ok = fs_delete((const char *const *)list, n, err, sizeof(err));
        free_list(list, n);
        respond_result(fd, ok, err);
    } else if (!strcmp(rest, "extract")) {
        to[0] = 0;
        json_str(body, "to", to, sizeof(to));
        int del = json_bool(body, "delete_after", 0);
        int ok = json_str(body, "path", path, sizeof(path)) && fs_extract(path, to, del, err, sizeof(err));
        respond_result(fd, ok, err[0] ? err : "path is required");
    } else if (!strcmp(rest, "hash")) {
        int ok = json_str(body, "path", path, sizeof(path)) && fs_hash(path, err, sizeof(err));
        respond_result(fd, ok, err[0] ? err : "path is required");
    } else if (!strcmp(rest, "install_pkg")) {
        int ok = json_str(body, "path", path, sizeof(path)) && fs_install_pkg(path, err, sizeof(err));
        respond_result(fd, ok, err[0] ? err : "path is required");
    } else if (!strcmp(rest, "job/cancel")) {
        fs_job_cancel();
        respond_result(fd, 1, NULL);
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
    jb_free(&b);
}

static void api_settings(int fd, const char *method, const char *body)
{
    char err[192] = "";
    jb_t b;
    jb_init(&b);
    if (!strcmp(method, "GET")) {
        settings_json(&b);
        respond_json(fd, 200, &b);
    } else if (!strcmp(method, "POST")) {
        if (!settings_update_json(body, err, sizeof(err))) {
            respond_result(fd, 0, err);
        } else {
            jb_printf(&b, "{\"ok\":true,\"settings\":");
            settings_json(&b);
            jb_printf(&b, "}");
            respond_json(fd, 200, &b);
        }
    } else {
        respond(fd, 400, "text/plain", NULL, "use GET or POST", 15);
    }
    jb_free(&b);
}

static void api_favorites_toggle(int fd, const char *method, const char *body)
{
    static char path[FS_PATH_MAX];
    char err[192] = "";
    if (strcmp(method, "POST") != 0) {
        respond(fd, 400, "text/plain", NULL, "use POST", 8);
        return;
    }
    int added = 0;
    if (!json_str(body, "path", path, sizeof(path)) || !settings_toggle_favorite(path, &added, err, sizeof(err))) {
        respond_result(fd, 0, err[0] ? err : "path is required");
        return;
    }
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{\"ok\":true,\"added\":%s,\"settings\":", added ? "true" : "false");
    settings_json(&b);
    jb_printf(&b, "}");
    respond_json(fd, 200, &b);
    jb_free(&b);
}

static size_t read_request(int fd, char *head, char **body)
{
    size_t n = 0;
    char *end = NULL;
    struct pollfd p = { fd, POLLIN, 0 };
    *body = NULL;
    while (n < HEAD_MAX - 1 && poll(&p, 1, 3000) > 0) {
        ssize_t r = read(fd, head + n, HEAD_MAX - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
        head[n] = 0;
        if ((end = strstr(head, "\r\n\r\n")) != NULL) break;
    }
    if (!end) return 0;
    size_t head_len = (size_t)(end - head) + 4, have = n - head_len, len = 0;
    for (char *h = head; h < end; h = strstr(h, "\r\n") + 2)
        if (!strncasecmp(h, "Content-Length:", 15)) {
            len = (size_t)strtoul(h + 15, NULL, 10);
            break;
        }
    if (len > BODY_MAX) len = BODY_MAX;
    *body = malloc(len + 1);
    if (!*body) return 0;
    if (have > len) have = len;
    memcpy(*body, head + head_len, have);
    while (have < len && poll(&p, 1, 3000) > 0) {
        ssize_t r = read(fd, *body + have, len - have);
        if (r <= 0) break;
        have += (size_t)r;
    }
    (*body)[have] = 0;
    head[head_len] = 0;
    return head_len;
}

static int from_our_page(const char *head)
{
    char host[128], origin[160], ours[160];
    size_t len = strlen(head);
    if (!http_header(head, len, "Host", host, sizeof(host)) || !host[0]) return 0;
    if (host[strspn(host, "0123456789.:")] != 0 && strcmp(host, "localhost") != 0 &&
        strncmp(host, "localhost:", 10) != 0)
        return 0;
    if (!http_header(head, len, "Origin", origin, sizeof(origin))) return 1;
    snprintf(ours, sizeof(ours), "http://%s", host);
    return strcasecmp(origin, ours) == 0;
}

static void handle(int fd)
{
    static char head[HEAD_MAX];
    char *body = NULL;
    if (!read_request(fd, head, &body)) {
        free(body);
        return;
    }
    char method[8], target[2048];
    if (sscanf(head, "%7s %2047s", method, target) != 2) {
        respond(fd, 400, "text/plain", NULL, "bad request", 11);
        free(body);
        return;
    }
    static char none[1];
    char *query = strchr(target, '?');
    if (query) *query++ = 0;
    else query = none;
    if (strcmp(method, "GET") != 0) log_line("web: %s %s", method, target);

    if (!strncmp(target, "/api/", 5) && !from_our_page(head)) {
        log_line("web: %s %s refused: not from our page", method, target);
        respond(fd, 403, "text/plain", NULL, "only the page itself may use the API", 36);
    } else if (!strcmp(target, "/") || !strcmp(target, "/index.html")) {
        respond(fd, 200, "text/html; charset=utf-8", NULL, HTML_INDEX, HTML_INDEX_LEN);
    } else if (!strcmp(target, "/ping")) {
        respond(fd, 200, "text/plain", "Access-Control-Allow-Origin: *\r\n", "ps5dm-ok", 8);
    } else if (!strcmp(target, "/api/state")) {
        send_state(fd);
    } else if (!strcmp(target, "/api/log")) {
        send_log(fd, query);
    } else if (!strcmp(target, "/api/settings")) {
        api_settings(fd, method, body);
    } else if (!strcmp(target, "/api/favorites/toggle")) {
        api_favorites_toggle(fd, method, body);
    } else if (!strncmp(target, "/api/downloads", 14) && (target[14] == 0 || target[14] == '/')) {
        api_downloads(fd, method, target[14] ? target + 15 : "", body);
    } else if (!strncmp(target, "/api/fs/", 8)) {
        api_fs(fd, method, target + 8, query, body);
    } else if (!strcmp(target, "/api/exit") && !strcmp(method, "POST")) {
        g_web.exit_asked = 1;
        respond_result(fd, 1, NULL);
    } else {
        respond(fd, 404, "text/plain", NULL, "not found", 9);
    }
    free(body);
}

static int open_listener(int quiet)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)g_web.port);
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    int bound = 0;
    for (int tries = 0; tries < 20 && !bound; tries++) {
        bound = bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0;
        if (!bound) usleep(250000);
    }
    if (!bound || listen(fd, 16) != 0) {
        if (!quiet) log_line("web: cannot listen on port %d (%s)", g_web.port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void *server(void *arg)
{
    (void)arg;
    while (g_web.running) {
        struct pollfd p = { g_web.fd, POLLIN, 0 };
        int r = poll(&p, 1, 500);
        if (r == 0) continue;
        int c = r > 0 ? accept(g_web.fd, NULL, NULL) : -1;
        if (c < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            log_line("web: listening socket lost (%s), reopening", strerror(errno));
            close(g_web.fd);
            g_web.fd = -1;
            while (g_web.running && g_web.fd < 0) {
                sleep_ms(1000);
                g_web.fd = open_listener(1);
            }
            if (g_web.fd >= 0) log_line("web: listening again on port %d", g_web.port);
            continue;
        }
        handle(c);
        close(c);
    }
    return NULL;
}

int web_init(int port, const char *log_path)
{
    g_web.port = port;
    snprintf(g_web.log_path, sizeof(g_web.log_path), "%s", log_path);
    g_web.fd = open_listener(0);
    if (g_web.fd < 0) return 0;
    g_web.started = now_ms();
    g_web.running = 1;
    if (!thread_start(&g_web.thread, server, NULL, "web")) {
        g_web.running = 0;
        close(g_web.fd);
        return 0;
    }
    log_line("web: page on port %d", port);
    return 1;
}

int web_exit_requested(void)
{
    return g_web.exit_asked;
}

void web_cleanup(void)
{
    if (!g_web.running) return;
    g_web.running = 0;
    pthread_join(g_web.thread, NULL);
    if (g_web.fd >= 0) close(g_web.fd);
    g_web.fd = -1;
}
