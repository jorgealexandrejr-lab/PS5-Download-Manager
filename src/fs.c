#include "fs.h"
#include "hash.h"
#include "log.h"
#include "ui_text.h"
#include "util.h"

#include <archive.h>
#include <archive_entry.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <sys/mount.h>
#include <sys/param.h>
#endif

#define MAX_ROOTS 16
#define COPY_BUF  (1024 * 1024)
#define JOB_MAX   256

static const char *g_default_roots[] = {
    "/data", "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7",
    "/mnt/ext0", "/mnt/ext1",
};
static char g_roots[MAX_ROOTS][FS_PATH_MAX];
static int g_nroots = -1;
static int (*g_busy)(const char *path);

void fs_set_roots(const char *const *roots, int n)
{
    g_nroots = 0;
    for (int i = 0; i < n && i < MAX_ROOTS; i++) snprintf(g_roots[g_nroots++], FS_PATH_MAX, "%s", roots[i]);
}

void fs_set_busy_check(int (*busy)(const char *path))
{
    g_busy = busy;
}

static void ensure_roots(void)
{
    if (g_nroots < 0)
        fs_set_roots(g_default_roots, (int)(sizeof(g_default_roots) / sizeof(g_default_roots[0])));
}

static int root_mounted(const char *root)
{
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
#ifdef __PROSPERO__
    if (strcmp(root, "/data") != 0) {
        struct statfs sf;
        if (statfs(root, &sf) != 0 || strcmp(sf.f_mntonname, root) != 0) return 0;
    }
#endif
    return 1;
}

static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n > 1 && dir[n - 1] == '/') n--;
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

static const char *root_of(const char *resolved)
{
    static char real[FS_PATH_MAX];
    ensure_roots();
    for (int i = 0; i < g_nroots; i++) {
        if (!root_mounted(g_roots[i]) || !realpath(g_roots[i], real)) continue;
        if (inside(resolved, real)) return g_roots[i];
    }
    return NULL;
}

int fs_resolve(const char *path, char *out, size_t n)
{
    char real[PATH_MAX];
    if (!path || !*path || strlen(path) >= FS_PATH_MAX || !realpath(path, real)) return 0;
    if (!root_of(real)) return 0;
    snprintf(out, n, "%s", real);
    return 1;
}

int fs_name_ok(const char *name)
{
    if (!name || !*name || strlen(name) > 255 || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) return 0;
    return 1;
}

void fs_clean_name(const char *name, char *out, size_t n)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 1 < n; p++)
        out[o++] = (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) ? '_' : (char)*p;
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;
    out[o] = 0;
    if (!out[0] || !strcmp(out, ".") || !strcmp(out, "..")) snprintf(out, n, "download");
}

static int ends_ci(const char *s, const char *suf)
{
    size_t sl = strlen(s), sufl = strlen(suf);
    return sl >= sufl && strcasecmp(s + sl - sufl, suf) == 0;
}

int fs_is_archive(const char *name)
{
    if (!name || !*name) return 0;
    return ends_ci(name, ".zip") || ends_ci(name, ".7z") || ends_ci(name, ".rar") || ends_ci(name, ".tar") ||
           ends_ci(name, ".tgz") || ends_ci(name, ".tar.gz") || ends_ci(name, ".tar.xz") || ends_ci(name, ".txz");
}

int fs_is_pkg(const char *name)
{
    if (!name || !*name) return 0;
    return ends_ci(name, ".pkg") || ends_ci(name, ".fpkg");
}

int fs_is_external(const char *path)
{
    if (!path) return 0;
    return strncmp(path, "/mnt/usb", 8) == 0 || strncmp(path, "/mnt/ext", 8) == 0;
}

int fs_resolve_new(const char *path, char *out, size_t n)
{
    char dir[FS_PATH_MAX], real[PATH_MAX];
    if (!path || strlen(path) >= FS_PATH_MAX) return 0;
    const char *slash = strrchr(path, '/');
    if (!slash || !fs_name_ok(slash + 1)) return 0;
    snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
    if (!dir[0]) return 0;
    if (!realpath(dir, real) || !root_of(real)) return 0;
    int k = snprintf(out, n, "%s/%s", strcmp(real, "/") ? real : "", slash + 1);
    return k > 0 && (size_t)k < n;
}

int fs_is_root(const char *resolved)
{
    char real[PATH_MAX];
    ensure_roots();
    for (int i = 0; i < g_nroots; i++)
        if (realpath(g_roots[i], real) && !strcmp(real, resolved)) return 1;
    return 0;
}

long long fs_free_bytes(const char *path)
{
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return -1;
    return (long long)sv.f_bavail * (long long)sv.f_frsize;
}

