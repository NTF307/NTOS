/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * EHCI (USB 2.0 host controller) driver: the host-controller side of the USB core (usb.h), like xhci.c.
 * PCs from about 2002 to 2013 have one or two EHCI controllers; from 2009 Intel chipsets put a "rate matching hub"
 * behind each EHCI port, so keyboards and mice (full/low speed) sit behind a high-speed hub and are reached with split
 * transactions through the hub's transaction translator. Full/low-speed devices plugged straight into an EHCI root port
 * belong to a companion controller: they are handed over (PORT_OWNER) to uhci.c or ohci.c.
 *
 * Model: like xhci.c, one kernel thread per controller polls every 2 ms (no interrupts) and scans ports every 250 ms.
 * Each endpoint is one queue head (QH): control and bulk in the asynchronous ring, interrupt in a single periodic
 * chain polled every frame (1 ms). A transfer is a chain of qTDs hung on the QH; one transfer per pipe at a time,
 * which is all the class drivers use (HID resubmits from its completion, storage waits for each transfer).
 * Every structure and buffer is below 4 GiB (dma_alloc), so CTRLDSSEGMENT stays 0 and 32-bit pointers suffice
 * (64-bit capable controllers only read the extra pointer words, which stay zero).
 */
#include "../kernel.h"
#include "usb.h"

/* ---- registers ----------------------------------------------------------------------------- */
#define CAP_CAPLENGTH   0x00
#define CAP_HCSPARAMS   0x04
#define CAP_HCCPARAMS   0x08
#define OP_USBCMD       0x00
#define OP_USBSTS       0x04
#define OP_USBINTR      0x08
#define OP_CTRLDSSEG    0x10
#define OP_PERIODIC     0x14
#define OP_ASYNC        0x18
#define OP_CONFIGFLAG   0x40
#define OP_PORTSC(p)    (0x44 + 4 * (p))

#define CMD_RS          (1u << 0)
#define CMD_HCRESET     (1u << 1)
#define CMD_PSE         (1u << 4)
#define CMD_ASE         (1u << 5)
#define CMD_IAAD        (1u << 6)
#define STS_IAA         (1u << 5)
#define STS_HCH         (1u << 12)
#define STS_PSS         (1u << 14)
#define STS_ASS         (1u << 15)

#define PORT_CCS        (1u << 0)
#define PORT_CSC        (1u << 1)
#define PORT_PE         (1u << 2)
#define PORT_PEC        (1u << 3)
#define PORT_OCC        (1u << 5)
#define PORT_PR         (1u << 8)
#define PORT_LS(v)      (((v) >> 10) & 3)
#define PORT_PP         (1u << 12)
#define PORT_OWNER      (1u << 13)
#define PORT_W1C        (PORT_CSC | PORT_PEC | PORT_OCC)

/* qTD token */
#define TD_ACTIVE       (1u << 7)
#define TD_HALTED       (1u << 6)
#define TD_ERRMASK      0x7Cu                     /* halted, buffer error, babble, transaction error, missed uframe */
#define TD_PID_OUT      (0u << 8)
#define TD_PID_IN       (1u << 8)
#define TD_PID_SETUP    (2u << 8)
#define TD_CERR3        (3u << 10)
#define TD_IOC          (1u << 15)
#define TD_LEN(n)       ((uint32_t)(n) << 16)
#define TD_REMAIN(t)    (((t) >> 16) & 0x7FFF)
#define TD_DT           (1u << 31)
#define LINK_T          1u
#define LINK_QH         2u                        /* Typ = QH */

#define MAX_DEVS        32
#define MAX_PORTS       16
#define MAX_HUB_PORTS   15
#define MAX_TIER        5
#define PIPE_TDS        24                        /* 24 x 16 KB: a 64 KB storage transfer fits with room to spare */

/* hardware structures (32-byte aligned; laid out by hand in DMA pages) */
struct qtd { volatile uint32_t next, alt, token, buf[5], ext[5]; uint32_t pad[3]; };          /* 64 bytes */
struct qh {
    volatile uint32_t link, ch, cap, cur;
    volatile uint32_t next, alt, token, buf[5], ext[5];                                       /* overlay */
    uint32_t pad[15];                                                                         /* 128 bytes */
};
_Static_assert(sizeof(struct qtd) == 64, "qtd");
_Static_assert(sizeof(struct qh) == 128, "qh");

struct epipe {                                    /* one per usb_pipe: its QH and qTD pool share one page */
    struct qh *qh; paddr_t qh_phys;
    struct qtd *td; paddr_t td_phys;              /* PIPE_TDS + 1 (the last one is the "stop" qTD) */
    int ntd, busy, periodic, linked;
};

