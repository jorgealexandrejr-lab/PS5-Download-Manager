#ifndef DL_H
#define DL_H

#include "http.h"
#include "json.h"

#include <stddef.h>

#define DL_MAX_CONNS 64

/* Loads the queue from state_dir/queue.json and starts the scheduler. Returns 1 on success. */
int dl_init(const char *state_dir);

/* Stops the downloads and the scheduler, saving where each one is so the next start resumes it. */
void dl_stop(void);

/* Queues a download into folder dir (name may be "" to take the server's). Returns its id, or 0
 * with err set. */
int dl_add(const char *url, const char *dir, const char *name, int conns, int insecure, char *err, size_t errn);

/* Like dl_add, with optional custom HTTP headers, auto-extract, and auto-install PKG flags. */
int dl_add_ex(const char *url, const char *dir, const char *name, int conns, int insecure,
              const http_req_opts_t *opts, int auto_extract, int delete_after_extract, int auto_install_pkg,
              char *err, size_t errn);

/* Pauses a running or queued download. Returns 1 on success. */
int dl_pause(int id);

/* Queues a paused download again. Returns 1 on success. */
int dl_resume(int id);

/* Queues a failed (or paused) download again; insecure 0/1 changes its certificate check, -1 keeps it. */
int dl_retry(int id, int insecure);

/* A new link for a paused or failed download, which is then queued. Returns 1, or 0 with err set. */
int dl_set_url(int id, const char *url, char *err, size_t errn);

/* Cancels a download and deletes its temporary files; a finished one only leaves the list. */
int dl_remove(int id);

/* "downloads":[...] for /api/state. */
void dl_state_json(jb_t *b);

/* 1 when a queued or running download writes inside path (or at it). */
int dl_busy_path(const char *path);

/* 1 when any download is currently queued or running. */
int dl_is_active(void);

#endif /* DL_H */
