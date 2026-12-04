/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * xHCI (USB 3.x host controller) driver + USB HID boot-protocol keyboard/mouse.
 *
 * Scope: boot-protocol HID keyboards and mice (including composite receivers
 * with several HID interfaces), on root ports or behind USB 2.0 hubs (up to
 * 5 tiers; front-panel ports and monitors usually sit behind one). Hub ports
 * are polled over control transfers like the root ports, so the hub's
 * interrupt endpoint is configured but never used. A USB 3 hub also exposes a
 * USB 2 hub on the companion port, which is where HID devices appear; its
 * SuperSpeed side is left alone. Hot-plug and unplug are handled.
 * Intel 7/8/9-series chipsets route their USB 2.0 ports to EHCI until the OS
 * switches them: probe() does that, as there is no EHCI driver.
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
#include "hid.h"
#include "../input.h"
#include "../blk.h"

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
#define TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3F)

enum {
    T_NORMAL = 1, T_SETUP = 2, T_DATA = 3, T_STATUS = 4, T_LINK = 6,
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
#define MAX_HID_IF  3
#define MAX_DEVS    32
#define MAX_PORTS   32
#define MAX_HUB_PORTS 15                          /* a route-string nibble */
#define MAX_TIER    5

enum { HID_KBD = 1, HID_MOUSE = 2, HID_GEN = 3 };    /* HID_GEN: no boot protocol, only the report descriptor says what it is */

struct hid_if {
    uint8_t     kind, iface, dci, ep_addr;
    uint16_t    maxpkt;
    struct ring ring;
    uint8_t    *buf;                              /* report buffer (DMA) */
    paddr_t     buf_phys;
    uint8_t     prev[8];
    uint8_t     errors;
    uint8_t     use_desc;                         /* 1 = reports are decoded with the parsed report descriptor (kernel/usb/hid.c) */
    uint16_t    rlen;                             /* report descriptor length from the HID descriptor */
    struct hid_desc desc;
    struct hid_state hs;
};

struct msc_if;

struct usbdev {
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
    int         nhid;
    struct hid_if hid[MAX_HID_IF];
    struct msc_if *msc;                           /* mass storage interface (Bulk-Only Transport), or 0 */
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
    volatile uint32_t scans;                      /* completed port scans (usb_probing) */
    ntos_spinlock evlock;                         /* the event ring: the xhci thread and storage I/O both poll it */
    struct mutex cmd_mx;                          /* one command ring user at a time */
    struct usbdev *port_dev[MAX_PORTS];
    uint8_t     port_fail[MAX_PORTS];             /* failed enumerations since connect */
    /* keyboard repeat */
    uint8_t     rep_usage;
    uint64_t    rep_next;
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
static void hid_transfer_done(struct xhci *x, struct usbdev *d, struct hid_if *h, uint32_t cc, uint32_t len);

static struct usbdev *dev_by_slot(struct xhci *x, uint32_t slot)
{
    for (int i = 0; i < MAX_DEVS; i++)
        if (x->dev[i].used && x->dev[i].slot == slot) return &x->dev[i];
    return 0;
}

static void msc_event(struct msc_if *m, uint32_t dci, uint32_t cc, uint32_t resid, uint64_t ptr);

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
                for (int i = 0; i < d->nhid; i++)
                    if (d->hid[i].dci == dci) {
                        uint32_t len = residual <= d->hid[i].maxpkt ? d->hid[i].maxpkt - residual : 0;
                        hid_transfer_done(x, d, &d->hid[i], cc, len);
                    }
                if (d->msc) msc_event(d->msc, dci, cc, residual, e->param);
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

/* ---- USB mass storage: Bulk-Only Transport + SCSI (sticks, card readers) -------------------- */
/* One interface class 08 / subclass 06 / protocol 50 per device, LUN 0, 512-byte blocks only. Registered as a block device
 * ("usb0", ...) once TEST UNIT READY and READ CAPACITY(10) succeed. All transfers go through one 64 KiB-aligned DMA buffer
 * (CBW/CSW at the start, up to 32 KiB of data behind them), serialised by m->mx. I/O runs in the caller's thread and polls
 * the event ring itself (process_events is locked, so it can run next to the xhci thread). Unplugging sets m->gone first:
 * every wait notices within a millisecond and fails, and dev_free() waits for the mutex before it frees anything. */
#define MSC_MAX     8
#define MSC_DATA    (32 * 1024)
#define MSC_DATA_OFF 4096
#define MSC_CBW_SIG 0x43425355u
#define MSC_CSW_SIG 0x53425355u

struct msc_if {
    int          used;
    volatile int gone;
    struct mutex mx;
    struct xhci *x;
    struct usbdev *d;
    struct blkdev blk;
    struct ring  in, out;
    uint8_t      iface, in_addr, out_addr, in_dci, out_dci;
    uint16_t     in_mps, out_mps;
    uint8_t     *buf;  paddr_t buf_phys;
    uint32_t     tag;
    volatile uint64_t done_ptr[2];                /* [0] = bulk IN, [1] = bulk OUT: TRB that completed last */
    volatile uint32_t done_cc[2], done_resid[2];
};
static struct msc_if msc_pool[MSC_MAX];

static void msc_event(struct msc_if *m, uint32_t dci, uint32_t cc, uint32_t resid, uint64_t ptr)
{
    int k = dci == m->in_dci ? 0 : dci == m->out_dci ? 1 : -1;
    if (k < 0) return;
    m->done_cc[k] = cc;
    m->done_resid[k] = resid;
    barrier();
    m->done_ptr[k] = ptr;
}

/* one bulk transfer (single TRB, buffer inside the DMA page). 0 = ok, *actual = bytes moved; -1 error/timeout, -2 gone, -3 stall (endpoint recovered) */
static int msc_bulk(struct msc_if *m, int out, paddr_t buf, uint32_t len, uint32_t *actual, uint32_t timeout_ms)
{
    struct xhci *x = m->x;
    int k = out ? 1 : 0;
    struct ring *r = out ? &m->out : &m->in;
    uint32_t dci = out ? m->out_dci : m->in_dci;
    if (m->gone) return -2;
    m->done_ptr[k] = 0;
    paddr_t p = ring_push(r, buf, len, TRB_TYPE(T_NORMAL) | TRB_IOC);
    ring_doorbell(x, m->d->slot, dci);
    uint64_t t0 = time_ms();
    for (;;) {
        process_events(x);
        if (m->done_ptr[k] == p) break;
        if (m->gone) return -2;
        uint64_t dt = time_ms() - t0;
        if (dt > timeout_ms) {
            kprintf("NTOS: usb storage: transfer timed out\n");
            return -1;
        }
        if (dt < 3) udelay(30); else sleep_ms(1);
    }
    uint32_t cc = m->done_cc[k], resid = m->done_resid[k];
    if (cc == CC_SUCCESS || cc == CC_SHORT) {
        if (actual) *actual = resid <= len ? len - resid : 0;
        return 0;
    }
    if (cc == CC_STALL) {
        reset_endpoint(x, m->d, dci, r);
        control(x, m->d, 0x02, 1, 0, out ? m->out_addr : m->in_addr, 0);        /* CLEAR_FEATURE(ENDPOINT_HALT) */
        return -3;
    }
    return -1;
}

static void msc_reset_recovery(struct msc_if *m)
{
    struct xhci *x = m->x;
    if (m->gone) return;
    control(x, m->d, 0x21, 0xFF, 0, m->iface, 0);                                /* Bulk-Only Mass Storage Reset */
    reset_endpoint(x, m->d, m->in_dci, &m->in);
    control(x, m->d, 0x02, 1, 0, m->in_addr, 0);
    reset_endpoint(x, m->d, m->out_dci, &m->out);
    control(x, m->d, 0x02, 1, 0, m->out_addr, 0);
}

/* One SCSI command. data points into the DMA buffer at MSC_DATA_OFF (dir_in: device -> host). Returns 0 = good, 1 = command
 * failed (CHECK CONDITION: ask for sense), <0 = transport error. */
static int msc_cmd(struct msc_if *m, const uint8_t *cdb, uint8_t cdblen, int dir_in, uint32_t len, uint32_t *got)
{
    uint8_t *cbw = m->buf, *csw = m->buf + 64;
    uint32_t n = 0;
    memset(cbw, 0, 31);
    uint32_t tag = ++m->tag;
    cbw[0] = 'U'; cbw[1] = 'S'; cbw[2] = 'B'; cbw[3] = 'C';
    cbw[4] = (uint8_t)tag; cbw[5] = (uint8_t)(tag >> 8); cbw[6] = (uint8_t)(tag >> 16); cbw[7] = (uint8_t)(tag >> 24);
    cbw[8] = (uint8_t)len; cbw[9] = (uint8_t)(len >> 8); cbw[10] = (uint8_t)(len >> 16); cbw[11] = (uint8_t)(len >> 24);
    cbw[12] = dir_in ? 0x80 : 0;
    cbw[13] = 0;                                                                 /* LUN 0 */
    cbw[14] = cdblen;
    memcpy(cbw + 15, cdb, cdblen);
    int r = msc_bulk(m, 1, m->buf_phys, 31, 0, 2000);
    if (r == -2) return -2;
    if (r) { msc_reset_recovery(m); return -1; }
    if (len) {
        r = msc_bulk(m, !dir_in, m->buf_phys + MSC_DATA_OFF, len, &n, 8000);
        if (r == -2) return -2;
        if (r == -1) { msc_reset_recovery(m); return -1; }
        /* -3: stalled and cleared; the status below tells what happened */
    }
    if (got) *got = n;
    r = msc_bulk(m, 0, m->buf_phys + 64, 13, 0, 2000);
    if (r == -3) r = msc_bulk(m, 0, m->buf_phys + 64, 13, 0, 2000);              /* one retry after clearing a stall */
    if (r == -2) return -2;
    if (r) { msc_reset_recovery(m); return -1; }
    uint32_t sig = csw[0] | csw[1] << 8 | csw[2] << 16 | (uint32_t)csw[3] << 24;
    uint32_t ctag = csw[4] | csw[5] << 8 | csw[6] << 16 | (uint32_t)csw[7] << 24;
    if (sig != MSC_CSW_SIG || ctag != tag || csw[12] > 2) { msc_reset_recovery(m); return -1; }
    if (csw[12] == 2) { msc_reset_recovery(m); return -1; }                      /* phase error */
    return csw[12];
}

static int msc_request_sense(struct msc_if *m, uint8_t *key, uint8_t *asc)
{
    static const uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    uint32_t n = 0;
    int r = msc_cmd(m, cdb, 6, 1, 18, &n);
    if (r < 0) return r;
    if (key) *key = n > 2 ? m->buf[MSC_DATA_OFF + 2] & 0xF : 0;
    if (asc) *asc = n > 12 ? m->buf[MSC_DATA_OFF + 12] : 0;
    return 0;
}

static int msc_rw(struct blkdev *b, uint64_t lba, uint32_t n, void *buf, int write)
{
    struct msc_if *m = b->drv;
    uint8_t *p = buf;
    mutex_lock(&m->mx);
    int rc = 0;
    while (n && !rc) {
        uint32_t c = n > MSC_DATA / 512 ? MSC_DATA / 512 : n;
        uint8_t cdb[10] = { write ? 0x2A : 0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba, 0,
                            (uint8_t)(c >> 8), (uint8_t)c, 0 };
        int r = -1;
        for (int tries = 0; tries < 3 && r; tries++) {
            if (m->gone) { rc = -1; break; }
            if (write) memcpy(m->buf + MSC_DATA_OFF, p, (size_t)c * 512);
            uint32_t got = 0;
            r = msc_cmd(m, cdb, 10, !write, c * 512, &got);
            if (r == 0 && got != c * 512) r = -1;
            if (r == 1) { msc_request_sense(m, 0, 0); r = -1; }                  /* clear the condition, then try again */
            if (r == -2) { rc = -1; break; }
        }
        if (rc || r) { rc = -1; break; }
        if (!write) memcpy(p, m->buf + MSC_DATA_OFF, (size_t)c * 512);
        p += (size_t)c * 512; lba += c; n -= c;
    }
    mutex_unlock(&m->mx);
    return rc;
}

static int msc_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf) { return msc_rw(b, lba, n, buf, 0); }
static int msc_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf) { return msc_rw(b, lba, n, (void *)(uintptr_t)buf, 1); }