struct ehci;
struct edev {
    struct usb_dev u;                             /* first: usb_dev * <-> edev * */
    struct ehci *e;
    int used, addr, is_hub, nports, port;          /* port: root port, 0-based */
    uint8_t speed, tier, hub_addr, hub_port;       /* hub_addr/port: the transaction translator (full/low speed only) */
    uint16_t ep0_mps;
    uint8_t *page; paddr_t page_phys;             /* EP0 QH (0), 3 qTDs (128..), setup (384), data buffer (2048..4095) */
    struct edev *parent, *child[MAX_HUB_PORTS + 1];
    uint8_t child_fail[MAX_HUB_PORTS + 1];
    struct epipe pipe[USB_MAX_PIPES];
};

struct ehci {
    struct usb_hc hc;
    struct ntos_pci_dev *pci;
    volatile uint8_t *cap, *op;
    uint32_t nports;
    struct mutex lock;                            /* schedules, qTDs; completions are reported outside it */
    uint32_t *frames; paddr_t frames_phys;        /* 1024-entry periodic frame list */
    struct qh *ahead, *phead; paddr_t ahead_phys, phead_phys;   /* async ring head (H bit) and periodic chain head */
    struct edev dev[MAX_DEVS];
    struct edev *port_dev[MAX_PORTS];
    uint8_t port_fail[MAX_PORTS], port_note[MAX_PORTS];
    uint8_t addr_used[128];
    int scans;
};

static inline uint32_t rd(volatile uint8_t *b, uint32_t o) { return *(volatile uint32_t *)(b + o); }
static inline void wr(volatile uint8_t *b, uint32_t o, uint32_t v) { *(volatile uint32_t *)(b + o) = v; }

static int wait_bits(volatile uint8_t *b, uint32_t o, uint32_t mask, uint32_t want, int ms)
{
    for (int i = 0; i < ms * 10; i++) { if ((rd(b, o) & mask) == want) return 0; udelay(100); }
    return -1;
}

/* ---- queue heads ------------------------------------------------------------------------------------------------ */
static uint32_t eps_of(uint8_t speed) { return speed == 3 ? 2u : speed == 2 ? 1u : 0u; }   /* EHCI: 0 full, 1 low, 2 high */

static void qh_init(struct edev *d, struct qh *q, uint8_t epnum, uint16_t mps, int control, int periodic)
{
    memset((void *)q, 0, sizeof *q);
    uint32_t ch = (uint32_t)d->addr | ((uint32_t)epnum << 8) | (eps_of(d->speed) << 12) | ((uint32_t)mps << 16);
    if (control) ch |= 1u << 14;                                          /* DTC: toggle from the qTDs */
    if (control && d->speed != 3) ch |= 1u << 27;                         /* full/low-speed control endpoint */
    if (!periodic) ch |= 4u << 28;                                        /* NAK reload */
    uint32_t cap = 1u << 30;                                              /* one transaction per microframe */
    if (d->speed != 3) cap |= ((uint32_t)d->hub_addr << 16) | ((uint32_t)d->hub_port << 23);
    if (periodic) cap |= d->speed == 3 ? 0x01u : (0x01u | (0x1Cu << 8));  /* start split in uframe 0, completes in 2-4 */
    q->ch = ch; q->cap = cap;
    q->next = LINK_T; q->alt = LINK_T; q->token = 0;
}

static void async_link(struct ehci *e, struct qh *q, paddr_t phys)
{
    q->link = e->ahead->link;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    e->ahead->link = (uint32_t)phys | LINK_QH;
}

/* unlink from the async ring and wait until the controller has let go of it (Interrupt on Async Advance) */
static void async_unlink(struct ehci *e, paddr_t phys)
{
    struct qh *prev = e->ahead;
    for (int guard = 0; guard < 256; guard++) {
        uint32_t l = prev->link & ~0x1Fu;
        if (l == (uint32_t)phys) { prev->link = ((struct qh *)P2V(phys))->link; break; }
        if (l == (uint32_t)e->ahead_phys) return;                         /* not in the ring */
        prev = (struct qh *)P2V(l);
    }
    wr(e->op, OP_USBSTS, STS_IAA);
    wr(e->op, OP_USBCMD, rd(e->op, OP_USBCMD) | CMD_IAAD);
    if (wait_bits(e->op, OP_USBSTS, STS_IAA, STS_IAA, 20)) sleep_ms(2);
    wr(e->op, OP_USBSTS, STS_IAA);
}

static void periodic_link(struct ehci *e, struct qh *q, paddr_t phys)
{
    q->link = e->phead->link;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    e->phead->link = (uint32_t)phys | LINK_QH;
}

static void periodic_unlink(struct ehci *e, paddr_t phys)
{
    struct qh *prev = e->phead;
    for (int guard = 0; guard < 256; guard++) {
        uint32_t l = prev->link;
        if (l & LINK_T) return;
        if ((l & ~0x1Fu) == (uint32_t)phys) { prev->link = ((struct qh *)P2V(phys))->link; break; }
        prev = (struct qh *)P2V(l & ~0x1Fu);
    }
    sleep_ms(2);                                                          /* one frame later nobody reads it any more */
}

