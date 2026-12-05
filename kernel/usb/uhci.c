/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * UHCI (USB 1.1, Intel/VIA) host controller driver: the host-controller side of the USB core (usb.h), like ehci.c.
 * Intel and VIA chipsets up to about 2010 pair every EHCI with UHCI "companion" controllers: keyboards and mice plugged
 * straight into a root port run at full/low speed, so EHCI hands them to the companion, which this driver runs. Older
 * PCs (before ~2002) have only UHCI. AMD/SiS/NVIDIA/ALi used OHCI instead (ohci.c, not written yet).
 *
 * Model: like ehci.c, one kernel thread per controller polls every 2 ms (no interrupts) and scans ports every 250 ms.
 * Registers are 16-bit I/O ports (BAR 4). The 1024-entry frame list points every frame at one fixed chain:
 * interrupt skeleton QH -> interrupt endpoints' QHs -> async skeleton QH -> control and bulk QHs. So interrupt
 * endpoints are polled every frame, whatever their bInterval asks (fine for HID). A UHCI TD carries at most one packet
 * and the data toggle lives in the TD, so this driver keeps each pipe's toggle and builds transfers as chunks of up to
 * PIPE_TDS packets: a 64 KB storage transfer is a few chunks, queued one after another from the poll loop.
 * Every structure and buffer is below 4 GiB (dma_alloc): UHCI pointers are 32 bits.
 */
#include "../kernel.h"
#include "usb.h"

/* ---- registers (I/O ports) -------------------------------------------------------------------------------------- */
#define R_CMD       0x00
#define R_STS       0x02
#define R_INTR      0x04
#define R_FRNUM     0x06
#define R_FLBASE    0x08
#define R_SOF       0x0C
#define R_PORT(p)   (0x10 + 2 * (p))

#define CMD_RS      0x0001
#define CMD_HCRESET 0x0002
#define CMD_GRESET  0x0004
#define CMD_CF      0x0040
#define CMD_MAXP    0x0080                        /* 64-byte bandwidth reclamation packets */
#define STS_HALTED  0x0020

#define PORT_CCS    0x0001
#define PORT_CSC    0x0002
#define PORT_PE     0x0004
#define PORT_PEC    0x0008
#define PORT_RSVD1  0x0080                        /* always reads 1: tells real ports from the end of the register block */
#define PORT_LSDA   0x0100
#define PORT_PR     0x0200
#define PORT_W1C    (PORT_CSC | PORT_PEC)

#define LEGSUP      0xC0                          /* PCI config: legacy keyboard/mouse emulation (SMM) */

/* TD control/status */
#define CS_ACTLEN(c) (((c) + 1) & 0x7FF)          /* bytes moved (encoded n-1, 0x7FF = 0) */
#define CS_BITSTUFF (1u << 17)
#define CS_CRCTO    (1u << 18)                    /* CRC error or timeout */
#define CS_NAK      (1u << 19)
#define CS_BABBLE   (1u << 20)
#define CS_DBUF     (1u << 21)
#define CS_STALLED  (1u << 22)
#define CS_ACTIVE   (1u << 23)
#define CS_IOC      (1u << 24)
#define CS_LS       (1u << 26)
#define CS_CERR3    (3u << 27)
#define CS_SPD      (1u << 29)                    /* short packet stops the queue (IN only) */
#define CS_ERRMASK  (CS_BITSTUFF | CS_CRCTO | CS_BABBLE | CS_DBUF | CS_STALLED)
/* TD token */
#define PID_IN      0x69u
#define PID_OUT     0xE1u
#define PID_SETUP   0x2Du
#define TOK(pid, addr, ep, tog, len) ((pid) | ((uint32_t)(addr) << 8) | ((uint32_t)(ep) << 15) | ((uint32_t)(tog) << 19) | \
                                      ((((uint32_t)(len) - 1u) & 0x7FFu) << 21))
#define LINK_T      1u
#define LINK_Q      2u
#define LINK_VF     4u                            /* depth first: the next TD of this queue in the same frame */

#define MAX_DEVS        32
#define MAX_PORTS       8
#define MAX_HUB_PORTS   15
#define MAX_TIER        5
#define PIPE_PAGES      2
#define PIPE_TDS        ((PIPE_PAGES * 4096 - 32) / 32)   /* 255 packets a chunk (16 KB at 64-byte packets) */
#define DEV_PAGES       4                         /* EP0: QH, setup, up to 382 TDs, 2 KB data at 12288 */
#define CTL_SETUP       16
#define CTL_TD0         64
#define CTL_DATA        12288
#define CTL_MAXTD       ((CTL_DATA - CTL_TD0) / 32)

