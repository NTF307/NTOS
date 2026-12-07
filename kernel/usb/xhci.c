/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * xHCI (USB 3.x host controller) driver. Class drivers (HID today) sit on the USB core (usb.h); this file implements the
 * host controller side of it (struct usb_hc_ops) and the hubs.
 *
 * Scope: boot-protocol HID keyboards and mice (including composite receivers
 * with several HID interfaces), on root ports or behind USB 2.0 hubs (up to
 * 5 tiers; front-panel ports and monitors usually sit behind one). Hub ports
 * are polled over control transfers like the root ports, so the hub's
 * interrupt endpoint is configured but never used. A USB 3 hub also exposes a
 * USB 2 hub on the companion port, which is where HID devices appear; its
 * SuperSpeed side is left alone. Hot-plug and unplug are handled.
 * Intel 7/8/9-series chipsets route their USB 2.0 ports to EHCI until the OS
 * switches them: probe() does that (ehci.c then sees those ports empty).
 *
 * Model: probe() takes the controller from the firmware (USB legacy handoff),
 * resets and starts it. Everything after that runs in one kernel thread per
 * controller that polls the event ring every 2 ms. Polling instead of MSI/INTx
 * keeps the driver independent of interrupt routing on unknown hardware; HID
 * devices report at most every 1-8 ms, so latency is unchanged.
 * Keyboards have no hardware typematic on USB: key repeat is generated here
 * (500 ms delay, 30/s), matching what PS/2 hardware does.
 */
#include "../kernel.h"
#include "usb.h"

/* ---- registers ----------------------------------------------------------------------------- */
#define CAP_CAPLENGTH   0x00
#define CAP_HCSPARAMS1  0x04
#define CAP_HCSPARAMS2  0x08
#define CAP_HCCPARAMS1  0x10
#define CAP_DBOFF       0x14
#define CAP_RTSOFF      0x18

#define OP_USBCMD       0x00
#define OP_USBSTS       0x04
#define OP_CRCR         0x18
#define OP_DCBAAP       0x30
#define OP_CONFIG       0x38
#define OP_PORTSC(p)    (0x400 + 0x10 * (p))      /* p is 0-based */

#define CMD_RS          (1u << 0)
#define CMD_HCRST       (1u << 1)
#define STS_HCH         (1u << 0)
#define STS_CNR         (1u << 11)

#define PORT_CCS        (1u << 0)
#define PORT_PED        (1u << 1)
#define PORT_PR         (1u << 4)
#define PORT_PP         (1u << 9)
#define PORT_SPEED(v)   (((v) >> 10) & 0xF)
#define PORT_CSC        (1u << 17)
#define PORT_PRC        (1u << 21)
#define PORT_RW1C       0x00FE0000u               /* CSC PEC WRC OCC PRC PLC CEC */

#define IR0             0x20                      /* interrupter 0 in the runtime space */
#define IR_IMAN         0x00
#define IR_IMOD         0x04
#define IR_ERSTSZ       0x08
#define IR_ERSTBA       0x10
#define IR_ERDP         0x18

/* ---- TRBs ---------------------------------------------------------------------------------- */
struct trb { uint64_t param; uint32_t status; uint32_t control; };

#define TRB_CYCLE       (1u << 0)
#define TRB_TC          (1u << 1)                 /* link: toggle cycle */
#define TRB_IOC         (1u << 5)
#define TRB_IDT         (1u << 6)
#define TRB_DIR_IN      (1u << 16)
#define TRB_SIA         (1u << 31)                /* isochronous: start in the next available frame */
#define TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3F)

enum {
    T_NORMAL = 1, T_SETUP = 2, T_DATA = 3, T_STATUS = 4, T_ISOCH = 5, T_LINK = 6,
    T_ENABLE_SLOT = 9, T_DISABLE_SLOT = 10, T_ADDRESS_DEV = 11, T_CONFIG_EP = 12,
    T_EVAL_CTX = 13, T_RESET_EP = 14, T_SET_TR_DEQ = 16,
    T_EV_TRANSFER = 32, T_EV_CMD_DONE = 33, T_EV_PORT = 34,
};

enum { CC_SUCCESS = 1, CC_STALL = 6, CC_SHORT = 13 };

#define RING_TRBS 256                             /* one 4 KiB page, last TRB is the link */

struct ring {
    struct trb *t;
    paddr_t     phys;
    uint32_t    enq;
    uint32_t    cycle;
};

/* ---- devices ------------------------------------------------------------------------------- */
#define MAX_DEVS    32
#define MAX_PORTS   32
#define MAX_HUB_PORTS 15                          /* a route-string nibble */
#define MAX_TIER    5

#define SSTREAMS 4                                /* primary stream array of 4 contexts: stream ids 1..3 (entry 0 is reserved) */
struct streams {
    uint64_t   *ctx;  paddr_t phys;               /* stream context array, 16 bytes per stream */
    struct ring ring[SSTREAMS];                   /* a transfer ring per stream id (ring[0] unused) */
};

struct usbdev {
    struct usb_dev u;                             /* must be first: the USB core hands out &d->u */
    int         used;
    uint8_t     slot, port, speed;                /* port: 0-based root port this device hangs off */
    uint32_t    route;                            /* xHCI route string: hub port per tier, 4 bits each */
    uint8_t     tier;                             /* 0 = on a root port */
    uint8_t     tt_slot, tt_port;                 /* LS/FS device behind a HS hub: that hub's slot and port */
    struct usbdev *parent;                        /* hub this device is plugged into, or 0 */
    uint8_t     parent_port;                      /* 1-based port on that hub */
    /* hubs */
    uint8_t     is_hub, nports, ttt;
    struct usbdev *child[MAX_HUB_PORTS + 1];      /* indexed by 1-based hub port */
    uint8_t     child_fail[MAX_HUB_PORTS + 1];
    uint16_t    ep0_maxpkt;
    struct ring ep0;
    void       *outctx;  paddr_t outctx_phys;
    uint8_t    *ctrlbuf; paddr_t ctrlbuf_phys;    /* 4 KiB: control data + HID report buffers */
    struct ring pring[USB_MAX_PIPES];             /* transfer ring of each u.pipe[] */
    struct streams *streams[USB_MAX_PIPES];       /* bulk streams of a pipe that has them (UAS), else 0 */
    uint8_t     maxdci;                           /* highest endpoint in use (slot context entries) */
    struct ring hubring;                          /* a hub's status-change endpoint ring (configured, never used) */
    /* last EP0 completion */
    volatile uint64_t ep0_done_ptr;
    volatile uint32_t ep0_done_cc, ep0_done_len;
};

