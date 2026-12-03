/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Clipboard interface (UTF-8 text). Hosted backend: in-process buffer. NTOS backend: maps to
 * SYS_CLIPBOARD_SET / SYS_CLIPBOARD_GET once the userspace runtime wrappers exist. */
#ifndef NTOS_GUI_APP_CLIP_H
#define NTOS_GUI_APP_CLIP_H

#include <ntos/types.h>

struct app_clip {
    void *ctx;
    int    (*set)(void *ctx, const char *utf8, size_t n);          /* 0 or -errno */
    /* copies up to cap bytes into buf (may be NULL when cap == 0); returns the full length */
    size_t (*get)(void *ctx, char *buf, size_t cap);
};

#endif
