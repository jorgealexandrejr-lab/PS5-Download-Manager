#define _GNU_SOURCE
/* The real download engine over the host HTTP client, against a small server written here. The
 * server can refuse ranges, cut connections, limit how many it takes at once, answer slowly, redirect
 * and change the file between runs. */

#include "dl.h"
#include "fs.h"
#include "http.h"
#include "json.h"
#include "log.h"
#include "util.h"

#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define FILE_SIZE (12LL * 1024 * 1024 + 777)

static int g_checks, g_failures;
static char g_root[256], g_state[300], g_dl_dir[300];
static int g_port;

/* What the server does */
static struct {
    pthread_mutex_t lock;
    int ranges;          /* answer Range requests with 206 */
    int max_conns;       /* more at once get 429; 0 for no limit */
    int cut_left;        /* responses still to cut short */
    long long cut_after; /* bytes sent before a cut */
    int slow_us;         /* pause per 8 KB sent */
    int seed;            /* the file's content and ETag */
    int open;            /* connections being answered */
    long long sent;      /* body bytes sent in total */
} S = { .lock = PTHREAD_MUTEX_INITIALIZER, .ranges = 1 };

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static unsigned char byte_at(long long i, int seed)
{
    return (unsigned char)((i * 131 + (i >> 9) + seed * 7) & 0xFF);
}

static void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}

static void *serve_one(void *arg)
{
    int fd = (int)(long)arg;
    char req[2048] = "", path[512] = "", hdr[512];
    size_t got = 0;
    while (got < sizeof(req) - 1 && !strstr(req, "\r\n\r\n")) {
        ssize_t r = recv(fd, req + got, sizeof(req) - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
        req[got] = 0;
    }
    sscanf(req, "GET %511s", path);
    pthread_mutex_lock(&S.lock);
    int seed = S.seed, ranges = S.ranges, slow = S.slow_us, full = S.max_conns && S.open >= S.max_conns;
    long long cut = -1;
    if (!full) {
        S.open++;
        if (S.cut_left > 0) {
            S.cut_left--;
            cut = S.cut_after;
        }
    }
    pthread_mutex_unlock(&S.lock);

    if (full) {
        const char *m = "HTTP/1.1 429 Too Many Requests\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(fd, m, strlen(m));
        close(fd);
        return NULL;
    }
    if (!strncmp(path, "/redirect", 9)) {
        int n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 302 Found\r\nLocation: /files/game.bin?sig=abc\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        send_all(fd, hdr, (size_t)n);
    } else {
        long long start = 0, end = FILE_SIZE - 1;
        int partial = 0;
        char *r = strcasestr(req, "\r\nRange: bytes=");
        if (r && ranges) {
            start = strtoll(r + 15, &r, 10);
            if (*r == '-' && r[1] >= '0' && r[1] <= '9') end = strtoll(r + 1, NULL, 10);
            if (end >= FILE_SIZE) end = FILE_SIZE - 1;
            partial = 1;
        }
        int n;
        if (partial)
            n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %lld-%lld/%lld\r\n"
                         "Content-Length: %lld\r\nETag: \"v%d\"\r\nContent-Disposition: attachment; filename=\"game.bin\"\r\n"
                         "Connection: close\r\n\r\n", start, end, FILE_SIZE, end - start + 1, seed);
        else
            n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\nETag: \"v%d\"\r\n"
                         "Content-Disposition: attachment; filename=\"game.bin\"\r\nConnection: close\r\n\r\n", FILE_SIZE, seed);
        send_all(fd, hdr, (size_t)n);
        char buf[4096];
        long long sent = 0;
        for (long long i = start; i <= end;) {
            size_t k = 0;
            while (k < sizeof(buf) && i <= end) buf[k++] = (char)byte_at(i++, seed);
            if (cut >= 0 && sent + (long long)k > cut) break;
            ssize_t w = send(fd, buf, k, MSG_NOSIGNAL);
            if (w <= 0) break;
            sent += w;
            if (slow) usleep((useconds_t)slow);
        }
        pthread_mutex_lock(&S.lock);
        S.sent += sent;
        pthread_mutex_unlock(&S.lock);
    }
    pthread_mutex_lock(&S.lock);
    S.open--;
    pthread_mutex_unlock(&S.lock);
    close(fd);
    return NULL;
}

static void *server_main(void *arg)
{
    int ls = (int)(long)arg;
    for (;;) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) continue;
        pthread_t t;
        if (pthread_create(&t, NULL, serve_one, (void *)(long)c) == 0) pthread_detach(t);
        else close(c);
    }
    return NULL;
}

static int start_server(void)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(ls, 64) != 0) return 0;
    getsockname(ls, (struct sockaddr *)&sin, &len);
    g_port = ntohs(sin.sin_port);
    pthread_t t;
    return pthread_create(&t, NULL, server_main, (void *)(long)ls) == 0;
}