struct xhci {
    struct ntos_pci_dev *pci;
    volatile uint8_t *cap, *op, *rt, *db;
    uint32_t    max_slots, max_ports, ctx_size;
    uint64_t   *dcbaa;   paddr_t dcbaa_phys;
    struct ring cmd;
    struct trb *evt;     paddr_t evt_phys;
    uint32_t    evt_deq, evt_cycle;
    uint64_t   *erst;    paddr_t erst_phys;
    void       *inctx;   paddr_t inctx_phys;
    /* last command completion */
    volatile uint64_t cmd_done_ptr;
    volatile uint32_t cmd_done_cc, cmd_done_slot;
    struct usbdev dev[MAX_DEVS];
    struct usb_hc hc;
    volatile uint32_t scans;                      /* completed port scans (usb_probing) */
    ntos_spinlock evlock;                         /* the event ring: the xhci thread and storage I/O both poll it */
    struct mutex cmd_mx;                          /* one command ring user at a time */
    struct usbdev *port_dev[MAX_PORTS];
    uint8_t     port_fail[MAX_PORTS];             /* failed enumerations since connect */
};

/* ---- MMIO helpers -------------------------------------------------------------------------- */
static inline uint32_t rd(volatile uint8_t *b, uint32_t off) { return *(volatile uint32_t *)(b + off); }
static inline void     wr(volatile uint8_t *b, uint32_t off, uint32_t v) { *(volatile uint32_t *)(b + off) = v; }
static inline void     wr64(volatile uint8_t *b, uint32_t off, uint64_t v)
{
    wr(b, off, (uint32_t)v);
    wr(b, off + 4, (uint32_t)(v >> 32));
}
static inline void barrier(void) { __asm__ volatile("mfence" ::: "memory"); }

static int wait_bits(volatile uint8_t *b, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
    for (uint32_t i = 0; i < ms * 10; i++) {
        if ((rd(b, off) & mask) == want) return 0;
        udelay(100);
    }
    return -1;
}

/* ---- rings --------------------------------------------------------------------------------- */
static int ring_init(struct ring *r)
{
    r->t = dma_alloc(4096, 64, &r->phys);
    if (!r->t) return -1;
    r->enq = 0;
    r->cycle = 1;
    struct trb *link = &r->t[RING_TRBS - 1];
    link->param = r->phys;
    link->status = 0;
    link->control = TRB_TYPE(T_LINK) | TRB_TC;    /* cycle bit set when the producer wraps */
    return 0;
}

/* Queues one TRB (control without the cycle bit); returns its physical address. */
static paddr_t ring_push(struct ring *r, uint64_t param, uint32_t status, uint32_t control)
{
    struct trb *t = &r->t[r->enq];
    paddr_t p = r->phys + (paddr_t)r->enq * sizeof(struct trb);
    t->param = param;
    t->status = status;
    barrier();
    t->control = control | r->cycle;
    if (++r->enq == RING_TRBS - 1) {              /* hand the link TRB to the controller and wrap */
        struct trb *link = &r->t[RING_TRBS - 1];
        barrier();
        link->control = (link->control & ~TRB_CYCLE) | r->cycle;
        r->enq = 0;
        r->cycle ^= 1;
    }
    return p;
}

static paddr_t ring_enq_phys(const struct ring *r) { return r->phys + (paddr_t)r->enq * sizeof(struct trb); }

static void ring_doorbell(struct xhci *x, uint32_t slot, uint32_t target)
{
    barrier();
    wr(x->db, 4 * slot, target);
}

/* ---- contexts ------------------------------------------------------------------------------ */
static uint32_t *ictx(struct xhci *x, int idx)    /* 0 = input control, 1 = slot, 2.. = endpoints (DCI+1) */
{
    return (uint32_t *)((uint8_t *)x->inctx + (size_t)idx * x->ctx_size);
}

static void ictx_clear(struct xhci *x) { memset(x->inctx, 0, 4096); }

/* ---- events -------------------------------------------------------------------------------- */
static struct usbdev *dev_by_slot(struct xhci *x, uint32_t slot)
{
    for (int i = 0; i < MAX_DEVS; i++)
        if (x->dev[i].used && x->dev[i].slot == slot) return &x->dev[i];
    return 0;
}

static void process_events_locked(struct xhci *x)
{
    int any = 0;
    for (;;) {
        struct trb *e = &x->evt[x->evt_deq];
        uint32_t ctl = e->control;
        if ((ctl & TRB_CYCLE) != x->evt_cycle) break;
        barrier();
        uint32_t type = TRB_GET_TYPE(ctl), cc = e->status >> 24;
        if (type == T_EV_CMD_DONE) {
            x->cmd_done_cc = cc;
            x->cmd_done_slot = ctl >> 24;
            barrier();
            x->cmd_done_ptr = e->param;
        } else if (type == T_EV_TRANSFER) {
            uint32_t slot = ctl >> 24, dci = (ctl >> 16) & 0x1F, residual = e->status & 0xFFFFFF;
            struct usbdev *d = dev_by_slot(x, slot);
            if (d && dci == 1) {
                d->ep0_done_cc = cc;
                d->ep0_done_len = residual;
                barrier();
                d->ep0_done_ptr = e->param;
            } else if (d) {
                for (int i = 0; i < USB_MAX_PIPES; i++) {
                    struct usb_pipe *p = &d->u.pipe[i];
                    if (!p->open || !p->configured || p->dci != dci) continue;
                    uint32_t len = residual <= p->reqlen ? p->reqlen - residual : 0;
                    int st = (cc == CC_SUCCESS || cc == CC_SHORT) ? USB_OK : cc == CC_STALL ? USB_ESTALL : USB_EIO;
                    p->cc = (uint8_t)cc;
                    p->last_stream = 0;
                    if (d->streams[i]) for (uint32_t s = 1; s < SSTREAMS; s++) {      /* which stream's ring holds the completed TRB */
                        const struct ring *r = &d->streams[i]->ring[s];
                        if (e->param >= r->phys && e->param < r->phys + 4096) p->last_stream = (uint8_t)s;
                    }
                    if (p->done) p->done(p, st, len);
                }
            }
        }
        /* port status change events are ignored: ports are scanned by polling PORTSC */
        if (++x->evt_deq == RING_TRBS) { x->evt_deq = 0; x->evt_cycle ^= 1; }
        any = 1;
    }
    if (any) {
        volatile uint8_t *ir = x->rt + IR0;
        wr64(ir, IR_ERDP, (x->evt_phys + (uint64_t)x->evt_deq * sizeof(struct trb)) | (1u << 3));
    }
}

static void process_events(struct xhci *x)
{
    spin_lock(&x->evlock);
    process_events_locked(x);
    spin_unlock(&x->evlock);
}

static int command_locked(struct xhci *x, uint64_t param, uint32_t control, uint32_t *slot_out)
{
    x->cmd_done_ptr = 0;
    paddr_t p = ring_push(&x->cmd, param, 0, control);
    ring_doorbell(x, 0, 0);
    for (int i = 0; i < 1000; i++) {
        process_events(x);
        if (x->cmd_done_ptr == p) {
            if (slot_out) *slot_out = x->cmd_done_slot;
            return (int)x->cmd_done_cc;
        }
        sleep_ms(1);
    }
    kprintf("NTOS: usb: command type %u timed out\n", (control >> 10) & 0x3F);
    return -1;
}

