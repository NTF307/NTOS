/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Boot splash (docs/design/splash-mockup.png): logo, wordmark, subtitle, thin progress bar and a
 * status line, centred and scaled relative to the screen height. Pure drawing on a gc, so the
 * kernel can call it straight on the framebuffer back buffer. */
#ifndef NTOS_GUI_SPLASH_H
#define NTOS_GUI_SPLASH_H

#include "draw.h"

#define NTOS_SPLASH_LIGHT 0
#define NTOS_SPLASH_DARK  1

/* Full redraw of the whole surface. progress_permille 0..1000. status may be NULL. */
void ntos_splash_draw(struct ntos_gc *gc, int theme, int progress_permille, const char *status);
/* Cheap update: redraws only the progress bar and the status line. If dirty is non-NULL it
 * receives the rectangle that changed (to hand to the display present). The full splash must
 * have been drawn before with the same surface size and theme. */
void ntos_splash_update_progress(struct ntos_gc *gc, int theme, int progress_permille, const char *status,
                                 struct ntos_rect *dirty);

#endif