static int msc_flush(struct blkdev *b)
{
    struct msc_if *m = b->drv;
    static const uint8_t cdb[10] = { 0x35 };                                     /* SYNCHRONIZE CACHE(10): whole medium */
    mutex_lock(&m->mx);
    int r = m->gone ? -2 : msc_cmd(m, cdb, 10, 0, 0, 0);
    if (r == 1) { msc_request_sense(m, 0, 0); r = 0; }                           /* "not supported": the stick has no cache to flush */
    mutex_unlock(&m->mx);
    return r < 0 ? -1 : 0;
}

/* Bring-up after Configure Endpoint: wait for the medium, read its size, register the block device. */
static int msc_attach(struct xhci *x, struct usbdev *d, struct msc_if *m, uint32_t port, uint16_t vid, uint16_t pid)
{
    uint8_t key = 0, asc = 0;
    int ready = 0;
    (void)x;
    mutex_lock(&m->mx);
    for (int i = 0; i < 15 && !ready && !m->gone; i++) {
        static const uint8_t tur[6] = { 0 };
        int r = msc_cmd(m, tur, 6, 0, 0, 0);
        if (r == 0) { ready = 1; break; }
        if (r == 1) msc_request_sense(m, &key, &asc);
        else if (r == -2) break;
        sleep_ms(200);
    }
    uint64_t nsect = 0;
    uint32_t bsz = 0;
    if (ready) {
        static const uint8_t cap[10] = { 0x25 };
        uint32_t got = 0;
        if (msc_cmd(m, cap, 10, 1, 8, &got) == 0 && got == 8) {
            const uint8_t *c = m->buf + MSC_DATA_OFF;
            uint32_t last = (uint32_t)c[0] << 24 | c[1] << 16 | c[2] << 8 | c[3];
            bsz = (uint32_t)c[4] << 24 | c[5] << 16 | c[6] << 8 | c[7];
            nsect = (uint64_t)last + 1;
        }
    }
    mutex_unlock(&m->mx);
    if (!ready) { kprintf("NTOS: usb storage: port %u %04x:%04x: no medium (sense %x/%02x)\n", port + 1, vid, pid, key, asc); return -1; }
    if (bsz != 512 || !nsect) { kprintf("NTOS: usb storage: port %u %04x:%04x: block size %u not supported\n", port + 1, vid, pid, bsz); return -1; }
    m->blk.drv = m;
    m->blk.nsect = nsect;
    m->blk.removable = 1;
    m->blk.read = msc_read; m->blk.write = msc_write; m->blk.flush = msc_flush;
    int idx = (int)(m - msc_pool);
    m->blk.name[0] = 'u'; m->blk.name[1] = 's'; m->blk.name[2] = 'b'; m->blk.name[3] = (char)('0' + idx); m->blk.name[4] = 0;
    kprintf("NTOS: usb storage ok port=%u dev=%04x:%04x speed=%u%s\n", port + 1, vid, pid, d->speed, d->tier ? " (behind a hub)" : "");
    return blk_register(&m->blk);
}

