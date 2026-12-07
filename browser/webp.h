/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* WebP decoder for the browser: the RIFF container (plain, or VP8X with an alpha chunk) around a VP8L lossless image or a VP8 lossy key frame.
 * Animated files are not supported. Written from the WebP container and lossless specifications and RFC 6386. Everything in a file is untrusted:
 * every read is bounded, and the memory a file can make us use is capped (the pixels go to the caller's buffer, the rest to an arena). */
#ifndef BROWSER_WEBP_H
#define BROWSER_WEBP_H

#include <stddef.h>
#include <stdint.h>
#include "mem.h"

#define B_WEBP_BAD (-1)                 /* corrupt or truncated */
#define B_WEBP_UNSUPPORTED (-2)         /* animated, or a feature we do not decode */

int b_is_webp(const uint8_t *d, size_t n);
/* the size of the (first) image; 0 on success */
int b_webp_info(const uint8_t *d, size_t n, int *w, int *h);
/* ARGB straight alpha into out (w x h, row pitch stride >= w pixels); 0 on success */
int b_webp_decode(const struct b_mem *mem, const uint8_t *d, size_t n, uint32_t *out, int stride);

#endif
