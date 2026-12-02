#ifndef FS_H
#define FS_H

#include "json.h"

#include <stddef.h>

#define FS_PATH_MAX 1024

/* Replaces the allowed roots (host tests). The PS5 uses /data, /mnt/usb0-7 and /mnt/ext0-1. */
void fs_set_roots(const char *const *roots, int n);

/* Tells the file manager which paths a running download writes in; such paths are not moved,
 * renamed or deleted. */
void fs_set_busy_check(int (*busy)(const char *path));

/* Resolves an existing path into out. Returns 1 only if it is inside a mounted root. */
int fs_resolve(const char *path, char *out, size_t n);

/* Resolves a path that may not exist yet: its folder must exist inside a root and its name must be
 * valid. Returns 1 on success. */
int fs_resolve_new(const char *path, char *out, size_t n);

/* 1 when the resolved path is one of the roots. */
int fs_is_root(const char *resolved);

/* Free bytes on the drive holding path, or -1. */
long long fs_free_bytes(const char *path);

/* 1 when name is usable as a file name on every drive (exFAT rules). */
int fs_name_ok(const char *name);

/* Copies name with the characters exFAT refuses replaced by '_'. */
void fs_clean_name(const char *name, char *out, size_t n);

/* 1 when filename ends with a supported archive extension (.zip, .7z, .rar, .tar, .tgz, .tar.gz, .tar.xz, .txz). */
int fs_is_archive(const char *name);

/* 1 when filename ends with .pkg or .fpkg (case-insensitive). */
int fs_is_pkg(const char *name);

/* 1 when path is on an external USB/ext drive (/mnt/usb* or /mnt/ext*). */
int fs_is_external(const char *path);

/* {"roots":[{path,free,total}]} of the mounted roots. */
void fs_roots_json(jb_t *b);

/* {"path","parent","entries":[{name,dir,size,mtime}]} for a folder. Returns 0 with err set on failure. */
int fs_list_json(const char *path, jb_t *b, char *err, size_t errn);

/* Creates a folder. Returns 0 with err set on failure. */
int fs_mkdir(const char *path, char *err, size_t errn);

/* Renames path to name in the same folder. Returns 0 with err set on failure. */
int fs_rename(const char *path, const char *name, char *err, size_t errn);

/* Starts a job copying (move = 0) or moving paths into the folder to. Returns 0 with err set. */
int fs_paste(int move, const char *const *paths, int n, const char *to, char *err, size_t errn);

/* Starts a job deleting paths, folders with what is inside. Returns 0 with err set. */
int fs_delete(const char *const *paths, int n, char *err, size_t errn);

/* Starts a job extracting an archive file into folder to (NULL/"" extracts into the archive's folder).
 * If delete_after is non-zero, deletes the archive after successful extraction. Returns 0 with err set. */
int fs_extract(const char *path, const char *to, int delete_after, char *err, size_t errn);

/* Starts a job computing MD5 and SHA-256 of a file. Returns 0 with err set. */
int fs_hash(const char *path, char *err, size_t errn);

/* Starts a job installing a .pkg/.fpkg via PS5 libSceAppInstUtil.
 * If the PKG is on internal storage (/data/...), deletes it after install succeeds.
 * If the PKG is on USB/external storage (/mnt/usb* or /mnt/ext*), never deletes it. */
int fs_install_pkg(const char *path, char *err, size_t errn);

/* 1 when any file job is currently running. */
int fs_job_running(void);

/* Asks the running job to stop. A cancelled copy removes what it wrote. */
void fs_job_cancel(void);

/* "job":{...} or "job":null, for /api/state. */
void fs_job_json(jb_t *b);

/* Waits for a running job to stop (cancelling it). */
void fs_stop(void);

#endif /* FS_H */