void fs_roots_json(jb_t *b)
{
    ensure_roots();
    jb_printf(b, "{\"roots\":[");
    int first = 1;
    for (int i = 0; i < g_nroots; i++) {
        struct statvfs sv;
        if (!root_mounted(g_roots[i]) || statvfs(g_roots[i], &sv) != 0) continue;
        jb_printf(b, "%s{\"path\":", first ? "" : ",");
        jb_str(b, g_roots[i]);
        jb_printf(b, ",\"free\":%lld,\"total\":%lld}", (long long)sv.f_bavail * (long long)sv.f_frsize,
                  (long long)sv.f_blocks * (long long)sv.f_frsize);
        first = 0;
    }
    jb_printf(b, "]}");
}

typedef struct {
    char name[256];
    int dir;
    long long size, mtime;
} entry_t;

static int entry_cmp(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

int fs_list_json(const char *path, jb_t *b, char *err, size_t errn)
{
    char dir[FS_PATH_MAX];
    if (!fs_resolve(path, dir, sizeof(dir))) {
        snprintf(err, errn, "folder outside the allowed drives");
        return 0;
    }
    DIR *d = opendir(dir);
    if (!d) {
        snprintf(err, errn, "cannot open the folder (%s)", strerror(errno));
        return 0;
    }
    int cap = 256, n = 0;
    entry_t *list = malloc(sizeof(*list) * (size_t)cap);
    struct dirent *e;
    while (list && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[FS_PATH_MAX * 2];
        struct stat st;
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        if (stat(full, &st) != 0) continue;
        if (n == cap) {
            entry_t *nl = realloc(list, sizeof(*list) * (size_t)cap * 2);
            if (!nl) break;
            list = nl;
            cap *= 2;
        }
        snprintf(list[n].name, sizeof(list[n].name), "%s", e->d_name);
        list[n].dir = S_ISDIR(st.st_mode);
        list[n].size = list[n].dir ? 0 : (long long)st.st_size;
        list[n].mtime = (long long)st.st_mtime;
        n++;
    }
    closedir(d);
    if (list) qsort(list, (size_t)n, sizeof(*list), entry_cmp);
    jb_printf(b, "{\"path\":");
    jb_str(b, dir);
    jb_printf(b, ",\"root\":%s,\"entries\":[", fs_is_root(dir) ? "true" : "false");
    for (int i = 0; i < n; i++) {
        jb_printf(b, "%s{\"name\":", i ? "," : "");
        jb_str(b, list[i].name);
        jb_printf(b, ",\"dir\":%s,\"size\":%lld,\"mtime\":%lld}", list[i].dir ? "true" : "false", list[i].size,
                  list[i].mtime);
    }
    jb_printf(b, "]}");
    free(list);
    return 1;
}

int fs_mkdir(const char *path, char *err, size_t errn)
{
    char target[FS_PATH_MAX];
    if (!fs_resolve_new(path, target, sizeof(target))) {
        snprintf(err, errn, "invalid name or folder outside the allowed drives");
        return 0;
    }
    if (mkdir(target, 0777) != 0) {
        snprintf(err, errn, "%s", errno == EEXIST ? "a file or folder with that name exists" : strerror(errno));
        return 0;
    }
    log_line("fs: folder %s created", target);
    return 1;
}

static int busy(const char *resolved)
{
    return g_busy && g_busy(resolved);
}

int fs_rename(const char *path, const char *name, char *err, size_t errn)
{
    char src[FS_PATH_MAX], dst[FS_PATH_MAX * 2];
    struct stat st;
    if (!fs_resolve(path, src, sizeof(src)) || fs_is_root(src)) {
        snprintf(err, errn, "this item cannot be renamed");
        return 0;
    }
    if (!fs_name_ok(name)) {
        snprintf(err, errn, "invalid name");
        return 0;
    }
    if (busy(src)) {
        snprintf(err, errn, "a download is writing there");
        return 0;
    }
    snprintf(dst, sizeof(dst), "%.*s/%s", (int)(strrchr(src, '/') - src), src, name);
    if (lstat(dst, &st) == 0) {
        snprintf(err, errn, "a file or folder with that name exists");
        return 0;
    }
    if (rename(src, dst) != 0) {
        snprintf(err, errn, "%s", strerror(errno));
        return 0;
    }
    log_line("fs: renamed %s to %s", src, name);
    return 1;
}

/* ---------------------------------------------------------------- jobs */

enum { JOB_COPY, JOB_MOVE, JOB_DELETE, JOB_EXTRACT, JOB_HASH, JOB_INSTALL_PKG };
enum { JS_RUNNING, JS_DONE, JS_FAILED, JS_CANCELLED };

static struct {
    pthread_mutex_t lock;
    int present, state, op;
    char paths[JOB_MAX][FS_PATH_MAX];
    int n;
    char to[FS_PATH_MAX];
    int delete_after;
    long long total, done;
    char current[256];
    char error[192];
    char md5[33];
    char sha256[65];
    volatile int cancel;
    char created[JOB_MAX][FS_PATH_MAX * 2];
    int ncreated;
    pthread_t thread;
    int has_thread;
} g_job = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void job_set_current(const char *path)
{
    const char *base = strrchr(path, '/');
    pthread_mutex_lock(&g_job.lock);
    snprintf(g_job.current, sizeof(g_job.current), "%s", base ? base + 1 : path);
    pthread_mutex_unlock(&g_job.lock);
}

static void job_add_done(long long k)
{
    pthread_mutex_lock(&g_job.lock);
    g_job.done += k;
    pthread_mutex_unlock(&g_job.lock);
}

static void job_fail(const char *fmt, const char *a, const char *b)
{
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.error[0]) snprintf(g_job.error, sizeof(g_job.error), fmt, a, b);
    pthread_mutex_unlock(&g_job.lock);
}