/* On unplug (dev_free): stop new I/O, wait for the one in flight, free the DMA memory. The block device is unregistered; a mounted
 * volume keeps pointing at the structure (pinned: never reused), and its read/write/flush fail at once because m->gone is set. */
static void msc_detach(struct msc_if *m)
{
    m->gone = 1;
    mutex_lock(&m->mx);
    if (m->in.t) dma_free(m->in.t, 4096);
    if (m->out.t) dma_free(m->out.t, 4096);
    if (m->buf) dma_free(m->buf, 65536);
    m->in.t = m->out.t = 0; m->buf = 0; m->d = 0;
    mutex_unlock(&m->mx);
    if (m->blk.name[0]) {
        blk_unregister(&m->blk);
        kprintf("NTOS: usb storage: %s removed\n", m->blk.name);
    }
    if (!m->blk.pinned) m->used = 0;               /* no mounted volume points at it: the slot (and its name) can be reused */
}

static struct msc_if *msc_alloc(struct xhci *x, struct usbdev *d)
{
    for (int i = 0; i < MSC_MAX; i++)
        if (!msc_pool[i].used) {
            struct msc_if *m = &msc_pool[i];
            memset(m, 0, sizeof *m);
            m->used = 1;
            m->x = x; m->d = d;
            return m;
        }
    return 0;
}

