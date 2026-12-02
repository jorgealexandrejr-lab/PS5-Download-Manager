#include "settings.h"
#include "dl.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static settings_t g_cfg;
static char g_path[FS_PATH_MAX + 32];

static void set_defaults(void)
{
    memset(&g_cfg, 0, sizeof(g_cfg));
#ifdef __PROSPERO__
    snprintf(g_cfg.default_dir, sizeof(g_cfg.default_dir), "/data");
    static const char *const def_favs[] = { "/data/homebrew", "/data", "/mnt/ext0", "/mnt/usb0" };
    for (int i = 0; i < 4; i++)
        snprintf(g_cfg.favorites[g_cfg.nfavs++], FS_PATH_MAX, "%s", def_favs[i]);
#else
    snprintf(g_cfg.default_dir, sizeof(g_cfg.default_dir), "/tmp/ps5dm-home");
    snprintf(g_cfg.favorites[g_cfg.nfavs++], FS_PATH_MAX, "/tmp/ps5dm-home");
#endif
    g_cfg.default_conns = 32;
    g_cfg.speed_limit = 0;
    g_cfg.keep_awake = 1;
    g_cfg.rest_on_done = 0;
    g_cfg.auto_extract = 0;
    g_cfg.delete_after_extract = 0;
    g_cfg.auto_install_pkg = 0;
}

static void append_json_locked(jb_t *b)
{
    jb_printf(b, "{\"default_dir\":");
    jb_str(b, g_cfg.default_dir);
    jb_printf(b,
              ",\"default_conns\":%d,\"speed_limit\":%lld,\"keep_awake\":%s,\"rest_on_done\":%s,"
              "\"auto_extract\":%s,\"delete_after_extract\":%s,\"auto_install_pkg\":%s,\"favorites\":[",
              g_cfg.default_conns, g_cfg.speed_limit, g_cfg.keep_awake ? "true" : "false",
              g_cfg.rest_on_done ? "true" : "false", g_cfg.auto_extract ? "true" : "false",
              g_cfg.delete_after_extract ? "true" : "false", g_cfg.auto_install_pkg ? "true" : "false");
    for (int i = 0; i < g_cfg.nfavs; i++) {
        if (i) jb_printf(b, ",");
        jb_str(b, g_cfg.favorites[i]);
    }
    jb_printf(b, "]}");
}

static void save_locked(void)
{
    if (!g_path[0]) return;
    jb_t b;
    jb_init(&b);
    append_json_locked(&b);
    jb_printf(&b, "\n");
    if (!b.failed) {
        char tmp[FS_PATH_MAX + 40];
        snprintf(tmp, sizeof(tmp), "%s.tmp", g_path);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            int ok = write(fd, b.buf, b.len) == (ssize_t)b.len;
            if (close(fd) != 0) ok = 0;
            if (ok && rename(tmp, g_path) != 0) ok = 0;
            if (!ok) {
                unlink(tmp);
                log_line("settings: could not save (%s)", strerror(errno));
            }
        }
    }
    jb_free(&b);
}

static void apply_json_locked(const char *s)
{
    char dir[FS_PATH_MAX];
    if (json_str(s, "default_dir", dir, sizeof(dir)) && dir[0])
        snprintf(g_cfg.default_dir, sizeof(g_cfg.default_dir), "%s", dir);
    if (json_get(s, "default_conns")) {
        int c = (int)json_num(s, "default_conns", g_cfg.default_conns);
        if (c < 1) c = 1;
        if (c > DL_MAX_CONNS) c = DL_MAX_CONNS;
        g_cfg.default_conns = c;
    }
    if (json_get(s, "speed_limit")) {
        long long lim = json_num(s, "speed_limit", 0);
        if (lim < 0) lim = 0;
        g_cfg.speed_limit = lim;
    }
    if (json_get(s, "keep_awake")) g_cfg.keep_awake = json_bool(s, "keep_awake", 1);
    if (json_get(s, "rest_on_done")) g_cfg.rest_on_done = json_bool(s, "rest_on_done", 0);
    if (json_get(s, "auto_extract")) g_cfg.auto_extract = json_bool(s, "auto_extract", 0);
    if (json_get(s, "delete_after_extract"))
        g_cfg.delete_after_extract = json_bool(s, "delete_after_extract", 0);
    if (json_get(s, "auto_install_pkg")) g_cfg.auto_install_pkg = json_bool(s, "auto_install_pkg", 0);
    const char *arr = json_get(s, "favorites");
    if (arr && *arr == '[') {
        g_cfg.nfavs = 0;
        const char *p = arr, *item;
        while (p && g_cfg.nfavs < SETTINGS_MAX_FAVS && (p = json_next(p, &item)) != NULL) {
            char fp[FS_PATH_MAX];
            if (json_str_at(item, fp, sizeof(fp)) && fp[0] == '/')
                snprintf(g_cfg.favorites[g_cfg.nfavs++], FS_PATH_MAX, "%s", fp);
        }
    }
}

