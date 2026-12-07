/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS image decoders: BMP, PNG, baseline JPEG, WebP (lossless and lossy key frames, no animation) -> ARGB8888 (straight alpha).
 * Freestanding, no malloc: query the size and work memory first, then decode into
 * a caller-provided buffer.
 *
 *   struct ntos_image_info info;
 *   if (ntos_image_info(data, len, &info) == 0) {
 *       uint32_t *px = alloc(info.width * info.height * 4);
 *       void *work = alloc(info.work_size);
 *       ntos_image_decode(data, len, px, info.width, work, info.work_size);
 *   }
 * Errors are -NTOS_EINVAL (corrupt/truncated), -NTOS_ENOSYS (unsupported variant),
 * -NTOS_ENOMEM (work buffer too small).
 */
#ifndef NTOS_GUI_IMAGE_H
#define NTOS_GUI_IMAGE_H

#include <ntos/types.h>

enum ntos_image_format { NTOS_IMG_UNKNOWN = 0, NTOS_IMG_BMP, NTOS_IMG_PNG, NTOS_IMG_JPEG, NTOS_IMG_WEBP };

struct ntos_image_info {
    uint32_t format;
    int32_t  width, height;
    uint32_t has_alpha;     /* 1 if the file may contain non-opaque pixels */
    uint32_t work_size;     /* bytes of scratch memory ntos_image_decode needs */
};

int ntos_image_info(const void *data, size_t len, struct ntos_image_info *info);
/* out: width x height ARGB pixels with row pitch `stride` (pixels, >= width). */
int ntos_image_decode(const void *data, size_t len, uint32_t *out, int stride,
                      void *work, size_t work_size);

/* PNG writer (pngenc.c): w x h ARGB pixels (row pitch `stride`) -> an RGB PNG in *out, allocated with re (n == 0
 * frees; free it the same way). 0 or -NTOS_EINVAL / -NTOS_ENOMEM. */
int ntos_png_encode(const uint32_t *px, int w, int h, int stride, void *(*re)(void *ctx, void *p, size_t n), void *ctx,
                    uint8_t **out, size_t *out_len);

/* raw deflate (RFC 1951) of s[0..n), one fixed-Huffman block (pngenc.c); *out allocated with re. 0 or -NTOS_ENOMEM */
int ntos_deflate(const uint8_t *s, size_t n, void *(*re)(void *ctx, void *p, size_t n), void *ctx, uint8_t **out, size_t *out_len);

/* per-format entry points (used by image.c) */
int ntos_bmp_info(const uint8_t *d, size_t n, struct ntos_image_info *i);
int ntos_bmp_decode(const uint8_t *d, size_t n, uint32_t *out, int stride);
int ntos_png_info(const uint8_t *d, size_t n, struct ntos_image_info *i);
int ntos_png_decode(const uint8_t *d, size_t n, uint32_t *out, int stride, void *work, size_t ws);
int ntos_jpeg_info(const uint8_t *d, size_t n, struct ntos_image_info *i);
int ntos_jpeg_decode(const uint8_t *d, size_t n, uint32_t *out, int stride, void *work, size_t ws);

int ntos_webp_info(const uint8_t *d, size_t n, struct ntos_image_info *i);
int ntos_webp_decode(const uint8_t *d, size_t n, uint32_t *out, int stride, void *work, size_t ws);

#define NTOS_IMAGE_MAX_DIM 16384

#endif