/* ---- reading the engine through dl_state_json, as the page does ---- */

typedef struct {
    char state[16], name[256], error[192];
    long long done, size;
    int accepted, refused, found;
} view_t;

static view_t view(int id)
{
    view_t v;
    jb_t b;
    const char *p, *item;
    memset(&v, 0, sizeof(v));
    jb_init(&b);
    jb_printf(&b, "{");
    dl_state_json(&b);
    jb_printf(&b, "}");
    for (p = json_get(b.buf, "downloads"); p && (p = json_next(p, &item)) != NULL;) {
        if (json_num(item, "id", 0) != id) continue;
        v.found = 1;
        json_str(item, "state", v.state, sizeof(v.state));
        json_str(item, "name", v.name, sizeof(v.name));
        json_str(item, "error", v.error, sizeof(v.error));
        v.done = json_num(item, "done", 0);
        v.size = json_num(item, "size", 0);
        v.accepted = (int)json_num(item, "accepted", 0);
        v.refused = (int)json_num(item, "refused", 0);
    }
    jb_free(&b);
    return v;
}

/* Waits until the download leaves the queued/running states, or reaches `until` bytes */
static view_t wait_for(int id, long long until)
{
    view_t v;
    for (int i = 0; i < 3000; i++) {
        v = view(id);
        if (!v.found) return v;
        if (until > 0 && v.done >= until) return v;
        if (until <= 0 && strcmp(v.state, "queued") && strcmp(v.state, "running")) return v;
        sleep_ms(10);
    }
    printf("timeout waiting for download %d (%s, %lld)\n", id, v.state, v.done);
    return v;
}

static void wait_state(int id, const char *state)
{
    for (int i = 0; i < 1000 && strcmp(view(id).state, state); i++) sleep_ms(10);
}

static int file_matches(const char *name, int seed)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", g_dl_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    long long i = 0;
    int c, ok = 1;
    while ((c = fgetc(f)) != EOF) {
        if ((unsigned char)c != byte_at(i, seed)) ok = 0;
        i++;
    }
    fclose(f);
    return ok && i == FILE_SIZE;
}

static int exists_in_dl(const char *name)
{
    char path[600];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", g_dl_dir, name);
    return stat(path, &st) == 0;
}

static void remove_file(const char *name)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", g_dl_dir, name);
    unlink(path);
}

static void server(int ranges, int max_conns, int cuts, int slow_us)
{
    pthread_mutex_lock(&S.lock);
    S.ranges = ranges;
    S.max_conns = max_conns;
    S.cut_left = cuts;
    S.cut_after = 300 * 1024;
    S.slow_us = slow_us;
    S.sent = 0;
    pthread_mutex_unlock(&S.lock);
}

static int add(const char *path, int conns)
{
    char url[128], err[192];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", g_port, path);
    int id = dl_add(url, g_dl_dir, "", conns, 0, err, sizeof(err));
    if (!id) printf("dl_add failed: %s\n", err);
    return id;
}

/* ---- tests ---- */

static void test_dl_ranges_eight_connections_file_matches(void)
{
    /* arrange */
    server(1, 0, 0, 200);
    /* act */
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done"), "8 connections: done");
    check(!strcmp(v.name, "game.bin") && file_matches("game.bin", 0), "8 connections: name from Content-Disposition, bytes match");
    check(v.accepted == 8, "8 connections: all 8 used at once");
    check(!exists_in_dl("game.bin.part") && !exists_in_dl("game.bin.part.json"), "8 connections: temporary files gone");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_no_ranges_one_connection_file_matches(void)
{
    /* arrange */
    server(0, 0, 0, 0);
    /* act */
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "no ranges: done over one connection");
    check(v.accepted == 1, "no ranges: one connection");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_server_limits_connections_goes_on_with_accepted(void)
{
    /* arrange */
    server(1, 2, 0, 300);
    /* act */
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "limit of 2: done and bytes match");
    check(v.refused > 0 && v.accepted <= 2, "limit of 2: refused connections counted");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_cut_connections_retry_file_matches(void)
{
    /* arrange */
    server(1, 0, 12, 100);
    /* act */
    int id = add("/files/game.bin", 4);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "cut connections: retried and bytes match");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_redirect_followed_file_matches(void)
{
    /* arrange */
    server(1, 0, 0, 0);
    /* act */
    int id = add("/redirect", 4);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "redirect: followed, bytes match");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_pause_restart_resume_keeps_what_was_done(void)
{
    /* arrange */
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    view_t mid = wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    /* act: the payload stops and starts again, then the user resumes */
    dl_stop();
    dl_init(g_state);
    view_t loaded = view(id);
    server(1, 0, 0, 0);
    dl_resume(id);
    view_t v = wait_for(id, 0);
    /* assert */
    check(mid.done >= FILE_SIZE / 3 && !strcmp(loaded.state, "paused") && loaded.done > 0,
          "resume: the paused download came back with its progress");
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "resume: done and bytes match");
    check(S.sent < FILE_SIZE - loaded.done / 2, "resume: what was done was not downloaded again");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_file_changed_on_server_starts_over(void)
{
    /* arrange */
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    /* act */
    pthread_mutex_lock(&S.lock);
    S.seed = 5;
    pthread_mutex_unlock(&S.lock);
    server(1, 0, 0, 0);
    dl_resume(id);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 5), "changed file: started over, new bytes match");
    dl_remove(id);
    remove_file("game.bin");
    S.seed = 0;
}

