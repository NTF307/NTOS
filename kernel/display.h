/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Display drivers that can change the video mode after boot (QEMU/Bochs, VMware SVGA II). Without one the
 * firmware framebuffer from the loader stays as it is. The compositor (gfxsrv.c) owns the switch. */
#ifndef NTOS_KERNEL_DISPLAY_H
#define NTOS_KERNEL_DISPLAY_H

#include <ntos/bootinfo.h>
#include <ntos/gfx.h>

struct display_drv {
    const char *name;
    int  (*modes)(struct ntos_display_mode *out, int max);           /* largest first */
    int  (*set)(uint32_t w, uint32_t h, struct ntos_framebuffer *out); /* 0: the mode is on, *out describes it */
    void (*update)(int32_t x, int32_t y, int32_t w, int32_t h);       /* optional: tell the device a rectangle changed */
};

void display_register(const struct display_drv *d);   /* the first one wins */
const struct display_drv *display_get(void);           /* NULL: firmware framebuffer only */

/* standard mode list filtered by what fits in vram_bytes at 32 bpp and max_w x max_h; largest first */
int display_std_modes(struct ntos_display_mode *out, int max, uint64_t vram_bytes, uint32_t max_w, uint32_t max_h);

#endif
