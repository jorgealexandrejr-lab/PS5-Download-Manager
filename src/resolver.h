#ifndef RESOLVER_H
#define RESOLVER_H

#include "http.h"

#include <stddef.h>

/* Resolves known file-host page URLs (Pixeldrain, Dropbox, GitHub blob, Google Drive, MediaFire,
 * Buzzheavier, Gofile) into direct download URLs. May update opts (e.g. Cookie for Gofile).
 * Returns 1 if url was rewritten into out_url, 0 if unchanged (out_url still gets url). */
int resolver_resolve(const char *url, int insecure, http_req_opts_t *opts, char *out_url, size_t out_n,
                     char *out_name, size_t name_n);

/* Pure URL rewrite checks (no network) for unit tests. Returns 1 if rewritten. */
int resolver_rewrite_static(const char *url, char *out_url, size_t out_n);

/* Extracts MediaFire direct download link from an HTML page. Returns 1 if found. */
int resolver_parse_mediafire_html(const char *html, char *out_url, size_t out_n);

/* Extracts Google Drive virus-scan confirmation URL from HTML. Returns 1 if found. */
int resolver_parse_gdrive_html(const char *html, const char *file_id, char *out_url, size_t out_n);

#endif /* RESOLVER_H */
