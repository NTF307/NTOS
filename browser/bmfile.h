/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Bookmarks as a Netscape bookmark file (the HTML every browser imports and exports). Export writes one <DT><A HREF> per entry; import reads
 * the file as untrusted text: at most B_BMF_MAX_IN bytes, only http(s) addresses without control characters, titles stripped of tags,
 * entities decoded, at most B_BMF_MAX entries looked at. */
#ifndef BROWSER_BMFILE_H
#define BROWSER_BMFILE_H

#include <stddef.h>

#define B_BMF_MAX_IN (256 * 1024)
#define B_BMF_MAX 2000
#define B_BMF_URL 256
#define B_BMF_TITLE 48

struct b_bmf_entry { char url[B_BMF_URL], title[B_BMF_TITLE]; };

/* The file text for n entries; returns the length written (0 when cap is too small for even the header). Stops before an entry that does not fit. */
size_t b_bmf_export(const struct b_bmf_entry *e, int n, char *out, size_t cap);
/* Calls add(user, url, title) for each acceptable link in html (title is never empty); returns how many it called and sets *rejected to the
 * number of links refused (bad scheme, too long, control characters). add returns nonzero to stop. */
int b_bmf_import(const char *html, size_t len, int (*add)(void *user, const char *url, const char *title), void *user, int *rejected);

#endif