/* ---- HID ----------------------------------------------------------------------------------- */
static void hid_queue(struct xhci *x, struct usbdev *d, struct hid_if *h)
{
    ring_push(&h->ring, h->buf_phys, h->maxpkt, TRB_TYPE(T_NORMAL) | TRB_IOC);
    ring_doorbell(x, d->slot, h->dci);
}

static int in_report(const uint8_t *r, uint8_t usage)
{
    for (int i = 2; i < 8; i++) if (r[i] == usage) return 1;
    return 0;
}

static void kbd_report(struct xhci *x, struct hid_if *h, const uint8_t *r, uint32_t len)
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
            if (x->rep_usage == h->prev[i]) x->rep_usage = 0;
        }
    for (int i = 2; i < 8; i++)
        if (r[i] >= 4 && !in_report(h->prev, r[i])) {
            input_key(r[i], 1);
            x->rep_usage = r[i];
            x->rep_next = time_ms() + 500;
        }
    memcpy(h->prev, r, 8);
}

static void mouse_report_usb(struct hid_if *h, const uint8_t *r, uint32_t len)
{
    if (len < 3) return;
    static int seen;
    if (!seen && (r[0] || r[1] || r[2])) { seen = 1; kprintf("NTOS: usb mouse input seen\n"); }
    int wheel = len >= 4 ? (int8_t)r[3] : 0;
    input_mouse_rel((int8_t)r[1], (int8_t)r[2], r[0] & 7, h->prev[0] & 7, wheel);
    h->prev[0] = r[0];
}