/* fill a qTD for len bytes at phys (len <= 16 KB from any offset); returns the bytes it covers */
static uint32_t td_fill(struct qtd *t, paddr_t phys, uint32_t len, uint32_t token)
{
    uint32_t room = 5 * 4096 - (uint32_t)(phys & 0xFFF);
    if (len > room) len = room;
    t->token = token | TD_LEN(len);
    for (int i = 0; i < 5; i++) { t->buf[i] = (uint32_t)((phys & ~0xFFFull) + (uint64_t)i * 4096); t->ext[i] = 0; }
    t->buf[0] = (uint32_t)phys;
    return len;
}

/* ---- control transfers ------------------------------------------------------------------------------------------ */
#define CTL_TD(d, i)     ((struct qtd *)((d)->page + 128 + 64 * (i)))
#define CTL_TD_PHYS(d, i) ((d)->page_phys + 128 + 64 * (i))
#define CTL_SETUP 384
#define CTL_DATA  2048

/* the caller holds e->lock; data goes through the device's page. Returns bytes transferred or < 0. */
static int control_locked(struct ehci *e, struct edev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
    if (len > 2048) return USB_ENOTSUP;
    int in = (rtype & 0x80) != 0;
    struct qh *q = (struct qh *)d->page;
    uint8_t *s = d->page + CTL_SETUP;
    s[0] = rtype; s[1] = req; s[2] = (uint8_t)value; s[3] = (uint8_t)(value >> 8);
    s[4] = (uint8_t)index; s[5] = (uint8_t)(index >> 8); s[6] = (uint8_t)len; s[7] = (uint8_t)(len >> 8);
    struct qtd *t0 = CTL_TD(d, 0), *t1 = CTL_TD(d, 1), *t2 = CTL_TD(d, 2);
    memset(t0, 0, 3 * 64);
    td_fill(t0, d->page_phys + CTL_SETUP, 8, TD_ACTIVE | TD_PID_SETUP | TD_CERR3);
    t2->token = TD_ACTIVE | (in && len ? TD_PID_OUT : TD_PID_IN) | TD_CERR3 | TD_IOC | TD_DT;   /* status stage */
    t2->next = LINK_T; t2->alt = LINK_T;
    if (len) {
        td_fill(t1, d->page_phys + CTL_DATA, len, TD_ACTIVE | (in ? TD_PID_IN : TD_PID_OUT) | TD_CERR3 | TD_DT);
        t1->next = (uint32_t)CTL_TD_PHYS(d, 2);
        t1->alt = (uint32_t)CTL_TD_PHYS(d, 2);                          /* a short IN goes on to the status stage */
        t0->next = (uint32_t)CTL_TD_PHYS(d, 1);
    } else t0->next = (uint32_t)CTL_TD_PHYS(d, 2);
    t0->alt = LINK_T;
    q->ch = (q->ch & ~((0x7FFu << 16) | 0x7Fu)) | ((uint32_t)d->ep0_mps << 16) | (uint32_t)d->addr;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    q->token = 0;
    q->next = (uint32_t)CTL_TD_PHYS(d, 0);                                /* the controller picks it up at its next visit */
    int r = -1;
    for (int i = 0; i < 1000; i++) {                                       /* up to ~1 s */
        uint32_t a = t0->token, b = len ? t1->token : 0, c = t2->token;
        if ((a | b | c) & TD_HALTED) { r = ((a | b | c) & (1u << 3) || (a | b | c) & (1u << 4)) ? USB_EIO : USB_ESTALL; break; }
        if (!(c & TD_ACTIVE)) { r = len ? (int)(len - TD_REMAIN(b)) : 0; break; }
        if (d->u.gone) { r = USB_EIO; break; }
        if (i < 20) udelay(50); else { mutex_unlock(&e->lock); sleep_ms(1); mutex_lock(&e->lock); }
    }
    q->next = LINK_T; q->token = 0;                                       /* idle, toggles and halts cleared */
    return r;
}

static int control(struct ehci *e, struct edev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
    mutex_lock(&e->lock);
    int r = control_locked(e, d, rtype, req, value, index, len);
    mutex_unlock(&e->lock);
    return r;
}

/* ---- USB core ops ----------------------------------------------------------------------------------------------- */
static int ehci_control(struct usb_dev *u, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    struct edev *d = (struct edev *)u;
    if (len > 2040) return USB_ENOTSUP;
    mutex_lock(&d->e->lock);
    if (!(rtype & 0x80) && len) memcpy(d->page + CTL_DATA, data, len);
    int r = control_locked(d->e, d, rtype, req, value, index, len);
    if (r > 0 && (rtype & 0x80)) memcpy(data, d->page + CTL_DATA, (size_t)r);
    mutex_unlock(&d->e->lock);
    return r;
}

