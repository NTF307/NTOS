/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB HID class driver on the USB core: keyboards, mice, tablets and media keys. A report descriptor that kernel/usb/hid.c
 * can parse decides how reports are decoded; boot-protocol keyboards and mice are the fallback when it cannot.
 * Keyboards have no hardware typematic on USB: key repeat is generated here (500 ms delay, 30/s), as PS/2 hardware does. */
#include "usb.h"
#include "hid.h"
#include "../input.h"

enum { HID_KBD = 1, HID_MOUSE = 2, HID_GEN = 3 };    /* HID_GEN: no boot protocol, only the report descriptor says what it is */

struct hid_if {
    uint8_t     kind, num, errors, use_desc;
    struct usb_pipe *pipe;
    uint8_t    *buf;                              /* report buffer (DMA) */
    paddr_t     buf_phys;
    uint8_t     prev[8];                          /* boot protocol: previous report */
    struct hid_desc desc;
    struct hid_state hs;
};

static uint8_t  rep_usage;                        /* key being repeated */
static uint64_t rep_next;

/* ---- boot protocol ------------------------------------------------------------------------------------------------- */
static int in_report(const uint8_t *r, uint8_t usage)
{
    for (int i = 2; i < 8; i++) if (r[i] == usage) return 1;
    return 0;
}

static void kbd_report(struct hid_if *h, const uint8_t *r, uint32_t len)
{
    if (len < 8) return;
    for (int i = 2; i < 8; i++) if (r[i] == 0x01) return;          /* phantom / rollover error */
    static int seen;
    if (!seen && (r[0] || r[2])) { seen = 1; kprintf("NTOS: usb kbd input seen\n"); }
    uint8_t mchg = r[0] ^ h->prev[0];
    for (int b = 0; b < 8; b++)
        if (mchg & (1 << b)) input_key((uint8_t)(0xE0 + b), (r[0] >> b) & 1);
    for (int i = 2; i < 8; i++)                                     /* releases first */
        if (h->prev[i] >= 4 && !in_report(r, h->prev[i])) {
            input_key(h->prev[i], 0);
            if (rep_usage == h->prev[i]) rep_usage = 0;
        }
    for (int i = 2; i < 8; i++)
        if (r[i] >= 4 && !in_report(h->prev, r[i])) {
            input_key(r[i], 1);
            rep_usage = r[i];
            rep_next = time_ms() + 500;
        }
    memcpy(h->prev, r, 8);
}

static void mouse_report_usb(struct hid_if *h, const uint8_t *r, uint32_t len)
{
    if (len < 3) return;
    static int seen;
    if (!seen && (r[0] || r[1] || r[2])) { seen = 1; kprintf("NTOS: usb mouse input seen\n"); }
    int wheel = len >= 4 ? (int8_t)r[3] : 0;
    input_mouse_rel((int8_t)r[1], (int8_t)r[2], r[0] & 0x1F, h->prev[0] & 0x1F, wheel);
    h->prev[0] = r[0];
}

/* ---- report descriptor sinks --------------------------------------------------------------------------------------- */
static void hs_key(void *c, uint8_t u, int down)
{
    static int seen;
    (void)c;
    if (!seen && down) { seen = 1; kprintf("NTOS: usb kbd input seen\n"); }
    input_key(u, down);
    if (down && u >= 4 && u < 0xE0) { rep_usage = u; rep_next = time_ms() + 500; }
    else if (!down && rep_usage == u) rep_usage = 0;
}

static void hs_rel(void *c, int dx, int dy, uint8_t b, uint8_t p, int wheel)
{
    static int seen;
    (void)c;
    if (!seen && (dx || dy || b)) { seen = 1; kprintf("NTOS: usb mouse input seen\n"); }
    input_mouse_rel(dx, dy, b & 0x1F, p & 0x1F, wheel);
}

static void hs_abs(void *c, int px, int py, uint8_t b, uint8_t p, int wheel)
{
    static int seen;
    (void)c;
    if (!seen) { seen = 1; kprintf("NTOS: usb tablet input seen\n"); }
    input_mouse_abs(px, py, b & 0x1F, p & 0x1F, wheel);
}

/* ---- transfers ----------------------------------------------------------------------------------------------------- */
static void hid_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct hid_if *h = p->ctx;
    if (status == USB_OK) {
        h->errors = 0;
        if (h->use_desc) {
            struct hid_sink sink = { 0, hs_key, hs_rel, hs_abs };
            hid_report(&h->desc, &h->hs, h->buf, len, &sink);
        } else if (h->kind == HID_KBD) kbd_report(h, h->buf, len);
        else mouse_report_usb(h, h->buf, len);
    } else {
        if (++h->errors > 20) { kprintf("NTOS: usb: port %u: HID endpoint keeps failing (status %d), giving up\n", p->dev->port + 1, status); return; }
        if (status == USB_ESTALL) usb_pipe_reset(p);
    }
    usb_submit(p, h->buf_phys, p->ep.maxpkt);
}

