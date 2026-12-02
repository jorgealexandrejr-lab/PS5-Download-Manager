#include "dl.h"
#include "fs.h"
#include "http.h"
#include "log.h"
#include "resolver.h"
#include "settings.h"
#include "ui_text.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_DL        64
#define MAX_SEG       256                   /* room to split with 64 connections */
#define MIN_SPLIT     (1024LL * 1024)       /* a split leaves at least this much to each side */
#define BUF_SIZE_2M    (2 * 1024 * 1024)    /* 2 MiB writes for <= 32 workers (64 MB max RAM) */
#define BUF_SIZE_1M    (1024 * 1024)        /* 1 MiB writes for > 32 workers (64 MB max RAM) */
#define SEQ_CHUNK_SIZE (4LL * 1024 * 1024)  /* 4 MiB ordered chunks for USB/exFAT sequential mode */
#define SEQ_MAX_CONNS  16                   /* max 16 * 4 MiB = 64 MiB RAM for USB/exFAT mode */
#define MAX_TRIES      6                    /* failures in a row before a connection gives up */
#define MAX_ROUNDS     2                    /* rounds of connections with no progress before failing */
#define SPACE_MARGIN   (16LL * 1024 * 1024)
#define DEFAULT_CONNS  32

enum { ST_QUEUED, ST_RUNNING, ST_PAUSED, ST_DONE, ST_FAILED };
static const char *const k_state[] = { "queued", "running", "paused", "done", "failed" };
enum { STOP_NONE, STOP_PAUSE, STOP_CANCEL, STOP_SHUTDOWN, STOP_FATAL };
enum { SLOT_FREE, SLOT_TODO, SLOT_BUSY, SLOT_READY, SLOT_FLUSHING };

typedef struct {
    long long off, len;
    int state;
    char *buf;
} seq_slot_t;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int win;
    int head;
    int assigned;
    int flushing;
    long long write_off;
    long long next_off;
    seq_slot_t slots[SEQ_MAX_CONNS];
} seq_ctl_t;

typedef struct {
    long long start, pos, end;  /* end is inclusive, -1 while the size is unknown */
    int owner;                  /* the worker on it, -1 for none */
} seg_t;

typedef struct dl dl_t;

typedef struct {
    dl_t *d;
    int idx;
    pthread_t th;
    int started;
    volatile int finished;
    http_conn_t *conn;          /* under g_lock, so it can be aborted */
    char name[8];
} worker_t;

struct dl {
    int used, id;
    char url[HTTP_URL_MAX];
    char resolved_url[HTTP_URL_MAX];
    char final_url[HTTP_URL_MAX];
    char dir[FS_PATH_MAX];
    char name[256];
    http_req_opts_t opts;
    int conns, insecure;
    int auto_extract, delete_after_extract, auto_install_pkg;
    int state;
    char error[192];
    int cert_error;
    long long size;
    int ranges;
    char etag[128], lastmod[64];
    seg_t seg[MAX_SEG];
    int nseg;
    long long done;
    long long recv;             /* bytes received, written or not, for the speed */
    /* while it runs */
    int active, accepted, refused;
    double speed, avg;
    volatile int stop;
    char werr[192];
    int fd;
    size_t buf_size;
    seq_ctl_t *seq;
    worker_t w[DL_MAX_CONNS];
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static dl_t g_dl[MAX_DL];
static int g_next_id = 1;
static char g_state_dir[FS_PATH_MAX];
static int g_dirty;
static volatile int g_running;
static pthread_t g_sched;
static pthread_t g_runner;
static int g_runner_busy, g_runner_joinable;
static dl_t *g_runner_dl;

/* Token bucket for optional global speed limit */
static pthread_mutex_t g_rate_lock = PTHREAD_MUTEX_INITIALIZER;
static long long g_rate_window_ms;
static long long g_rate_bytes;

/* ---------------------------------------------------------------- helpers */

static dl_t *find(int id)
{
    for (int i = 0; i < MAX_DL; i++)
        if (g_dl[i].used && g_dl[i].id == id) return &g_dl[i];
    return NULL;
}

static void part_path(const dl_t *d, char *out, size_t n, const char *ext)
{
    snprintf(out, n, "%s/%s%s", d->dir, d->name, ext);
}

static int exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n > 1 && dir[n - 1] == '/') n--;
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

static void host_of(const char *url, char *out, size_t n)
{
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    snprintf(out, n, "%.*s", (int)strcspn(s, "/?#"), s);
}