static struct usb_pipe *ehci_pipe_open(struct usb_dev *u, const struct usb_ep *ep)
{
    struct edev *d = (struct edev *)u;
    if (ep->type != USB_EP_BULK && ep->type != USB_EP_INTR) return 0;
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct usb_pipe *p = &u->pipe[i];
        if (p->open) continue;
        struct epipe *x = &d->pipe[i];
        paddr_t ph;
        uint8_t *pg = dma_alloc(4096, 4096, &ph);
        if (!pg) return 0;
        memset(x, 0, sizeof *x);
        x->qh = (struct qh *)pg; x->qh_phys = ph;
        x->td = (struct qtd *)(pg + 128); x->td_phys = ph + 128;
        x->periodic = ep->type == USB_EP_INTR;
        qh_init(d, x->qh, ep->addr & 0xF, ep->maxpkt ? ep->maxpkt : 8, 0, x->periodic);
        memset(p, 0, sizeof *p);
        p->dev = u; p->ep = *ep; p->open = 1;
        return p;
    }
    return 0;
}

static int ehci_commit(struct usb_dev *u)
{
    struct edev *d = (struct edev *)u;
    mutex_lock(&d->e->lock);
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct epipe *x = &d->pipe[i];
        if (!u->pipe[i].open || x->linked) continue;
        if (x->periodic) periodic_link(d->e, x->qh, x->qh_phys); else async_link(d->e, x->qh, x->qh_phys);
        x->linked = 1;
        u->pipe[i].configured = 1;
    }
    mutex_unlock(&d->e->lock);
    return 0;
}

static int ehci_submit(struct usb_pipe *p, paddr_t phys, uint32_t len)
{
    struct edev *d = (struct edev *)p->dev;
    struct epipe *x = &d->pipe[p - p->dev->pipe];
    if (phys + len > 4 * GIB || d->u.gone) return USB_EIO;
    mutex_lock(&d->e->lock);
    if (x->busy) { mutex_unlock(&d->e->lock); return USB_EIO; }
    int in = (p->ep.addr & 0x80) != 0;
    uint32_t mps = p->ep.maxpkt ? p->ep.maxpkt : 8, pid = in ? TD_PID_IN : TD_PID_OUT;
    struct qtd *stop = &x->td[PIPE_TDS];
    memset((void *)stop, 0, sizeof *stop);
    stop->next = LINK_T; stop->alt = LINK_T;                              /* inactive: a short packet parks here */
    paddr_t stop_phys = x->td_phys + 64u * PIPE_TDS;
    int n = 0;
    uint32_t off = 0;
    do {
        if (n == PIPE_TDS) { mutex_unlock(&d->e->lock); return USB_ENOTSUP; }
        struct qtd *t = &x->td[n];
        memset((void *)t, 0, sizeof *t);
        uint32_t want = len - off, room = 5 * 4096 - (uint32_t)((phys + off) & 0xFFF);
        if (want > room) want = room - room % mps;                        /* only the last qTD may end on a short packet */
        td_fill(t, phys + off, want, TD_ACTIVE | pid | TD_CERR3);
        t->pad[0] = want;                                                 /* asked for (not read by the controller) */
        t->alt = (uint32_t)stop_phys;
        off += want; n++;
    } while (off < len);
    for (int i = 0; i < n; i++) x->td[i].next = i + 1 < n ? (uint32_t)(x->td_phys + 64u * (uint32_t)(i + 1)) : LINK_T;
    x->td[n - 1].token |= TD_IOC;
    x->ntd = n; x->busy = 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    x->qh->next = (uint32_t)x->td_phys;                                   /* keeps the toggle in the overlay */
    mutex_unlock(&d->e->lock);
    return 0;
}

static void ehci_reset_pipe(struct usb_pipe *p)
{
    struct edev *d = (struct edev *)p->dev;
    struct epipe *x = &d->pipe[p - p->dev->pipe];
    mutex_lock(&d->e->lock);
    x->busy = 0;
    x->qh->next = LINK_T; x->qh->alt = LINK_T;
    x->qh->token = 0;                                                     /* clears the halt and data toggle 0 */
    mutex_unlock(&d->e->lock);
}

static void pipe_free(struct ehci *e, struct edev *d, int i)
{
    struct epipe *x = &d->pipe[i];
    if (!x->qh) return;
    if (x->linked) { if (x->periodic) periodic_unlink(e, x->qh_phys); else async_unlink(e, x->qh_phys); }
    dma_free(x->qh, 4096);
    memset(x, 0, sizeof *x);
}

static void ehci_pipe_close(struct usb_pipe *p)
{
    struct edev *d = (struct edev *)p->dev;
    mutex_lock(&d->e->lock);
    pipe_free(d->e, d, (int)(p - p->dev->pipe));
    p->open = 0; p->configured = 0;
    mutex_unlock(&d->e->lock);
}