/* hardware structures (16-byte aligned) */
struct td { volatile uint32_t link, cs, token, buf; uint32_t want, pad[3]; };   /* 32 bytes: want = bytes asked for */
struct qh { volatile uint32_t link, elem; uint32_t pad[2]; };                   /* 16 bytes */
_Static_assert(sizeof(struct td) == 32, "td");
_Static_assert(sizeof(struct qh) == 16, "qh");

struct upipe {                                    /* one per usb_pipe: its QH and TDs share PIPE_PAGES pages */
    struct qh *qh; paddr_t qh_phys;
    struct td *td; paddr_t td_phys;
    int ntd, busy, periodic, linked, toggle;
    paddr_t phys; uint32_t len, off, got;         /* the transfer: off = bytes queued so far, got = bytes done */
};

struct uhci;
struct udev {
    struct usb_dev u;                             /* first: usb_dev * <-> udev * */
    struct uhci *c;
    int used, addr, is_hub, nports, port;          /* port: root port, 0-based */
    uint8_t speed, tier;
    uint16_t ep0_mps;
    uint8_t *page; paddr_t page_phys;             /* DEV_PAGES pages, see CTL_* */
    struct udev *parent, *child[MAX_HUB_PORTS + 1];
    uint8_t child_fail[MAX_HUB_PORTS + 1];
    struct upipe pipe[USB_MAX_PIPES];
};

struct uhci {
    struct usb_hc hc;
    struct ntos_pci_dev *pci;
    uint16_t io;
    uint32_t nports;
    struct mutex lock;                            /* schedule and TDs; completions are reported outside it */
    uint32_t *frames; paddr_t frames_phys;
    struct qh *iskel, *askel; paddr_t iskel_phys, askel_phys;
    struct udev dev[MAX_DEVS];
    struct udev *port_dev[MAX_PORTS];
    uint8_t port_fail[MAX_PORTS];
    uint8_t addr_used[128];
    int scans;
};

static inline uint16_t prd(struct uhci *c, uint32_t p) { return inw((uint16_t)(c->io + R_PORT(p))); }
static inline void pwr(struct uhci *c, uint32_t p, uint16_t v) { outw((uint16_t)(c->io + R_PORT(p)), v); }

/* ---- schedule --------------------------------------------------------------------------------------------------- */
static void qh_link(struct qh *skel, struct qh *q, paddr_t phys)
{
    q->link = skel->link;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    skel->link = (uint32_t)phys | LINK_Q;
}

/* take a QH out of the chain; one frame later the controller no longer looks at it */
static void qh_unlink(struct uhci *c, paddr_t phys)
{
    struct qh *prev = c->iskel;
    for (int guard = 0; guard < 512; guard++) {
        uint32_t l = prev->link;
        if (l & LINK_T) return;
        if ((l & ~0xFu) == (uint32_t)phys) { prev->link = ((struct qh *)P2V(phys))->link; break; }
        prev = (struct qh *)P2V(l & ~0xFu);
    }
    sleep_ms(2);
}

/* ---- control transfers ------------------------------------------------------------------------------------------ */
#define CTD(d, i)      ((struct td *)((d)->page + CTL_TD0 + 32 * (i)))
#define CTD_PHYS(d, i) ((uint32_t)((d)->page_phys + CTL_TD0 + 32u * (uint32_t)(i)))

