/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* QEMU / Bochs standard VGA and bochs-display (PCI 1234:1111): live mode changes through the DISPI registers.
 * BAR0 is the linear framebuffer; BAR2, when present, holds the DISPI registers at 0x500 (16-bit, index * 2),
 * otherwise they are reached through ports 0x1CE / 0x1CF. 32 bpp, x8r8g8b8. */
#include <ntos/driver.h>
#include "../../kernel/kernel.h"
#include "../../kernel/display.h"

enum { D_ID = 0, D_XRES, D_YRES, D_BPP, D_ENABLE, D_BANK, D_VIRT_W, D_VIRT_H, D_XOFF, D_YOFF, D_VRAM64K };
#define DISPI_ENABLED 0x01
#define DISPI_LFB     0x40

static volatile uint8_t *mmio;
static uint64_t lfb_phys, vram;

static void wr(int idx, uint16_t v)
{
    if (mmio) { *(volatile uint16_t *)(mmio + 0x500 + idx * 2) = v; return; }
    outw(0x1CE, (uint16_t)idx);
    outw(0x1CF, v);
}

static uint16_t rd(int idx)
{
    if (mmio) return *(volatile uint16_t *)(mmio + 0x500 + idx * 2);
    outw(0x1CE, (uint16_t)idx);
    return inw(0x1CF);
}

static int b_modes(struct ntos_display_mode *out, int max) { return display_std_modes(out, max, vram, 2560, 1600); }

static int b_set(uint32_t w, uint32_t h, struct ntos_framebuffer *fb)
{
    if ((uint64_t)w * h * 4 > vram) return -NTOS_EINVAL;
    wr(D_ENABLE, 0);
    wr(D_XRES, (uint16_t)w);
    wr(D_YRES, (uint16_t)h);
    wr(D_BPP, 32);
    wr(D_VIRT_W, (uint16_t)w);
    wr(D_VIRT_H, (uint16_t)h);
    wr(D_XOFF, 0);
    wr(D_YOFF, 0);
    wr(D_ENABLE, DISPI_ENABLED | DISPI_LFB);
    if (rd(D_XRES) != w || rd(D_YRES) != h) return -NTOS_EINVAL;
    memset(fb, 0, sizeof *fb);
    fb->phys_addr = lfb_phys;
    fb->width = w; fb->height = h; fb->pitch = w * 4; fb->bpp = 32;
    fb->red_pos = 16; fb->red_size = 8; fb->green_pos = 8; fb->green_size = 8; fb->blue_pos = 0; fb->blue_size = 8;
    return 0;
}

static const struct display_drv bochs_drv = { "bochs-dispi", b_modes, b_set, 0 };

static int bochs_probe(struct ntos_pci_dev *d)
{
    if (d->bar_is_io[0] || !d->bar[0]) return -1;
    if (!d->bar_is_io[2] && d->bar[2] && d->bar_size[2] >= 0x1000) mmio = mmio_map(d->bar[2], 0x1000);
    uint16_t id = rd(D_ID);
    if (id < 0xB0C0 || id > 0xB0CF) { kprintf("NTOS: display: bochs id %x not supported\n", id); return -1; }
    lfb_phys = d->bar[0];
    vram = (uint64_t)rd(D_VRAM64K) * 65536;
    if (!vram || vram > d->bar_size[0]) vram = d->bar_size[0];
    kprintf("NTOS: display: bochs dispi id=%x vram=%u KiB regs=%s\n", id, (unsigned)(vram >> 10), mmio ? "mmio" : "ports");
    display_register(&bochs_drv);
    return 0;
}

static const struct ntos_pci_id bochs_ids[] = { { 0x1234, 0x1111, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver bochs_driver = { "bochs-display", bochs_ids, bochs_probe, 0 };
NTOS_DRIVER(bochs_driver);