static int command(struct xhci *x, uint64_t param, uint32_t control, uint32_t *slot_out)
{
    mutex_lock(&x->cmd_mx);
    int r = command_locked(x, param, control, slot_out);
    mutex_unlock(&x->cmd_mx);
    return r;
}

/* ---- endpoint recovery after a STALL ------------------------------------------------------- */
static void reset_endpoint(struct xhci *x, struct usbdev *d, uint32_t dci, struct ring *r)
{
    command(x, 0, TRB_TYPE(T_RESET_EP) | (dci << 16) | ((uint32_t)d->slot << 24), 0);
    command(x, ring_enq_phys(r) | r->cycle, TRB_TYPE(T_SET_TR_DEQ) | (dci << 16) | ((uint32_t)d->slot << 24), 0);
}

/* ---- control transfers --------------------------------------------------------------------- */
/* Returns the number of bytes transferred, or < 0 on error. Data goes through d->ctrlbuf. */
static int control(struct xhci *x, struct usbdev *d, uint8_t rtype, uint8_t req, uint16_t value,
                   uint16_t index, uint16_t len)
{
    int in = (rtype & 0x80) != 0;
    uint64_t setup = (uint64_t)rtype | ((uint64_t)req << 8) | ((uint64_t)value << 16) |
                     ((uint64_t)index << 32) | ((uint64_t)len << 48);
    uint32_t trt = len ? (in ? 3u : 2u) : 0u;
    d->ep0_done_ptr = 0;
    ring_push(&d->ep0, setup, 8, TRB_TYPE(T_SETUP) | TRB_IDT | (trt << 16));
    if (len)
        ring_push(&d->ep0, d->ctrlbuf_phys, len, TRB_TYPE(T_DATA) | (in ? TRB_DIR_IN : 0));
    paddr_t st = ring_push(&d->ep0, 0, 0, TRB_TYPE(T_STATUS) | TRB_IOC | ((len && in) ? 0 : TRB_DIR_IN));
    ring_doorbell(x, d->slot, 1);
    for (int i = 0; i < 500; i++) {
        process_events(x);
        if (d->ep0_done_ptr) {
            uint32_t cc = d->ep0_done_cc;
            if (d->ep0_done_ptr == st && (cc == CC_SUCCESS || cc == CC_SHORT)) return len;
            if (cc == CC_STALL) reset_endpoint(x, d, 1, &d->ep0);
            if (d->ep0_done_ptr != st && cc == CC_SHORT) { d->ep0_done_ptr = 0; continue; }   /* data-stage short: wait for status */
            return -(int)cc;
        }
        sleep_ms(1);
    }
    return -1000;
}

static uint8_t int_interval(uint32_t speed, uint8_t binterval);
/* isochronous bInterval is already an exponent (2^(n-1) frames); the endpoint context wants a 125 us exponent */
static uint8_t iso_interval(uint32_t speed, uint8_t binterval)
{
    uint8_t e = binterval ? (uint8_t)(binterval - 1) : 0;
    if (speed == 1 || speed == 2) e = (uint8_t)(e + 3);
    return e > 15 ? 15 : e;
}
static void slot_ctx_fill(struct xhci *x, struct usbdev *d, uint32_t ctx_entries);

/* ---- USB core ops -------------------------------------------------------------------------------------------------- */
static int xhci_control(struct usb_dev *u, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    struct usbdev *d = (struct usbdev *)u;
    struct xhci *x = u->hc->priv;
    if (len > 2040) return USB_ENOTSUP;
    if (!(rtype & 0x80) && len) memcpy(d->ctrlbuf, data, len);
    int r = control(x, d, rtype, req, value, index, len);
    if (r >= 0 && (rtype & 0x80) && len) memcpy(data, d->ctrlbuf, len);
    return r;
}

static struct usb_pipe *xhci_pipe_open(struct usb_dev *u, const struct usb_ep *ep)
{
    struct usbdev *d = (struct usbdev *)u;
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct usb_pipe *p = &u->pipe[i];
        if (p->open) continue;
        if (ring_init(&d->pring[i])) return 0;
        memset(p, 0, sizeof *p);
        p->dev = u;
        p->ep = *ep;
        p->open = 1;
        p->dci = (uint8_t)((ep->addr & 0xF) * 2 + ((ep->addr & 0x80) ? 1 : 0));
        return p;
    }
    return 0;
}

static int xhci_commit(struct usb_dev *u)
{
    struct usbdev *d = (struct usbdev *)u;
    struct xhci *x = u->hc->priv;
    ictx_clear(x);
    uint32_t add = 1;
    int any = 0;
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct usb_pipe *p = &u->pipe[i];
        if (!p->open) continue;
        if (p->dci > d->maxdci) d->maxdci = p->dci;
        if (p->configured) continue;
        any = 1;
        add |= 1u << p->dci;
        int intr = p->ep.type == USB_EP_INTR, iso = p->ep.type == USB_EP_ISOCH, in = (p->ep.addr & 0x80) != 0;
        uint32_t etype = iso ? (in ? 5u : 1u) : intr ? (in ? 7u : 3u) : (in ? 6u : 2u);
        uint32_t esit = (intr || iso) ? (uint32_t)p->ep.maxpkt * (p->ep.burst + 1u) : 0;
        uint32_t *ep = ictx(x, p->dci + 1);
        ep[0] = intr ? (uint32_t)int_interval(d->speed, p->ep.interval) << 16 : iso ? (uint32_t)iso_interval(d->speed, p->ep.interval) << 16 : 0;
        ep[1] = (iso ? 0u : 3u << 1) | (etype << 3) | ((uint32_t)p->ep.burst << 8) | ((uint32_t)p->ep.maxpkt << 16);   /* CErr 3, none for isochronous */
        ep[2] = (uint32_t)d->pring[i].phys | 1;
        ep[3] = (uint32_t)(d->pring[i].phys >> 32);
        if (d->streams[i]) {                                           /* bulk streams: MaxPStreams = 1 (4 contexts), LSA = 1 (a linear array, no secondary arrays), TR dequeue points at the array */
            ep[0] |= (1u << 10) | (1u << 15);
            ep[2] = (uint32_t)d->streams[i]->phys;
            ep[3] = (uint32_t)(d->streams[i]->phys >> 32);
        }
        ep[4] = intr ? (p->ep.maxpkt | (esit << 16)) : 1024;
    }
    if (!any) return 0;
    ictx(x, 0)[1] = add;
    slot_ctx_fill(x, d, d->maxdci);
    int cc = command(x, x->inctx_phys, TRB_TYPE(T_CONFIG_EP) | ((uint32_t)d->slot << 24), 0);
    if (cc != CC_SUCCESS) { kprintf("NTOS: usb: port %u: configure endpoint failed (%d)\n", d->port + 1, cc); return -1; }
    for (int i = 0; i < USB_MAX_PIPES; i++) if (u->pipe[i].open) u->pipe[i].configured = 1;
    return 0;
}

