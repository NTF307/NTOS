/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Small "key=value" settings files in /config (lib/prefs.c): one pair per line, '#' starts a comment, spaces around
 * key and value are ignored. Used for desktop.conf, time.conf and mouse.conf. Portable, host-tested. */
#ifndef NTOS_PREFS_H
#define NTOS_PREFS_H
#include <stddef.h>

#define NTOS_PREFS_MAX 512                  /* the largest settings file we read or write */

/* copy the value of key into out (NUL-terminated). 0 = found, -1 = absent */
int ntos_pref_get(const char *text, const char *key, char *out, size_t out_size);
/* value as an integer in [lo, hi], or def when absent / not a number / out of range */
int ntos_pref_int(const char *text, const char *key, int lo, int hi, int def);
/* set key=value in text (capacity cap): replaces the existing line or appends one. 0, or -1 if it does not fit */
int ntos_pref_set(char *text, size_t cap, const char *key, const char *value);
int ntos_pref_set_int(char *text, size_t cap, const char *key, int value);
#endif