/* completions: found under the lock, reported after it (a completion may submit the next transfer) */
static void ehci_poll(struct usb_hc *hc)
{
    struct ehci *e = hc->priv;
    struct { struct usb_pipe *p; int st; uint32_t len; } done[16];
    int nd = 0;
    mutex_lock(&e->lock);
    for (int k = 0; k < MAX_DEVS && nd < 16; k++) {
        struct edev *d = &e->dev[k];
        if (!d->used) continue;
        for (int i = 0; i < USB_MAX_PIPES && nd < 16; i++) {
            struct epipe *x = &d->pipe[i];
            if (!x->busy) continue;
            uint32_t got = 0; int st = 1;                                  /* 1 = still running */
            for (int t = 0; t < x->ntd; t++) {
                uint32_t tok = x->td[t].token;
                if (tok & TD_HALTED) { st = (tok & ((1u << 3) | (1u << 4) | (1u << 5))) ? USB_EIO : USB_ESTALL; break; }
                if (tok & TD_ACTIVE) break;
                got += x->td[t].pad[0] - TD_REMAIN(tok);
                if (TD_REMAIN(tok)) { st = USB_OK; break; }                /* short packet: the transfer ends here */
                if (t == x->ntd - 1) st = USB_OK;
            }
            if (st == 1) continue;
            x->busy = 0;
            if (st != USB_OK) { x->qh->next = LINK_T; }
            done[nd].p = &d->u.pipe[i]; done[nd].st = st; done[nd].len = got; nd++;
        }
    }
    mutex_unlock(&e->lock);
    for (int i = 0; i < nd; i++) if (done[i].p->done) done[i].p->done(done[i].p, done[i].st, done[i].len);
}

static const struct usb_hc_ops ehci_ops = {
    .control = ehci_control, .pipe_open = ehci_pipe_open, .commit = ehci_commit, .submit = ehci_submit,
    .reset_pipe = ehci_reset_pipe, .poll = ehci_poll, .isoch = 0, .pipe_close = ehci_pipe_close,
};

/* ---- devices ---------------------------------------------------------------------------------------------------- */
static void dev_free(struct ehci *e, struct edev *d)
{
    d->u.gone = 1;
    while (__atomic_load_n(&d->u.busy, __ATOMIC_SEQ_CST)) sleep_ms(1);
    for (int p = 1; p <= MAX_HUB_PORTS; p++) if (d->child[p]) { dev_free(e, d->child[p]); d->child[p] = 0; }
    usb_unbind(&d->u);
    mutex_lock(&e->lock);
    for (int i = 0; i < USB_MAX_PIPES; i++) pipe_free(e, d, i);
    if (d->page) { async_unlink(e, d->page_phys); dma_free(d->page, 4096); }
    if (d->addr) e->addr_used[d->addr] = 0;
    mutex_unlock(&e->lock);
    if (d->u.cfg) kfree(d->u.cfg);
    memset(d, 0, sizeof *d);
}

static int hub_setup(struct ehci *e, struct edev *d, uint8_t config_value);

/* speed: xHCI ids as the core uses them (1 full, 2 low, 3 high) */
static struct edev *enumerate(struct ehci *e, struct edev *parent, uint32_t pport, uint32_t port, uint8_t speed)
{
    struct edev *d = 0;
    mutex_lock(&e->lock);
    for (int i = 0; i < MAX_DEVS; i++) if (!e->dev[i].used) { d = &e->dev[i]; break; }
    if (d) { memset(d, 0, sizeof *d); d->used = 1; }
    mutex_unlock(&e->lock);
    if (!d) { kprintf("NTOS: ehci: too many devices\n"); return 0; }
    d->e = e; d->port = (int)port; d->speed = speed;
    d->u.hc = &e->hc; d->u.port = (uint8_t)port; d->u.speed = speed;
    if (parent) {
        d->parent = parent; d->tier = (uint8_t)(parent->tier + 1); d->u.tier = d->tier;
        if (speed != 3 && parent->speed == 3) { d->hub_addr = (uint8_t)parent->addr; d->hub_port = (uint8_t)pport; }
        else { d->hub_addr = parent->hub_addr; d->hub_port = parent->hub_port; }
    }
    d->ep0_mps = speed == 3 ? 64 : 8;
    d->page = dma_alloc(4096, 4096, &d->page_phys);
    if (!d->page) goto fail;
    mutex_lock(&e->lock);
    qh_init(d, (struct qh *)d->page, 0, d->ep0_mps, 1, 0);
    async_link(e, (struct qh *)d->page, d->page_phys);
    mutex_unlock(&e->lock);