/* sinks for hid_report(): same input entry points as the boot-protocol paths */
static void hs_key(void *c, uint8_t u, int down)
{
    struct xhci *x = c;
    static int seen;
    if (!seen && down) { seen = 1; kprintf("NTOS: usb kbd input seen\n"); }
    input_key(u, down);
    if (down && u >= 4 && u < 0xE0) { x->rep_usage = u; x->rep_next = time_ms() + 500; }
    else if (!down && x->rep_usage == u) x->rep_usage = 0;
}

static void hs_rel(void *c, int dx, int dy, uint8_t b, uint8_t p, int wheel)
{
    static int seen;
    (void)c;
    if (!seen && (dx || dy || b)) { seen = 1; kprintf("NTOS: usb mouse input seen\n"); }
    input_mouse_rel(dx, dy, b & 7, p & 7, wheel);
}

static void hs_abs(void *c, int px, int py, uint8_t b, uint8_t p, int wheel)
{
    static int seen;
    (void)c;
    if (!seen) { seen = 1; kprintf("NTOS: usb tablet input seen\n"); }
    input_mouse_abs(px, py, b & 7, p & 7, wheel);
}

static void hid_transfer_done(struct xhci *x, struct usbdev *d, struct hid_if *h, uint32_t cc, uint32_t len)
{
    if (cc == CC_SUCCESS || cc == CC_SHORT) {
        h->errors = 0;
        if (h->use_desc) {
            struct hid_sink sink = { x, hs_key, hs_rel, hs_abs };
            hid_report(&h->desc, &h->hs, h->buf, len, &sink);
        } else if (h->kind == HID_KBD) kbd_report(x, h, h->buf, len);
        else mouse_report_usb(h, h->buf, len);
    } else {
        if (++h->errors > 20) { kprintf("NTOS: usb: port %u: HID endpoint keeps failing (cc %u), giving up\n", d->port + 1, cc); return; }
        if (cc == CC_STALL) reset_endpoint(x, d, h->dci, &h->ring);
    }
    hid_queue(x, d, h);
}

