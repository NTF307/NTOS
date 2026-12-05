/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* virtio-gpu 2D (PCI 1AF4:1050: QEMU/KVM -device virtio-vga or virtio-gpu-pci), virtio 1.0 only: live mode changes.
 * Until the first vg_set() the firmware framebuffer (virtio-vga's VGA part) stays on screen. vg_set() makes a host
 * resource of the new size whose backing is one contiguous block of guest RAM, and points scanout 0 at it. The
 * compositor then draws into that RAM (mapped write-combining) and vg_update() tells the host which rectangle
 * changed: TRANSFER_TO_HOST_2D + RESOURCE_FLUSH. Polled control queue, one command at a time, no interrupts.
 * Command and structure numbers are the ones in the virtio 1.2 specification, section 5.7. */
#include <ntos/driver.h>
#include <string.h>
#include "../../kernel/kernel.h"
#include "../../kernel/display.h"

#define S_ACK 1
#define S_DRIVER 2
#define S_DRIVER_OK 4
#define S_FEATURES_OK 8
#define S_FAILED 0x80

enum {
    CMD_GET_DISPLAY_INFO = 0x0100, CMD_RESOURCE_CREATE_2D, CMD_RESOURCE_UNREF, CMD_SET_SCANOUT, CMD_RESOURCE_FLUSH,
    CMD_TRANSFER_TO_HOST_2D, CMD_RESOURCE_ATTACH_BACKING, CMD_RESOURCE_DETACH_BACKING,
    RESP_OK_NODATA = 0x1100, RESP_OK_DISPLAY_INFO = 0x1101,
};
#define FMT_B8G8R8X8 2                   /* bytes B, G, R, X in memory: our 0xXXRRGGBB pixels */
#define MAX_W 2560
#define MAX_H 1600
#define QS 16

struct hdr { uint32_t type, flags; uint64_t fence; uint32_t ctx; uint8_t ring, pad[3]; };
struct rect { uint32_t x, y, w, h; };

static volatile uint16_t *notify;
static uint8_t *qmem; static paddr_t qphys;
static volatile uint8_t *desc, *avail, *used;
static uint16_t avail_idx, used_seen;
static uint8_t *cmd; static paddr_t cmd_p;             /* request at 0, response at 2048 */
static ntos_spinlock lock = SPINLOCK_INIT;
static uint32_t pref_w, pref_h, res_id, cur_w;
static uint8_t *fbmem; static paddr_t fb_p; static size_t fb_bytes;

static void wr8(volatile uint8_t *b, uint32_t o, uint8_t v) { *(volatile uint8_t *)(b + o) = v; }
static void wr16(volatile uint8_t *b, uint32_t o, uint16_t v) { *(volatile uint16_t *)(b + o) = v; }
static void wr32(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }
static void wr64(volatile uint8_t *b, uint32_t o, uint64_t v) { wr32(b, o, (uint32_t)v); wr32(b, o + 4, (uint32_t)(v >> 32)); }
static uint8_t rd8(volatile uint8_t *b, uint32_t o) { return *(volatile uint8_t *)(b + o); }
static uint16_t rd16(volatile uint8_t *b, uint32_t o) { return *(volatile uint16_t *)(b + o); }

/* send cmd[0..len) and wait for a response of resp_len bytes; returns the response type (0 on timeout) */
static uint32_t submit(size_t len, size_t resp_len)
{
    uint8_t *resp = cmd + 2048;
    memset(resp, 0, resp_len);
    volatile uint8_t *d0 = desc, *d1 = desc + 16;
    wr64(d0, 0, cmd_p); wr32(d0, 8, (uint32_t)len); wr16(d0, 12, 1); wr16(d0, 14, 1);
    wr64(d1, 0, cmd_p + 2048); wr32(d1, 8, (uint32_t)resp_len); wr16(d1, 12, 2); wr16(d1, 14, 0);
    wr16(avail, 4 + 2 * (avail_idx % QS), 0);
    __asm__ volatile("" ::: "memory");
    avail_idx++;
    wr16(avail, 2, avail_idx);
    __asm__ volatile("mfence" ::: "memory");
    *notify = 0;
    uint64_t t0 = time_ms();
    while (rd16(used, 2) == used_seen) {
        if (time_ms() - t0 > 2000) return 0;
        __asm__ volatile("pause");
    }
    used_seen++;
    __asm__ volatile("" ::: "memory");
    return ((struct hdr *)resp)->type;
}

static void *req(uint32_t type, size_t len)
{
    memset(cmd, 0, len);
    ((struct hdr *)cmd)->type = type;
    return cmd;
}

static int simple(size_t len)
{
    return submit(len, sizeof(struct hdr)) == RESP_OK_NODATA ? 0 : -NTOS_EIO;
}

static void vg_update(int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (w <= 0 || h <= 0 || !res_id) return;
    spin_lock(&lock);
    struct { struct hdr h; struct rect r; uint64_t off; uint32_t id, pad; } *t = req(CMD_TRANSFER_TO_HOST_2D, sizeof *t);
    t->r = (struct rect){ (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    t->off = (uint64_t)y * cur_w * 4 + (uint64_t)x * 4;
    t->id = res_id;
    simple(sizeof *t);
    struct { struct hdr h; struct rect r; uint32_t id, pad; } *f = req(CMD_RESOURCE_FLUSH, sizeof *f);
    f->r = (struct rect){ (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    f->id = res_id;
    simple(sizeof *f);
    spin_unlock(&lock);
}

static int vg_modes(struct ntos_display_mode *out, int max)
{
    return display_std_modes(out, max, (uint64_t)MAX_W * MAX_H * 4, MAX_W, MAX_H);
}

static int vg_set(uint32_t w, uint32_t h, struct ntos_framebuffer *fb)
{
    if (w < 320 || h < 200 || w > MAX_W || h > MAX_H) return -NTOS_EINVAL;
    size_t bytes = (size_t)w * h * 4;
    paddr_t np;
    uint8_t *nm = dma_alloc(bytes, 4096, &np);                         /* the new screen first: no half switch */
    if (!nm) return -NTOS_ENOMEM;
    spin_lock(&lock);
    uint32_t id = res_id + 1, ok = 1;
    struct { struct hdr hd; uint32_t id, format, width, height; } *c = req(CMD_RESOURCE_CREATE_2D, sizeof *c);
    c->id = id; c->format = FMT_B8G8R8X8; c->width = w; c->height = h;
    if (simple(sizeof *c)) ok = 0;
    if (ok) {
        struct { struct hdr h; uint32_t id, n; uint64_t addr; uint32_t len, pad; } *b = req(CMD_RESOURCE_ATTACH_BACKING, sizeof *b);
        b->id = id; b->n = 1; b->addr = np; b->len = (uint32_t)bytes;
        if (simple(sizeof *b)) ok = 0;
    }
    if (ok) {
        struct { struct hdr h; struct rect r; uint32_t scanout, id; } *s = req(CMD_SET_SCANOUT, sizeof *s);
        s->r = (struct rect){ 0, 0, w, h }; s->scanout = 0; s->id = id;
        if (simple(sizeof *s)) ok = 0;
    }
    uint32_t old = res_id;
    if (ok && old) {                                                    /* the old screen is not shown any more */
        struct { struct hdr h; uint32_t id, pad; } *u = req(CMD_RESOURCE_DETACH_BACKING, sizeof *u);
        u->id = old;
        simple(sizeof *u);
        u = req(CMD_RESOURCE_UNREF, sizeof *u);
        u->id = old;
        simple(sizeof *u);
    }
    uint8_t *oldm = fbmem; size_t oldb = fb_bytes;
    if (ok) { res_id = id; cur_w = w; fbmem = nm; fb_p = np; fb_bytes = bytes; }
    spin_unlock(&lock);
    if (!ok) { dma_free(nm, bytes); return -NTOS_EIO; }
    if (oldm) dma_free(oldm, oldb);
    memset(fb, 0, sizeof *fb);
    fb->phys_addr = fb_p;
    fb->width = w; fb->height = h; fb->pitch = w * 4; fb->bpp = 32;
    fb->red_pos = 16; fb->red_size = 8; fb->green_pos = 8; fb->green_size = 8; fb->blue_pos = 0; fb->blue_size = 8;
    return 0;
}

static const struct display_drv vg_drv = { "virtio-gpu", vg_modes, vg_set, vg_update };

static int vg_probe(struct ntos_pci_dev *pd)
{
    struct { int found; uint8_t bar; uint32_t off, mult; } cap[5];
    memset(cap, 0, sizeof cap);
    pci_enable_bus_master(pd);
    pci_write32(pd, 4, pci_read32(pd, 4) | 0x6);                      /* memory space + bus master */
    uint8_t ptr = (uint8_t)(pci_read32(pd, 0x34) & 0xFC);
    for (int guard = 0; ptr >= 0x40 && guard < 48; guard++) {
        uint32_t h = pci_read32(pd, ptr);
        uint8_t id = (uint8_t)h, next = (uint8_t)((h >> 8) & 0xFC), type = (uint8_t)(h >> 24);
        if (id == 0x09 && type >= 1 && type <= 4) {
            cap[type].found = 1;
            cap[type].bar = (uint8_t)pci_read32(pd, ptr + 4);
            cap[type].off = pci_read32(pd, ptr + 8);
            if (type == 2) cap[type].mult = pci_read32(pd, ptr + 16);
        }
        ptr = next;
    }
    if (!cap[1].found || !cap[2].found) return -1;
    volatile uint8_t *bars[6] = { 0 };
    for (int t = 1; t <= 2; t++) {
        uint8_t b = cap[t].bar;
        if (b > 5 || pd->bar_is_io[b] || !pd->bar[b]) return -1;
        if (!bars[b]) bars[b] = mmio_map(pd->bar[b], pd->bar_size[b]);
        if (!bars[b]) return -1;
    }
    volatile uint8_t *c = bars[cap[1].bar] + cap[1].off;
    wr8(c, 0x14, 0);                                                  /* reset */
    for (int i = 0; i < 100 && rd8(c, 0x14); i++) sleep_ms(1);
    wr8(c, 0x14, S_ACK);
    wr8(c, 0x14, S_ACK | S_DRIVER);
    wr32(c, 0x00, 1);
    uint32_t hi = *(volatile uint32_t *)(c + 4);
    if (!(hi & 1)) { wr8(c, 0x14, S_FAILED); return -1; }
    wr32(c, 0x08, 0); wr32(c, 0x0C, 0);                               /* no 3D, no EDID: plain 2D */
    wr32(c, 0x08, 1); wr32(c, 0x0C, 1);                               /* VERSION_1 */
    wr8(c, 0x14, S_ACK | S_DRIVER | S_FEATURES_OK);
    if (!(rd8(c, 0x14) & S_FEATURES_OK)) { wr8(c, 0x14, S_FAILED); return -1; }
    wr16(c, 0x16, 0);                                                 /* queue 0: control */
    if (rd16(c, 0x18) < 2) { wr8(c, 0x14, S_FAILED); return -1; }
    size_t used_off = NTOS_ALIGN_UP(16u * QS + 6 + 2u * QS, 4096), total = used_off + 6 + 8u * QS;
    qmem = dma_alloc(total, 4096, &qphys);
    cmd = dma_alloc(4096, 4096, &cmd_p);
    if (!qmem || !cmd) { wr8(c, 0x14, S_FAILED); return -1; }
    desc = qmem; avail = qmem + 16u * QS; used = qmem + used_off;
    wr16(c, 0x18, QS);
    wr64(c, 0x20, qphys); wr64(c, 0x28, qphys + 16u * QS); wr64(c, 0x30, qphys + used_off);
    notify = (volatile uint16_t *)(bars[cap[2].bar] + cap[2].off + (uint32_t)rd16(c, 0x1E) * cap[2].mult);
    wr16(c, 0x1C, 1);                                                 /* queue_enable */
    wr8(c, 0x14, S_ACK | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
    req(CMD_GET_DISPLAY_INFO, sizeof(struct hdr));
    if (submit(sizeof(struct hdr), sizeof(struct hdr) + 16 * 24) != RESP_OK_DISPLAY_INFO) {
        kprintf("NTOS: display: virtio-gpu did not answer\n");
        return -1;
    }
    const uint8_t *pm = cmd + 2048 + sizeof(struct hdr);                /* pmodes[0]: rect, enabled, flags */
    pref_w = *(const uint32_t *)(pm + 8); pref_h = *(const uint32_t *)(pm + 12);
    kprintf("NTOS: display: virtio-gpu 2D, scanout 0 %ux%u%s\n", pref_w, pref_h, *(const uint32_t *)(pm + 16) ? "" : " (off)");
    display_register(&vg_drv);
    return 0;
}

static const struct ntos_pci_id vg_ids[] = { { 0x1AF4, 0x1050, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 } };
static const struct ntos_driver vg_driver = { "virtio-gpu", vg_ids, vg_probe, 0 };
NTOS_DRIVER(vg_driver);
