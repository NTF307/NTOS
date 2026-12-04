/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Registry for display drivers that can switch modes live (see display.h). */
#include "kernel.h"
#include "display.h"

static const struct display_drv *drv;

void display_register(const struct display_drv *d)
{
    if (drv) return;
    drv = d;
    kprintf("NTOS: display: %s can change modes\n", d->name);
}

const struct display_drv *display_get(void) { return drv; }

int display_std_modes(struct ntos_display_mode *out, int max, uint64_t vram_bytes, uint32_t max_w, uint32_t max_h)
{
    static const uint16_t std[][2] = {
        { 2560, 1600 }, { 2560, 1440 }, { 1920, 1200 }, { 1920, 1080 }, { 1680, 1050 }, { 1600, 1200 }, { 1600, 900 },
        { 1440, 900 }, { 1366, 768 }, { 1280, 1024 }, { 1280, 800 }, { 1280, 720 }, { 1152, 864 }, { 1024, 768 },
        { 800, 600 }, { 640, 480 },
    };
    int n = 0;
    for (unsigned i = 0; i < sizeof std / sizeof std[0] && n < max; i++) {
        if (std[i][0] > max_w || std[i][1] > max_h) continue;
        if ((uint64_t)std[i][0] * std[i][1] * 4 > vram_bytes) continue;
        out[n].width = std[i][0];
        out[n].height = std[i][1];
        n++;
    }
    return n;
}
