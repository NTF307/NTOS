/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Client-side view of the window manager as a function table, so the shell (and any app)
 * can be written once and bound either directly to a struct wm (hosted tests, kernel-side
 * clients) or to SYS_WIN_* syscalls (userspace). */
#ifndef NTOS_GUI_WM_CLIENT_H
#define NTOS_GUI_WM_CLIENT_H

#include "wm.h"

struct ntos_wm_client {
    void *ctx;
    int  (*create)(void *ctx, const struct ntos_win_desc *d);
    void (*destroy)(void *ctx, int id);
    int  (*surface)(void *ctx, int id, struct ntos_surface *out);
    int  (*present)(void *ctx, int id, const struct ntos_rect *dirty, int n);
    int  (*next_event)(void *ctx, int id, struct ntos_event *ev);
    int  (*set)(void *ctx, int id, int prop, uint64_t value);
    void (*screen_info)(void *ctx, struct ntos_screen_info *out);
    /* privileged (shell only) */
    int  (*list)(void *ctx, struct wm_win_info *out, int max);
    void (*activate)(void *ctx, int id);
    void (*minimize)(void *ctx, int id);
    void (*request_close)(void *ctx, int id);
    void (*set_work_area)(void *ctx, const struct ntos_rect *r);
    /* system theme (NTOS_THEME_CODE): any client may read it; Settings sets it (every window gets NTOS_EV_REDRAW) */
    uint32_t (*get_theme)(void *ctx);
    void (*set_theme)(void *ctx, uint32_t code);
};

/* Bind the table directly to a window manager instance. */
void wm_client_direct(struct ntos_wm_client *c, struct wm *wm);

#endif
