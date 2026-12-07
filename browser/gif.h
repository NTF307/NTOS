/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* GIF decoder for the browser: transparency kept. b_gif_decode gives the first frame; b_gif_scan and b_gif_decode_all give every frame (animations). */
#ifndef NTOS_BROWSER_GIF_H
#define NTOS_BROWSER_GIF_H
#include <stddef.h>
#include <stdint.h>

int b_is_gif(const uint8_t *d, size_t n);
/* canvas size from the logical screen descriptor; 0 on success */
int b_gif_info(const uint8_t *d, size_t n, int *w, int *h);
/* ARGB pixels, w x h with row pitch stride (pixels, >= w); 0 on success. Transparent pixels are 0x00000000. */
int b_gif_decode(const uint8_t *d, size_t n, uint32_t *out, int stride);
/* Counts the frames (without decoding them) and says how many times the animation plays (0 = forever, 1 = once): from the NETSCAPE loop count, no
 * extension meaning once. 0 on success. */
int b_gif_scan(const uint8_t *d, size_t n, int *nframes, int *plays);
/* Every frame as a full canvas (W x H, no row padding, disposal methods applied between frames) into out, which holds maxframes + 1 canvases (the last
 * is scratch), and each frame's delay in ms (at least 20) into delay_ms[maxframes]. Returns the frames decoded (>= 1) or -1; stops quietly at bad data. */
int b_gif_decode_all(const uint8_t *d, size_t n, uint32_t *out, int maxframes, uint16_t *delay_ms);
#endif