static int xhci_submit(struct usb_pipe *p, paddr_t phys, uint32_t len)
{
    struct usbdev *d = (struct usbdev *)p->dev;
    struct xhci *x = p->dev->hc->priv;
    ring_push(&d->pring[p - p->dev->pipe], phys, len, TRB_TYPE(T_NORMAL) | TRB_IOC);
    ring_doorbell(x, d->slot, p->dci);
    return 0;
}

/* Isochronous: one TD per service interval, "start as soon as possible" after the previous one (SIA); full/low speed devices have
 * no burst, so TBC and TLBPC stay 0. Underruns and missed intervals do not halt the endpoint. */
static int xhci_isoch(struct usb_pipe *p, paddr_t phys, uint32_t len)
{
    struct usbdev *d = (struct usbdev *)p->dev;
    struct xhci *x = p->dev->hc->priv;
    ring_push(&d->pring[p - p->dev->pipe], phys, len, TRB_TYPE(T_ISOCH) | TRB_IOC | TRB_SIA);
    if (!p->defer_kick) ring_doorbell(x, d->slot, p->dci);
    return 0;
}

static void xhci_kick(struct usb_pipe *p)
{
    struct usbdev *d = (struct usbdev *)p->dev;
    ring_doorbell(p->dev->hc->priv, d->slot, p->dci);
}

static void streams_free(struct usbdev *d, int i)
{
    struct streams *s = d->streams[i];
    if (!s) return;
    for (int k = 1; k < SSTREAMS; k++) if (s->ring[k].t) dma_free(s->ring[k].t, 4096);
    if (s->ctx) dma_free(s->ctx, SSTREAMS * 16);
    kfree(s);
    d->streams[i] = 0;
}

/* Bulk streams on a pipe opened but not yet committed (UAS): a linear primary stream context array of SSTREAMS entries and one transfer ring per stream id. */
static int xhci_pipe_streams(struct usb_pipe *p, uint32_t n)
{
    struct usbdev *d = (struct usbdev *)p->dev;
    struct xhci *x = p->dev->hc->priv;
    int i = (int)(p - p->dev->pipe);
    if (n != SSTREAMS || p->configured || ((rd(x->cap, CAP_HCCPARAMS1) >> 12) & 0xF) < 1) return -1;      /* MaxPSASize: the controller must allow 2^(n+1) >= 4 */
    struct streams *s = kzalloc(sizeof *s);
    if (!s) return -1;
    s->ctx = dma_alloc(SSTREAMS * 16, 64, &s->phys);
    if (!s->ctx) { kfree(s); return -1; }
    memset(s->ctx, 0, SSTREAMS * 16);
    for (int k = 1; k < SSTREAMS; k++) {
        if (ring_init(&s->ring[k])) { d->streams[i] = s; streams_free(d, i); return -1; }
        s->ctx[2 * k] = s->ring[k].phys | (1u << 1) | 1;                 /* SCT 1: primary transfer ring, dequeue cycle state 1 */
        s->ctx[2 * k + 1] = 0;
    }
    d->streams[i] = s;
    p->nstreams = SSTREAMS;
    return 0;
}

static int xhci_submit_stream(struct usb_pipe *p, uint32_t id, paddr_t phys, uint32_t len)
{
    struct usbdev *d = (struct usbdev *)p->dev;
    struct xhci *x = p->dev->hc->priv;
    struct streams *s = d->streams[p - p->dev->pipe];
    if (!s || id < 1 || id >= SSTREAMS) return USB_ENOTSUP;
    ring_push(&s->ring[id], phys, len, TRB_TYPE(T_NORMAL) | TRB_IOC);
    ring_doorbell(x, d->slot, p->dci | (id << 16));
    return 0;
}

static void xhci_pipe_close(struct usb_pipe *p)
{
    struct usbdev *d = (struct usbdev *)p->dev;
    struct xhci *x = p->dev->hc->priv;
    int i = (int)(p - p->dev->pipe);
    if (p->configured) {
        ictx_clear(x);
        ictx(x, 0)[0] = 1u << p->dci;                                 /* drop the endpoint, keep the slot */
        ictx(x, 0)[1] = 1;
        slot_ctx_fill(x, d, d->maxdci);
        command(x, x->inctx_phys, TRB_TYPE(T_CONFIG_EP) | ((uint32_t)d->slot << 24), 0);
    }
    if (d->pring[i].t) dma_free(d->pring[i].t, 4096);
    memset(&d->pring[i], 0, sizeof d->pring[i]);
    streams_free(d, i);
    p->open = p->configured = 0;
}

static void xhci_reset_pipe(struct usb_pipe *p)
{
    struct usbdev *d = (struct usbdev *)p->dev;
    struct xhci *x = p->dev->hc->priv;
    struct streams *s = d->streams[p - p->dev->pipe];
    if (!s) { reset_endpoint(x, d, p->dci, &d->pring[p - p->dev->pipe]); return; }
    command(x, 0, TRB_TYPE(T_RESET_EP) | ((uint32_t)p->dci << 16) | ((uint32_t)d->slot << 24), 0);
    for (uint32_t k = 1; k < SSTREAMS; k++) {                              /* every stream continues after what was queued: the Set TR Dequeue Pointer command names the stream in bits 31:16 of its status */
        struct ring *r = &s->ring[k];
        mutex_lock(&x->cmd_mx);
        x->cmd_done_ptr = 0;
        paddr_t cp = ring_push(&x->cmd, ring_enq_phys(r) | r->cycle | (1u << 1), k << 16, TRB_TYPE(T_SET_TR_DEQ) | ((uint32_t)p->dci << 16) | ((uint32_t)d->slot << 24));
        ring_doorbell(x, 0, 0);
        for (int w = 0; w < 1000 && x->cmd_done_ptr != cp; w++) { process_events(x); sleep_ms(1); }
        mutex_unlock(&x->cmd_mx);
    }
}

static void xhci_poll(struct usb_hc *hc) { process_events(hc->priv); }

static const struct usb_hc_ops xhci_ops = {
    .poll = xhci_poll,
    .control = xhci_control, .pipe_open = xhci_pipe_open, .commit = xhci_commit,
    .submit = xhci_submit, .reset_pipe = xhci_reset_pipe, .isoch = xhci_isoch, .pipe_close = xhci_pipe_close, .kick = xhci_kick,
    .pipe_streams = xhci_pipe_streams, .submit_stream = xhci_submit_stream,
};

/* ---- enumeration --------------------------------------------------------------------------- */
static uint16_t ep0_default_maxpkt(uint32_t speed)
{
    switch (speed) {
    case 2: return 8;            /* low speed */
    case 1: return 8;            /* full speed: 8 until the device descriptor says otherwise */
    case 3: return 64;           /* high speed */
    default: return 512;         /* SuperSpeed and up */
    }
}

