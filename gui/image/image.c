/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "image.h"

int ntos_image_info(const void *data, size_t len, struct ntos_image_info *info)
{
    const uint8_t *d = data;
    memset(info, 0, sizeof *info);
    if (!data || len < 4) return -NTOS_EINVAL;
    if (d[0] == 'B' && d[1] == 'M') return ntos_bmp_info(d, len, info);
    if (d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') return ntos_png_info(d, len, info);
    if (d[0] == 0xFF && d[1] == 0xD8) return ntos_jpeg_info(d, len, info);
    if (len >= 16 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) return ntos_webp_info(d, len, info);
    return -NTOS_ENOSYS;
}

int ntos_image_decode(const void *data, size_t len, uint32_t *out, int stride, void *work, size_t ws)
{
    const uint8_t *d = data;
    struct ntos_image_info info;
    int r = ntos_image_info(data, len, &info);
    if (r) return r;
    if (stride < info.width) return -NTOS_EINVAL;
    if (info.work_size && (!work || ws < info.work_size)) return -NTOS_ENOMEM;
    switch (info.format) {
    case NTOS_IMG_BMP:  return ntos_bmp_decode(d, len, out, stride);
    case NTOS_IMG_PNG:  return ntos_png_decode(d, len, out, stride, work, ws);
    case NTOS_IMG_JPEG: return ntos_jpeg_decode(d, len, out, stride, work, ws);
    case NTOS_IMG_WEBP: return ntos_webp_decode(d, len, out, stride, work, ws);
    }
    return -NTOS_ENOSYS;
}
