/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* VMware SVGA II (PCI 15AD:0405; VMware Workstation/Player/ESXi, QEMU -vga vmware): live mode changes.
 * BAR0 is an I/O window (index port +0, value port +1, 32-bit), BAR1 the framebuffer, BAR2 the command FIFO.
 * With SVGA enabled the host only redraws what it is told about: the compositor's blit calls vs_update(), which
 * queues an UPDATE command in the FIFO. Register and command numbers are the documented SVGA II ones. */
#include <ntos/driver.h>
#include "../../kernel/kernel.h"
#include "../../kernel/display.h"

enum {
    R_ID = 0, R_ENABLE = 1, R_WIDTH = 2, R_HEIGHT = 3, R_MAX_WIDTH = 4, R_MAX_HEIGHT = 5, R_BPP = 7,
    R_BYTES_PER_LINE = 12, R_FB_START = 13, R_FB_OFFSET = 14, R_VRAM_SIZE = 15, R_FB_SIZE = 16, R_CAPS = 17,
    R_MEM_START = 18, R_MEM_SIZE = 19, R_CONFIG_DONE = 20, R_SYNC = 21, R_BUSY = 22,
};
#define SVGA_ID_2      0x90000002u
#define CMD_UPDATE     1
enum { F_MIN = 0, F_MAX, F_NEXT, F_STOP };     /* FIFO header words */

static uint16_t io;
static volatile uint32_t *fifo;
static uint32_t fifo_size, vram_bytes, max_w, max_h;
static uint64_t fb_phys;
static ntos_spinlock flock = SPINLOCK_INIT;

static void wr(uint32_t idx, uint32_t v) { outl(io, idx); outl((uint16_t)(io + 1), v); }
static uint32_t rd(uint32_t idx) { outl(io, idx); return inl((uint16_t)(io + 1)); }

/* the device drains the FIFO when told to sync; it is then empty */
static void fifo_sync(void)
{
    wr(R_SYNC, 1);
    for (int i = 0; i < 1000000 && rd(R_BUSY); i++) { }
}

static void fifo_put(uint32_t v)
{
    uint32_t next = fifo[F_NEXT], stop = fifo[F_STOP], min = fifo[F_MIN], max = fifo[F_MAX];
    uint32_t after = next + 4 >= max ? min : next + 4;
    if (after == stop) { fifo_sync(); }                   /* full: wait until the host caught up */
    fifo[next / 4] = v;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    fifo[F_NEXT] = after;
}

static void vs_update(int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (w <= 0 || h <= 0) return;
    spin_lock(&flock);
    uint32_t next = fifo[F_NEXT], stop = fifo[F_STOP];
    uint32_t used = next >= stop ? next - stop : fifo[F_MAX] - fifo[F_MIN] - (stop - next);
    if (used + 6 * 4 >= fifo[F_MAX] - fifo[F_MIN]) fifo_sync();
    fifo_put(CMD_UPDATE); fifo_put((uint32_t)x); fifo_put((uint32_t)y); fifo_put((uint32_t)w); fifo_put((uint32_t)h);
    spin_unlock(&flock);
}

static int vs_modes(struct ntos_display_mode *out, int max)
{
    return display_std_modes(out, max, vram_bytes, max_w < 2560 ? max_w : 2560, max_h < 1600 ? max_h : 1600);
}

static int vs_set(uint32_t w, uint32_t h, struct ntos_framebuffer *fb)
{
    if (w > max_w || h > max_h || (uint64_t)w * h * 4 > vram_bytes) return -NTOS_EINVAL;
    spin_lock(&flock);
    wr(R_WIDTH, w);
    wr(R_HEIGHT, h);
    wr(R_BPP, 32);
    wr(R_ENABLE, 1);
    wr(R_CONFIG_DONE, 1);
    uint32_t pitch = rd(R_BYTES_PER_LINE), off = rd(R_FB_OFFSET), gw = rd(R_WIDTH), gh = rd(R_HEIGHT);
    spin_unlock(&flock);
    if (gw != w || gh != h || pitch < w * 4) return -NTOS_EINVAL;
    memset(fb, 0, sizeof *fb);
    fb->phys_addr = fb_phys + off;
    fb->width = w; fb->height = h; fb->pitch = pitch; fb->bpp = 32;
    fb->red_pos = 16; fb->red_size = 8; fb->green_pos = 8; fb->green_size = 8; fb->blue_pos = 0; fb->blue_size = 8;
    return 0;
}

static const struct display_drv vs_drv = { "vmware-svga", vs_modes, vs_set, vs_update };

static int vs_probe(struct ntos_pci_dev *d)
{
    if (!d->bar_is_io[0] || d->bar_is_io[1] || d->bar_is_io[2] || !d->bar[1] || !d->bar[2]) return -1;
    io = (uint16_t)d->bar[0];
    wr(R_ID, SVGA_ID_2);
    if (rd(R_ID) != SVGA_ID_2) { kprintf("NTOS: display: vmware svga without SVGA II\n"); return -1; }
    fb_phys = rd(R_FB_START);
    if (!fb_phys) fb_phys = d->bar[1];
    vram_bytes = rd(R_FB_SIZE);
    uint32_t vram = rd(R_VRAM_SIZE);
    if (vram > vram_bytes) vram_bytes = vram;
    if (d->bar_size[1] && vram_bytes > d->bar_size[1]) vram_bytes = (uint32_t)d->bar_size[1];
    max_w = rd(R_MAX_WIDTH); max_h = rd(R_MAX_HEIGHT);
    uint64_t mem = rd(R_MEM_START);
    fifo_size = rd(R_MEM_SIZE);
    if (!mem) mem = d->bar[2];
    if (fifo_size < 4096 || fifo_size > (2u << 20)) fifo_size = d->bar_size[2] && d->bar_size[2] < (2u << 20) ? (uint32_t)d->bar_size[2] : 65536;
    if (!max_w || !max_h || !vram_bytes) return -1;
    fifo = mmio_map(mem, fifo_size);
    if (!fifo) return -1;
    /* the FIFO is set up now, but SVGA mode (and CONFIG_DONE) waits for the first vs_set(): until then the
     * firmware framebuffer the loader chose stays on screen untouched */
    fifo[F_MIN] = 16;
    fifo[F_MAX] = fifo_size;
    fifo[F_NEXT] = 16;
    fifo[F_STOP] = 16;
    kprintf("NTOS: display: vmware svga II vram=%u KiB max=%ux%u fifo=%u KiB caps=%x\n",
            (unsigned)(vram_bytes >> 10), max_w, max_h, fifo_size >> 10, rd(R_CAPS));
    display_register(&vs_drv);
    return 0;
}

static const struct ntos_pci_id vs_ids[] = { { 0x15AD, 0x0405, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver vs_driver = { "vmware-svga", vs_ids, vs_probe, 0 };
NTOS_DRIVER(vs_driver);