    if (control(e, d, 0x80, 6, 0x0100, 0, 8) < 8) { kprintf("NTOS: ehci: port %u: no device descriptor\n", port + 1); goto fail; }
    if (d->page[CTL_DATA + 7]) d->ep0_mps = d->page[CTL_DATA + 7];
    int addr = 0;
    mutex_lock(&e->lock);
    for (int a = 1; a < 128; a++) if (!e->addr_used[a]) { e->addr_used[a] = 1; addr = a; break; }
    mutex_unlock(&e->lock);
    if (!addr) goto fail;
    if (control(e, d, 0x00, 5, (uint16_t)addr, 0, 0) < 0) { e->addr_used[addr] = 0; kprintf("NTOS: ehci: port %u: set address failed\n", port + 1); goto fail; }
    d->addr = addr;
    sleep_ms(2);                                                          /* SET_ADDRESS recovery */
    if (control(e, d, 0x80, 6, 0x0100, 0, 18) < 18) goto fail;
    const uint8_t *b = d->page + CTL_DATA;
    uint8_t cls = b[4];
    d->u.vid = (uint16_t)(b[8] | b[9] << 8); d->u.pid = (uint16_t)(b[10] | b[11] << 8);
    if (control(e, d, 0x80, 6, 0x0200, 0, 9) < 9) goto fail;
    uint16_t total = (uint16_t)(b[2] | b[3] << 8);
    if (total > 2040) total = 2040;
    uint8_t cfgv = b[5];
    int got = control(e, d, 0x80, 6, 0x0200, 0, total);
    if (got < 9) goto fail;
    total = (uint16_t)got;
    if (cls == 9) {
        if (speed != 3) { kprintf("NTOS: ehci: port %u: full-speed hub %04x:%04x not supported\n", port + 1, d->u.vid, d->u.pid); return d; }
        if (d->tier >= MAX_TIER) { kprintf("NTOS: ehci: port %u: hub too deep\n", port + 1); return d; }
        if (hub_setup(e, d, cfgv) < 0) goto fail;
        kprintf("NTOS: ehci hub ok port=%u tier=%u dev=%04x:%04x ports=%u\n", port + 1, d->tier, d->u.vid, d->u.pid, d->nports);
        return d;
    }
    d->u.cfg = kzalloc(total);
    if (!d->u.cfg) goto fail;
    memcpy(d->u.cfg, d->page + CTL_DATA, total);
    d->u.cfg_len = total; d->u.cfg_value = cfgv;
    if (control(e, d, 0x00, 9, cfgv, 0, 0) < 0) { kprintf("NTOS: ehci: port %u: set configuration failed\n", port + 1); goto fail; }
    kprintf("NTOS: ehci: port %u: device %04x:%04x %s speed\n", port + 1, d->u.vid, d->u.pid, speed == 3 ? "high" : speed == 2 ? "low" : "full");
    int nb = usb_bind(&d->u);
    if (nb < 0) goto fail;
    if (!nb) kprintf("NTOS: ehci: port %u: device %04x:%04x class %02x, no driver for it (ignored)\n", port + 1, d->u.vid, d->u.pid, cls);
    return d;
fail:
    dev_free(e, d);
    return 0;
}

/* ---- hubs (high speed; full/low-speed devices behind them use the hub's transaction translator) ------------------ */
enum { HUB_PORT_RESET = 4, HUB_PORT_POWER = 8, HUB_C_PORT_CONNECTION = 16, HUB_C_PORT_RESET = 20 };

static int hub_feature(struct ehci *e, struct edev *h, uint8_t req, uint16_t feature, uint32_t port)
{
    return control(e, h, 0x23, req, feature, (uint16_t)port, 0);
}

static int hub_port_status(struct ehci *e, struct edev *h, uint32_t port, uint16_t *st, uint16_t *chg)
{
    if (control(e, h, 0xA3, 0, 0, (uint16_t)port, 4) < 4) return -1;
    const uint8_t *b = h->page + CTL_DATA;
    *st = (uint16_t)(b[0] | b[1] << 8); *chg = (uint16_t)(b[2] | b[3] << 8);
    return 0;
}

static int hub_setup(struct ehci *e, struct edev *d, uint8_t config_value)
{
    if (control(e, d, 0x00, 9, config_value, 0, 0) < 0) return -1;
    if (control(e, d, 0xA0, 6, 0x2900, 0, 9) < 7) { kprintf("NTOS: ehci: port %u: no hub descriptor\n", d->port + 1); return -1; }
    const uint8_t *b = d->page + CTL_DATA;
    uint8_t n = b[2], pwr = b[5];
    d->is_hub = 1;
    d->nports = n > MAX_HUB_PORTS ? MAX_HUB_PORTS : n;
    for (int p = 1; p <= d->nports; p++) hub_feature(e, d, 3, HUB_PORT_POWER, (uint32_t)p);
    sleep_ms(pwr * 2u > 100 ? pwr * 2u : 100);
    return 0;
}

static void hub_scan(struct ehci *e, struct edev *h)
{
    for (uint32_t p = 1; p <= (uint32_t)h->nports; p++) {
        uint16_t st, chg;
        if (hub_port_status(e, h, p, &st, &chg) < 0) return;
        if (chg & 1) hub_feature(e, h, 1, HUB_C_PORT_CONNECTION, p);
        struct edev *c = h->child[p];
        if (!(st & 1)) {
            if (c) { kprintf("NTOS: ehci: device removed from hub port %u\n", p); dev_free(e, c); h->child[p] = 0; }
            h->child_fail[p] = 0;
            continue;
        }
        if (c && !(chg & 1)) { if (c->is_hub) hub_scan(e, c); continue; }
        if (c) { dev_free(e, c); h->child[p] = 0; }
        if (h->child_fail[p] >= 3) continue;
        sleep_ms(100);
        hub_feature(e, h, 3, HUB_PORT_RESET, p);
        int ok = 0;
        for (int i = 0; i < 50 && !ok; i++) { sleep_ms(10); if (hub_port_status(e, h, p, &st, &chg) == 0 && (chg & (1u << 4))) ok = 1; }
        hub_feature(e, h, 1, HUB_C_PORT_RESET, p);
        sleep_ms(10);
        if (!ok || hub_port_status(e, h, p, &st, &chg) < 0 || !(st & 2)) {
            if (++h->child_fail[p] == 3) kprintf("NTOS: ehci: hub port %u: reset failed, giving up until re-plugged\n", p);
            continue;
        }
        uint8_t speed = (st & (1u << 9)) ? 2 : (st & (1u << 10)) ? 3 : 1;
        c = enumerate(e, h, p, (uint32_t)h->port, speed);
        if (c) h->child[p] = c;
        else if (++h->child_fail[p] == 3) kprintf("NTOS: ehci: hub port %u: giving up on this device until it is re-plugged\n", p);
    }
}