void settings_init(const char *state_dir)
{
    pthread_mutex_lock(&g_lock);
    set_defaults();
    if (state_dir && state_dir[0]) snprintf(g_path, sizeof(g_path), "%s/settings.json", state_dir);
    else g_path[0] = 0;
    FILE *f = g_path[0] ? fopen(g_path, "rb") : NULL;
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *buf = n > 0 && n < 256 * 1024 ? malloc((size_t)n + 1) : NULL;
        if (buf) {
            size_t got = fread(buf, 1, (size_t)n, f);
            buf[got] = 0;
            apply_json_locked(buf);
            free(buf);
        }
        fclose(f);
    }
    pthread_mutex_unlock(&g_lock);
}

void settings_get(settings_t *out)
{
    pthread_mutex_lock(&g_lock);
    *out = g_cfg;
    pthread_mutex_unlock(&g_lock);
}

void settings_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    append_json_locked(b);
    pthread_mutex_unlock(&g_lock);
}

int settings_update_json(const char *json, char *err, size_t errn)
{
    if (!json || !*json) {
        snprintf(err, errn, "empty settings body");
        return 0;
    }
    char dir[FS_PATH_MAX], resolved[FS_PATH_MAX];
    if (json_str(json, "default_dir", dir, sizeof(dir)) && dir[0]) {
        if (!fs_resolve(dir, resolved, sizeof(resolved))) {
            snprintf(err, errn, "default folder is outside the allowed drives");
            return 0;
        }
    }
    pthread_mutex_lock(&g_lock);
    apply_json_locked(json);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    log_line("settings: updated (conns %d, speed_limit %lld, keep_awake %d, rest_on_done %d, auto_extract %d)",
             g_cfg.default_conns, g_cfg.speed_limit, g_cfg.keep_awake, g_cfg.rest_on_done, g_cfg.auto_extract);
    return 1;
}

int settings_toggle_favorite(const char *path, int *added, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX];
    if (!fs_resolve(path, resolved, sizeof(resolved))) {
        snprintf(err, errn, "folder is outside the allowed drives");
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    int idx = -1;
    for (int i = 0; i < g_cfg.nfavs; i++) {
        if (strcmp(g_cfg.favorites[i], resolved) == 0) {
            idx = i;
            break;
        }
    }
    if (idx >= 0) {
        for (int i = idx; i + 1 < g_cfg.nfavs; i++)
            memcpy(g_cfg.favorites[i], g_cfg.favorites[i + 1], FS_PATH_MAX);
        g_cfg.nfavs--;
        if (added) *added = 0;
    } else {
        if (g_cfg.nfavs >= SETTINGS_MAX_FAVS) {
            pthread_mutex_unlock(&g_lock);
            snprintf(err, errn, "favorite limit reached (%d)", SETTINGS_MAX_FAVS);
            return 0;
        }
        snprintf(g_cfg.favorites[g_cfg.nfavs++], FS_PATH_MAX, "%s", resolved);
        if (added) *added = 1;
    }
    save_locked();
    pthread_mutex_unlock(&g_lock);
    return 1;
}

void settings_clear_rest_on_done(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_cfg.rest_on_done) {
        g_cfg.rest_on_done = 0;
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

long long settings_speed_limit(void)
{
    pthread_mutex_lock(&g_lock);
    long long v = g_cfg.speed_limit;
    pthread_mutex_unlock(&g_lock);
    return v;
}

int settings_keep_awake(void)
{
    pthread_mutex_lock(&g_lock);
    int v = g_cfg.keep_awake;
    pthread_mutex_unlock(&g_lock);
    return v;
}

int settings_rest_on_done(void)
{
    pthread_mutex_lock(&g_lock);
    int v = g_cfg.rest_on_done;
    pthread_mutex_unlock(&g_lock);
    return v;
}