/* the caller holds c->lock; data goes through the device's page. Returns bytes transferred or < 0. */
static int control_locked(struct uhci *c, struct udev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
    if (len > 2048) return USB_ENOTSUP;
    int in = (rtype & 0x80) != 0;
    uint32_t mps = d->ep0_mps ? d->ep0_mps : 8, ls = d->speed == 2 ? CS_LS : 0;
    uint32_t ndata = (len + mps - 1) / mps;
    if (ndata + 2 > CTL_MAXTD) return USB_ENOTSUP;
    struct qh *q = (struct qh *)d->page;
    uint8_t *s = d->page + CTL_SETUP;
    s[0] = rtype; s[1] = req; s[2] = (uint8_t)value; s[3] = (uint8_t)(value >> 8);
    s[4] = (uint8_t)index; s[5] = (uint8_t)(index >> 8); s[6] = (uint8_t)len; s[7] = (uint8_t)(len >> 8);
    struct td *t = CTD(d, 0);
    t->cs = CS_ACTIVE | CS_CERR3 | ls;
    t->token = TOK(PID_SETUP, d->addr, 0, 0, 8);
    t->buf = (uint32_t)(d->page_phys + CTL_SETUP);
    t->want = 8;
    uint32_t off = 0;
    for (uint32_t i = 0; i < ndata; i++) {
        uint32_t n = len - off > mps ? mps : len - off;
        t = CTD(d, 1 + i);
        t->cs = CS_ACTIVE | CS_CERR3 | ls | (in ? CS_SPD : 0);
        t->token = TOK(in ? PID_IN : PID_OUT, d->addr, 0, (i + 1) & 1, n);
        t->buf = (uint32_t)(d->page_phys + CTL_DATA + off);
        t->want = n;
        off += n;
    }
    uint32_t last = ndata + 1;
    t = CTD(d, last);                                                      /* status stage: the other direction, DATA1 */
    t->cs = CS_ACTIVE | CS_CERR3 | ls | CS_IOC;
    t->token = TOK(in && len ? PID_OUT : PID_IN, d->addr, 0, 1, 0);
    t->buf = 0; t->want = 0;
    for (uint32_t i = 0; i <= last; i++) CTD(d, i)->link = i < last ? CTD_PHYS(d, i + 1) | LINK_VF : LINK_T;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    q->elem = CTD_PHYS(d, 0);
    int r = -1;
    uint32_t got = 0;
    for (int i = 0; i < 1000; i++) {                                       /* up to ~1 s */
        int fin = 0;
        got = 0;
        for (uint32_t k = 0; k <= last; k++) {
            uint32_t cs = CTD(d, k)->cs;
            if (cs & CS_ACTIVE) break;
            if (cs & CS_ERRMASK) { r = (cs & (CS_CRCTO | CS_BABBLE | CS_DBUF | CS_BITSTUFF)) ? USB_EIO : USB_ESTALL; fin = 1; break; }
            if (k == last) { r = (int)got; fin = 1; break; }
            if (k >= 1) {
                uint32_t a = CS_ACTLEN(cs);
                got += a;
                if (a < CTD(d, k)->want) {                                 /* short IN: on to the status stage */
                    if ((q->elem & ~0xFu) != CTD_PHYS(d, last)) q->elem = CTD_PHYS(d, last);
                    k = last - 1;
                }
            }
        }
        if (fin) break;
        if (d->u.gone) { r = USB_EIO; break; }
        if (i < 20) udelay(50); else { mutex_unlock(&c->lock); sleep_ms(1); mutex_lock(&c->lock); }
    }
    q->elem = LINK_T;
    return r;
}

static int control(struct uhci *c, struct udev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
    mutex_lock(&c->lock);
    int r = control_locked(c, d, rtype, req, value, index, len);
    mutex_unlock(&c->lock);
    return r;
}

/* ---- USB core ops ----------------------------------------------------------------------------------------------- */
static int uhci_control(struct usb_dev *u, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    struct udev *d = (struct udev *)u;
    if (len > 2040) return USB_ENOTSUP;
    mutex_lock(&d->c->lock);
    if (!(rtype & 0x80) && len) memcpy(d->page + CTL_DATA, data, len);
    int r = control_locked(d->c, d, rtype, req, value, index, len);
    if (r > 0 && (rtype & 0x80)) memcpy(data, d->page + CTL_DATA, (size_t)r);
    mutex_unlock(&d->c->lock);
    return r;
}

static struct usb_pipe *uhci_pipe_open(struct usb_dev *u, const struct usb_ep *ep)
{
    struct udev *d = (struct udev *)u;
    if (ep->type != USB_EP_BULK && ep->type != USB_EP_INTR) return 0;
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct usb_pipe *p = &u->pipe[i];
        if (p->open) continue;
        struct upipe *x = &d->pipe[i];
        paddr_t ph;
        uint8_t *pg = dma_alloc(PIPE_PAGES * 4096, 4096, &ph);
        if (!pg) return 0;
        memset(x, 0, sizeof *x);
        x->qh = (struct qh *)pg; x->qh_phys = ph;
        x->td = (struct td *)(pg + 32); x->td_phys = ph + 32;
        x->qh->link = LINK_T; x->qh->elem = LINK_T;
        x->periodic = ep->type == USB_EP_INTR;
        memset(p, 0, sizeof *p);
        p->dev = u; p->ep = *ep; p->open = 1;
        return p;
    }
    return 0;
}