static void test_dl_cancel_deletes_temporary_files(void)
{
    /* arrange */
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    wait_for(id, 1024 * 1024);
    int part_existed = exists_in_dl("game.bin.part");
    /* act */
    dl_remove(id);
    for (int i = 0; i < 500 && view(id).found; i++) sleep_ms(10);
    /* assert */
    check(part_existed, "cancel: the part file existed while running");
    check(!view(id).found, "cancel: left the list");
    check(!exists_in_dl("game.bin.part") && !exists_in_dl("game.bin.part.json"), "cancel: temporary files deleted");
}

static void test_dl_add_outside_roots_refused(void)
{
    /* arrange */
    char err[192];
    /* act */
    int id = dl_add("http://127.0.0.1/x", "/etc", "", 8, 0, err, sizeof(err));
    int bad = dl_add("ftp://x/y", g_dl_dir, "", 8, 0, err, sizeof(err));
    /* assert */
    check(!id && !bad, "folder outside the roots and non-http links refused");
}

static int file_matches_at(const char *dir, const char *name, int seed)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    long long i = 0;
    int c, ok = 1;
    while ((c = fgetc(f)) != EOF) {
        if ((unsigned char)c != byte_at(i, seed)) ok = 0;
        i++;
    }
    fclose(f);
    return ok && i == FILE_SIZE;
}

static void test_dl_usb_sequential_mode(void)
{
    char usb_dir[320], url[128], err[192], fpath[600];
    snprintf(usb_dir, sizeof(usb_dir), "%s/usb0", g_root);
    mkdir(usb_dir, 0777);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/files/usbgame.bin", g_port);

    /* Multi-connection sequential download with mid-stream cuts */
    server(1, 0, 2, 100);
    int id = dl_add(url, usb_dir, "", 8, 0, err, sizeof(err));
    view_t v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && file_matches_at(usb_dir, v.name, 0),
          "usb sequential: 8 conns + cuts, exact byte match");
    check(v.accepted >= 2, "usb sequential: used multiple parallel connections");
    snprintf(fpath, sizeof(fpath), "%s/%s", usb_dir, v.name);
    dl_remove(id);
    unlink(fpath);

    /* Pause and resume in USB sequential mode */
    server(1, 0, 0, 2500);
    id = dl_add(url, usb_dir, "", 2, 0, err, sizeof(err));
    wait_for(id, 4 * 1024 * 1024);
    dl_pause(id);
    wait_state(id, "paused");
    view_t paused = view(id);
    check(!strcmp(paused.state, "paused") && paused.done >= 4 * 1024 * 1024 && paused.done < FILE_SIZE,
          "usb sequential: paused cleanly mid-file");
    server(1, 0, 0, 0);
    dl_resume(id);
    v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && file_matches_at(usb_dir, v.name, 0),
          "usb sequential: resumed and exact byte match");
    snprintf(fpath, sizeof(fpath), "%s/%s", usb_dir, v.name);
    dl_remove(id);
    unlink(fpath);
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_dl_XXXXXX";
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(g_state, sizeof(g_state), "%s/state", g_root);
    snprintf(g_dl_dir, sizeof(g_dl_dir), "%s/dl", g_root);
    mkdir(g_state, 0777);
    mkdir(g_dl_dir, 0777);
    char logp[400];
    snprintf(logp, sizeof(logp), "%s/log.txt", g_root);
    log_init(logp);
    const char *roots[] = { g_root };
    fs_set_roots(roots, 1);
    if (!start_server() || !http_init() || !dl_init(g_state)) {
        printf("test_dl_local: setup failed\n");
        return 1;
    }

    test_dl_ranges_eight_connections_file_matches();
    test_dl_no_ranges_one_connection_file_matches();
    test_dl_server_limits_connections_goes_on_with_accepted();
    test_dl_cut_connections_retry_file_matches();
    test_dl_redirect_followed_file_matches();
    test_dl_pause_restart_resume_keeps_what_was_done();
    test_dl_file_changed_on_server_starts_over();
    test_dl_cancel_deletes_temporary_files();
    test_dl_add_outside_roots_refused();
    test_dl_usb_sequential_mode();
    dl_stop();

    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_dl_local: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