static uint8_t int_interval(uint32_t speed, uint8_t binterval)
{
    if (speed == 1 || speed == 2) {               /* bInterval in 1 ms frames -> 125 us exponent */
        uint32_t frames = binterval ? binterval : 1, e = 3;
        while (e < 10 && (1u << (e + 1)) <= frames * 8) e++;
        return (uint8_t)e;
    }
    uint8_t e = binterval ? (uint8_t)(binterval - 1) : 0;
    return e > 15 ? 15 : e;
}

static void slot_ctx_fill(struct xhci *x, struct usbdev *d, uint32_t ctx_entries)
{
    uint32_t *s = ictx(x, 1);
    s[0] = (d->route & 0xFFFFF) | ((uint32_t)d->speed << 20) | (d->is_hub ? 1u << 26 : 0) | (ctx_entries << 27);
    s[1] = ((uint32_t)(d->port + 1) << 16) | (d->is_hub ? (uint32_t)d->nports << 24 : 0);
    s[2] = (uint32_t)d->tt_slot | ((uint32_t)d->tt_port << 8) | (d->is_hub ? (uint32_t)d->ttt << 16 : 0);
}

static void dev_free(struct xhci *x, struct usbdev *d)
{
    d->u.gone = 1;                                    /* storage I/O and control calls from other threads fail at once ... */
    while (__atomic_load_n(&d->u.busy, __ATOMIC_SEQ_CST)) sleep_ms(1);     /* ... and we wait until they have left */
    for (int p = 1; p <= MAX_HUB_PORTS; p++)          /* a hub takes everything behind it along */
        if (d->child[p]) { dev_free(x, d->child[p]); d->child[p] = 0; }
    if (d->slot) {
        command(x, 0, TRB_TYPE(T_DISABLE_SLOT) | ((uint32_t)d->slot << 24), 0);
        x->dcbaa[d->slot] = 0;
    }
    if (d->outctx) dma_free(d->outctx, 4096);
    if (d->ep0.t) dma_free(d->ep0.t, 4096);
    if (d->ctrlbuf) dma_free(d->ctrlbuf, 4096);
    usb_unbind(&d->u);
    for (int i = 0; i < USB_MAX_PIPES; i++) { if (d->pring[i].t) dma_free(d->pring[i].t, 4096); streams_free(d, i); }
    if (d->hubring.t) dma_free(d->hubring.t, 4096);
    if (d->u.cfg) kfree(d->u.cfg);
    memset(d, 0, sizeof *d);
}

static int hub_setup(struct xhci *x, struct usbdev *d, uint8_t config_value, uint16_t total);

/* Enumerates the device on a root port (parent 0) or on port pport of hub parent. Returns it, or 0 on failure. */
static struct usbdev *enumerate(struct xhci *x, struct usbdev *parent, uint32_t pport, uint32_t port, uint32_t speed)
{
    struct usbdev *d = 0;
    for (int i = 0; i < MAX_DEVS; i++) if (!x->dev[i].used) { d = &x->dev[i]; break; }
    if (!d) { kprintf("NTOS: usb: too many devices\n"); return 0; }
    memset(d, 0, sizeof *d);
    d->used = 1;
    d->port = (uint8_t)port;
    d->speed = (uint8_t)speed;
    d->u.hc = &x->hc;
    d->u.port = (uint8_t)port;
    d->u.speed = (uint8_t)speed;
    if (parent) {
        d->parent = parent;
        d->parent_port = (uint8_t)pport;
        d->tier = (uint8_t)(parent->tier + 1);
        d->u.tier = d->tier;
        d->route = parent->route | (pport << (4 * parent->tier));
        if ((speed == 1 || speed == 2) && parent->speed == 3) { d->tt_slot = parent->slot; d->tt_port = (uint8_t)pport; }
        else { d->tt_slot = parent->tt_slot; d->tt_port = parent->tt_port; }
    }

    uint32_t slot = 0;
    int cc = command(x, 0, TRB_TYPE(T_ENABLE_SLOT), &slot);
    if (cc != CC_SUCCESS || !slot) { kprintf("NTOS: usb: port %u: enable slot failed (%d)\n", port + 1, cc); goto fail; }
    d->slot = (uint8_t)slot;
    d->outctx = dma_alloc(4096, 64, &d->outctx_phys);
    d->ctrlbuf = dma_alloc(4096, 64, &d->ctrlbuf_phys);
    if (!d->outctx || !d->ctrlbuf || ring_init(&d->ep0)) goto fail;
    x->dcbaa[slot] = d->outctx_phys;

    /* Address Device: slot + EP0 */
    d->ep0_maxpkt = ep0_default_maxpkt(speed);
    ictx_clear(x);
    ictx(x, 0)[1] = 0x3;                          /* add A0 (slot) + A1 (EP0) */
    slot_ctx_fill(x, d, 1);
    uint32_t *ep0 = ictx(x, 2);
    ep0[1] = (3u << 1) | (4u << 3) | ((uint32_t)d->ep0_maxpkt << 16);   /* CErr 3, control EP */
    ep0[2] = (uint32_t)d->ep0.phys | 1;
    ep0[3] = (uint32_t)(d->ep0.phys >> 32);
    ep0[4] = 8;
    cc = command(x, x->inctx_phys, TRB_TYPE(T_ADDRESS_DEV) | (slot << 24), 0);
    if (cc != CC_SUCCESS) { kprintf("NTOS: usb: port %u: address device failed (%d)\n", port + 1, cc); goto fail; }

    /* device descriptor: first 8 bytes for bMaxPacketSize0 */
    if (control(x, d, 0x80, 6, 0x0100, 0, 8) < 0) { kprintf("NTOS: usb: port %u: no device descriptor\n", port + 1); goto fail; }
    uint16_t mps = speed >= 4 ? (uint16_t)(1u << d->ctrlbuf[7]) : d->ctrlbuf[7];
    if (mps && mps != d->ep0_maxpkt) {
        d->ep0_maxpkt = mps;
        ictx_clear(x);
        ictx(x, 0)[1] = 0x2;                      /* evaluate EP0 */
        ictx(x, 2)[1] = (3u << 1) | (4u << 3) | ((uint32_t)mps << 16);
        command(x, x->inctx_phys, TRB_TYPE(T_EVAL_CTX) | (slot << 24), 0);
    }
    if (control(x, d, 0x80, 6, 0x0100, 0, 18) < 0) goto fail;
    uint8_t dev_class = d->ctrlbuf[4];
    uint16_t vid = (uint16_t)(d->ctrlbuf[8] | d->ctrlbuf[9] << 8), pid = (uint16_t)(d->ctrlbuf[10] | d->ctrlbuf[11] << 8);
    d->u.vid = vid;
    d->u.pid = pid;