static int uhci_commit(struct usb_dev *u)
{
    struct udev *d = (struct udev *)u;
    mutex_lock(&d->c->lock);
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct upipe *x = &d->pipe[i];
        if (!u->pipe[i].open || x->linked) continue;
        qh_link(x->periodic ? d->c->iskel : d->c->askel, x->qh, x->qh_phys);
        x->linked = 1;
        u->pipe[i].configured = 1;
    }
    mutex_unlock(&d->c->lock);
    return 0;
}

/* queue the next chunk of the pipe's transfer (lock held) */
static void queue_chunk(struct udev *d, struct usb_pipe *p, struct upipe *x)
{
    int in = (p->ep.addr & 0x80) != 0;
    uint32_t mps = p->ep.maxpkt ? p->ep.maxpkt : 8, ls = d->speed == 2 ? CS_LS : 0;
    int n = 0, tog = x->toggle;
    do {
        uint32_t want = x->len - x->off > mps ? mps : x->len - x->off;
        struct td *t = &x->td[n];
        t->cs = CS_ACTIVE | CS_CERR3 | ls | (in ? CS_SPD : 0);
        t->token = TOK(in ? PID_IN : PID_OUT, d->addr, p->ep.addr & 0xF, tog, want);
        t->buf = (uint32_t)(x->phys + x->off);
        t->want = want;
        tog ^= 1;
        x->off += want; n++;
    } while (x->off < x->len && n < PIPE_TDS);
    for (int i = 0; i < n; i++) x->td[i].link = i + 1 < n ? (uint32_t)(x->td_phys + 32u * (uint32_t)(i + 1)) | LINK_VF : LINK_T;
    x->ntd = n;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    x->qh->elem = (uint32_t)x->td_phys;
}

static int uhci_submit(struct usb_pipe *p, paddr_t phys, uint32_t len)
{
    struct udev *d = (struct udev *)p->dev;
    struct upipe *x = &d->pipe[p - p->dev->pipe];
    if (phys + len > 4 * GIB || d->u.gone) return USB_EIO;
    mutex_lock(&d->c->lock);
    if (x->busy) { mutex_unlock(&d->c->lock); return USB_EIO; }
    x->phys = phys; x->len = len; x->off = 0; x->got = 0;
    x->busy = 1;
    queue_chunk(d, p, x);
    mutex_unlock(&d->c->lock);
    return 0;
}

static void uhci_reset_pipe(struct usb_pipe *p)
{
    struct udev *d = (struct udev *)p->dev;
    struct upipe *x = &d->pipe[p - p->dev->pipe];
    mutex_lock(&d->c->lock);
    x->busy = 0;
    x->qh->elem = LINK_T;
    x->toggle = 0;                                                         /* after CLEAR_FEATURE(HALT) the device is at DATA0 */
    mutex_unlock(&d->c->lock);
}

static void pipe_free(struct uhci *c, struct udev *d, int i)
{
    struct upipe *x = &d->pipe[i];
    if (!x->qh) return;
    x->qh->elem = LINK_T;
    if (x->linked) qh_unlink(c, x->qh_phys);
    dma_free(x->qh, PIPE_PAGES * 4096);
    memset(x, 0, sizeof *x);
}

static void uhci_pipe_close(struct usb_pipe *p)
{
    struct udev *d = (struct udev *)p->dev;
    mutex_lock(&d->c->lock);
    pipe_free(d->c, d, (int)(p - p->dev->pipe));
    p->open = 0; p->configured = 0;
    mutex_unlock(&d->c->lock);
}

