/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* URL helpers for the browser: resolve references against a base, normalise what the user typed in the address bar. */
#ifndef BROWSER_URL_H
#define BROWSER_URL_H

#include <stddef.h>

/* RFC 3986 reference resolution (http/https/file; other schemes are returned unchanged). Dot segments are removed.
 * Returns 0, or -1 if the result does not fit in cap or the input is unusable. */
int b_url_resolve(const char *base, const char *ref, char *out, size_t cap);
/* Address-bar text to a URL: a path starting with a single "/" becomes file://; otherwise adds a scheme (http for localhost / IPv4 / host:port, else https) and a root path.
 * Returns 0, or -1 for empty input or input with spaces. */
int b_url_from_input(const char *in, char *out, size_t cap);
/* Part after '#' or NULL. */
const char *b_url_fragment(const char *url);
/* Truncates at '#'. */
void b_url_strip_fragment(char *url);
/* 1 if the URL is http: or https: */
int b_url_is_http(const char *url);
/* 1 if the URL is file: (read through the VFS; web pages may not load these). */
int b_url_is_file(const char *url);
/* The percent-decoded path of a file: URL (query and fragment dropped). Returns 0, or -1 if it is not a file URL or does not fit. */
int b_url_file_path(const char *url, char *out, size_t cap);
/* The file name a download is saved as: filename*= / filename= of the Content-Disposition value `disp` (may be NULL), else the last path segment of
 * `url`. Sanitised: no path separators (everything up to the last / or \ is dropped), no control bytes, no leading dots, only [A-Za-z0-9._ +()~,@=-]
 * (anything else becomes '_'), no trailing dots or spaces, at most `max` characters with the extension kept; "download.bin" if nothing is left. */
void b_download_name(const char *disp, const char *url, char *out, size_t cap);
/* The same cleaning for any text (a page title): returns 1 and the name in out (at most max characters), or 0 when nothing is left. */
int b_name_from_text(const char *s, char *out, size_t cap, size_t max);
/* Host part (without port) copied into out. */
int b_url_host(const char *url, char *out, size_t cap);

#endif