    uint8_t ncfg = d->ctrlbuf[17];

    /* configuration descriptor; with several configurations prefer one that has a CDC-ECM interface (class 2, sub 6) */
    uint16_t total = 0;
    uint8_t config_value = 0;
    uint8_t pick = 0;
    for (uint8_t ci = 0; ci < (ncfg > 4 ? 4 : ncfg) || ci == 0; ci++) {
        if (control(x, d, 0x80, 6, (uint16_t)(0x0200 | ci), 0, 9) < 0) { if (ci == 0) goto fail; break; }
        uint16_t t = (uint16_t)(d->ctrlbuf[2] | d->ctrlbuf[3] << 8);
        if (t > 1024) t = 1024;
        if (control(x, d, 0x80, 6, (uint16_t)(0x0200 | ci), 0, t) < 0) { if (ci == 0) goto fail; break; }
        int ecm = 0, vendor_nic = usb_vendor_id_known(vid, pid);
        for (uint16_t o = 0; o + 9 <= t && d->ctrlbuf[o] >= 2; o = (uint16_t)(o + d->ctrlbuf[o])) {
            if (d->ctrlbuf[o + 1] != 4) continue;
            if (!vendor_nic && d->ctrlbuf[o + 5] == 2 && d->ctrlbuf[o + 6] == 6) ecm = 1;
            if (vendor_nic && d->ctrlbuf[o + 5] == 0xFF) ecm = 1;               /* a USB Ethernet chip with its own driver: its vendor-specific configuration (the CDC one is the fallback) */
        }
        if (ci == 0 || ecm) { pick = ci; if (ecm) break; }
    }
    if (control(x, d, 0x80, 6, (uint16_t)(0x0200 | pick), 0, 9) < 0) goto fail;
    total = (uint16_t)(d->ctrlbuf[2] | d->ctrlbuf[3] << 8);
    if (total > 1024) total = 1024;
    config_value = d->ctrlbuf[5];
    if (control(x, d, 0x80, 6, (uint16_t)(0x0200 | pick), 0, total) < 0) goto fail;

    if (dev_class == 9) {
        if (speed >= 4) { kprintf("NTOS: usb: port %u: USB 3 hub %04x:%04x, using its USB 2 side\n", port + 1, vid, pid); goto keep; }
        if (d->tier >= MAX_TIER) { kprintf("NTOS: usb: port %u: hub %04x:%04x too deep (tier %u)\n", port + 1, vid, pid, d->tier); goto keep; }
        if (hub_setup(x, d, config_value, total) < 0) goto fail;
        kprintf("NTOS: usb hub ok port=%u tier=%u dev=%04x:%04x ports=%u speed=%u\n", port + 1, d->tier, vid, pid, d->nports, speed);
        return d;
    }

    /* everything else goes to the class drivers */
    d->u.cfg = kzalloc(total);
    if (!d->u.cfg) goto fail;
    memcpy(d->u.cfg, d->ctrlbuf, total);
    d->u.cfg_len = total;
    d->u.cfg_value = config_value;
    if (control(x, d, 0x00, 9, config_value, 0, 0) < 0) { kprintf("NTOS: usb: port %u: set configuration failed\n", port + 1); goto fail; }
    int nb = usb_bind(&d->u);
    if (nb < 0) goto fail;
    if (!nb) kprintf("NTOS: usb: port %u: device %04x:%04x class %02x, no driver for it (ignored)\n", port + 1, vid, pid, dev_class);
    return d;

keep:                                             /* addressed but unused: keep the slot so we don't retry */
    return d;
fail:
    dev_free(x, d);
    return 0;
}

/* ---- hubs (USB 2.0) ------------------------------------------------------------------------ */
enum { HUB_PORT_CONNECTION = 0, HUB_PORT_RESET = 4, HUB_PORT_POWER = 8, HUB_C_PORT_CONNECTION = 16, HUB_C_PORT_RESET = 20 };

static int hub_feature(struct xhci *x, struct usbdev *h, uint8_t req, uint16_t feature, uint32_t port)
{
    return control(x, h, 0x23, req, feature, (uint16_t)port, 0);      /* 1 = CLEAR_FEATURE, 3 = SET_FEATURE */
}

static int hub_port_status(struct xhci *x, struct usbdev *h, uint32_t port, uint16_t *st, uint16_t *chg)
{
    if (control(x, h, 0xA3, 0, 0, (uint16_t)port, 4) < 0) return -1;
    *st = (uint16_t)(h->ctrlbuf[0] | h->ctrlbuf[1] << 8);
    *chg = (uint16_t)(h->ctrlbuf[2] | h->ctrlbuf[3] << 8);
    return 0;
}

/* After SET_CONFIGURATION: read the hub descriptor, tell the controller the slot is a hub, power the ports. */
static int hub_setup(struct xhci *x, struct usbdev *d, uint8_t config_value, uint16_t total)
{
    uint8_t ep_addr = 0, binterval = 0;
    uint16_t ep_mps = 0;
    for (uint32_t off = 0; off + 2 <= total; ) {                     /* the hub's status-change endpoint */
        uint8_t blen = d->ctrlbuf[off], btype = d->ctrlbuf[off + 1];
        if (blen < 2 || off + blen > total) break;
        const uint8_t *b = &d->ctrlbuf[off];
        if (btype == 5 && blen >= 7 && (b[2] & 0x80) && (b[3] & 3) == 3 && !ep_addr) {
            ep_addr = b[2]; ep_mps = (uint16_t)((b[4] | b[5] << 8) & 0x7FF); binterval = b[6];
        }
        off += blen;
    }
    if (control(x, d, 0x00, 9, config_value, 0, 0) < 0) { kprintf("NTOS: usb: port %u: hub set configuration failed\n", d->port + 1); return -1; }
    if (control(x, d, 0xA0, 6, 0x2900, 0, 9) < 7) { kprintf("NTOS: usb: port %u: no hub descriptor\n", d->port + 1); return -1; }
    uint8_t n = d->ctrlbuf[2], pwr = d->ctrlbuf[5];
    uint16_t chars = (uint16_t)(d->ctrlbuf[3] | d->ctrlbuf[4] << 8);
    d->is_hub = 1;
    d->nports = n > MAX_HUB_PORTS ? MAX_HUB_PORTS : n;
    d->ttt = (uint8_t)((chars >> 5) & 3);

    /* Configure Endpoint with the slot context's Hub fields set (Evaluate Context cannot change them) */
    ictx_clear(x);
    uint32_t add = 1, max_dci = 1;
    if (ep_addr && ring_init(&d->hubring) == 0) {
        uint32_t dci = (ep_addr & 0xF) * 2u + 1u;
        uint32_t *ep = ictx(x, (int)dci + 1);
        if (!ep_mps) ep_mps = 1;
        ep[0] = (uint32_t)int_interval(d->speed, binterval) << 16;
        ep[1] = (3u << 1) | (7u << 3) | ((uint32_t)ep_mps << 16);
        ep[2] = (uint32_t)d->hubring.phys | 1;
        ep[3] = (uint32_t)(d->hubring.phys >> 32);
        ep[4] = ep_mps | ((uint32_t)ep_mps << 16);
        add |= 1u << dci;
        max_dci = dci;
    }
    ictx(x, 0)[1] = add;
    slot_ctx_fill(x, d, max_dci);
    int cc = command(x, x->inctx_phys, TRB_TYPE(T_CONFIG_EP) | ((uint32_t)d->slot << 24), 0);
    if (cc != CC_SUCCESS) { kprintf("NTOS: usb: port %u: hub configure endpoint failed (%d)\n", d->port + 1, cc); return -1; }

    for (uint32_t p = 1; p <= d->nports; p++) hub_feature(x, d, 3, HUB_PORT_POWER, p);
    sleep_ms(pwr * 2u > 100 ? pwr * 2u : 100);                       /* bPwrOn2PwrGood is in 2 ms units */
    return 0;
}

