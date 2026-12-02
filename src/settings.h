#ifndef SETTINGS_H
#define SETTINGS_H

#include "fs.h"
#include "json.h"

#include <stddef.h>

#define SETTINGS_MAX_FAVS 16

typedef struct {
    char default_dir[FS_PATH_MAX];
    int default_conns;
    long long speed_limit;      /* bytes/sec, 0 = unlimited */
    int keep_awake;             /* prevent auto rest mode while busy */
    int rest_on_done;           /* enter rest mode when queue + jobs finish */
    int auto_extract;           /* auto extract archives when download finishes */
    int delete_after_extract;   /* delete archive after successful auto-extract */
    int auto_install_pkg;       /* auto install .pkg/.fpkg when download finishes */
    char favorites[SETTINGS_MAX_FAVS][FS_PATH_MAX];
    int nfavs;
} settings_t;

/* Loads settings from state_dir/settings.json (or initializes defaults). */
void settings_init(const char *state_dir);

/* Copies the current settings into out. */
void settings_get(settings_t *out);

/* Appends the settings JSON object to b. */
void settings_json(jb_t *b);

/* Applies partial updates from a JSON body and saves to disk. Returns 1 on success. */
int settings_update_json(const char *json, char *err, size_t errn);

/* Adds or removes a favorite folder path. Returns 1 on success. */
int settings_toggle_favorite(const char *path, int *added, char *err, size_t errn);

/* Clears the one-shot rest_on_done flag after standby is triggered. */
void settings_clear_rest_on_done(void);

/* Lightweight atomic-style getters for hot paths (no large stack copies). */
long long settings_speed_limit(void);
int settings_keep_awake(void);
int settings_rest_on_done(void);

#endif /* SETTINGS_H */