/* completions: found under the lock, reported after it (a completion may submit the next transfer) */
static void uhci_poll(struct usb_hc *hc)
{
    struct uhci *c = hc->priv;
    struct { struct usb_pipe *p; int st; uint32_t len; } done[16];
    int nd = 0;
    mutex_lock(&c->lock);
    for (int k = 0; k < MAX_DEVS && nd < 16; k++) {
        struct udev *d = &c->dev[k];
        if (!d->used) continue;
        for (int i = 0; i < USB_MAX_PIPES && nd < 16; i++) {
            struct upipe *x = &d->pipe[i];
            if (!x->busy) continue;
            uint32_t got = 0; int st = 1, ndone = 0, shrt = 0;              /* st 1 = still running */
            for (int t = 0; t < x->ntd; t++) {
                uint32_t cs = x->td[t].cs;
                if (cs & CS_ACTIVE) break;
                if (cs & CS_ERRMASK) { st = (cs & (CS_CRCTO | CS_BABBLE | CS_DBUF | CS_BITSTUFF)) ? USB_EIO : USB_ESTALL; break; }
                uint32_t a = CS_ACTLEN(cs);
                got += a; ndone++;
                if (a < x->td[t].want) { shrt = 1; st = USB_OK; break; }    /* short packet: the transfer ends here */
                if (t == x->ntd - 1) st = USB_OK;
            }
            if (st == 1) continue;
            if (st != USB_OK) {
                x->qh->elem = LINK_T;
                x->busy = 0;
                done[nd].p = &d->u.pipe[i]; done[nd].st = st; done[nd].len = x->got + got; nd++;
                continue;
            }
            x->toggle ^= ndone & 1;
            x->got += got;
            if (!shrt && x->off < x->len) { queue_chunk(d, &d->u.pipe[i], x); continue; }
            x->qh->elem = LINK_T;
            x->busy = 0;
            done[nd].p = &d->u.pipe[i]; done[nd].st = USB_OK; done[nd].len = x->got; nd++;
        }
    }
    mutex_unlock(&c->lock);
    for (int i = 0; i < nd; i++) if (done[i].p->done) done[i].p->done(done[i].p, done[i].st, done[i].len);
}

static const struct usb_hc_ops uhci_ops = {
    .control = uhci_control, .pipe_open = uhci_pipe_open, .commit = uhci_commit, .submit = uhci_submit,
    .reset_pipe = uhci_reset_pipe, .poll = uhci_poll, .isoch = 0, .pipe_close = uhci_pipe_close,
};

/* ---- devices ---------------------------------------------------------------------------------------------------- */
static void dev_free(struct uhci *c, struct udev *d)
{
    d->u.gone = 1;
    while (__atomic_load_n(&d->u.busy, __ATOMIC_SEQ_CST)) sleep_ms(1);
    for (int p = 1; p <= MAX_HUB_PORTS; p++) if (d->child[p]) { dev_free(c, d->child[p]); d->child[p] = 0; }
    usb_unbind(&d->u);
    mutex_lock(&c->lock);
    for (int i = 0; i < USB_MAX_PIPES; i++) pipe_free(c, d, i);
    if (d->page) { ((struct qh *)d->page)->elem = LINK_T; qh_unlink(c, d->page_phys); dma_free(d->page, DEV_PAGES * 4096); }
    if (d->addr) c->addr_used[d->addr] = 0;
    mutex_unlock(&c->lock);
    if (d->u.cfg) kfree(d->u.cfg);
    memset(d, 0, sizeof *d);
}

static int hub_setup(struct uhci *c, struct udev *d, uint8_t config_value);

/* speed: xHCI ids as the core uses them (1 full, 2 low) */
static struct udev *enumerate(struct uhci *c, struct udev *parent, uint32_t port, uint8_t speed)
{
    struct udev *d = 0;
    mutex_lock(&c->lock);
    for (int i = 0; i < MAX_DEVS; i++) if (!c->dev[i].used) { d = &c->dev[i]; break; }
    if (d) { memset(d, 0, sizeof *d); d->used = 1; }
    mutex_unlock(&c->lock);
    if (!d) { kprintf("NTOS: uhci: too many devices\n"); return 0; }
    d->c = c; d->port = (int)port; d->speed = speed;
    d->u.hc = &c->hc; d->u.port = (uint8_t)port; d->u.speed = speed;
    if (parent) { d->parent = parent; d->tier = (uint8_t)(parent->tier + 1); d->u.tier = d->tier; }
    d->ep0_mps = 8;
    d->page = dma_alloc(DEV_PAGES * 4096, 4096, &d->page_phys);
    if (!d->page) goto fail;
    mutex_lock(&c->lock);
    ((struct qh *)d->page)->elem = LINK_T;
    qh_link(c->askel, (struct qh *)d->page, d->page_phys);
    mutex_unlock(&c->lock);