static void key_repeat(struct xhci *x)
{
    if (!x->rep_usage) return;
    uint64_t now = time_ms();
    if (now >= x->rep_next) {
        input_key(x->rep_usage, 1);
        x->rep_next = now + 33;
    }
}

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
    if (d->msc) msc_detach(d->msc);                   /* stop storage I/O before anything is freed */
    for (int p = 1; p <= MAX_HUB_PORTS; p++)          /* a hub takes everything behind it along */
        if (d->child[p]) { dev_free(x, d->child[p]); d->child[p] = 0; }
    if (d->slot) {
        command(x, 0, TRB_TYPE(T_DISABLE_SLOT) | ((uint32_t)d->slot << 24), 0);
        x->dcbaa[d->slot] = 0;
    }
    if (d->outctx) dma_free(d->outctx, 4096);
    if (d->ep0.t) dma_free(d->ep0.t, 4096);
    if (d->ctrlbuf) dma_free(d->ctrlbuf, 4096);
    for (int i = 0; i < d->nhid; i++) if (d->hid[i].ring.t) dma_free(d->hid[i].ring.t, 4096);
    if (x->rep_usage) x->rep_usage = 0;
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
    if (parent) {
        d->parent = parent;
        d->parent_port = (uint8_t)pport;
        d->tier = (uint8_t)(parent->tier + 1);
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

    /* configuration descriptor */
    if (control(x, d, 0x80, 6, 0x0200, 0, 9) < 0) goto fail;
    uint16_t total = (uint16_t)(d->ctrlbuf[2] | d->ctrlbuf[3] << 8);
    if (total > 1024) total = 1024;
    uint8_t config_value = d->ctrlbuf[5];
    if (control(x, d, 0x80, 6, 0x0200, 0, total) < 0) goto fail;

    if (dev_class == 9) {
        if (speed >= 4) { kprintf("NTOS: usb: port %u: USB 3 hub %04x:%04x, using its USB 2 side\n", port + 1, vid, pid); goto keep; }
        if (d->tier >= MAX_TIER) { kprintf("NTOS: usb: port %u: hub %04x:%04x too deep (tier %u)\n", port + 1, vid, pid, d->tier); goto keep; }
        if (hub_setup(x, d, config_value, total) < 0) goto fail;
        kprintf("NTOS: usb hub ok port=%u tier=%u dev=%04x:%04x ports=%u speed=%u\n", port + 1, d->tier, vid, pid, d->nports, speed);
        return d;
    }

    /* mass storage: Bulk-Only Transport interface (class 08, subclass 06, protocol 50), alternate setting 0 */
    {
        int in_ep = -1, out_ep = -1, found = 0, cur = 0, last_in = 0;
        uint8_t iface = 0, in_burst = 0, out_burst = 0;
        uint16_t in_mps = 0, out_mps = 0;
        for (uint32_t off = 0; off + 2 <= total; ) {
            uint8_t blen = d->ctrlbuf[off], btype = d->ctrlbuf[off + 1];
            if (blen < 2 || off + blen > total) break;
            const uint8_t *b = &d->ctrlbuf[off];
            if (btype == 4 && blen >= 9) {
                cur = !found && b[3] == 0 && b[5] == 8 && b[6] == 6 && b[7] == 0x50;
                if (cur) iface = b[2];
                else if (found == 1 && in_ep >= 0 && out_ep >= 0) found = 2;
            } else if (btype == 5 && blen >= 7 && cur && (b[3] & 3) == 2) {
                uint16_t mps = (uint16_t)((b[4] | b[5] << 8) & 0x7FF);
                if ((b[2] & 0x80) && in_ep < 0) { in_ep = b[2]; in_mps = mps; last_in = 1; found = 1; }
                else if (!(b[2] & 0x80) && out_ep < 0) { out_ep = b[2]; out_mps = mps; last_in = 0; found = 1; }
                else last_in = -1;
            } else if (btype == 0x30 && blen >= 6 && cur) {            /* SuperSpeed endpoint companion of the endpoint above */
                if (last_in == 1) in_burst = b[2] & 3; else if (last_in == 0) out_burst = b[2] & 3;
            }
            off += blen;
        }
        if (in_ep >= 0 && out_ep >= 0) {
            struct msc_if *m = msc_alloc(x, d);
            if (!m) { kprintf("NTOS: usb: port %u: too many storage devices\n", port + 1); goto keep; }
            m->iface = iface; m->in_addr = (uint8_t)in_ep; m->out_addr = (uint8_t)out_ep;
            m->in_dci = (uint8_t)((in_ep & 0xF) * 2 + 1); m->out_dci = (uint8_t)((out_ep & 0xF) * 2);
            m->in_mps = in_mps; m->out_mps = out_mps;
            m->buf = dma_alloc(65536, 65536, &m->buf_phys);
            if (!m->buf || ring_init(&m->in) || ring_init(&m->out)) { d->msc = m; goto fail; }
            d->msc = m;
            if (control(x, d, 0x00, 9, config_value, 0, 0) < 0) { kprintf("NTOS: usb: port %u: set configuration failed\n", port + 1); goto fail; }
            ictx_clear(x);
            uint32_t max_dci = m->in_dci > m->out_dci ? m->in_dci : m->out_dci;
            ictx(x, 0)[1] = 1u | (1u << m->in_dci) | (1u << m->out_dci);
            uint32_t *ei = ictx(x, m->in_dci + 1), *eo = ictx(x, m->out_dci + 1);
            ei[1] = (3u << 1) | (6u << 3) | ((uint32_t)in_burst << 8) | ((uint32_t)in_mps << 16);      /* bulk IN */
            ei[2] = (uint32_t)m->in.phys | 1; ei[3] = (uint32_t)(m->in.phys >> 32); ei[4] = 1024;
            eo[1] = (3u << 1) | (2u << 3) | ((uint32_t)out_burst << 8) | ((uint32_t)out_mps << 16);    /* bulk OUT */
            eo[2] = (uint32_t)m->out.phys | 1; eo[3] = (uint32_t)(m->out.phys >> 32); eo[4] = 1024;
            slot_ctx_fill(x, d, max_dci);
            cc = command(x, x->inctx_phys, TRB_TYPE(T_CONFIG_EP) | ((uint32_t)slot << 24), 0);
            if (cc != CC_SUCCESS) { kprintf("NTOS: usb: port %u: configure endpoint failed (%d)\n", port + 1, cc); goto fail; }
            if (msc_attach(x, d, m, port, vid, pid) < 0) { msc_detach(m); d->msc = 0; goto keep; }
            return d;
        }
    }

    /* find boot-protocol HID interfaces and their interrupt IN endpoints */
    uint8_t cur_kind = 0, cur_iface = 0, cur_hid = 0;
    uint16_t cur_rlen = 0;
    for (uint32_t off = 0; off + 2 <= total && d->nhid < MAX_HID_IF; ) {
        uint8_t blen = d->ctrlbuf[off], btype = d->ctrlbuf[off + 1];
        if (blen < 2 || off + blen > total) break;
        const uint8_t *b = &d->ctrlbuf[off];
        if (btype == 4 && blen >= 9) {
            cur_kind = 0; cur_rlen = 0;
            cur_iface = b[2];
            cur_hid = b[5] == 3 && b[3] == 0;                 /* HID interface, alternate setting 0 */
            if (cur_hid && b[6] == 1 && (b[7] == 1 || b[7] == 2)) cur_kind = b[7] == 1 ? HID_KBD : HID_MOUSE;
        } else if (btype == 0x21 && blen >= 9 && cur_hid) {
            if (b[6] == 0x22) cur_rlen = (uint16_t)(b[7] | b[8] << 8);
        } else if (btype == 5 && blen >= 7 && cur_hid && (b[2] & 0x80) && (b[3] & 3) == 3) {
            struct hid_if *h = &d->hid[d->nhid++];
            h->kind = cur_kind ? cur_kind : HID_GEN;
            h->rlen = cur_rlen;
            h->iface = cur_iface;
            h->ep_addr = b[2];
            h->dci = (uint8_t)((b[2] & 0xF) * 2 + 1);
            h->maxpkt = (uint16_t)((b[4] | b[5] << 8) & 0x7FF);
            if (h->maxpkt > 64) h->maxpkt = 64;
            h->buf = d->ctrlbuf + 2048 + 64 * (d->nhid - 1);
            h->buf_phys = d->ctrlbuf_phys + 2048 + 64 * (uint64_t)(d->nhid - 1);
            uint32_t burst = ((uint32_t)(b[4] | b[5] << 8) >> 11) & 3;
            if (ring_init(&h->ring)) goto fail;
            /* remember interval/burst in the input context build below */
            h->prev[7] = int_interval(speed, b[6]);
            h->prev[6] = (uint8_t)burst;
            cur_kind = 0; cur_hid = 0;            /* first interrupt IN endpoint of the interface */
        }
        off += blen;
    }
    if (!d->nhid) { kprintf("NTOS: usb: port %u: device %04x:%04x class %02x, no HID interface (ignored)\n", port + 1, vid, pid, dev_class); goto keep; }

    if (control(x, d, 0x00, 9, config_value, 0, 0) < 0) { kprintf("NTOS: usb: port %u: set configuration failed\n", port + 1); goto fail; }

    /* Report descriptors: a parsed one wins (tablets, media keys, any report layout); boot protocol is the fallback */
    for (int i = 0; i < d->nhid; i++) {
        struct hid_if *h = &d->hid[i];
        int ok = 0;
        if (h->rlen >= 4 && h->rlen <= 2040 && control(x, d, 0x81, 6, 0x2200, h->iface, h->rlen) >= 0 && hid_parse(d->ctrlbuf, h->rlen, &h->desc) == 0) ok = 1;
        if (ok) {
            h->use_desc = 1;
            control(x, d, 0x21, 0x0B, 1, h->iface, 0);    /* SET_PROTOCOL(report): firmware may have left the device in boot protocol */
        } else if (h->kind == HID_GEN) {
            kprintf("NTOS: usb: port %u: device %04x:%04x interface %u: HID report descriptor not usable (ignored)\n", port + 1, vid, pid, h->iface);
            h->dci = 0;                                   /* never matches an endpoint */
        }
    }

    /* Configure Endpoint: all HID interrupt endpoints at once */
    ictx_clear(x);
    uint32_t add = 1, max_dci = 1;
    for (int i = 0; i < d->nhid; i++) {
        struct hid_if *h = &d->hid[i];
        if (!h->dci) continue;
        add |= 1u << h->dci;
        if (h->dci > max_dci) max_dci = h->dci;
        uint32_t *ep = ictx(x, h->dci + 1);
        uint32_t esit = (uint32_t)h->maxpkt * (h->prev[6] + 1u);
        ep[0] = (uint32_t)h->prev[7] << 16;
        ep[1] = (3u << 1) | (7u << 3) | ((uint32_t)h->prev[6] << 8) | ((uint32_t)h->maxpkt << 16);   /* interrupt IN */
        ep[2] = (uint32_t)h->ring.phys | 1;
        ep[3] = (uint32_t)(h->ring.phys >> 32);
        ep[4] = h->maxpkt | (esit << 16);
        h->prev[6] = h->prev[7] = 0;
    }
    if (max_dci == 1) { kprintf("NTOS: usb: port %u: device %04x:%04x: no usable HID interface (ignored)\n", port + 1, vid, pid); goto keep; }
    ictx(x, 0)[1] = add;
    slot_ctx_fill(x, d, max_dci);
    cc = command(x, x->inctx_phys, TRB_TYPE(T_CONFIG_EP) | ((uint32_t)slot << 24), 0);
    if (cc != CC_SUCCESS) { kprintf("NTOS: usb: port %u: configure endpoint failed (%d)\n", port + 1, cc); goto fail; }

    for (int i = 0; i < d->nhid; i++) {
        struct hid_if *h = &d->hid[i];
        if (!h->dci) continue;
        if (!h->use_desc) control(x, d, 0x21, 0x0B, 0, h->iface, 0);    /* SET_PROTOCOL(boot); failures are tolerated */
        control(x, d, 0x21, 0x0A, 0, h->iface, 0);    /* SET_IDLE(0): report only on change */
        hid_queue(x, d, h);
        const char *name = h->kind == HID_KBD ? "kbd" : "mouse";
        if (h->use_desc) name = h->desc.abs ? "tablet" : (h->desc.pointer && !h->desc.keys) ? "mouse" : (h->desc.keys && !h->desc.pointer) ? "kbd" : "hid";
        kprintf("NTOS: usb %s ok port=%u dev=%04x:%04x speed=%u%s%s\n",
                name, port + 1, vid, pid, speed, h->use_desc ? " (report descriptor)" : "", d->tier ? " (behind a hub)" : "");
    }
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
    if (ep_addr && ring_init(&d->hid[0].ring) == 0) {                 /* hid[0].ring holds the unused interrupt ring */
        uint32_t dci = (ep_addr & 0xF) * 2u + 1u;
        uint32_t *ep = ictx(x, (int)dci + 1);
        if (!ep_mps) ep_mps = 1;
        ep[0] = (uint32_t)int_interval(d->speed, binterval) << 16;
        ep[1] = (3u << 1) | (7u << 3) | ((uint32_t)ep_mps << 16);
        ep[2] = (uint32_t)d->hid[0].ring.phys | 1;
        ep[3] = (uint32_t)(d->hid[0].ring.phys >> 32);
        ep[4] = ep_mps | ((uint32_t)ep_mps << 16);
        add |= 1u << dci;
        max_dci = dci;
        d->nhid = 1;                                                  /* so dev_free releases the ring; dci 0 = never matched */
        d->hid[0].dci = 0;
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
int usb_probing(void)
{
    for (int i = 0; i < nxhci; i++) if (xhci_list[i]->scans < 3) return 1;
    return 0;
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
        key_repeat(x);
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
