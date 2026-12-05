/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Picture wallpaper: guibox (Settings, Image Viewer, `imgview --wallpaper FILE` at boot) decodes a PNG/JPEG/BMP,
 * shrinks it to just cover the screen and writes raw pixels to NTOS_WALLPAPER_FILE (RAM). The desktop shell only
 * reads that file (and scales it to cover the screen), so it needs no image decoders; the serial in the header tells it the picture changed.
 * Portable: host-tested. */
#ifndef NTOS_GUI_WALLPAPER_H
#define NTOS_GUI_WALLPAPER_H
#include <stddef.h>
#include <stdint.h>
#include "fs.h"

#define NTOS_WALLPAPER_FILE  "/etc/wallpaper.bin"
#define NTOS_WALLPAPER_MAGIC 0x5057544Eu       /* "NTWP" */

struct ntos_wall_hdr { uint32_t magic, width, height, serial; };   /* then width * height ARGB pixels */

/* Decode src and write the wallpaper file, scaled down (never up) so it still covers max_w x max_h.
 * 0 or -NTOS_E* (unreadable file, not an image, too big, out of memory). */
int wallpaper_make(const struct app_fs *fs, void *(*re)(void *ctx, void *p, size_t n), void *ctx,
                   const char *src, int max_w, int max_h, uint32_t serial);
#endif