    if (control(c, d, 0x80, 6, 0x0100, 0, 8) < 8) { kprintf("NTOS: uhci: port %u: no device descriptor\n", port + 1); goto fail; }
    if (d->page[CTL_DATA + 7]) d->ep0_mps = d->page[CTL_DATA + 7];
    int addr = 0;
    mutex_lock(&c->lock);
    for (int a = 1; a < 128; a++) if (!c->addr_used[a]) { c->addr_used[a] = 1; addr = a; break; }
    mutex_unlock(&c->lock);
    if (!addr) goto fail;
    if (control(c, d, 0x00, 5, (uint16_t)addr, 0, 0) < 0) { c->addr_used[addr] = 0; kprintf("NTOS: uhci: port %u: set address failed\n", port + 1); goto fail; }
    d->addr = addr;
    sleep_ms(2);                                                           /* SET_ADDRESS recovery */
    if (control(c, d, 0x80, 6, 0x0100, 0, 18) < 18) goto fail;
    const uint8_t *b = d->page + CTL_DATA;
    uint8_t cls = b[4];
    d->u.vid = (uint16_t)(b[8] | b[9] << 8); d->u.pid = (uint16_t)(b[10] | b[11] << 8);
    if (control(c, d, 0x80, 6, 0x0200, 0, 9) < 9) goto fail;
    uint16_t total = (uint16_t)(b[2] | b[3] << 8);
    if (total > 2040) total = 2040;
    uint8_t cfgv = b[5];
    int got = control(c, d, 0x80, 6, 0x0200, 0, total);
    if (got < 9) goto fail;
    total = (uint16_t)got;
    if (cls == 9) {
        if (d->tier >= MAX_TIER) { kprintf("NTOS: uhci: port %u: hub too deep\n", port + 1); return d; }
        if (hub_setup(c, d, cfgv) < 0) goto fail;
        kprintf("NTOS: uhci hub ok port=%u tier=%u dev=%04x:%04x ports=%u\n", port + 1, d->tier, d->u.vid, d->u.pid, d->nports);
        return d;
    }
    d->u.cfg = kzalloc(total);
    if (!d->u.cfg) goto fail;
    memcpy(d->u.cfg, d->page + CTL_DATA, total);
    d->u.cfg_len = total; d->u.cfg_value = cfgv;
    if (control(c, d, 0x00, 9, cfgv, 0, 0) < 0) { kprintf("NTOS: uhci: port %u: set configuration failed\n", port + 1); goto fail; }
    kprintf("NTOS: uhci: port %u: device %04x:%04x %s speed\n", port + 1, d->u.vid, d->u.pid, speed == 2 ? "low" : "full");
    int nb = usb_bind(&d->u);
    if (nb < 0) goto fail;
    if (!nb) kprintf("NTOS: uhci: port %u: device %04x:%04x class %02x, no driver for it (ignored)\n", port + 1, d->u.vid, d->u.pid, cls);
    return d;
fail:
    dev_free(c, d);
    return 0;
}

/* ---- hubs (full speed; low-speed devices behind them are reached with PRE packets, which UHCI sends by itself) --- */
enum { HUB_PORT_RESET = 4, HUB_PORT_POWER = 8, HUB_C_PORT_CONNECTION = 16, HUB_C_PORT_RESET = 20 };

static int hub_feature(struct uhci *c, struct udev *h, uint8_t req, uint16_t feature, uint32_t port)
{
    return control(c, h, 0x23, req, feature, (uint16_t)port, 0);
}

static int hub_port_status(struct uhci *c, struct udev *h, uint32_t port, uint16_t *st, uint16_t *chg)
{
    if (control(c, h, 0xA3, 0, 0, (uint16_t)port, 4) < 4) return -1;
    const uint8_t *b = h->page + CTL_DATA;
    *st = (uint16_t)(b[0] | b[1] << 8); *chg = (uint16_t)(b[2] | b[3] << 8);
    return 0;
}

static int hub_setup(struct uhci *c, struct udev *d, uint8_t config_value)
{
    if (control(c, d, 0x00, 9, config_value, 0, 0) < 0) return -1;
    if (control(c, d, 0xA0, 6, 0x2900, 0, 9) < 7) { kprintf("NTOS: uhci: port %u: no hub descriptor\n", d->port + 1); return -1; }
    const uint8_t *b = d->page + CTL_DATA;
    uint8_t n = b[2], pwr = b[5];
    d->is_hub = 1;
    d->nports = n > MAX_HUB_PORTS ? MAX_HUB_PORTS : n;
    for (int p = 1; p <= d->nports; p++) hub_feature(c, d, 3, HUB_PORT_POWER, (uint32_t)p);
    sleep_ms(pwr * 2u > 100 ? pwr * 2u : 100);
    return 0;
}