static void hub_scan(struct xhci *x, struct usbdev *h)
{
    for (uint32_t p = 1; p <= h->nports; p++) {
        uint16_t st, chg;
        if (hub_port_status(x, h, p, &st, &chg) < 0) return;          /* hub going away: its parent will notice */
        if (chg & 1) hub_feature(x, h, 1, HUB_C_PORT_CONNECTION, p);
        struct usbdev *c = h->child[p];
        if (!(st & 1)) {
            if (c) {
                kprintf("NTOS: usb: port %u: device removed from hub port %u\n", h->port + 1, p);
                dev_free(x, c);
                h->child[p] = 0;
            }
            h->child_fail[p] = 0;
            continue;
        }
        if (c && !(chg & 1)) {                                         /* bound and not re-plugged */
            if (c->is_hub) hub_scan(x, c);
            continue;
        }
        if (c) { dev_free(x, c); h->child[p] = 0; }                     /* replugged between two scans */
        if (h->child_fail[p] >= 3) continue;
        sleep_ms(100);                                                  /* connect debounce */
        hub_feature(x, h, 3, HUB_PORT_RESET, p);
        int done = 0;
        for (int i = 0; i < 50 && !done; i++) {
            sleep_ms(10);
            if (hub_port_status(x, h, p, &st, &chg) == 0 && (chg & (1u << 4))) done = 1;
        }
        hub_feature(x, h, 1, HUB_C_PORT_RESET, p);
        sleep_ms(10);                                                   /* reset recovery */
        if (!done || hub_port_status(x, h, p, &st, &chg) < 0 || !(st & 2)) {
            if (++h->child_fail[p] == 3) kprintf("NTOS: usb: hub port %u: reset failed, giving up until re-plugged\n", p);
            continue;
        }
        uint32_t speed = (st & (1u << 9)) ? 2 : (st & (1u << 10)) ? 3 : 1;   /* low / high / full */
        c = enumerate(x, h, p, h->port, speed);
        if (c) h->child[p] = c;
        else if (++h->child_fail[p] == 3) kprintf("NTOS: usb: hub port %u: giving up on this device until it is re-plugged\n", p);
    }
}

/* ---- ports --------------------------------------------------------------------------------- */
static uint32_t portsc_keep(uint32_t v) { return v & ~(PORT_PED | PORT_RW1C); }

static void scan_ports(struct xhci *x)
{
    for (uint32_t p = 0; p < x->max_ports && p < MAX_PORTS; p++) {
        uint32_t v = rd(x->op, OP_PORTSC(p));
        if (v & PORT_CSC) wr(x->op, OP_PORTSC(p), portsc_keep(v) | PORT_CSC);
        int connected = (v & PORT_CCS) != 0;
        struct usbdev *d = x->port_dev[p];
        if (!connected) {
            if (d) {
                kprintf("NTOS: usb: port %u: device removed\n", p + 1);
                dev_free(x, d);
                x->port_dev[p] = 0;
            }
            x->port_fail[p] = 0;
            continue;
        }
        if (d || x->port_fail[p] >= 3) continue;   /* bound, or gave up until it is re-plugged */
        if (!(v & PORT_PED)) {                    /* USB2 ports need a reset to enable; USB3 ports train on their own */
            wr(x->op, OP_PORTSC(p), portsc_keep(v) | PORT_PR);
            for (int i = 0; i < 100; i++) {
                v = rd(x->op, OP_PORTSC(p));
                if (v & PORT_PRC) break;
                sleep_ms(2);
            }
            wr(x->op, OP_PORTSC(p), portsc_keep(v) | PORT_PRC);
            sleep_ms(10);                         /* reset recovery */
            v = rd(x->op, OP_PORTSC(p));
            if (!(v & PORT_PED)) continue;        /* retry on the next scan */
        }
        x->port_dev[p] = enumerate(x, 0, 0, p, PORT_SPEED(v));
        if (!x->port_dev[p] && ++x->port_fail[p] == 3)
            kprintf("NTOS: usb: port %u: giving up on this device until it is re-plugged\n", p + 1);
    }
    for (uint32_t p = 0; p < x->max_ports && p < MAX_PORTS; p++)
        if (x->port_dev[p] && x->port_dev[p]->is_hub) hub_scan(x, x->port_dev[p]);
}

static struct xhci *xhci_list[4];
static int nxhci;

/* 1 while a controller is still looking at its ports for the first time (a stick may be about to show up as a block device) */
int ehci_probing(void);
int usb_probing(void)
{
    for (int i = 0; i < nxhci; i++) if (xhci_list[i]->scans < 3) return 1;
    return ehci_probing();
}

static void xhci_thread(void *arg)
{
    struct xhci *x = arg;
    sleep_ms(50);                                 /* let ports settle after power-on */
    uint64_t next_scan = 0;
    for (;;) {
        process_events(x);
        uint64_t now = time_ms();
        if (now >= next_scan) { scan_ports(x); next_scan = now + 250; if (x->scans < 3) x->scans++; }
        usb_hid_poll();
        sleep_ms(2);
    }
}

/* ---- bring-up ------------------------------------------------------------------------------ */
static void legacy_handoff(struct xhci *x)
{
    uint32_t off = (rd(x->cap, CAP_HCCPARAMS1) >> 16) << 2;
    for (int guard = 0; off && guard < 64; guard++) {
        uint32_t v = rd(x->cap, off);
        if ((v & 0xFF) == 1) {                    /* USB Legacy Support */
            if (v & (1u << 16)) {
                wr(x->cap, off, v | (1u << 24));  /* OS owned */
                if (wait_bits(x->cap, off, (1u << 16), 0, 1000))
                    kprintf("NTOS: usb: firmware did not release the controller, taking it anyway\n");
            }
            uint32_t ctl = rd(x->cap, off + 4);
            wr(x->cap, off + 4, (ctl & ~0x0000E011u) | 0xE0000000u);   /* SMIs off, clear status */
            return;
        }
        uint32_t next = (v >> 8) & 0xFF;
        if (!next) break;
        off += next << 2;
    }
}

