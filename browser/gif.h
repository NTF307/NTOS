/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* GIF decoder for the browser: the first frame only (animations show their first picture), transparency kept. */
#ifndef NTOS_BROWSER_GIF_H
#define NTOS_BROWSER_GIF_H
#include <stddef.h>
#include <stdint.h>

int b_is_gif(const uint8_t *d, size_t n);
/* canvas size from the logical screen descriptor; 0 on success */
int b_gif_info(const uint8_t *d, size_t n, int *w, int *h);
/* ARGB pixels, w x h with row pitch stride (pixels, >= w); 0 on success. Transparent pixels are 0x00000000. */
int b_gif_decode(const uint8_t *d, size_t n, uint32_t *out, int stride);
#endif