static void hub_scan(struct uhci *c, struct udev *h)
{
    for (uint32_t p = 1; p <= (uint32_t)h->nports; p++) {
        uint16_t st, chg;
        if (hub_port_status(c, h, p, &st, &chg) < 0) return;
        if (chg & 1) hub_feature(c, h, 1, HUB_C_PORT_CONNECTION, p);
        struct udev *ch = h->child[p];
        if (!(st & 1)) {
            if (ch) { kprintf("NTOS: uhci: device removed from hub port %u\n", p); dev_free(c, ch); h->child[p] = 0; }
            h->child_fail[p] = 0;
            continue;
        }
        if (ch && !(chg & 1)) { if (ch->is_hub) hub_scan(c, ch); continue; }
        if (ch) { dev_free(c, ch); h->child[p] = 0; }
        if (h->child_fail[p] >= 3) continue;
        sleep_ms(100);
        hub_feature(c, h, 3, HUB_PORT_RESET, p);
        int ok = 0;
        for (int i = 0; i < 50 && !ok; i++) { sleep_ms(10); if (hub_port_status(c, h, p, &st, &chg) == 0 && (chg & (1u << 4))) ok = 1; }
        hub_feature(c, h, 1, HUB_C_PORT_RESET, p);
        sleep_ms(10);
        if (!ok || hub_port_status(c, h, p, &st, &chg) < 0 || !(st & 2)) {
            if (++h->child_fail[p] == 3) kprintf("NTOS: uhci: hub port %u: reset failed, giving up until re-plugged\n", p);
            continue;
        }
        ch = enumerate(c, h, (uint32_t)h->port, (st & (1u << 9)) ? 2 : 1);
        if (ch) h->child[p] = ch;
        else if (++h->child_fail[p] == 3) kprintf("NTOS: uhci: hub port %u: giving up on this device until it is re-plugged\n", p);
    }
}

/* ---- root ports ------------------------------------------------------------------------------------------------- */
static int port_reset(struct uhci *c, uint32_t p)
{
    pwr(c, p, PORT_PR);
    sleep_ms(50);
    pwr(c, p, 0);
    udelay(50);
    for (int i = 0; i < 10; i++) {                                        /* enable; some controllers need a few tries */
        uint16_t v = prd(c, p);
        if (!(v & PORT_CCS)) return -1;
        if (v & PORT_W1C) { pwr(c, p, (uint16_t)((v & PORT_PE) | (v & PORT_W1C))); continue; }
        if (v & PORT_PE) return 0;
        pwr(c, p, PORT_PE);
        sleep_ms(10);
    }
    return -1;
}

static void scan_ports(struct uhci *c)
{
    for (uint32_t p = 0; p < c->nports; p++) {
        uint16_t v = prd(c, p);
        if (v & PORT_W1C) pwr(c, p, (uint16_t)((v & PORT_PE) | (v & PORT_W1C)));
        struct udev *d = c->port_dev[p];
        if (d && (!(v & PORT_CCS) || (v & PORT_CSC))) {                    /* gone, or unplugged and plugged again */
            kprintf("NTOS: uhci: port %u: device removed\n", p + 1);
            dev_free(c, d); c->port_dev[p] = d = 0;
        }
        if (!(v & PORT_CCS)) { c->port_fail[p] = 0; continue; }
        if (d || c->port_fail[p] >= 3) continue;
        sleep_ms(100);                                                     /* connect debounce */
        if (port_reset(c, p) < 0) {
            if (++c->port_fail[p] == 3) kprintf("NTOS: uhci: port %u: reset failed, giving up until re-plugged\n", p + 1);
            continue;
        }
        sleep_ms(10);
        c->port_dev[p] = enumerate(c, 0, p, (prd(c, p) & PORT_LSDA) ? 2 : 1);
        if (!c->port_dev[p] && ++c->port_fail[p] == 3) kprintf("NTOS: uhci: port %u: giving up on this device until it is re-plugged\n", p + 1);
    }
    for (uint32_t p = 0; p < c->nports; p++)
        if (c->port_dev[p] && c->port_dev[p]->is_hub) hub_scan(c, c->port_dev[p]);
}

static struct uhci *uhci_list[8];
static int nuhci;

int uhci_probing(void)
{
    for (int i = 0; i < nuhci; i++) if (uhci_list[i]->scans < 4) return 1;
    return 0;
}

static void uhci_thread(void *arg)
{
    struct uhci *c = arg;
    sleep_ms(500);                                                         /* EHCI first: it hands full/low-speed devices over */
    uint64_t next_scan = 0;
    for (;;) {
        uhci_poll(&c->hc);
        uint64_t now = time_ms();
        if (now >= next_scan) { scan_ports(c); next_scan = now + 250; if (c->scans < 4) c->scans++; }
        usb_hid_poll();
        sleep_ms(2);
    }
}