static void gb(long long bytes, char *out, size_t n)
{
    snprintf(out, n, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
}

static int write_file(const char *path, const char *data, size_t len)
{
    char tmp[FS_PATH_MAX + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    int ok = write(fd, data, len) == (ssize_t)len;
    if (close(fd) != 0) ok = 0;
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) unlink(tmp);
    return ok;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 && n < 4 * 1024 * 1024 ? malloc((size_t)n + 1) : NULL;
    if (buf) {
        size_t got = fread(buf, 1, (size_t)n, f);
        buf[got] = 0;
    }
    fclose(f);
    return buf;
}

static void throttle_bytes(dl_t *d, long long n)
{
    long long lim = settings_speed_limit();
    if (lim <= 0) return;
    for (;;) {
        if (d->stop) return;
        long long sleep_for = 0;
        pthread_mutex_lock(&g_rate_lock);
        long long now = now_ms();
        if (g_rate_window_ms == 0 || now - g_rate_window_ms >= 250) {
            g_rate_window_ms = now;
            g_rate_bytes = 0;
        }
        long long budget = lim / 4;
        if (budget < 16384) budget = 16384;
        if (g_rate_bytes < budget) {
            g_rate_bytes += n;
            pthread_mutex_unlock(&g_rate_lock);
            return;
        }
        sleep_for = 250 - (now - g_rate_window_ms);
        pthread_mutex_unlock(&g_rate_lock);
        if (sleep_for < 10) sleep_for = 10;
        if (sleep_for > 250) sleep_for = 250;
        sleep_ms((int)sleep_for);
    }
}

/* ---------------------------------------------------------------- saved state */

static void save_queue_locked(void)
{
    jb_t b;
    char path[FS_PATH_MAX + 16];
    jb_init(&b);
    jb_printf(&b, "{\"next_id\":%d,\"downloads\":[", g_next_id);
    int first = 1;
    for (int i = 0; i < MAX_DL; i++) {
        dl_t *d = &g_dl[i];
        if (!d->used) continue;
        int st = d->state == ST_RUNNING ? ST_QUEUED : d->state;
        jb_printf(&b, "%s{\"id\":%d,\"url\":", first ? "" : ",", d->id);
        jb_str(&b, d->url);
        jb_printf(&b, ",\"dir\":");
        jb_str(&b, d->dir);
        jb_printf(&b, ",\"name\":");
        jb_str(&b, d->name);
        jb_printf(&b, ",\"referer\":");
        jb_str(&b, d->opts.referer);
        jb_printf(&b, ",\"cookie\":");
        jb_str(&b, d->opts.cookie);
        jb_printf(&b, ",\"auth\":");
        jb_str(&b, d->opts.auth);
        jb_printf(&b, ",\"user_agent\":");
        jb_str(&b, d->opts.user_agent);
        jb_printf(&b, ",\"conns\":%d,\"insecure\":%d,\"auto_extract\":%d,\"delete_after_extract\":%d,\"auto_install_pkg\":%d,"
                  "\"state\":\"%s\",\"size\":%lld,\"done\":%lld,\"error\":",
                  d->conns, d->insecure, d->auto_extract, d->delete_after_extract, d->auto_install_pkg, k_state[st],
                  d->size, d->done);
        jb_str(&b, d->error);
        jb_printf(&b, ",\"cert_error\":%d}", d->cert_error);
        first = 0;
    }
    jb_printf(&b, "]}\n");
    snprintf(path, sizeof(path), "%s/queue.json", g_state_dir);
    if (!b.failed && !write_file(path, b.buf, b.len)) log_line("dl: queue.json not written (%s)", strerror(errno));
    jb_free(&b);
    g_dirty = 0;
}

static void save_part(dl_t *d)
{
    jb_t b;
    char path[FS_PATH_MAX + 300];
    jb_init(&b);
    pthread_mutex_lock(&g_lock);
    jb_printf(&b, "{\"size\":%lld,\"ranges\":%d,\"etag\":", d->size, d->ranges);
    jb_str(&b, d->etag);
    jb_printf(&b, ",\"lastmod\":");
    jb_str(&b, d->lastmod);
    jb_printf(&b, ",\"segs\":[");
    for (int i = 0; i < d->nseg; i++)
        jb_printf(&b, "%s[%lld,%lld,%lld]", i ? "," : "", d->seg[i].start, d->seg[i].pos, d->seg[i].end);
    jb_printf(&b, "]}\n");
    part_path(d, path, sizeof(path), ".part.json");
    pthread_mutex_unlock(&g_lock);
    if (!b.failed) write_file(path, b.buf, b.len);
    jb_free(&b);
}

static void load_part(dl_t *d)
{
    char path[FS_PATH_MAX + 300];
    part_path(d, path, sizeof(path), ".part.json");
    char *s = read_file(path);
    if (!s) return;
    d->size = json_num(s, "size", -1);
    d->ranges = json_bool(s, "ranges", 0);
    json_str(s, "etag", d->etag, sizeof(d->etag));
    json_str(s, "lastmod", d->lastmod, sizeof(d->lastmod));
    const char *arr = json_get(s, "segs"), *item, *p = arr;
    d->nseg = 0;
    d->done = 0;
    long long remaining = 0;
    while (p && d->nseg < MAX_SEG && (p = json_next(p, &item)) != NULL) {
        long long v[3];
        const char *q = item + 1;
        int k = 0;
        for (; k < 3; k++) {
            char *end;
            v[k] = strtoll(q, &end, 10);
            if (end == q) break;
            q = end + 1;
        }
        if (k < 3) break;
        seg_t *sg = &d->seg[d->nseg++];
        sg->start = v[0];
        sg->pos = v[1];
        sg->end = v[2];
        sg->owner = -1;
        if (sg->end >= 0 && sg->pos <= sg->end) remaining += sg->end - sg->pos + 1;
    }
    if (d->size > 0) d->done = d->size - remaining;
    free(s);
}

static void load_queue(void)
{
    char path[FS_PATH_MAX + 16];
    memset(g_dl, 0, sizeof(g_dl));
    for (int i = 0; i < MAX_DL; i++) g_dl[i].fd = -1;
    snprintf(path, sizeof(path), "%s/queue.json", g_state_dir);
    char *s = read_file(path);
    if (!s) return;
    g_next_id = (int)json_num(s, "next_id", 1);
    const char *p = json_get(s, "downloads"), *item;
    int n = 0;
    while (p && n < MAX_DL && (p = json_next(p, &item)) != NULL) {
        dl_t *d = &g_dl[n];
        char st[16];
        memset(d, 0, sizeof(*d));
        d->id = (int)json_num(item, "id", 0);
        if (d->id <= 0 || !json_str(item, "url", d->url, sizeof(d->url)) || !json_str(item, "dir", d->dir, sizeof(d->dir)))
            continue;
        json_str(item, "name", d->name, sizeof(d->name));
        json_str(item, "referer", d->opts.referer, sizeof(d->opts.referer));
        json_str(item, "cookie", d->opts.cookie, sizeof(d->opts.cookie));
        json_str(item, "auth", d->opts.auth, sizeof(d->opts.auth));
        json_str(item, "user_agent", d->opts.user_agent, sizeof(d->opts.user_agent));
        d->conns = (int)json_num(item, "conns", DEFAULT_CONNS);
        d->insecure = json_bool(item, "insecure", 0);
        d->auto_extract = json_bool(item, "auto_extract", 0);
        d->delete_after_extract = json_bool(item, "delete_after_extract", 0);
        d->auto_install_pkg = json_bool(item, "auto_install_pkg", 0);
        d->size = json_num(item, "size", -1);
        d->done = json_num(item, "done", 0);
        json_str(item, "error", d->error, sizeof(d->error));
        d->cert_error = json_bool(item, "cert_error", 0);
        json_str(item, "state", st, sizeof(st));
        d->state = ST_QUEUED;
        for (int k = 0; k < 5; k++)
            if (!strcmp(st, k_state[k])) d->state = k == ST_RUNNING ? ST_QUEUED : k;
        if (d->state != ST_DONE && d->name[0]) load_part(d);
        d->fd = -1;
        d->used = 1;
        if (d->id >= g_next_id) g_next_id = d->id + 1;
        n++;
    }
    free(s);
    log_line("dl: %d download(s) in the queue", n);
}

/* ---------------------------------------------------------------- workers */

static int acquire_locked(dl_t *d, int idx)
{
    for (int i = 0; i < d->nseg; i++) {
        seg_t *s = &d->seg[i];
        if (s->owner < 0 && (s->end < 0 || s->pos <= s->end)) {
            s->owner = idx;
            return i;
        }
    }
    if (!d->ranges || d->nseg >= MAX_SEG) return -1;
    int best = -1;
    long long best_left = 0;
    for (int i = 0; i < d->nseg; i++) {
        seg_t *s = &d->seg[i];
        if (s->owner < 0 || s->end < 0) continue;
        long long left = s->end - s->pos + 1;
        if (left > best_left) {
            best_left = left;
            best = i;
        }
    }
    if (best < 0 || best_left < 2 * MIN_SPLIT) return -1;
    seg_t *old = &d->seg[best], *s = &d->seg[d->nseg];
    long long mid = old->pos + best_left / 2;
    s->start = s->pos = mid;
    s->end = old->end;
    s->owner = idx;
    old->end = mid - 1;
    return d->nseg++;
}

static void release(dl_t *d, int si)
{
    pthread_mutex_lock(&g_lock);
    if (si >= 0) d->seg[si].owner = -1;
    pthread_mutex_unlock(&g_lock);
}

static void set_werr(dl_t *d, const char *msg)
{
    pthread_mutex_lock(&g_lock);
    snprintf(d->werr, sizeof(d->werr), "%s", msg);
    pthread_mutex_unlock(&g_lock);
}

static void backoff(dl_t *d, int sec)
{
    for (int i = 0; i < sec * 10 && !d->stop; i++) sleep_ms(100);
}

static int write_at(dl_t *d, const char *buf, long long len, long long off)
{
    long long w = 0;
    while (w < len) {
        ssize_t k = pwrite(d->fd, buf + w, (size_t)(len - w), (off_t)(off + w));
        if (k <= 0) {
            char msg[192];
            snprintf(msg, sizeof(msg), "cannot write the file: %s", errno == ENOSPC ? "drive full" : strerror(errno));
            pthread_mutex_lock(&g_lock);
            snprintf(d->error, sizeof(d->error), "%s", msg);
            d->stop = STOP_FATAL;
            pthread_mutex_unlock(&g_lock);
            log_line("dl %d: %s", d->id, msg);
            return 0;
        }
        w += k;
    }
    return 1;
}

static int work_segment(worker_t *w, int si, char *buf, size_t buf_sz)
{
    dl_t *d = w->d;
    int fails = 0, use_original = 0;
    for (;;) {
        if (d->stop) return 0;
        pthread_mutex_lock(&g_lock);
        long long pos = d->seg[si].pos, end = d->seg[si].end;
        pthread_mutex_unlock(&g_lock);
        if (end >= 0 && pos > end) return 1;

        http_info_t info;
        int ignored_range = 0;
        const char *url = use_original ? d->resolved_url : d->final_url;
        http_conn_t *c = http_get_ex(url, d->ranges ? pos : -1, d->ranges ? end : -1, d->insecure, &d->opts, &info,
                                     NULL, 0);
        if (c && d->ranges && (info.status != 206 || info.range_start != pos)) {
            http_close(c);
            c = NULL;
            ignored_range = 1;
            snprintf(info.error, sizeof(info.error), "the server ignored the range (HTTP %d)", info.status);
        }
        if (!c) {
            if (info.status == 403 && !use_original && strcmp(d->resolved_url, d->final_url)) {
                use_original = 1;
                continue;
            }
            int limit = ignored_range || info.status == 403 || info.status == 429 || info.status == 503 ||
                        info.status == 509;
            pthread_mutex_lock(&g_lock);
            int others = d->active;
            pthread_mutex_unlock(&g_lock);
            if (limit && others > 0) {
                pthread_mutex_lock(&g_lock);
                d->refused++;
                snprintf(d->werr, sizeof(d->werr), "%s", info.error);
                d->seg[si].owner = -1;
                pthread_mutex_unlock(&g_lock);
                log_line("dl %d: connection %d refused (%s); going on with %d", d->id, w->idx + 1, info.error, others);
                return 0;
            }
            set_werr(d, info.error);
            if (++fails >= MAX_TRIES) {
                log_line("dl %d: connection %d gave up after %d tries: %s", d->id, w->idx + 1, fails, info.error);
                release(d, si);
                return 0;
            }
            log_line("dl %d: connection %d try %d failed: %s", d->id, w->idx + 1, fails, info.error);
            backoff(d, fails < 5 ? 1 << fails : 30);
            continue;
        }

        pthread_mutex_lock(&g_lock);
        w->conn = c;
        d->active++;
        if (d->active > d->accepted) d->accepted = d->active;
        pthread_mutex_unlock(&g_lock);

        long long got = 0, at = pos;
        size_t fill = 0;
        int ended = 0, broken = 0, seg_done = 0;
        while (!seg_done) {
            int n = d->stop ? 0 : http_read(c, buf + fill, buf_sz - fill);
            if (n > 0) {
                fill += (size_t)n;
                pthread_mutex_lock(&g_lock);
                d->recv += n;
                pthread_mutex_unlock(&g_lock);
                throttle_bytes(d, n);
            }
            if (n == 0 && !d->stop) ended = 1;
            if (n < 0) broken = 1;
            if (fill == buf_sz || n <= 0) {
                pthread_mutex_lock(&g_lock);
                long long e = d->seg[si].end;
                pthread_mutex_unlock(&g_lock);
                long long k = (long long)fill;
                if (e >= 0 && at + k - 1 > e) k = e - at + 1;
                if (k > 0 && !write_at(d, buf, k, at)) break;
                if (k > 0) {
                    pthread_mutex_lock(&g_lock);
                    d->seg[si].pos = at + k;
                    d->done += k;
                    pthread_mutex_unlock(&g_lock);
                    got += k;
                }
                at += (long long)fill;
                fill = 0;
                if (e >= 0 && at > e) seg_done = 1;
            }
            if (n <= 0) break;
        }

        pthread_mutex_lock(&g_lock);
        w->conn = NULL;
        d->active--;
        long long p = d->seg[si].pos, e = d->seg[si].end;
        if (ended && e < 0) {
            d->seg[si].end = p - 1;
            d->size = p;
            e = p - 1;
        }
        pthread_mutex_unlock(&g_lock);
        http_close(c);
        if (d->stop) return 0;
        if (e >= 0 && p > e) return 1;

        if (got > 0) fails = 0;
        if (!d->ranges) {
            pthread_mutex_lock(&g_lock);
            d->done -= d->seg[si].pos - d->seg[si].start;
            d->seg[si].pos = d->seg[si].start;
            pthread_mutex_unlock(&g_lock);
        }
        char msg[96];
        snprintf(msg, sizeof(msg), "the connection %s", broken ? "failed while reading" : "was closed early");
        set_werr(d, msg);
        if (++fails >= MAX_TRIES) {
            log_line("dl %d: connection %d gave up: %s", d->id, w->idx + 1, msg);
            release(d, si);
            return 0;
        }
        backoff(d, 1);
    }
}

static void *worker_main(void *arg)
{
    worker_t *w = arg;
    dl_t *d = w->d;
    log_thread_name(w->name);
    size_t buf_sz = d->buf_size ? d->buf_size : BUF_SIZE_1M;
    char *buf = malloc(buf_sz);
    if (!buf) log_line("dl %d: connection %d has no memory for its buffer", d->id, w->idx + 1);
    while (buf && !d->stop) {
        pthread_mutex_lock(&g_lock);
        int si = acquire_locked(d, w->idx);
        pthread_mutex_unlock(&g_lock);
        if (si < 0 || !work_segment(w, si, buf, buf_sz)) break;
    }
    free(buf);
    __atomic_store_n(&w->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* ---------------------------------------------------------------- USB/exFAT sequential engine */

static int is_usb_nonsparse(const char *dir)
{
#ifdef __PROSPERO__
    return fs_is_external(dir);
#else
    return fs_is_external(dir) || strstr(dir, "/usb") != NULL || strstr(dir, "/ext") != NULL;
#endif
}

static seq_ctl_t *seq_create(int win, long long start_off)
{
    if (win < 1) win = 1;
    if (win > SEQ_MAX_CONNS) win = SEQ_MAX_CONNS;
    seq_ctl_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    s->win = win;
    s->write_off = start_off;
    s->next_off = start_off;
    return s;
}

static void seq_reset_round(seq_ctl_t *s, long long start_off)
{
    pthread_mutex_lock(&s->lock);
    s->head = 0;
    s->assigned = 0;
    s->flushing = 0;
    s->write_off = start_off;
    s->next_off = start_off;
    for (int i = 0; i < s->win; i++) s->slots[i].state = SLOT_FREE;
    pthread_mutex_unlock(&s->lock);
}

static void seq_wake(seq_ctl_t *s)
{
    pthread_mutex_lock(&s->lock);
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static void seq_destroy(seq_ctl_t *s)
{
    if (!s) return;
    for (int i = 0; i < s->win; i++) free(s->slots[i].buf);
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static int seq_acquire(dl_t *d, seq_ctl_t *s, int *out_slot, char **out_buf, long long *out_off, long long *out_len)
{
    pthread_mutex_lock(&s->lock);
    for (;;) {
        if (d->stop || s->write_off >= d->size) {
            pthread_mutex_unlock(&s->lock);
            return 0;
        }
        /* 1. Re-claim lowest-offset failed slot first so the head never stalls */
        for (int step = 0; step < s->assigned; step++) {
            int i = (s->head + step) % s->win;
            if (s->slots[i].state == SLOT_TODO) {
                s->slots[i].state = SLOT_BUSY;
                *out_slot = i;
                *out_buf = s->slots[i].buf;
                *out_off = s->slots[i].off;
                *out_len = s->slots[i].len;
                pthread_mutex_unlock(&s->lock);
                return 1;
            }
        }
        /* 2. Allocate next sequential chunk if window has room */
        if (s->assigned < s->win && s->next_off < d->size) {
            int i = (s->head + s->assigned) % s->win;
            if (!s->slots[i].buf) {
                s->slots[i].buf = malloc(SEQ_CHUNK_SIZE);
                if (!s->slots[i].buf) {
                    pthread_mutex_unlock(&s->lock);
                    pthread_mutex_lock(&g_lock);
                    snprintf(d->error, sizeof(d->error), "out of memory");
                    d->stop = STOP_FATAL;
                    pthread_mutex_unlock(&g_lock);
                    seq_wake(s);
                    return 0;
                }
            }
            long long off = s->next_off;
            long long len = d->size - off;
            if (len > SEQ_CHUNK_SIZE) len = SEQ_CHUNK_SIZE;
            s->next_off += len;
            s->assigned++;
            s->slots[i].off = off;
            s->slots[i].len = len;
            s->slots[i].state = SLOT_BUSY;
            *out_slot = i;
            *out_buf = s->slots[i].buf;
            *out_off = off;
            *out_len = len;
            pthread_mutex_unlock(&s->lock);
            return 1;
        }
        /* 3. Window full (waiting for head chunk to finish and flush) */
        pthread_cond_wait(&s->cond, &s->lock);
    }
}

static void seq_release_todo(seq_ctl_t *s, int slot)
{
    pthread_mutex_lock(&s->lock);
    if (s->slots[slot].state == SLOT_BUSY) s->slots[slot].state = SLOT_TODO;
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static void seq_mark_ready_and_flush(dl_t *d, seq_ctl_t *s, int slot)
{
    pthread_mutex_lock(&s->lock);
    s->slots[slot].state = SLOT_READY;
    if (s->flushing) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    s->flushing = 1;
    while (s->assigned > 0 && s->slots[s->head].state == SLOT_READY && !d->stop) {
        int h = s->head;
        char *wbuf = s->slots[h].buf;
        long long woff = s->slots[h].off;
        long long wlen = s->slots[h].len;
        s->slots[h].state = SLOT_FLUSHING;
        pthread_mutex_unlock(&s->lock);

        int wok = write_at(d, wbuf, wlen, woff);
        if (wok) {
            pthread_mutex_lock(&g_lock);
            d->seg[0].pos = woff + wlen;
            d->done = woff + wlen;
            pthread_mutex_unlock(&g_lock);
        }

        pthread_mutex_lock(&s->lock);
        if (!wok) {
            s->slots[h].state = SLOT_TODO;
            break;
        }
        s->slots[h].state = SLOT_FREE;
        s->write_off = woff + wlen;
        s->head = (s->head + 1) % s->win;
        s->assigned--;
        pthread_cond_broadcast(&s->cond);
    }
    s->flushing = 0;
    if (d->stop || s->write_off >= d->size) pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static int work_seq_slot(worker_t *w, char *buf, long long off, long long len)
{
    dl_t *d = w->d;
    long long pos = 0;
    int fails = 0, use_original = 0;
    while (pos < len) {
        if (d->stop) return 0;
        long long req_start = off + pos;
        long long req_end = off + len - 1;
        http_info_t info;
        int ignored_range = 0;
        const char *url = use_original ? d->resolved_url : d->final_url;
        http_conn_t *c = http_get_ex(url, req_start, req_end, d->insecure, &d->opts, &info, NULL, 0);
        if (c && (info.status != 206 || info.range_start != req_start)) {
            http_close(c);
            c = NULL;
            ignored_range = 1;
            snprintf(info.error, sizeof(info.error), "the server ignored the range (HTTP %d)", info.status);
        }
        if (!c) {
            if (info.status == 403 && !use_original && strcmp(d->resolved_url, d->final_url)) {
                use_original = 1;
                continue;
            }
            int limit = ignored_range || info.status == 403 || info.status == 429 || info.status == 503 ||
                        info.status == 509;
            pthread_mutex_lock(&g_lock);
            int others = d->active;
            pthread_mutex_unlock(&g_lock);
            if (limit && others > 0) {
                pthread_mutex_lock(&g_lock);
                d->refused++;
                snprintf(d->werr, sizeof(d->werr), "%s", info.error);
                pthread_mutex_unlock(&g_lock);
                log_line("dl %d: connection %d refused (%s); going on with %d", d->id, w->idx + 1, info.error, others);
                return 0;
            }
            set_werr(d, info.error);
            if (++fails >= MAX_TRIES) {
                log_line("dl %d: connection %d gave up after %d tries: %s", d->id, w->idx + 1, fails, info.error);
                return 0;
            }
            log_line("dl %d: connection %d try %d failed: %s", d->id, w->idx + 1, fails, info.error);
            backoff(d, fails < 5 ? 1 << fails : 30);
            continue;
        }

        pthread_mutex_lock(&g_lock);
        w->conn = c;
        d->active++;
        if (d->active > d->accepted) d->accepted = d->active;
        pthread_mutex_unlock(&g_lock);

        long long got = 0;
        int broken = 0;
        while (pos < len) {
            int n = d->stop ? 0 : http_read(c, buf + pos, (size_t)(len - pos));
            if (n > 0) {
                pos += n;
                got += n;
                pthread_mutex_lock(&g_lock);
                d->recv += n;
                pthread_mutex_unlock(&g_lock);
                throttle_bytes(d, n);
            } else {
                if (n < 0) broken = 1;
                break;
            }
        }

        pthread_mutex_lock(&g_lock);
        w->conn = NULL;
        d->active--;
        pthread_mutex_unlock(&g_lock);
        http_close(c);

        if (d->stop) return 0;
        if (pos >= len) return 1;
        if (got > 0) fails = 0;
        char msg[96];
        snprintf(msg, sizeof(msg), "the connection %s", broken ? "failed while reading" : "was closed early");
        set_werr(d, msg);
        if (++fails >= MAX_TRIES) {
            log_line("dl %d: connection %d gave up: %s", d->id, w->idx + 1, msg);
            return 0;
        }
        backoff(d, 1);
    }
    return 1;
}

static void *seq_worker_main(void *arg)
{
    worker_t *w = arg;
    dl_t *d = w->d;
    seq_ctl_t *s = d->seq;
    log_thread_name(w->name);
    while (!d->stop) {
        int slot = -1;
        char *buf = NULL;
        long long off = 0, len = 0;
        if (!seq_acquire(d, s, &slot, &buf, &off, &len)) break;
        if (work_seq_slot(w, buf, off, len)) {
            seq_mark_ready_and_flush(d, s, slot);
        } else {
            seq_release_todo(s, slot);
            break;
        }
    }
    __atomic_store_n(&w->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* ---------------------------------------------------------------- one download */

static int complete_locked(const dl_t *d)
{
    if (d->nseg == 0) return 0;
    for (int i = 0; i < d->nseg; i++)
        if (d->seg[i].end < 0 || d->seg[i].pos <= d->seg[i].end) return 0;
    return 1;
}

static void fail(dl_t *d, const char *msg, int cert)
{
    char name[256];
    pthread_mutex_lock(&g_lock);
    d->state = ST_FAILED;
    snprintf(d->error, sizeof(d->error), "%s", msg);
    d->cert_error = cert;
    d->speed = 0;
    if (d->name[0]) snprintf(name, sizeof(name), "%s", d->name);
    else host_of(d->url, name, sizeof(name));
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    log_line("dl %d: failed: %s", d->id, msg);
    notify_ps5(ui_text(UI_DL_FAILED), name);
}

static void pick_name(dl_t *d, const char *wanted)
{
    char clean[256], cand[256], path[FS_PATH_MAX + 300];
    fs_clean_name(wanted, clean, sizeof(clean));
    const char *dot = strrchr(clean, '.');
    size_t stem = dot && dot != clean ? (size_t)(dot - clean) : strlen(clean);
    for (int i = 0; i < 10000; i++) {
        if (i == 0) snprintf(cand, sizeof(cand), "%s", clean);
        else snprintf(cand, sizeof(cand), "%.*s (%d)%s", (int)stem, clean, i, clean + stem);
        int taken = 0;
        snprintf(path, sizeof(path), "%s/%s", d->dir, cand);
        if (exists(path)) taken = 1;
        snprintf(path, sizeof(path), "%s/%s.part", d->dir, cand);
        if (exists(path)) taken = 1;
        pthread_mutex_lock(&g_lock);
        for (int k = 0; k < MAX_DL && !taken; k++)
            if (g_dl[k].used && &g_dl[k] != d && g_dl[k].state != ST_DONE && !strcmp(g_dl[k].dir, d->dir) &&
                !strcmp(g_dl[k].name, cand))
                taken = 1;
        if (!taken) snprintf(d->name, sizeof(d->name), "%s", cand);
        pthread_mutex_unlock(&g_lock);
        if (!taken) return;
    }
}

static void delete_files(const char *dir, const char *name)
{
    char path[FS_PATH_MAX + 300];
    if (!name[0]) return;
    snprintf(path, sizeof(path), "%s/%s.part", dir, name);
    unlink(path);
    snprintf(path, sizeof(path), "%s/%s.part.json", dir, name);
    unlink(path);
}

static void finish_stopped(dl_t *d, int stop)
{
    if (stop == STOP_CANCEL) {
        delete_files(d->dir, d->name);
        pthread_mutex_lock(&g_lock);
        d->used = 0;
        g_dirty = 1;
        pthread_mutex_unlock(&g_lock);
        log_line("dl %d: cancelled, temporary files deleted", d->id);
        return;
    }
    pthread_mutex_lock(&g_lock);
    d->state = stop == STOP_PAUSE ? ST_PAUSED : ST_QUEUED;
    d->speed = 0;
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    log_line("dl %d: %s at %lld of %lld", d->id, stop == STOP_PAUSE ? "paused" : "stopped for shutdown", d->done, d->size);
}

static void run(dl_t *d)
{
    char where[300], host[256], msg[192], resolved_name[256] = "";
    http_info_t info;
    long long t_start = now_ms();

    http_url_for_log(d->url, where, sizeof(where));
    host_of(d->url, host, sizeof(host));
    log_line("dl %d: starting %s, %d connection(s)%s", d->id, where, d->conns, d->insecure ? ", certificate not checked" : "");

    /* 0. Resolve supported file-host links (Pixeldrain, Google Drive, MediaFire, Buzzheavier, Gofile, etc.) */
    resolver_resolve(d->url, d->insecure, &d->opts, d->resolved_url, sizeof(d->resolved_url), resolved_name,
                     sizeof(resolved_name));

    /* 1. Probe: one byte, to learn the size, whether ranges work, and where redirects end */
    http_conn_t *c = http_get_ex(d->resolved_url, 0, 0, d->insecure, &d->opts, &info, d->final_url,
                                 sizeof(d->final_url));
    if (!c) {
        if (d->stop) finish_stopped(d, d->stop);
        else fail(d, info.error, info.cert_error);
        return;
    }
    int ranges = info.status == 206 && info.range_total > 0;
    long long size = ranges ? info.range_total : info.status == 200 ? info.length : -1;
    http_close(c);
    http_url_for_log(d->final_url, where, sizeof(where));
    log_line("dl %d: %s answers HTTP %d, size %lld, ranges %s%s%s", d->id, where, info.status, size, ranges ? "yes" : "no",
             info.etag[0] ? ", ETag " : "", info.etag);

    /* 2. Name, and whether what is on disk can be kept */
    if (!d->name[0]) {
        char wanted[256];
        if (info.filename[0]) snprintf(wanted, sizeof(wanted), "%s", info.filename);
        else if (resolved_name[0]) snprintf(wanted, sizeof(wanted), "%s", resolved_name);
        else if (!http_url_name(d->final_url, wanted, sizeof(wanted)) &&
                 !http_url_name(d->url, wanted, sizeof(wanted)))
            snprintf(wanted, sizeof(wanted), "download");
        pick_name(d, wanted);
        log_line("dl %d: file name %s", d->id, d->name);
    }
    char part[FS_PATH_MAX + 300];
    part_path(d, part, sizeof(part), ".part");
    const char *why = NULL;
    pthread_mutex_lock(&g_lock);
    if (d->nseg > 0) {
        if (!exists(part)) why = "the temporary file is gone";
        else if (!ranges) why = "the server cannot resume";
        else if (d->size != size) why = "the file size changed on the server";
        else if (d->etag[0] && info.etag[0] && strcmp(d->etag, info.etag)) why = "the file changed on the server (ETag)";
        else if (!d->etag[0] && d->lastmod[0] && info.last_modified[0] && strcmp(d->lastmod, info.last_modified))
            why = "the file changed on the server (Last-Modified)";
    }
    int restart = d->nseg == 0 || why;
    if (restart) {
        d->nseg = 0;
        d->done = 0;
    }
    d->size = size;
    d->ranges = ranges;
    snprintf(d->etag, sizeof(d->etag), "%s", info.etag);
    snprintf(d->lastmod, sizeof(d->lastmod), "%s", info.last_modified);
    pthread_mutex_unlock(&g_lock);
    if (why) log_line("dl %d: starting over: %s", d->id, why);
    else if (!restart) log_line("dl %d: resuming at %lld of %lld", d->id, d->done, d->size);
    notify_ps5(ui_text(UI_DL_STARTED), d->name);

    long long free_b = fs_free_bytes(d->dir);
    if (size > 0 && free_b >= 0 && size - d->done + SPACE_MARGIN > free_b) {
        char need[32], have[32];
        gb(size - d->done, need, sizeof(need));
        gb(free_b, have, sizeof(have));
        snprintf(msg, sizeof(msg), "not enough space: needs %s, %s free", need, have);
        fail(d, msg, 0);
        return;
    }

    d->fd = open(part, O_RDWR | O_CREAT | (restart ? O_TRUNC : 0), 0666);
    if (d->fd < 0) {
        snprintf(msg, sizeof(msg), "cannot create the file (%s)", strerror(errno));
        fail(d, msg, 0);
        return;
    }
    /* Instant sparse pre-sizing on UFS (/data) to reduce fragmentation; skip on USB/exFAT where
     * ftruncate can synchronously zero-fill multi-GB files. */
    if (restart && size > 0 && strncmp(d->dir, "/data", 5) == 0) {
        if (ftruncate(d->fd, (off_t)size) != 0)
            log_line("dl %d: pre-size skipped (%s)", d->id, strerror(errno));
    }

    /* 3. Segments (or ordered sequential chunk mode on USB/exFAT to prevent multi-GB zero-fill stalls) */
    int seq_mode = ranges && size > 0 && d->conns > 1 && is_usb_nonsparse(d->dir) && (restart || d->nseg <= 1);
    int seq_workers = 0;
    if (seq_mode) {
        seq_workers = d->conns > SEQ_MAX_CONNS ? SEQ_MAX_CONNS : d->conns;
        long long rem_chunks = (size - d->done + SEQ_CHUNK_SIZE - 1) / SEQ_CHUNK_SIZE;
        if (rem_chunks < 1) rem_chunks = 1;
        if (seq_workers > rem_chunks) seq_workers = (int)rem_chunks;
        d->seq = seq_create(seq_workers, d->done);
        if (!d->seq) seq_mode = 0;
    }

    pthread_mutex_lock(&g_lock);
    if (seq_mode) {
        d->nseg = 1;
        d->seg[0].start = 0;
        d->seg[0].pos = d->done;
        d->seg[0].end = size - 1;
        d->seg[0].owner = -1;
    } else if (d->nseg == 0) {
        int n = 1;
        if (ranges && size > 0) {
            n = d->conns;
            while (n > 1 && size / n < MIN_SPLIT) n--;
        }
        long long step = size > 0 ? size / n : 0;
        for (int i = 0; i < n; i++) {
            d->seg[i].start = d->seg[i].pos = step * i;
            d->seg[i].end = size > 0 ? (i == n - 1 ? size - 1 : step * (i + 1) - 1) : -1;
        }
        d->nseg = n;
    }
    for (int i = 0; i < d->nseg; i++) d->seg[i].owner = -1;
    d->accepted = d->refused = 0;
    d->werr[0] = 0;
    d->buf_size = d->conns <= 32 ? BUF_SIZE_2M : BUF_SIZE_1M;
    pthread_mutex_unlock(&g_lock);
    if (seq_mode)
        log_line("dl %d: USB/exFAT sequential mode: %d connection(s), %lld MiB chunks", d->id, seq_workers,
                 SEQ_CHUNK_SIZE / (1024LL * 1024));
    save_part(d);

    /* 4. Connections, in rounds */
    long long done_at_start = d->done, last_save = now_ms();
    d->recv = d->done;
    long long samples_t[8], samples_b[8];
    int ns = 0, rounds_idle = 0, nworkers = seq_mode ? seq_workers : (ranges ? d->conns : 1);
    for (;;) {
        long long round_start_done = d->done;
        if (seq_mode) {
            seq_reset_round(d->seq, d->done);
            pthread_mutex_lock(&g_lock);
            d->recv = d->done;
            pthread_mutex_unlock(&g_lock);
        }
        for (int i = 0; i < nworkers; i++) {
            worker_t *w = &d->w[i];
            memset(w, 0, sizeof(*w));
            w->d = d;
            w->idx = i;
            snprintf(w->name, sizeof(w->name), "dl%d.%d", d->id % 100, i + 1);
            w->started = thread_start(&w->th, seq_mode ? seq_worker_main : worker_main, w, w->name);
            if (!w->started) w->finished = 1;
        }
        for (;;) {
            sleep_ms(250);
            long long now = now_ms();
            int alive = 0;
            for (int i = 0; i < nworkers; i++)
                if (!__atomic_load_n(&d->w[i].finished, __ATOMIC_ACQUIRE)) alive++;
            int stopped = 0;
            pthread_mutex_lock(&g_lock);
            stopped = d->stop;
            if (stopped) {
                for (int i = 0; i < nworkers; i++)
                    if (d->w[i].conn) http_abort(d->w[i].conn);
            }
            if (ns == 8) {
                memmove(samples_t, samples_t + 1, sizeof(samples_t[0]) * 7);
                memmove(samples_b, samples_b + 1, sizeof(samples_b[0]) * 7);
                ns = 7;
            }
            samples_t[ns] = now;
            samples_b[ns] = d->recv;
            ns++;
            if (ns > 1 && samples_t[ns - 1] > samples_t[0])
                d->speed = (double)(samples_b[ns - 1] - samples_b[0]) * 1000.0 / (double)(samples_t[ns - 1] - samples_t[0]);
            if (now > t_start) d->avg = (double)(d->recv - done_at_start) * 1000.0 / (double)(now - t_start);
            pthread_mutex_unlock(&g_lock);
            if (stopped && d->seq) seq_wake(d->seq);
            if (now - last_save >= 2000) {
                save_part(d);
                last_save = now;
            }
            if (!alive) break;
        }
        for (int i = 0; i < nworkers; i++)
            if (d->w[i].started) pthread_join(d->w[i].th, NULL);
        pthread_mutex_lock(&g_lock);
        int complete = complete_locked(d);
        int accepted = d->accepted;
        pthread_mutex_unlock(&g_lock);
        if (complete || d->stop) break;
        rounds_idle = d->done > round_start_done ? 0 : rounds_idle + 1;
        if (rounds_idle >= MAX_ROUNDS) break;
        nworkers = ranges ? (accepted > 0 ? accepted : 1) : 1;
        if (nworkers > d->conns) nworkers = d->conns;
        if (seq_mode && nworkers > d->seq->win) nworkers = d->seq->win;
        log_line("dl %d: round ended with work left (%s); again with %d connection(s)", d->id,
                 d->werr[0] ? d->werr : "no error", nworkers);
        backoff(d, rounds_idle ? 5 : 1);
    }
    if (d->seq) {
        seq_destroy(d->seq);
        d->seq = NULL;
    }

    /* 5. The outcome */
    long long secs10 = (now_ms() - t_start) / 100;
    pthread_mutex_lock(&g_lock);
    int complete = complete_locked(d), stop = d->stop;
    double avg = d->avg;
    int accepted = d->accepted, refused = d->refused;
    pthread_mutex_unlock(&g_lock);
    log_line("dl %d: %lld bytes in %lld.%lld s, average %.2f MB/s, %d connection(s) at most, %d refused", d->id,
             d->done - done_at_start, secs10 / 10, secs10 % 10, avg / (1024.0 * 1024.0), accepted, refused);
    http_log_pools();
    if (complete) fsync(d->fd);
    close(d->fd);
    d->fd = -1;

    if (stop == STOP_CANCEL) {
        finish_stopped(d, stop);
        return;
    }
    if (complete) {
        char final_path[FS_PATH_MAX + 300], json[FS_PATH_MAX + 300];
        snprintf(final_path, sizeof(final_path), "%s/%s", d->dir, d->name);
        if (exists(final_path)) {
            char old[256];
            snprintf(old, sizeof(old), "%s", d->name);
            pick_name(d, old);
            snprintf(final_path, sizeof(final_path), "%s/%s", d->dir, d->name);
        }
        part_path(d, json, sizeof(json), ".part.json");
        if (rename(part, final_path) != 0) {
            snprintf(msg, sizeof(msg), "the file is complete but could not be renamed (%s)", strerror(errno));
            fail(d, msg, 0);
            return;
        }
        unlink(json);
        pthread_mutex_lock(&g_lock);
        d->state = ST_DONE;
        d->speed = 0;
        d->error[0] = 0;
        int do_extract = d->auto_extract;
        int del_arc = d->delete_after_extract;
        int do_pkg = d->auto_install_pkg;
        g_dirty = 1;
        pthread_mutex_unlock(&g_lock);
        log_line("dl %d: done: %s", d->id, final_path);
        notify_ps5(ui_text(UI_DL_DONE), d->name);

        if (do_extract && fs_is_archive(d->name)) {
            char xerr[192] = "";
            if (!fs_extract(final_path, d->dir, del_arc, xerr, sizeof(xerr)))
                log_line("dl %d: auto-extract skipped: %s", d->id, xerr);
        } else if (do_pkg && fs_is_pkg(d->name)) {
            char perr[192] = "";
            if (!fs_install_pkg(final_path, perr, sizeof(perr)))
                log_line("dl %d: auto-install PKG skipped: %s", d->id, perr);
        }
        return;
    }
    save_part(d);
    if (stop == STOP_PAUSE || stop == STOP_SHUTDOWN) {
        finish_stopped(d, stop);
        return;
    }
    if (stop == STOP_FATAL) {
        fail(d, d->error, 0);
        return;
    }
    fail(d, d->werr[0] ? d->werr : "the server stopped sending", 0);
}

static void *runner_main(void *arg)
{
    dl_t *d = arg;
    run(d);
    pthread_mutex_lock(&g_lock);
    g_runner_busy = 0;
    g_runner_dl = NULL;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void *sched_main(void *arg)
{
    (void)arg;
    while (g_running) {
        pthread_mutex_lock(&g_lock);
        if (!g_runner_busy && g_runner_joinable) {
            pthread_mutex_unlock(&g_lock);
            pthread_join(g_runner, NULL);
            pthread_mutex_lock(&g_lock);
            g_runner_joinable = 0;
        }
        if (!g_runner_busy && !g_runner_joinable) {
            for (int i = 0; i < MAX_DL; i++) {
                dl_t *d = &g_dl[i];
                if (!d->used || d->state != ST_QUEUED) continue;
                d->state = ST_RUNNING;
                d->stop = STOP_NONE;
                d->error[0] = 0;
                d->cert_error = 0;
                d->speed = d->avg = 0;
                d->active = 0;
                g_runner_busy = 1;
                g_runner_dl = d;
                if (thread_start(&g_runner, runner_main, d, "download")) {
                    g_runner_joinable = 1;
                } else {
                    g_runner_busy = 0;
                    g_runner_dl = NULL;
                    d->state = ST_FAILED;
                    snprintf(d->error, sizeof(d->error), "could not start");
                }
                g_dirty = 1;
                break;
            }
        }
        if (g_dirty) save_queue_locked();
        pthread_mutex_unlock(&g_lock);
        sleep_ms(250);
    }
    return NULL;
}

/* ---------------------------------------------------------------- API */

int dl_init(const char *state_dir)
{
    snprintf(g_state_dir, sizeof(g_state_dir), "%s", state_dir);
    load_queue();
    g_running = 1;
    if (!thread_start(&g_sched, sched_main, NULL, "downloads")) {
        g_running = 0;
        return 0;
    }
    return 1;
}

void dl_stop(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_runner_dl) g_runner_dl->stop = STOP_SHUTDOWN;
    pthread_mutex_unlock(&g_lock);
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_sched, NULL);
    if (g_runner_joinable) {
        pthread_join(g_runner, NULL);
        g_runner_joinable = 0;
    }
    pthread_mutex_lock(&g_lock);
    save_queue_locked();
    pthread_mutex_unlock(&g_lock);
}

int dl_add_ex(const char *url, const char *dir, const char *name, int conns, int insecure,
              const http_req_opts_t *opts, int auto_extract, int delete_after_extract, int auto_install_pkg,
              char *err, size_t errn)
{
    char resolved[FS_PATH_MAX], where[300];
    struct stat st;
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) || strlen(url) >= HTTP_URL_MAX) {
        snprintf(err, errn, "the link must start with http:// or https://");
        return 0;
    }
    if (!fs_resolve(dir, resolved, sizeof(resolved)) || stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errn, "the folder is outside the allowed drives");
        return 0;
    }
    if (name && name[0] && !fs_name_ok(name)) {
        snprintf(err, errn, "invalid file name");
        return 0;
    }
    if (conns <= 0) conns = DEFAULT_CONNS;
    if (conns > DL_MAX_CONNS) conns = DL_MAX_CONNS;
    pthread_mutex_lock(&g_lock);
    dl_t *d = NULL;
    for (int i = 0; i < MAX_DL && !d; i++)
        if (!g_dl[i].used) d = &g_dl[i];
    if (!d) {
        pthread_mutex_unlock(&g_lock);
        snprintf(err, errn, "the list is full: remove finished downloads");
        return 0;
    }
    memset(d, 0, sizeof(*d));
    d->used = 1;
    d->id = g_next_id++;
    snprintf(d->url, sizeof(d->url), "%s", url);
    snprintf(d->dir, sizeof(d->dir), "%s", resolved);
    if (name) snprintf(d->name, sizeof(d->name), "%s", name);
    if (opts) d->opts = *opts;
    d->conns = conns;
    d->insecure = insecure;
    d->auto_extract = auto_extract ? 1 : 0;
    d->delete_after_extract = delete_after_extract ? 1 : 0;
    d->auto_install_pkg = auto_install_pkg ? 1 : 0;
    d->state = ST_QUEUED;
    d->size = -1;
    d->fd = -1;
    int id = d->id;
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    if (name && name[0]) pick_name(d, name);
    http_url_for_log(url, where, sizeof(where));
    log_line("dl %d: added %s to %s, %d connection(s)%s%s", id, where, resolved, conns,
             auto_extract ? ", auto-extract" : "", auto_install_pkg ? ", auto-install-pkg" : "");
    return id;
}

int dl_add(const char *url, const char *dir, const char *name, int conns, int insecure, char *err, size_t errn)
{
    return dl_add_ex(url, dir, name, conns, insecure, NULL, 0, 0, 0, err, errn);
}

int dl_pause(int id)
{
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (d && d->state == ST_RUNNING) {
        d->stop = STOP_PAUSE;
        ok = 1;
    } else if (d && d->state == ST_QUEUED) {
        d->state = ST_PAUSED;
        g_dirty = ok = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int dl_resume(int id)
{
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (d && d->state == ST_PAUSED) {
        d->state = ST_QUEUED;
        g_dirty = ok = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int dl_retry(int id, int insecure)
{
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (d && (d->state == ST_FAILED || d->state == ST_PAUSED)) {
        if (insecure >= 0) d->insecure = insecure;
        d->state = ST_QUEUED;
        d->error[0] = 0;
        d->cert_error = 0;
        g_dirty = ok = 1;
    }
    pthread_mutex_unlock(&g_lock);
    if (ok) log_line("dl %d: retry%s", id, insecure == 1 ? " without checking the certificate" : "");
    return ok;
}

int dl_set_url(int id, const char *url, char *err, size_t errn)
{
    char where[300];
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) || strlen(url) >= HTTP_URL_MAX) {
        snprintf(err, errn, "the link must start with http:// or https://");
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    int ok = d && (d->state == ST_FAILED || d->state == ST_PAUSED);
    if (ok) {
        snprintf(d->url, sizeof(d->url), "%s", url);
        d->state = ST_QUEUED;
        d->error[0] = 0;
        d->cert_error = 0;
        g_dirty = 1;
    }
    pthread_mutex_unlock(&g_lock);
    if (!ok) {
        snprintf(err, errn, "pause the download before changing its link");
        return 0;
    }
    http_url_for_log(url, where, sizeof(where));
    log_line("dl %d: new link %s", id, where);
    return 1;
}

int dl_remove(int id)
{
    char dir[FS_PATH_MAX], name[256];
    int del = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (!d) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (d->state == ST_RUNNING) {
        d->stop = STOP_CANCEL;
        pthread_mutex_unlock(&g_lock);
        log_line("dl %d: cancel asked", id);
        return 1;
    }
    if (d->state != ST_DONE) {
        snprintf(dir, sizeof(dir), "%s", d->dir);
        snprintf(name, sizeof(name), "%s", d->name);
        del = 1;
    }
    d->used = 0;
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    if (del) delete_files(dir, name);
    log_line("dl %d: removed from the list%s", id, del ? ", temporary files deleted" : "");
    return 1;
}

void dl_state_json(jb_t *b)
{
    char host[256];
    pthread_mutex_lock(&g_lock);
    jb_printf(b, "\"downloads\":[");
    int first = 1;
    for (int i = 0; i < MAX_DL; i++) {
        dl_t *d = &g_dl[i];
        if (!d->used) continue;
        host_of(d->url, host, sizeof(host));
        long long eta = d->speed > 1 && d->size > 0 ? (long long)((double)(d->size - d->done) / d->speed) : -1;
        jb_printf(b, "%s{\"id\":%d,\"name\":", first ? "" : ",", d->id);
        jb_str(b, d->name);
        jb_printf(b, ",\"host\":");
        jb_str(b, host);
        jb_printf(b, ",\"dir\":");
        jb_str(b, d->dir);
        jb_printf(b,
                  ",\"state\":\"%s\",\"size\":%lld,\"done\":%lld,\"speed\":%.0f,\"avg\":%.0f,\"eta\":%lld,\"conns\":%d,"
                  "\"active\":%d,\"accepted\":%d,\"refused\":%d,\"ranges\":%s,\"insecure\":%s,\"cert_error\":%s,"
                  "\"auto_extract\":%s,\"auto_install_pkg\":%s,\"error\":",
                  k_state[d->state], d->size, d->done, d->state == ST_RUNNING ? d->speed : 0.0, d->avg, eta, d->conns,
                  d->state == ST_RUNNING ? d->active : 0, d->accepted, d->refused, d->ranges ? "true" : "false",
                  d->insecure ? "true" : "false", d->cert_error ? "true" : "false",
                  d->auto_extract ? "true" : "false", d->auto_install_pkg ? "true" : "false");
        jb_str(b, d->state == ST_FAILED ? d->error : "");
        jb_printf(b, "}");
        first = 0;
    }
    jb_printf(b, "]");
    pthread_mutex_unlock(&g_lock);
}

int dl_busy_path(const char *path)
{
    char part[FS_PATH_MAX + 300];
    int busy = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DL && !busy; i++) {
        dl_t *d = &g_dl[i];
        if (!d->used || (d->state != ST_RUNNING && d->state != ST_QUEUED)) continue;
        if (d->name[0]) part_path(d, part, sizeof(part), ".part");
        else snprintf(part, sizeof(part), "%s", d->dir);
        busy = inside(part, path);
    }
    pthread_mutex_unlock(&g_lock);
    return busy;
}

int dl_is_active(void)
{
    int active = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DL; i++) {
        if (g_dl[i].used && (g_dl[i].state == ST_RUNNING || g_dl[i].state == ST_QUEUED)) {
            active = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return active;
}