/* ---- root ports ------------------------------------------------------------------------------------------------- */
static uint32_t keep(uint32_t v) { return v & ~(PORT_W1C | PORT_PE); }

static void scan_ports(struct ehci *e)
{
    for (uint32_t p = 0; p < e->nports && p < MAX_PORTS; p++) {
        uint32_t v = rd(e->op, OP_PORTSC(p));
        if (v & PORT_W1C) wr(e->op, OP_PORTSC(p), keep(v) | (v & PORT_W1C));
        struct edev *d = e->port_dev[p];
        if (!(v & PORT_CCS) || (v & PORT_OWNER)) {
            if (d) { kprintf("NTOS: ehci: port %u: device removed\n", p + 1); dev_free(e, d); e->port_dev[p] = 0; }
            if (!(v & PORT_CCS)) { e->port_fail[p] = 0; e->port_note[p] = 0; }
            continue;
        }
        if (d || e->port_fail[p] >= 3) continue;
        if (PORT_LS(v) == 1) {                                            /* K state: a low-speed device */
            if (!e->port_note[p]++) kprintf("NTOS: ehci: port %u: low-speed device, handed to the companion controller\n", p + 1);
            wr(e->op, OP_PORTSC(p), keep(v) | PORT_OWNER);
            continue;
        }
        sleep_ms(100);                                                    /* connect debounce */
        v = rd(e->op, OP_PORTSC(p));
        wr(e->op, OP_PORTSC(p), (keep(v) | PORT_PR));
        sleep_ms(50);
        wr(e->op, OP_PORTSC(p), keep(rd(e->op, OP_PORTSC(p))) & ~PORT_PR);
        wait_bits(e->op, OP_PORTSC(p), PORT_PR, 0, 10);
        sleep_ms(10);
        v = rd(e->op, OP_PORTSC(p));
        if (!(v & PORT_CCS)) continue;
        if (!(v & PORT_PE)) {                                             /* not high speed */
            if (!e->port_note[p]++) kprintf("NTOS: ehci: port %u: full-speed device, handed to the companion controller\n", p + 1);
            wr(e->op, OP_PORTSC(p), keep(v) | PORT_OWNER);
            continue;
        }
        e->port_dev[p] = enumerate(e, 0, 0, p, 3);
        if (!e->port_dev[p] && ++e->port_fail[p] == 3) kprintf("NTOS: ehci: port %u: giving up on this device until it is re-plugged\n", p + 1);
    }
    for (uint32_t p = 0; p < e->nports && p < MAX_PORTS; p++)
        if (e->port_dev[p] && e->port_dev[p]->is_hub) hub_scan(e, e->port_dev[p]);
}

static struct ehci *ehci_list[4];
static int nehci;

int uhci_probing(void);
int ohci_probing(void);
int ehci_probing(void)
{
    for (int i = 0; i < nehci; i++) if (ehci_list[i]->scans < 3) return 1;
    return uhci_probing() || ohci_probing();
}

static void ehci_thread(void *arg)
{
    struct ehci *e = arg;
    sleep_ms(300);                                                        /* an xHCI may take the ports first (Intel PCH routing) */
    uint64_t next_scan = 0;
    for (;;) {
        ehci_poll(&e->hc);
        uint64_t now = time_ms();
        if (now >= next_scan) { scan_ports(e); next_scan = now + 250; if (e->scans < 3) e->scans++; }
        usb_hid_poll();
        sleep_ms(2);
    }
}

/* ---- bring-up --------------------------------------------------------------------------------------------------- */
static void legacy_handoff(struct ehci *e)
{
    uint32_t off = (rd(e->cap, CAP_HCCPARAMS) >> 8) & 0xFF;
    for (int guard = 0; off >= 0x40 && guard < 16; guard++) {
        uint32_t v = pci_read32(e->pci, (uint8_t)off);
        if ((v & 0xFF) == 1) {                                            /* USBLEGSUP */
            if (v & (1u << 16)) {
                pci_write32(e->pci, (uint8_t)off, v | (1u << 24));
                for (int i = 0; i < 1000 && (pci_read32(e->pci, (uint8_t)off) & (1u << 16)); i++) sleep_ms(1);
                if (pci_read32(e->pci, (uint8_t)off) & (1u << 16)) kprintf("NTOS: ehci: firmware did not release the controller, taking it anyway\n");
            }
            pci_write32(e->pci, (uint8_t)(off + 4), 0xE0000000u);          /* SMIs off, clear their status */
            return;
        }
        off = (v >> 8) & 0xFF;
    }
}

