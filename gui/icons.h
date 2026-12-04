/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Icons drawn in code (polygons and rounded rectangles), same spirit as the fox tile: simple and
 * geometric, sharp at any size, colours from the theme. No image files. */
#ifndef NTOS_GUI_ICONS_H
#define NTOS_GUI_ICONS_H

#include "draw.h"
#include "theme.h"

enum ntos_icon {
    NTOS_ICON_FOLDER, NTOS_ICON_FILE, NTOS_ICON_TEXT, NTOS_ICON_IMAGE, NTOS_ICON_LOCK,
    /* application tiles (rounded tile + glyph, like the fox tile) */
    NTOS_ICON_APP_FILES, NTOS_ICON_APP_EDITOR, NTOS_ICON_APP_IMGVIEW, NTOS_ICON_APP_SETTINGS,
    NTOS_ICON_APP_ABOUT, NTOS_ICON_APP_GENERIC, NTOS_ICON_APP_CLAUDE, NTOS_ICON_VIDEO, NTOS_ICON_APP_VIDEO, NTOS_ICON_POWER, NTOS_ICON_APP_BROWSER,
    NTOS_ICON_COUNT
};

/* Draws the icon in a size x size box with its top-left at (x,y). */
void ntos_icon_draw(struct ntos_gc *gc, const struct ntos_theme *th, int icon, int x, int y, int size);
/* File type from the name's extension (FILE, TEXT or IMAGE). */
int  ntos_icon_for_name(const char *name);
/* Application icon from a window title ("notes.txt - Text Editor" -> editor) or an app id. */
int  ntos_icon_for_title(const char *title);
int  ntos_icon_for_app_id(const char *id);

#endif