/* ---- driver -------------------------------------------------------------------------------------------------------- */
static int hid_probe(struct usb_dev *d, const struct usb_iface *ifc, void **priv)
{
    struct usb_ep ep;
    if (usb_find_ep(ifc, 1, USB_EP_INTR, 0, &ep) < 0) return -1;
    struct hid_if *h = kzalloc(sizeof *h);
    if (!h) return -1;
    h->num = ifc->num;
    h->kind = (ifc->sub == 1 && ifc->proto == 1) ? HID_KBD : (ifc->sub == 1 && ifc->proto == 2) ? HID_MOUSE : HID_GEN;

    /* Report descriptor: a parsed one wins (tablets, media keys, any report layout); boot protocol is the fallback */
    const uint8_t *hd = usb_find_desc(ifc, 0x21);
    uint16_t rlen = (hd && hd[0] >= 9 && hd[6] == 0x22) ? (uint16_t)(hd[7] | hd[8] << 8) : 0;
    int ok = 0;
    if (rlen >= 4 && rlen <= 2040) {
        uint8_t *rd = kzalloc(rlen);
        if (rd && usb_control(d, 0x81, 6, 0x2200, ifc->num, rd, rlen) >= 0 && hid_parse(rd, rlen, &h->desc) == 0) ok = 1;
        if (rd) kfree(rd);
    }
    if (ok) {
        h->use_desc = 1;
        usb_control(d, 0x21, 0x0B, 1, ifc->num, 0, 0);    /* SET_PROTOCOL(report): firmware may have left the device in boot protocol */
    } else if (h->kind == HID_GEN) {
        kprintf("NTOS: usb: port %u: device %04x:%04x interface %u: HID report descriptor not usable (ignored)\n", d->port + 1, d->vid, d->pid, ifc->num);
        kfree(h);
        return -1;
    }
    if (ep.maxpkt > 64) ep.maxpkt = 64;
    h->buf = dma_alloc(64, 64, &h->buf_phys);
    h->pipe = h->buf ? usb_pipe_open(d, &ep, hid_done, h) : 0;
    if (!h->pipe) { if (h->buf) dma_free(h->buf, 64); kfree(h); return -1; }
    *priv = h;
    return 0;
}

static void hid_start(struct usb_dev *d, const struct usb_iface *ifc, void *priv)
{
    struct hid_if *h = priv;
    if (!h->use_desc) usb_control(d, 0x21, 0x0B, 0, ifc->num, 0, 0);    /* SET_PROTOCOL(boot); failures are tolerated */
    usb_control(d, 0x21, 0x0A, 0, ifc->num, 0, 0);                      /* SET_IDLE(0): report only on change */
    usb_submit(h->pipe, h->buf_phys, h->pipe->ep.maxpkt);
    const char *name = h->kind == HID_KBD ? "kbd" : "mouse";
    if (h->use_desc) name = h->desc.abs ? "tablet" : (h->desc.pointer && !h->desc.keys) ? "mouse" : (h->desc.keys && !h->desc.pointer) ? "kbd" : "hid";
    kprintf("NTOS: usb %s ok port=%u dev=%04x:%04x speed=%u%s%s\n",
            name, d->port + 1, d->vid, d->pid, d->speed, h->use_desc ? " (report descriptor)" : "", d->tier ? " (behind a hub)" : "");
}

static void hid_disconnect(struct usb_dev *d, void *priv)
{
    struct hid_if *h = priv;
    (void)d;
    rep_usage = 0;
    h->pipe->done = 0;
    dma_free(h->buf, 64);
    kfree(h);
}

static const struct usb_driver hid_driver = {
    .name = "hid", .match = USB_M_CLASS, .cls = 3,
    .probe = hid_probe, .start = hid_start, .disconnect = hid_disconnect,
};

void usb_hid_register(void) { usb_register(&hid_driver); }

void usb_hid_poll(void)
{
    if (!rep_usage) return;
    uint64_t now = time_ms(), next = __atomic_load_n(&rep_next, __ATOMIC_RELAXED);
    /* xHCI and EHCI threads both call this: only one of them sends each repeat */
    if (now >= next && __atomic_compare_exchange_n(&rep_next, &next, now + 33, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
        input_key(rep_usage, 1);
}