static long long measure(const char *path, int items)
{
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return items ? 1 : (long long)st.st_size;
    long long sum = items ? 1 : 0;
    DIR *d = opendir(path);
    struct dirent *e;
    if (!d) return sum;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[FS_PATH_MAX * 2];
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        sum += measure(sub, items);
    }
    closedir(d);
    return sum;
}

static int remove_tree(const char *path, int count)
{
    struct stat st;
    int ok = 1;
    if (lstat(path, &st) != 0) return errno == ENOENT;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        if (!d) {
            job_fail("cannot open %s (%s)", path, strerror(errno));
            return 0;
        }
        while ((e = readdir(d)) != NULL && (!count || !g_job.cancel)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[FS_PATH_MAX * 2];
            snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            ok &= remove_tree(sub, count);
        }
        closedir(d);
        if (count && g_job.cancel) return 0;
        if (rmdir(path) != 0) {
            job_fail("cannot remove %s (%s)", path, strerror(errno));
            return 0;
        }
    } else {
        if (count) job_set_current(path);
        if (unlink(path) != 0) {
            job_fail("cannot remove %s (%s)", path, strerror(errno));
            return 0;
        }
    }
    if (count) job_add_done(1);
    return ok;
}

static int copy_file(const char *src, const char *dst, char *buf)
{
    int in = open(src, O_RDONLY), out = -1, ok = 0;
    struct stat st;
    if (in < 0 || fstat(in, &st) != 0) {
        job_fail("cannot read %s (%s)", src, strerror(errno));
        if (in >= 0) close(in);
        return 0;
    }
    out = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (out < 0) {
        job_fail("cannot write %s (%s)", dst, strerror(errno));
        close(in);
        return 0;
    }
    job_set_current(src);
    for (;;) {
        if (g_job.cancel) break;
        ssize_t r = read(in, buf, COPY_BUF);
        if (r < 0) {
            job_fail("cannot read %s (%s)", src, strerror(errno));
            break;
        }
        if (r == 0) {
            ok = 1;
            break;
        }
        ssize_t w = 0;
        while (w < r) {
            ssize_t k = write(out, buf + w, (size_t)(r - w));
            if (k <= 0) break;
            w += k;
        }
        if (w < r) {
            job_fail("cannot write %s (%s)", dst, errno == ENOSPC ? "drive full" : strerror(errno));
            break;
        }
        job_add_done(r);
    }
    close(in);
    if (close(out) != 0) ok = 0;
    return ok;
}

static int copy_tree(const char *src, const char *dst, char *buf)
{
    struct stat st;
    if (lstat(src, &st) != 0) {
        job_fail("%s is gone (%s)", src, strerror(errno));
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) return copy_file(src, dst, buf);
    if (mkdir(dst, 0777) != 0) {
        job_fail("cannot create %s (%s)", dst, strerror(errno));
        return 0;
    }
    DIR *d = opendir(src);
    struct dirent *e;
    int ok = d != NULL;
    while (d && ok && !g_job.cancel && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s[FS_PATH_MAX * 2], t[FS_PATH_MAX * 2];
        snprintf(s, sizeof(s), "%s/%s", src, e->d_name);
        snprintf(t, sizeof(t), "%s/%s", dst, e->d_name);
        ok = copy_tree(s, t, buf);
    }
    if (d) closedir(d);
    return ok && !g_job.cancel;
}

static void free_target(const char *dir, const char *base, char *out, size_t n)
{
    struct stat st;
    snprintf(out, n, "%s/%s", dir, base);
    if (lstat(out, &st) != 0) return;
    const char *dot = strrchr(base, '.');
    size_t stem = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    for (int i = 1; i < 10000; i++) {
        snprintf(out, n, "%s/%.*s (%d)%s", dir, (int)stem, base, i, base + stem);
        if (lstat(out, &st) != 0) return;
    }
}

/* Creates all intermediate directories along path (excluding the final component if file_mode). */
static int mkdir_p(const char *base_dir, const char *rel, int is_dir)
{
    char cur[FS_PATH_MAX * 2];
    size_t pos = (size_t)snprintf(cur, sizeof(cur), "%s", base_dir);
    const char *p = rel;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *slash = strchr(p, '/');
        if (!slash && !is_dir) break;
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (pos + 1 + len >= sizeof(cur)) return 0;
        cur[pos++] = '/';
        memcpy(cur + pos, p, len);
        pos += len;
        cur[pos] = 0;
        if (mkdir(cur, 0777) != 0 && errno != EEXIST) return 0;
        if (!slash) break;
        p = slash + 1;
    }
    return 1;
}