/* ---- bring-up --------------------------------------------------------------------------------------------------- */
static int uhci_start(struct uhci *c)
{
    uint32_t leg = pci_read32(c->pci, LEGSUP);                             /* firmware keyboard emulation off, its status cleared */
    pci_write32(c->pci, LEGSUP, (leg & 0xFFFF0000u) | 0x8F00u);
    outw((uint16_t)(c->io + R_INTR), 0);
    outw((uint16_t)(c->io + R_CMD), 0);
    for (int i = 0; i < 20 && !(inw((uint16_t)(c->io + R_STS)) & STS_HALTED); i++) sleep_ms(1);
    outw((uint16_t)(c->io + R_CMD), CMD_GRESET);
    sleep_ms(50);
    outw((uint16_t)(c->io + R_CMD), 0);
    sleep_ms(10);
    outw((uint16_t)(c->io + R_CMD), CMD_HCRESET);
    int ok = 0;
    for (int i = 0; i < 100 && !ok; i++) { if (!(inw((uint16_t)(c->io + R_CMD)) & CMD_HCRESET)) ok = 1; else sleep_ms(1); }
    if (!ok) return -1;
    c->nports = 0;
    for (uint32_t p = 0; p < MAX_PORTS; p++) {                            /* 2 on every chipset; probe in case of more */
        uint16_t v = prd(c, p);
        if (v == 0xFFFF || !(v & PORT_RSVD1)) break;
        c->nports++;
    }
    if (!c->nports) return -2;

    paddr_t hp;
    uint8_t *pg = dma_alloc(4096, 4096, &c->frames_phys);
    uint8_t *sk = dma_alloc(4096, 4096, &hp);
    if (!pg || !sk) return -3;
    c->frames = (uint32_t *)pg;
    c->iskel = (struct qh *)sk; c->iskel_phys = hp;
    c->askel = (struct qh *)(sk + 16); c->askel_phys = hp + 16;
    c->askel->link = LINK_T; c->askel->elem = LINK_T;
    c->iskel->link = (uint32_t)c->askel_phys | LINK_Q; c->iskel->elem = LINK_T;
    for (int i = 0; i < 1024; i++) c->frames[i] = (uint32_t)c->iskel_phys | LINK_Q;
    outw((uint16_t)(c->io + R_STS), 0x3F);                                 /* clear stale status */
    outw((uint16_t)(c->io + R_FRNUM), 0);
    outl((uint16_t)(c->io + R_FLBASE), (uint32_t)c->frames_phys);
    outb((uint16_t)(c->io + R_SOF), 0x40);                                 /* 1 ms frames */
    outw((uint16_t)(c->io + R_CMD), CMD_RS | CMD_CF | CMD_MAXP);
    sleep_ms(2);
    if (inw((uint16_t)(c->io + R_STS)) & STS_HALTED) return -4;
    return 0;
}

static int uhci_probe(struct ntos_pci_dev *pd)
{
    if (!pd->bar_is_io[4] || !pd->bar[4]) return -NTOS_EINVAL;
    struct uhci *c = kzalloc(sizeof *c);
    if (!c) return -NTOS_ENOMEM;
    c->pci = pd;
    c->io = (uint16_t)pd->bar[4];
    c->hc.ops = &uhci_ops; c->hc.priv = c;
    struct mutex m0 = MUTEX_INIT;
    c->lock = m0;
    usb_core_init();
    pci_write32(pd, 0x04, pci_read32(pd, 0x04) | 0x5);                    /* I/O space + bus master */
    pci_enable_bus_master(pd);
    int r = uhci_start(c);
    if (r) { kprintf("NTOS: uhci %02x:%02x.%u start failed (%d)\n", pd->bus, pd->slot, pd->func, r); kfree(c); return -NTOS_EIO; }
    pd->driver_data = c;
    kprintf("NTOS: usb uhci ok %02x:%02x.%u ports=%u\n", pd->bus, pd->slot, pd->func, c->nports);
    if (nuhci < 8) uhci_list[nuhci++] = c;
    thread_create("uhci", uhci_thread, c);
    return 0;
}

static const struct ntos_pci_id uhci_ids[] = {
    { 0, 0, 0x0C, 0x03, 0x00, 1 },                                        /* serial bus / USB / UHCI */
    { 0, 0, 0, 0, 0, 0 },
};

static const struct ntos_driver uhci_driver = { "uhci", uhci_ids, uhci_probe, 0 };
NTOS_DRIVER(uhci_driver);