static int xhci_start(struct xhci *x)
{
    legacy_handoff(x);
    if (!(rd(x->op, OP_USBSTS) & STS_HCH)) {
        wr(x->op, OP_USBCMD, rd(x->op, OP_USBCMD) & ~CMD_RS);
        if (wait_bits(x->op, OP_USBSTS, STS_HCH, STS_HCH, 100)) return -1;
    }
    wr(x->op, OP_USBCMD, CMD_HCRST);
    udelay(1000);
    if (wait_bits(x->op, OP_USBCMD, CMD_HCRST, 0, 1000)) return -2;
    if (wait_bits(x->op, OP_USBSTS, STS_CNR, 0, 1000)) return -3;

    uint32_t hcs1 = rd(x->cap, CAP_HCSPARAMS1), hcs2 = rd(x->cap, CAP_HCSPARAMS2);
    x->max_slots = hcs1 & 0xFF;
    if (x->max_slots > 64) x->max_slots = 64;
    x->max_ports = hcs1 >> 24;
    x->ctx_size = (rd(x->cap, CAP_HCCPARAMS1) & (1u << 2)) ? 64 : 32;
    wr(x->op, OP_CONFIG, (rd(x->op, OP_CONFIG) & ~0xFFu) | x->max_slots);

    x->dcbaa = dma_alloc(4096, 64, &x->dcbaa_phys);
    x->inctx = dma_alloc(4096, 64, &x->inctx_phys);
    x->evt = dma_alloc(4096, 64, &x->evt_phys);
    x->erst = dma_alloc(4096, 64, &x->erst_phys);
    if (!x->dcbaa || !x->inctx || !x->evt || !x->erst || ring_init(&x->cmd)) return -4;

    uint32_t nsp = ((hcs2 >> 27) & 0x1F) | (((hcs2 >> 21) & 0x1F) << 5);
    if (nsp) {
        paddr_t arr_phys;
        uint64_t *arr = dma_alloc(4096, 64, &arr_phys);
        if (!arr || nsp > 512) return -5;
        for (uint32_t i = 0; i < nsp; i++) {
            paddr_t pp;
            if (!dma_alloc(4096, 4096, &pp)) return -5;
            arr[i] = pp;
        }
        x->dcbaa[0] = arr_phys;
    }
    wr64(x->op, OP_DCBAAP, x->dcbaa_phys);
    wr64(x->op, OP_CRCR, x->cmd.phys | 1);

    x->erst[0] = x->evt_phys;
    x->erst[1] = RING_TRBS;                       /* segment size (low dword), rest reserved */
    x->evt_deq = 0;
    x->evt_cycle = 1;
    volatile uint8_t *ir = x->rt + IR0;
    wr(ir, IR_ERSTSZ, 1);
    wr64(ir, IR_ERDP, x->evt_phys);
    wr64(ir, IR_ERSTBA, x->erst_phys);
    wr(ir, IR_IMOD, 0);
    wr(ir, IR_IMAN, 1);                           /* clear pending, interrupts stay off: we poll */

    for (uint32_t p = 0; p < x->max_ports; p++) {   /* power every port */
        uint32_t v = rd(x->op, OP_PORTSC(p));
        if (!(v & PORT_PP)) wr(x->op, OP_PORTSC(p), portsc_keep(v) | PORT_PP);
    }
    wr(x->op, OP_USBCMD, CMD_RS);
    if (wait_bits(x->op, OP_USBSTS, STS_HCH, 0, 100)) return -6;
    return 0;
}

/* Intel 7/8/9-series PCHs power up with their USB 2.0 ports routed to EHCI (and SuperSpeed off): hand every
 * port the firmware allows to xHCI, as Linux does. The masks say which ports may be switched. */
static void intel_route_ports(struct ntos_pci_dev *pd)
{
    static const uint16_t ids[] = { 0x1E31, 0x8C31, 0x9C31, 0x8CB1, 0x9CB1 };
    if (pd->vendor != 0x8086) return;
    int match = 0;
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++) if (pd->device == ids[i]) match = 1;
    if (!match) return;
    uint32_t ss = pci_read32(pd, 0xDC), hs = pci_read32(pd, 0xD4);   /* USB3PRM, USB2PRM */
    pci_write32(pd, 0xD8, ss);                                          /* USB3_PSSEN */
    pci_write32(pd, 0xD0, hs);                                          /* XUSB2PR */
    kprintf("NTOS: usb: intel %04x: USB 2.0 ports routed to xHCI (mask %x), SuperSpeed %x\n", pd->device, hs, ss);
}

static int xhci_probe(struct ntos_pci_dev *pd)
{
    if (pd->bar_is_io[0] || !pd->bar[0]) return -NTOS_EINVAL;
    intel_route_ports(pd);
    struct xhci *x = kzalloc(sizeof *x);
    if (!x) return -NTOS_ENOMEM;
    x->pci = pd;
    x->hc.ops = &xhci_ops;
    x->hc.priv = x;
    usb_core_init();
    pci_write32(pd, 0x04, pci_read32(pd, 0x04) | 0x6);   /* memory space + bus master */
    pci_enable_bus_master(pd);
    size_t sz = pd->bar_size[0] ? pd->bar_size[0] : 0x10000;
    x->cap = mmio_map(pd->bar[0], sz);
    if (!x->cap) { kfree(x); return -NTOS_ENOMEM; }
    x->op = x->cap + (rd(x->cap, CAP_CAPLENGTH) & 0xFF);
    x->rt = x->cap + (rd(x->cap, CAP_RTSOFF) & ~0x1Fu);
    x->db = x->cap + (rd(x->cap, CAP_DBOFF) & ~0x3u);
    int r = xhci_start(x);
    if (r) {
        kprintf("NTOS: usb: xhci %02x:%02x.%u start failed (%d)\n", pd->bus, pd->slot, pd->func, r);
        return -NTOS_EIO;                         /* memory deliberately leaked: controller state unknown */
    }
    pd->driver_data = x;
    kprintf("NTOS: usb xhci ok %02x:%02x.%u ports=%u slots=%u ctx=%u\n",
            pd->bus, pd->slot, pd->func, x->max_ports, x->max_slots, x->ctx_size);
    if (nxhci < 4) xhci_list[nxhci++] = x;
    thread_create("xhci", xhci_thread, x);
    return 0;
}

static const struct ntos_pci_id xhci_ids[] = {
    { 0, 0, 0x0C, 0x03, 0x30, 1 },                /* serial bus / USB / xHCI */
    { 0, 0, 0, 0, 0, 0 },
};

static const struct ntos_driver xhci_driver = { "xhci", xhci_ids, xhci_probe, 0 };
NTOS_DRIVER(xhci_driver);
