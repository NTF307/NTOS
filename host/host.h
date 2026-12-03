/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Windows host shim: shows an ntos_surface in a Win32 window and feeds input as
 * struct ntos_event, or (headless) just saves screenshots. Host-only, never built for the OS. */
#ifndef NTOS_HOST_H
#define NTOS_HOST_H

#include <ntos/gfx.h>

/* Allocate a surface (malloc'd pixels, stride == width). */
int  host_surface_alloc(struct ntos_surface *s, int w, int h);
void host_surface_free(struct ntos_surface *s);

/* Window mode */
int  host_window_open(int w, int h, const char *title);   /* 0 = ok */
void host_window_close(void);
/* Returns 1 and fills *ev if an event is pending (non-blocking), else 0.
 * KEY_DOWN is delivered twice for printable keys: once from the key press (key set,
 * codepoint 0) and once with key = 0 and codepoint = the typed character. */
int  host_poll(struct ntos_event *ev);
void host_present(const struct ntos_surface *s);
void host_sleep_ms(int ms);
int  host_quit_requested(void);
/* high resolution timer, microseconds */
double host_time_us(void);

/* Headless / screenshot: PNG (uncompressed deflate) or BMP, chosen by extension. */
int  host_save_image(const struct ntos_surface *s, const char *path);

#endif