/* Sanitizes an archive entry pathname against path traversal and illegal exFAT characters. */
static int safe_rel_path(const char *raw, char *out, size_t cap)
{
    if (!raw || !*raw) return 0;
    size_t o = 0;
    const char *p = raw;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *end = p;
        while (*end && *end != '/' && *end != '\\') end++;
        size_t len = (size_t)(end - p);
        if (len == 1 && p[0] == '.') {
            p = end;
            continue;
        }
        if (len == 2 && p[0] == '.' && p[1] == '.') return 0;
        char seg[256], clean[256];
        if (len >= sizeof(seg)) len = sizeof(seg) - 1;
        memcpy(seg, p, len);
        seg[len] = 0;
        fs_clean_name(seg, clean, sizeof(clean));
        size_t cl = strlen(clean);
        if (o + (o ? 1 : 0) + cl + 1 >= cap) return 0;
        if (o) out[o++] = '/';
        memcpy(out + o, clean, cl);
        o += cl;
        p = end;
    }
    out[o] = 0;
    return o > 0;
}

static int run_extract_job(const char *src, const char *dst_dir, int delete_after)
{
    struct archive *a = archive_read_new();
    if (!a) {
        job_fail("out of memory%s%s", "", "");
        return 0;
    }
    archive_read_support_filter_gzip(a);
    archive_read_support_filter_xz(a);
    archive_read_support_filter_lzma(a);
    archive_read_support_format_zip(a);
    archive_read_support_format_7zip(a);
    archive_read_support_format_rar(a);
    archive_read_support_format_rar5(a);
    archive_read_support_format_tar(a);
    if (archive_read_open_filename(a, src, 256 * 1024) != ARCHIVE_OK) {
        job_fail("cannot open archive: %s%s", archive_error_string(a) ? archive_error_string(a) : "unsupported", "");
        archive_read_free(a);
        return 0;
    }

    /* Use archive compressed size as fallback progress baseline; grow total if uncompressed bytes exceed it. */
    struct stat st;
    long long total_est = stat(src, &st) == 0 ? (long long)st.st_size : 0;
    pthread_mutex_lock(&g_job.lock);
    g_job.total = total_est;
    g_job.done = 0;
    pthread_mutex_unlock(&g_job.lock);

    struct archive_entry *entry = NULL;
    int r, ok = 1;
    char *rel = malloc(FS_PATH_MAX);
    char *full = malloc(FS_PATH_MAX * 2);
    if (!rel || !full) {
        free(rel);
        free(full);
        archive_read_free(a);
        job_fail("out of memory%s%s", "", "");
        return 0;
    }

    while (!g_job.cancel && (r = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        const char *ename = archive_entry_pathname_utf8(entry);
        if (!ename || !*ename) ename = archive_entry_pathname(entry);
        mode_t ftype = archive_entry_filetype(entry);
        if (!safe_rel_path(ename, rel, FS_PATH_MAX)) {
            archive_read_data_skip(a);
            continue;
        }
        job_set_current(rel);
        snprintf(full, FS_PATH_MAX * 2, "%s/%s", dst_dir, rel);

        if (S_ISDIR(ftype)) {
            if (!mkdir_p(dst_dir, rel, 1)) {
                job_fail("cannot create folder %s (%s)", rel, strerror(errno));
                ok = 0;
                break;
            }
            continue;
        }
        if (!S_ISREG(ftype)) {
            archive_read_data_skip(a);
            continue;
        }
        if (!mkdir_p(dst_dir, rel, 0)) {
            job_fail("cannot create parent folder for %s (%s)", rel, strerror(errno));
            ok = 0;
            break;
        }
        int out = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (out < 0) {
            job_fail("cannot write %s (%s)", rel, strerror(errno));
            ok = 0;
            break;
        }
        const void *block = NULL;
        size_t bsize = 0;
        la_int64_t boff = 0;
        while (!g_job.cancel) {
            int dr = archive_read_data_block(a, &block, &bsize, &boff);
            if (dr == ARCHIVE_EOF) break;
            if (dr != ARCHIVE_OK) {
                job_fail("corrupt or unsupported archive (%s)%s",
                         archive_error_string(a) ? archive_error_string(a) : "read error", "");
                ok = 0;
                break;
            }
            const char *p = block;
            size_t left = bsize;
            while (left > 0) {
                ssize_t w = write(out, p, left);
                if (w <= 0) {
                    job_fail("cannot write %s (%s)", rel, errno == ENOSPC ? "drive full" : strerror(errno));
                    ok = 0;
                    break;
                }
                p += w;
                left -= (size_t)w;
            }
            if (!ok) break;
            pthread_mutex_lock(&g_job.lock);
            g_job.done += (long long)bsize;
            if (g_job.done > g_job.total) g_job.total = g_job.done;
            pthread_mutex_unlock(&g_job.lock);
        }
        if (close(out) != 0 && ok) {
            job_fail("cannot close %s (%s)", rel, strerror(errno));
            ok = 0;
        }
        if (g_job.cancel) unlink(full);
        if (!ok) break;
    }

    if (ok && !g_job.cancel && r != ARCHIVE_EOF) {
        job_fail("archive error: %s%s", archive_error_string(a) ? archive_error_string(a) : "read failed", "");
        ok = 0;
    }

    free(rel);
    free(full);
    archive_read_free(a);

    if (ok && !g_job.cancel && delete_after) {
        if (unlink(src) == 0) log_line("fs: deleted archive after extract: %s", src);
    }

    const char *base = strrchr(src, '/');
    base = base ? base + 1 : src;
    if (!g_job.cancel) notify_ps5(ui_text(ok ? UI_EXTRACT_DONE : UI_EXTRACT_FAIL), base);
    return ok;
}

static int run_hash_job(const char *src, char *buf)
{
    int fd = open(src, O_RDONLY);
    if (fd < 0) {
        job_fail("cannot read %s (%s)", src, strerror(errno));
        return 0;
    }
    job_set_current(src);
    md5_ctx_t mctx;
    sha256_ctx_t sctx;
    md5_init(&mctx);
    sha256_init(&sctx);
    int ok = 0;
    for (;;) {
        if (g_job.cancel) break;
        ssize_t r = read(fd, buf, COPY_BUF);
        if (r < 0) {
            job_fail("cannot read %s (%s)", src, strerror(errno));
            break;
        }
        if (r == 0) {
            ok = 1;
            break;
        }
        md5_update(&mctx, buf, (size_t)r);
        sha256_update(&sctx, buf, (size_t)r);
        job_add_done(r);
    }
    close(fd);
    if (ok && !g_job.cancel) {
        char md5[33], sha[65];
        md5_final_hex(&mctx, md5);
        sha256_final_hex(&sctx, sha);
        pthread_mutex_lock(&g_job.lock);
        memcpy(g_job.md5, md5, sizeof(md5));
        memcpy(g_job.sha256, sha, sizeof(sha));
        pthread_mutex_unlock(&g_job.lock);
        log_line("fs: hash %s md5=%s sha256=%s", src, md5, sha);
    }
    return ok;
}

#ifdef __PROSPERO__
#define PKG_PLAYGO_ID_SZ 3
#define PKG_CID_SZ       0x30
#define PKG_LANG_SZ      8
#define PKG_NUM_LANGS    30
#define PKG_NUM_IDS      64

typedef struct {
    char content_id[PKG_CID_SZ];
    int content_type;
    int content_platform;
} pkg_install_info_t;

typedef struct {
    const char *uri;
    const char *ex_uri;
    const char *playgo_scenario_id;
    const char *content_id;
    const char *content_name;
    const char *icon_url;
} pkg_meta_info_t;

typedef struct {
    char languages[PKG_NUM_LANGS][PKG_LANG_SZ];
    char playgo_scenario_ids[PKG_NUM_IDS][PKG_PLAYGO_ID_SZ];
    char content_ids[PKG_NUM_IDS][PKG_CID_SZ];
    unsigned char unknown[6480];
} pkg_playgo_info_t;

typedef struct {
    int32_t error_code;
    int32_t version;
    char description[512];
    char type[9];
} pkg_error_info_t;

typedef struct {
    char status[16];
    char src_type[8];
    uint32_t remain_time;
    uint64_t downloaded_size;
    uint64_t initial_chunk_size;
    uint64_t total_size;
    uint32_t promote_progress;
    pkg_error_info_t error_info;
    int32_t local_copy_percent;
    bool is_copy_only;
} pkg_status_info_t;

int sceAppInstUtilInitialize(void);
int sceAppInstUtilInstallByPackage(pkg_meta_info_t *meta, pkg_install_info_t *pkg_info, pkg_playgo_info_t *playgo);
int sceAppInstUtilGetInstallStatus(const char *content_id, pkg_status_info_t *status);

static const char *pkg_err_hint(int code)
{
    switch ((uint32_t)code) {
    case 0x80980002u: return "not enough free space";
    case 0x80980003u: return "invalid package or parameter";
    case 0x80980006u: return "invalid DRM (make sure kstuff/HEN is active)";
    case 0x80980008u: return "corrupt package";
    case 0x8098000cu: return "app is currently running (close it first)";
    case 0x80980015u: return "installer busy";
    case 0x80980016u: return "app already installed";
    case 0x80980019u: return "invalid patch package";
    case 0x8098002au: return "not enough space on external HDD";
    default: return "install error";
    }
}
#endif

static int run_install_pkg_job(const char *src)
{
    const char *base = strrchr(src, '/');
    base = base ? base + 1 : src;
    job_set_current(src);

#ifdef __PROSPERO__
    int is_internal = (strncmp(src, "/data/", 6) == 0);
    int init_rc = sceAppInstUtilInitialize();
    if (init_rc != 0) log_line("fs: sceAppInstUtilInitialize returned 0x%08x (continuing)", (unsigned)init_rc);

    pkg_playgo_info_t *pg = calloc(1, sizeof(*pg));
    pkg_install_info_t *pkg_info = calloc(1, sizeof(*pkg_info));
    pkg_status_info_t *st = calloc(1, sizeof(*st));
    if (!pg || !pkg_info || !st) {
        free(pg);
        free(pkg_info);
        free(st);
        job_fail("out of memory%s%s", "", "");
        return 0;
    }

    pkg_meta_info_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.uri = src;
    meta.ex_uri = "";
    meta.playgo_scenario_id = "";
    meta.content_id = "";
    meta.content_name = base;
    meta.icon_url = "";

    int rc = sceAppInstUtilInstallByPackage(&meta, pkg_info, pg);
    free(pg);
    if (rc != 0) {
        char code_str[64];
        snprintf(code_str, sizeof(code_str), "%s (0x%08x)", pkg_err_hint(rc), (unsigned)rc);
        job_fail("PKG install failed: %s%s", code_str, "");
        log_line("fs: sceAppInstUtilInstallByPackage(%s) failed: 0x%08x", src, (unsigned)rc);
        notify_ps5(ui_text(UI_PKG_FAIL), base);
        free(pkg_info);
        free(st);
        return 0;
    }

    pkg_info->content_id[PKG_CID_SZ - 1] = 0;
    log_line("fs: PKG install started for %s (content_id=%s, internal=%d)", src,
             pkg_info->content_id[0] ? pkg_info->content_id : "(none)", is_internal);
    notify_ps5(ui_text(UI_PKG_STARTED), base);

    int ok = 1;
    int verified_done = 0;
    if (pkg_info->content_id[0]) {
        int query_fails = 0;
        while (!g_job.cancel) {
            memset(st, 0, sizeof(*st));
            int sr = sceAppInstUtilGetInstallStatus(pkg_info->content_id, st);
            if (sr != 0) {
                if (++query_fails >= 20) {
                    log_line("fs: GetInstallStatus returned 0x%08x 20x; stopping poll without deleting PKG", (unsigned)sr);
                    break;
                }
                sleep_ms(500);
                continue;
            }
            query_fails = 0;
            st->status[sizeof(st->status) - 1] = 0;
            st->error_info.description[sizeof(st->error_info.description) - 1] = 0;

            pthread_mutex_lock(&g_job.lock);
            if (st->total_size > 0) {
                g_job.total = (long long)st->total_size;
                g_job.done = (long long)st->downloaded_size;
                if (g_job.done > g_job.total) g_job.done = g_job.total;
            } else if (st->promote_progress > 0 || st->local_copy_percent > 0) {
                g_job.total = 100;
                int pct = st->promote_progress > 0 ? (int)st->promote_progress : st->local_copy_percent;
                if (pct > 100) pct = 100;
                g_job.done = pct;
            }
            pthread_mutex_unlock(&g_job.lock);

            if (st->error_info.error_code != 0 || strcasecmp(st->status, "error") == 0) {
                char emsg[128];
                snprintf(emsg, sizeof(emsg), "%s (0x%08x)",
                         st->error_info.description[0] ? st->error_info.description : pkg_err_hint(st->error_info.error_code),
                         (unsigned)st->error_info.error_code);
                job_fail("PKG install error: %s%s", emsg, "");
                log_line("fs: PKG install error for %s: %s", src, emsg);
                ok = 0;
                break;
            }
            if (strcasecmp(st->status, "playable") == 0 || strcasecmp(st->status, "installed") == 0) {
                pthread_mutex_lock(&g_job.lock);
                if (g_job.total > 0) g_job.done = g_job.total;
                pthread_mutex_unlock(&g_job.lock);
                verified_done = 1;
                break;
            }
            sleep_ms(500);
        }
    } else {
        log_line("fs: PKG queued in system installer without content_id; keeping file untouched for safety");
    }

    free(pkg_info);
    free(st);

    if (ok && !g_job.cancel) {
        if (verified_done && is_internal) {
            sleep_ms(1000); /* allow ShellCore to close its file descriptor */
            if (unlink(src) == 0) log_line("fs: deleted internal PKG after install: %s", src);
            else log_line("fs: could not delete internal PKG %s (%s)", src, strerror(errno));
        } else if (verified_done) {
            log_line("fs: kept external USB/ext PKG after install: %s", src);
        }
        notify_ps5(ui_text(UI_PKG_DONE), base);
    } else if (!ok) {
        notify_ps5(ui_text(UI_PKG_FAIL), base);
    }
    return ok;
#else
    /* Host build test stub: verifies file is readable and enforces the exact internal-vs-external delete rule. */
    struct stat st;
    if (stat(src, &st) != 0 || S_ISDIR(st.st_mode)) {
        job_fail("PKG file not found: %s%s", src, "");
        return 0;
    }
    pthread_mutex_lock(&g_job.lock);
    g_job.total = (long long)st.st_size > 0 ? (long long)st.st_size : 100;
    g_job.done = g_job.total;
    pthread_mutex_unlock(&g_job.lock);
    int is_ext = fs_is_external(src) || strstr(src, "/usb") != NULL || strstr(src, "/ext") != NULL;
    if (!is_ext) {
        if (unlink(src) == 0) log_line("fs: [host] deleted internal PKG after install: %s", src);
    } else {
        log_line("fs: [host] kept external PKG after install: %s", src);
    }
    notify_ps5(ui_text(UI_PKG_DONE), base);
    return 1;
#endif
}

static void *job_main(void *arg)
{
    (void)arg;
    int need_buf = (g_job.op == JOB_COPY || g_job.op == JOB_MOVE || g_job.op == JOB_HASH);
    char *buf = need_buf ? malloc(COPY_BUF) : NULL;
    int ok = 1;
    if (need_buf && !buf) {
        job_fail("out of memory%s%s", "", "");
        ok = 0;
    }
    if (ok && g_job.op == JOB_EXTRACT) {
        ok = run_extract_job(g_job.paths[0], g_job.to, g_job.delete_after);
    } else if (ok && g_job.op == JOB_HASH) {
        ok = run_hash_job(g_job.paths[0], buf);
    } else if (ok && g_job.op == JOB_INSTALL_PKG) {
        ok = run_install_pkg_job(g_job.paths[0]);
    } else {
        for (int i = 0; ok && i < g_job.n && !g_job.cancel; i++) {
            const char *src = g_job.paths[i];
            if (g_job.op == JOB_DELETE) {
                ok = remove_tree(src, 1);
                continue;
            }
            const char *base = strrchr(src, '/') + 1;
            char dst[FS_PATH_MAX * 2];
            free_target(g_job.to, base, dst, sizeof(dst));
            struct stat s1, s2;
            if (g_job.op == JOB_MOVE && stat(src, &s1) == 0 && stat(g_job.to, &s2) == 0 && s1.st_dev == s2.st_dev) {
                job_set_current(src);
                if (rename(src, dst) == 0) {
                    job_add_done(measure(dst, 0));
                    continue;
                }
            }
            snprintf(g_job.created[g_job.ncreated++], sizeof(g_job.created[0]), "%s", dst);
            ok = copy_tree(src, dst, buf);
            if (ok && g_job.op == JOB_MOVE) {
                ok = remove_tree(src, 0);
                g_job.ncreated--;
            }
        }
        if (g_job.cancel && (g_job.op == JOB_COPY || g_job.op == JOB_MOVE))
            for (int i = 0; i < g_job.ncreated; i++) remove_tree(g_job.created[i], 0);
    }
    free(buf);
    pthread_mutex_lock(&g_job.lock);
    g_job.state = g_job.cancel ? JS_CANCELLED : ok && !g_job.error[0] ? JS_DONE : JS_FAILED;
    if (g_job.op != JOB_HASH) g_job.current[0] = 0;
    pthread_mutex_unlock(&g_job.lock);
    static const char *names[] = { "copy", "move", "delete", "extract", "hash", "install_pkg" };
    static const char *states[] = { "", "done", "failed", "cancelled" };
    log_line("fs: %s of %d item(s) %s%s%s", names[g_job.op], g_job.n, states[g_job.state], g_job.error[0] ? ": " : "",
             g_job.error);
    return NULL;
}

static int job_start(int op, const char *const *paths, int n, const char *to, int delete_after, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX], dir[FS_PATH_MAX] = "";
    if (n <= 0 || n > JOB_MAX) {
        snprintf(err, errn, "nothing selected, or too many items");
        return 0;
    }
    pthread_mutex_lock(&g_job.lock);
    int running = g_job.present && g_job.state == JS_RUNNING;
    pthread_mutex_unlock(&g_job.lock);
    if (running) {
        snprintf(err, errn, "another file operation is running");
        return 0;
    }
    if (op == JOB_COPY || op == JOB_MOVE || op == JOB_EXTRACT) {
        struct stat st;
        if (!fs_resolve(to, dir, sizeof(dir)) || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            snprintf(err, errn, "the target folder is outside the allowed drives");
            return 0;
        }
    }
    if (g_job.has_thread) {
        pthread_join(g_job.thread, NULL);
        g_job.has_thread = 0;
    }
    static char checked[JOB_MAX][FS_PATH_MAX];
    for (int i = 0; i < n; i++) {
        if (!fs_resolve(paths[i], resolved, sizeof(resolved))) {
            snprintf(err, errn, "an item is outside the allowed drives");
            return 0;
        }
        if ((op == JOB_MOVE || op == JOB_DELETE) && fs_is_root(resolved)) {
            snprintf(err, errn, "a drive itself cannot be moved or deleted");
            return 0;
        }
        if ((op == JOB_MOVE || op == JOB_DELETE || (op == JOB_EXTRACT && delete_after) || op == JOB_INSTALL_PKG) && busy(resolved)) {
            snprintf(err, errn, "a download is writing in %s", resolved);
            return 0;
        }
        if ((op == JOB_COPY || op == JOB_MOVE) && inside(dir, resolved)) {
            snprintf(err, errn, "a folder cannot go inside itself");
            return 0;
        }
        if (op == JOB_EXTRACT || op == JOB_HASH || op == JOB_INSTALL_PKG) {
            struct stat st;
            if (stat(resolved, &st) != 0 || S_ISDIR(st.st_mode)) {
                snprintf(err, errn, "select a regular file");
                return 0;
            }
        }
        snprintf(checked[i], FS_PATH_MAX, "%s", resolved);
    }
    pthread_mutex_lock(&g_job.lock);
    g_job.present = 1;
    g_job.state = JS_RUNNING;
    g_job.op = op;
    g_job.n = n;
    for (int i = 0; i < n; i++) memcpy(g_job.paths[i], checked[i], FS_PATH_MAX);
    snprintf(g_job.to, sizeof(g_job.to), "%s", dir);
    g_job.delete_after = delete_after;
    g_job.done = 0;
    g_job.total = 0;
    g_job.current[0] = g_job.error[0] = g_job.md5[0] = g_job.sha256[0] = 0;
    g_job.cancel = 0;
    g_job.ncreated = 0;
    pthread_mutex_unlock(&g_job.lock);
    long long total = 0;
    for (int i = 0; i < n; i++) total += measure(checked[i], op == JOB_DELETE);
    g_job.total = total;
    if (!thread_start(&g_job.thread, job_main, NULL, "file job")) {
        g_job.state = JS_FAILED;
        snprintf(err, errn, "could not start the job");
        return 0;
    }
    g_job.has_thread = 1;
    static const char *names[] = { "copy", "move", "delete", "extract", "hash", "install_pkg" };
    log_line("fs: %s of %d item(s)%s%s started", names[op], n, dir[0] ? " to " : "", dir);
    return 1;
}

