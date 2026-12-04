/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The "About NTOS" content required by NOTICE (logo, version, copyright line, project link, GPL
 * no-warranty text, credits), shared by the About window and the Settings app. */
#ifndef NTOS_GUI_ABOUT_H
#define NTOS_GUI_ABOUT_H

#include "draw.h"
#include "theme.h"

#include <ntos/version.h>    /* NTOS_VERSION */
#define NTOS_COPYRIGHT "Copyright (C) 2026 NTF307 and NTOS contributors"
#define NTOS_URL       "https://github.com/NTF307/NTOS"

/* Draws the content starting at (x,y), w px wide; returns the y below it. */
int ntos_about_paint(struct ntos_gc *gc, const struct ntos_theme *th, int dark, int x, int y, int w);

#endif
