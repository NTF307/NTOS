/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The history file /config/history.txt: one "url<TAB>title<LF>" line per page, newest first. Both fields come from web pages and from a file that
 * anything could have edited, so they are untrusted: writing replaces every control character (TAB, CR, LF, NUL, ...) with a space and refuses
 * addresses that are not plain http(s); reading works on the byte count (a NUL is just another bad byte), drops lines that are too long or have a
 * bad address, turns control characters of the title into spaces, and stops at the entry cap. */
#ifndef BROWSER_HISTFILE_H
#define BROWSER_HISTFILE_H

#include <stddef.h>

#define B_HF_URL 256
#define B_HF_TITLE 48
#define B_HF_LINE (B_HF_URL + B_HF_TITLE + 8)       /* longer lines are dropped */

struct b_hf_entry { char url[B_HF_URL], title[B_HF_TITLE]; };

/* Copies src to dst (at most cap-1 bytes) with every byte below 32 or equal to 127 replaced by a space. */
void b_hf_clean(char *dst, size_t cap, const char *src);
/* 1 if url is an acceptable address: http:// or https://, shorter than B_HF_URL, no control characters or spaces. */
int b_hf_url_ok(const char *url);
/* The file text for n entries (entries with a bad address are skipped); returns the length written. Never splits an entry. */
size_t b_hf_format(const struct b_hf_entry *e, int n, char *out, size_t cap);
/* Reads at most max entries from buf[0..len); returns how many. */
int b_hf_parse(const char *buf, size_t len, struct b_hf_entry *out, int max);


#define B_HF_ZHOST 64
struct b_hf_zoom { char host[B_HF_ZHOST]; unsigned short z; };
/* Reads the zoom file ("host<TAB>percent" lines, untrusted): at most max entries; hosts without control characters, '/' or spaces, percent in
 * [zmin, zmax] and not 100, at most 5 digits. Returns how many. */
int b_hf_zoom_parse(const char *buf, size_t len, struct b_hf_zoom *out, int max, int zmin, int zmax);

#endif