static int ehci_start(struct ehci *e)
{
    legacy_handoff(e);
    wr(e->op, OP_USBINTR, 0);
    if (!(rd(e->op, OP_USBSTS) & STS_HCH)) {
        wr(e->op, OP_USBCMD, rd(e->op, OP_USBCMD) & ~CMD_RS);
        if (wait_bits(e->op, OP_USBSTS, STS_HCH, STS_HCH, 50)) return -1;
    }
    wr(e->op, OP_USBCMD, CMD_HCRESET);
    if (wait_bits(e->op, OP_USBCMD, CMD_HCRESET, 0, 250)) return -2;
    e->nports = rd(e->cap, CAP_HCSPARAMS) & 0xF;

    uint8_t *pg = dma_alloc(4096, 4096, &e->frames_phys);                 /* frame list */
    paddr_t hp;
    uint8_t *heads = dma_alloc(4096, 4096, &hp);                          /* async head QH at 0, periodic head QH at 128 */
    if (!pg || !heads) return -3;
    e->frames = (uint32_t *)pg;
    e->ahead = (struct qh *)heads; e->ahead_phys = hp;
    e->phead = (struct qh *)(heads + 128); e->phead_phys = hp + 128;
    memset(heads, 0, 256);
    e->ahead->link = (uint32_t)hp | LINK_QH;                              /* a ring of one */
    e->ahead->ch = 1u << 15;                                              /* H: head of the reclamation list */
    e->ahead->next = LINK_T; e->ahead->alt = LINK_T; e->ahead->token = TD_HALTED;
    e->phead->link = LINK_T;
    e->phead->cap = 1u << 30;
    e->phead->next = LINK_T; e->phead->alt = LINK_T; e->phead->token = TD_HALTED;
    for (int i = 0; i < 1024; i++) e->frames[i] = (uint32_t)e->phead_phys | LINK_QH;

    wr(e->op, OP_CTRLDSSEG, 0);
    wr(e->op, OP_PERIODIC, (uint32_t)e->frames_phys);
    wr(e->op, OP_ASYNC, (uint32_t)e->ahead_phys);
    wr(e->op, OP_USBCMD, (8u << 16) | CMD_PSE | CMD_ASE | CMD_RS);       /* 1024 frames, both schedules on */
    if (wait_bits(e->op, OP_USBSTS, STS_HCH, 0, 50)) return -4;
    wr(e->op, OP_CONFIGFLAG, 1);                                          /* every port to us (companions only by hand-over) */
    sleep_ms(5);
    if (rd(e->cap, CAP_HCSPARAMS) & (1u << 4))                            /* port power control */
        for (uint32_t p = 0; p < e->nports; p++) {
            uint32_t v = rd(e->op, OP_PORTSC(p));
            if (!(v & PORT_PP)) wr(e->op, OP_PORTSC(p), keep(v) | PORT_PP);
        }
    sleep_ms(20);
    return 0;
}

static int ehci_probe(struct ntos_pci_dev *pd)
{
    if (pd->bar_is_io[0] || !pd->bar[0]) return -NTOS_EINVAL;
    struct ehci *e = kzalloc(sizeof *e);
    if (!e) return -NTOS_ENOMEM;
    e->pci = pd;
    e->hc.ops = &ehci_ops; e->hc.priv = e;
    struct mutex m0 = MUTEX_INIT;
    e->lock = m0;
    usb_core_init();
    pci_write32(pd, 0x04, pci_read32(pd, 0x04) | 0x6);
    pci_enable_bus_master(pd);
    e->cap = mmio_map(pd->bar[0], pd->bar_size[0] ? pd->bar_size[0] : 0x400);
    if (!e->cap) { kfree(e); return -NTOS_ENOMEM; }
    e->op = e->cap + (rd(e->cap, CAP_CAPLENGTH) & 0xFF);
    int r = ehci_start(e);
    if (r) { kprintf("NTOS: ehci %02x:%02x.%u start failed (%d)\n", pd->bus, pd->slot, pd->func, r); return -NTOS_EIO; }
    pd->driver_data = e;
    kprintf("NTOS: usb ehci ok %02x:%02x.%u ports=%u\n", pd->bus, pd->slot, pd->func, e->nports);
    if (nehci < 4) ehci_list[nehci++] = e;
    thread_create("ehci", ehci_thread, e);
    return 0;
}

static const struct ntos_pci_id ehci_ids[] = {
    { 0, 0, 0x0C, 0x03, 0x20, 1 },                                        /* serial bus / USB / EHCI */
    { 0, 0, 0, 0, 0, 0 },
};

static const struct ntos_driver ehci_driver = { "ehci", ehci_ids, ehci_probe, 0 };
NTOS_DRIVER(ehci_driver);