int fs_paste(int move, const char *const *paths, int n, const char *to, char *err, size_t errn)
{
    return job_start(move ? JOB_MOVE : JOB_COPY, paths, n, to, 0, err, errn);
}

int fs_delete(const char *const *paths, int n, char *err, size_t errn)
{
    return job_start(JOB_DELETE, paths, n, NULL, 0, err, errn);
}

int fs_extract(const char *path, const char *to, int delete_after, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX], parent[FS_PATH_MAX];
    if (!fs_resolve(path, resolved, sizeof(resolved))) {
        snprintf(err, errn, "file is outside the allowed drives");
        return 0;
    }
    const char *target = to;
    if (!target || !target[0]) {
        const char *slash = strrchr(resolved, '/');
        if (!slash) {
            snprintf(err, errn, "invalid archive path");
            return 0;
        }
        snprintf(parent, sizeof(parent), "%.*s", (int)(slash - resolved), resolved);
        target = parent;
    }
    const char *list[1] = { resolved };
    return job_start(JOB_EXTRACT, list, 1, target, delete_after, err, errn);
}

int fs_hash(const char *path, char *err, size_t errn)
{
    const char *list[1] = { path };
    return job_start(JOB_HASH, list, 1, NULL, 0, err, errn);
}

int fs_install_pkg(const char *path, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX];
    if (!fs_resolve(path, resolved, sizeof(resolved))) {
        snprintf(err, errn, "file is outside the allowed drives");
        return 0;
    }
    if (!fs_is_pkg(resolved)) {
        snprintf(err, errn, "select a .pkg or .fpkg file");
        return 0;
    }
    const char *list[1] = { resolved };
    return job_start(JOB_INSTALL_PKG, list, 1, NULL, 0, err, errn);
}

int fs_job_running(void)
{
    pthread_mutex_lock(&g_job.lock);
    int r = g_job.present && g_job.state == JS_RUNNING;
    pthread_mutex_unlock(&g_job.lock);
    return r;
}

void fs_job_cancel(void)
{
    g_job.cancel = 1;
}

void fs_job_json(jb_t *b)
{
    static const char *ops[] = { "copy", "move", "delete", "extract", "hash", "install_pkg" };
    static const char *states[] = { "running", "done", "failed", "cancelled" };
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.present) {
        jb_printf(b, "\"job\":null");
    } else {
        jb_printf(b, "\"job\":{\"op\":\"%s\",\"state\":\"%s\",\"count\":%d,\"total\":%lld,\"done\":%lld,\"current\":",
                  ops[g_job.op], states[g_job.state], g_job.n, g_job.total, g_job.done);
        jb_str(b, g_job.current);
        jb_printf(b, ",\"to\":");
        jb_str(b, g_job.to);
        jb_printf(b, ",\"md5\":");
        jb_str(b, g_job.md5);
        jb_printf(b, ",\"sha256\":");
        jb_str(b, g_job.sha256);
        jb_printf(b, ",\"error\":");
        jb_str(b, g_job.error);
        jb_printf(b, "}");
    }
    pthread_mutex_unlock(&g_job.lock);
}

void fs_stop(void)
{
    g_job.cancel = 1;
    if (g_job.has_thread) {
        pthread_join(g_job.thread, NULL);
        g_job.has_thread = 0;
    }
}
