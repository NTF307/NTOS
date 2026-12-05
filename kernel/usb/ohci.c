/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * OHCI (USB 1.1: AMD, NVIDIA, SiS, ALi, Apple, many ARM boards) host controller driver: the host-controller side of the
 * USB core (usb.h), like uhci.c. Chipsets with EHCI from those vendors use OHCI companions for full/low-speed devices.
 *
 * Model: like the other drivers, one kernel thread per controller polls every 2 ms (no interrupts) and scans the root hub
 * every 250 ms. Each endpoint is an endpoint descriptor (ED) on one of three lists, each starting at a skeleton ED that
 * never moves: control and bulk (registers point at their skeletons) and interrupt (all 32 HCCA slots point at its
 * skeleton, so interrupt endpoints are polled every frame). Each ED owns a ring of transfer descriptors (TDs) with the
 * usual OHCI dummy tail: a transfer fills TDs from the tail onwards and then moves TailP, so HeadP is only written while
 * the ED is halted. A TD moves up to 8 KB; the data toggle is carried in the ED. A short IN packet in a TD that is not
 * the transfer's last one halts the ED with DATAUNDERRUN; that counts as a normal short transfer and the rest is skipped.
 * Every structure and buffer is below 4 GiB (dma_alloc): OHCI pointers are 32 bits.
 */
#include "../kernel.h"
#include "usb.h"

/* ---- registers -------------------------------------------------------------------------------------------------- */
#define R_REV       0x00
#define R_CTRL      0x04
#define R_CMDSTS    0x08
#define R_INTSTS    0x0C
#define R_INTDIS    0x14
#define R_HCCA      0x18
#define R_CTRLHEAD  0x20
#define R_CTRLCUR   0x24
#define R_BULKHEAD  0x28
#define R_BULKCUR   0x2C
#define R_FMINTV    0x34
#define R_PERSTART  0x40
#define R_LSTHRESH  0x44
#define R_RHDESCA   0x48
#define R_RHDESCB   0x4C
#define R_RHSTS     0x50
#define R_PORT(p)   (0x54 + 4 * (p))

#define CTRL_CBSR3  0x003u                        /* 4 control EDs per bulk ED */
#define CTRL_PLE    0x004u
#define CTRL_CLE    0x010u
#define CTRL_BLE    0x020u
#define CTRL_HCFS   0x0C0u
#define CTRL_OPER   0x080u
#define CTRL_IR     0x100u                        /* firmware (SMM) owns the controller */
#define CMD_HCR     0x01u
#define CMD_CLF     0x02u
#define CMD_BLF     0x04u
#define CMD_OCR     0x08u
#define INT_WDH     0x02u
#define INT_ALL     0xC000007Fu

#define PORT_CCS    (1u << 0)
#define PORT_PES    (1u << 1)
#define PORT_PRS    (1u << 4)                     /* write: SetPortReset */
#define PORT_PPS    (1u << 8)                     /* write: SetPortPower */
#define PORT_LSDA   (1u << 9)                     /* read: low speed (writing it would cut the power!) */
#define PORT_CSC    (1u << 16)
#define PORT_PRSC   (1u << 20)
#define PORT_CHG    0x001F0000u
#define RHS_LPSC    (1u << 16)                    /* write: power on all ports */

/* ED dword 0 */
#define ED_FA(a)    ((uint32_t)(a))
#define ED_EN(e)    ((uint32_t)(e) << 7)
#define ED_LS       (1u << 13)
#define ED_SKIP     (1u << 14)
#define ED_MPS(m)   ((uint32_t)(m) << 16)
#define HEAD_H      1u                            /* halted */
#define HEAD_C      2u                            /* toggle carry */
/* TD dword 0 */
#define TD_R        (1u << 18)                    /* a short packet is fine */
#define TD_SETUP    (0u << 19)
#define TD_OUT      (1u << 19)
#define TD_IN       (2u << 19)
#define TD_NOINT    (7u << 21)
#define TD_T_ED     (0u << 24)                    /* toggle from the ED's carry */
#define TD_T_DATA0  (2u << 24)
#define TD_T_DATA1  (3u << 24)
#define TD_CC(f)    ((f) >> 28)
#define TD_CC_NEW   (15u << 28)                   /* "not accessed" */
#define CC_OK       0
#define CC_STALL    4
#define CC_UNDERRUN 9

#define MAX_DEVS        32
#define MAX_PORTS       15
#define MAX_HUB_PORTS   15
#define MAX_TIER        5
#define RING            128                       /* TDs per endpoint ring: 127 x 8 KB in flight at most */
#define CTL_RING        8
#define CTL_SETUP       16
#define CTL_TD0         64
#define CTL_DATA        2048

/* hardware structures (16-byte aligned) */
struct ed { volatile uint32_t flags, tail, head, next; };
struct td { volatile uint32_t flags, cbp, next, be; };
_Static_assert(sizeof(struct ed) == 16, "ed");
_Static_assert(sizeof(struct td) == 16, "td");

struct ring {                                     /* an ED and its TD ring (dummy-tail discipline) */
    struct ed *ed; paddr_t ed_phys;
    struct td *td; paddr_t td_phys;
    int n, tail;                                  /* tail = the dummy slot: where the next transfer starts */
    int first, ntd;                               /* the transfer in flight: slots first .. first+ntd-1 */
    uint32_t want[RING]; paddr_t start[RING];     /* per slot: bytes asked for and where they start */
};

struct opipe {
    struct ring r; int busy, periodic, linked;
    paddr_t phys; uint32_t len, off, got, chunk;   /* the transfer: off = bytes queued so far, chunk = bytes in the TDs now */
};

struct ohci;
struct odev {
    struct usb_dev u;                             /* first: usb_dev * <-> odev * */
    struct ohci *c;
    int used, addr, is_hub, nports, port;
    uint8_t speed, tier;
    uint16_t ep0_mps;
    uint8_t *page; paddr_t page_phys;             /* EP0 ED (0), setup (16), TD ring (64..), data (2048..4095) */
    struct ring ctl;
    struct odev *parent, *child[MAX_HUB_PORTS + 1];
    uint8_t child_fail[MAX_HUB_PORTS + 1];
    struct opipe pipe[USB_MAX_PIPES];
};

struct ohci {
    struct usb_hc hc;
    struct ntos_pci_dev *pci;
    volatile uint8_t *r;
    uint32_t nports;
    struct mutex lock;
    uint8_t *hcca; paddr_t hcca_phys;
    struct ed *cskel, *bskel, *iskel; paddr_t cskel_phys, bskel_phys, iskel_phys;
    struct odev dev[MAX_DEVS];
    struct odev *port_dev[MAX_PORTS];
    uint8_t port_fail[MAX_PORTS];
    uint8_t addr_used[128];
    int scans;
};

static inline uint32_t rd(struct ohci *c, uint32_t o) { return *(volatile uint32_t *)(c->r + o); }
static inline void wr(struct ohci *c, uint32_t o, uint32_t v) { *(volatile uint32_t *)(c->r + o) = v; }

/* ---- EDs and TD rings ------------------------------------------------------------------------------------------- */
static uint32_t ed_flags(struct odev *d, uint8_t epnum, uint16_t mps)
{
    return ED_FA(d->addr) | ED_EN(epnum) | (d->speed == 2 ? ED_LS : 0) | ED_MPS(mps);   /* direction from the TDs */
}

static void ring_init(struct ring *r, struct ed *ed, paddr_t ed_phys, struct td *td, paddr_t td_phys, int n, uint32_t flags)
{
    memset(r, 0, sizeof *r);
    r->ed = ed; r->ed_phys = ed_phys; r->td = td; r->td_phys = td_phys; r->n = n;
    ed->flags = flags;
    ed->tail = (uint32_t)td_phys;
    ed->head = (uint32_t)td_phys;                                          /* empty: head == tail */
    ed->next = 0;
}

static paddr_t slot_phys(struct ring *r, int i) { return r->td_phys + 16u * (uint32_t)(i % r->n); }

/* fill the slot at r->tail + k (not yet visible to the controller) */
static void ring_put(struct ring *r, int k, uint32_t flags, paddr_t buf, uint32_t len)
{
    int i = (r->tail + k) % r->n;
    struct td *t = &r->td[i];
    t->flags = flags | TD_NOINT | TD_CC_NEW;
    t->cbp = len ? (uint32_t)buf : 0;
    t->be = len ? (uint32_t)(buf + len - 1) : 0;
    t->next = (uint32_t)slot_phys(r, i + 1);
    r->want[i] = len; r->start[i] = buf;
}

/* hand slots tail .. tail+n-1 to the controller: the slot after them becomes the new dummy tail */
static void ring_go(struct ring *r, int n)
{
    r->first = r->tail; r->ntd = n;
    r->tail = (r->tail + n) % r->n;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    r->ed->tail = (uint32_t)slot_phys(r, r->tail);
}

/* 1 = still running; else USB_OK / USB_ESTALL / USB_EIO with *got bytes. A halted ED is restarted at the tail. */
static int ring_check(struct ring *r, uint32_t *got)
{
    uint32_t head = r->ed->head;
    int halted = (head & HEAD_H) != 0;
    paddr_t hp = head & ~0xFu;
    if (!halted && hp != slot_phys(r, r->tail)) return 1;
    int st = USB_OK;
    *got = 0;
    for (int k = 0; k < r->ntd; k++) {
        int i = (r->first + k) % r->n;
        if (slot_phys(r, i) == hp && halted) break;                       /* not reached */
        struct td *t = &r->td[i];
        uint32_t cc = TD_CC(t->flags), n = r->want[i];
        if (cc == 15) break;                                               /* not accessed (skipped after an earlier halt) */
        if (t->cbp) n = (uint32_t)(t->cbp - r->start[i]);
        *got += n;
        if (cc == CC_OK) continue;
        if (cc == CC_UNDERRUN) break;                                      /* short packet: fine, the rest is skipped */
        st = cc == CC_STALL ? USB_ESTALL : USB_EIO;
        break;
    }
    if (halted) r->ed->head = (uint32_t)slot_phys(r, r->tail) | (head & HEAD_C);   /* skip what is left, keep the toggle */
    r->ntd = 0;
    return st;
}

static void ed_link(struct ed *skel, struct ed *e, paddr_t phys)
{
    e->next = skel->next;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    skel->next = (uint32_t)phys;
}

static void ed_unlink(struct ohci *c, struct ed *skel, paddr_t phys)
{
    struct ed *prev = skel;
    for (int guard = 0; guard < 512 && prev->next; guard++) {
        if ((prev->next & ~0xFu) == (uint32_t)phys) { prev->next = ((struct ed *)P2V(phys))->next; break; }
        prev = (struct ed *)P2V(prev->next & ~0xFu);
    }
    (void)c;
    sleep_ms(2);                                                           /* a frame later the controller is past it */
}

/* ---- control transfers ------------------------------------------------------------------------------------------ */
static int control_locked(struct ohci *c, struct odev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
    if (len > 2048) return USB_ENOTSUP;
    int in = (rtype & 0x80) != 0;
    struct ring *r = &d->ctl;
    uint8_t *s = d->page + CTL_SETUP;
    s[0] = rtype; s[1] = req; s[2] = (uint8_t)value; s[3] = (uint8_t)(value >> 8);
    s[4] = (uint8_t)index; s[5] = (uint8_t)(index >> 8); s[6] = (uint8_t)len; s[7] = (uint8_t)(len >> 8);
    r->ed->flags = ed_flags(d, 0, d->ep0_mps);                             /* address and max packet may have changed */
    int n = 0;
    ring_put(r, n++, TD_SETUP | TD_T_DATA0, d->page_phys + CTL_SETUP, 8);
    if (len) ring_put(r, n++, (in ? TD_IN | TD_R : TD_OUT) | TD_T_DATA1, d->page_phys + CTL_DATA, len);
    ring_put(r, n++, (in && len ? TD_OUT : TD_IN) | TD_T_DATA1, 0, 0);
    ring_go(r, n);
    wr(c, R_CMDSTS, CMD_CLF);
    int res = USB_EIO;
    for (int i = 0; i < 1000; i++) {                                       /* up to ~1 s */
        uint32_t got;
        int st = ring_check(r, &got);
        if (st != 1) {
            /* got counts the setup stage too (8 bytes) */
            res = st == USB_OK ? (int)(got >= 8 ? got - 8 : 0) : st;
            break;
        }
        if (d->u.gone) {
            r->ed->flags |= ED_SKIP; sleep_ms(2);
            r->ed->head = (uint32_t)slot_phys(r, r->tail); r->ed->flags &= ~ED_SKIP;
            r->ntd = 0;
            break;
        }
        if (i < 20) udelay(50); else { mutex_unlock(&c->lock); sleep_ms(1); mutex_lock(&c->lock); }
        if (i == 999) {                                                    /* timed out: take the TDs back */
            r->ed->flags |= ED_SKIP; sleep_ms(2);
            r->ed->head = (uint32_t)slot_phys(r, r->tail); r->ed->flags &= ~ED_SKIP;
            r->ntd = 0;
        }
    }
    return res;
}

static int control(struct ohci *c, struct odev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
    mutex_lock(&c->lock);
    int r = control_locked(c, d, rtype, req, value, index, len);
    mutex_unlock(&c->lock);
    return r;
}

/* ---- USB core ops ----------------------------------------------------------------------------------------------- */
static int ohci_control(struct usb_dev *u, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    struct odev *d = (struct odev *)u;
    if (len > 2040) return USB_ENOTSUP;
    mutex_lock(&d->c->lock);
    if (!(rtype & 0x80) && len) memcpy(d->page + CTL_DATA, data, len);
    int r = control_locked(d->c, d, rtype, req, value, index, len);
    if (r > 0 && (rtype & 0x80)) memcpy(data, d->page + CTL_DATA, (size_t)r);
    mutex_unlock(&d->c->lock);
    return r;
}

static struct usb_pipe *ohci_pipe_open(struct usb_dev *u, const struct usb_ep *ep)
{
    struct odev *d = (struct odev *)u;
    if (ep->type != USB_EP_BULK && ep->type != USB_EP_INTR) return 0;
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct usb_pipe *p = &u->pipe[i];
        if (p->open) continue;
        struct opipe *x = &d->pipe[i];
        paddr_t ph;
        uint8_t *pg = dma_alloc(4096, 4096, &ph);
        if (!pg) return 0;
        memset(x, 0, sizeof *x);
        ring_init(&x->r, (struct ed *)pg, ph, (struct td *)(pg + 64), ph + 64, RING, ed_flags(d, ep->addr & 0xF, ep->maxpkt ? ep->maxpkt : 8));
        x->periodic = ep->type == USB_EP_INTR;
        memset(p, 0, sizeof *p);
        p->dev = u; p->ep = *ep; p->open = 1;
        return p;
    }
    return 0;
}

static int ohci_commit(struct usb_dev *u)
{
    struct odev *d = (struct odev *)u;
    mutex_lock(&d->c->lock);
    for (int i = 0; i < USB_MAX_PIPES; i++) {
        struct opipe *x = &d->pipe[i];
        if (!u->pipe[i].open || x->linked) continue;
        ed_link(x->periodic ? d->c->iskel : d->c->bskel, x->r.ed, x->r.ed_phys);
        x->linked = 1;
        u->pipe[i].configured = 1;
    }
    mutex_unlock(&d->c->lock);
    return 0;
}

/* Queue the next part of the pipe's transfer (lock held). IN: up to RING-1 TDs of 8 KB. OUT: one TD of at most 1 KB at a
 * time, because QEMU's OHCI counts each OUT packet against a 32-step loop guard per list pass and stops the whole
 * controller (UnrecoverableError) beyond it. Full speed moves ~19 packets a frame, so real hardware loses nothing. */
static void queue_chunk(struct odev *d, struct usb_pipe *p, struct opipe *x)
{
    int in = (p->ep.addr & 0x80) != 0;
    uint32_t mps = p->ep.maxpkt ? p->ep.maxpkt : 8;
    int n = 0;
    x->chunk = 0;
    do {
        uint32_t want = x->len - x->off, room = 8192 - (uint32_t)((x->phys + x->off) & 0xFFF);   /* a TD spans two pages at most */
        if (!in && room > 1024) room = 1024;
        if (want > room) want = room - room % mps;
        x->off += want; x->chunk += want;
        uint32_t f = (in ? TD_IN : TD_OUT) | TD_T_ED | (in && x->off >= x->len ? TD_R : 0);   /* only the last TD may end short */
        ring_put(&x->r, n++, f, x->phys + x->off - want, want);
    } while (x->off < x->len && n < RING - 1 && in);
    ring_go(&x->r, n);
    if (!x->periodic) wr(d->c, R_CMDSTS, CMD_BLF);
}

static int ohci_submit(struct usb_pipe *p, paddr_t phys, uint32_t len)
{
    struct odev *d = (struct odev *)p->dev;
    struct opipe *x = &d->pipe[p - p->dev->pipe];
    if (phys + len > 4 * GIB || d->u.gone) return USB_EIO;
    mutex_lock(&d->c->lock);
    if (x->busy) { mutex_unlock(&d->c->lock); return USB_EIO; }
    x->phys = phys; x->len = len; x->off = 0; x->got = 0;
    x->busy = 1;
    queue_chunk(d, p, x);
    mutex_unlock(&d->c->lock);
    return 0;
}

static void ohci_reset_pipe(struct usb_pipe *p)
{
    struct odev *d = (struct odev *)p->dev;
    struct opipe *x = &d->pipe[p - p->dev->pipe];
    mutex_lock(&d->c->lock);
    x->r.ed->flags |= ED_SKIP;
    sleep_ms(2);
    x->r.ed->head = (uint32_t)slot_phys(&x->r, x->r.tail);                /* empty, not halted, toggle DATA0 */
    x->r.ed->flags &= ~ED_SKIP;
    x->r.ntd = 0;
    x->busy = 0;
    mutex_unlock(&d->c->lock);
}

static void pipe_free(struct ohci *c, struct odev *d, int i)
{
    struct opipe *x = &d->pipe[i];
    if (!x->r.ed) return;
    x->r.ed->flags |= ED_SKIP;
    if (x->linked) ed_unlink(c, x->periodic ? c->iskel : c->bskel, x->r.ed_phys);
    else sleep_ms(2);
    dma_free(x->r.ed, 4096);
    memset(x, 0, sizeof *x);
}

static void ohci_pipe_close(struct usb_pipe *p)
{
    struct odev *d = (struct odev *)p->dev;
    mutex_lock(&d->c->lock);
    pipe_free(d->c, d, (int)(p - p->dev->pipe));
    p->open = 0; p->configured = 0;
    mutex_unlock(&d->c->lock);
}

static void ohci_poll(struct usb_hc *hc)
{
    struct ohci *c = hc->priv;
    struct { struct usb_pipe *p; int st; uint32_t len; } done[16];
    int nd = 0;
    mutex_lock(&c->lock);
    wr(c, R_INTSTS, INT_WDH);                                              /* we do not use the done queue */
    for (int k = 0; k < MAX_DEVS && nd < 16; k++) {
        struct odev *d = &c->dev[k];
        if (!d->used) continue;
        for (int i = 0; i < USB_MAX_PIPES && nd < 16; i++) {
            struct opipe *x = &d->pipe[i];
            if (!x->busy) continue;
            uint32_t got;
            int st = ring_check(&x->r, &got);
            if (st == 1) continue;
            x->got += got;
            if (st == USB_OK && got == x->chunk && x->off < x->len) { queue_chunk(d, &d->u.pipe[i], x); continue; }
            x->busy = 0;
            done[nd].p = &d->u.pipe[i]; done[nd].st = st; done[nd].len = x->got; nd++;
        }
    }
    mutex_unlock(&c->lock);
    for (int i = 0; i < nd; i++) if (done[i].p->done) done[i].p->done(done[i].p, done[i].st, done[i].len);
}

static const struct usb_hc_ops ohci_ops = {
    .control = ohci_control, .pipe_open = ohci_pipe_open, .commit = ohci_commit, .submit = ohci_submit,
    .reset_pipe = ohci_reset_pipe, .poll = ohci_poll, .isoch = 0, .pipe_close = ohci_pipe_close,
};

/* ---- devices ---------------------------------------------------------------------------------------------------- */
static void dev_free(struct ohci *c, struct odev *d)
{
    d->u.gone = 1;
    while (__atomic_load_n(&d->u.busy, __ATOMIC_SEQ_CST)) sleep_ms(1);
    for (int p = 1; p <= MAX_HUB_PORTS; p++) if (d->child[p]) { dev_free(c, d->child[p]); d->child[p] = 0; }
    usb_unbind(&d->u);
    mutex_lock(&c->lock);
    for (int i = 0; i < USB_MAX_PIPES; i++) pipe_free(c, d, i);
    if (d->page) { d->ctl.ed->flags |= ED_SKIP; ed_unlink(c, c->cskel, d->page_phys); dma_free(d->page, 4096); }
    if (d->addr) c->addr_used[d->addr] = 0;
    mutex_unlock(&c->lock);
    if (d->u.cfg) kfree(d->u.cfg);
    memset(d, 0, sizeof *d);
}

static int hub_setup(struct ohci *c, struct odev *d, uint8_t config_value);

static struct odev *enumerate(struct ohci *c, struct odev *parent, uint32_t port, uint8_t speed)
{
    struct odev *d = 0;
    mutex_lock(&c->lock);
    for (int i = 0; i < MAX_DEVS; i++) if (!c->dev[i].used) { d = &c->dev[i]; break; }
    if (d) { memset(d, 0, sizeof *d); d->used = 1; }
    mutex_unlock(&c->lock);
    if (!d) { kprintf("NTOS: ohci: too many devices\n"); return 0; }
    d->c = c; d->port = (int)port; d->speed = speed;
    d->u.hc = &c->hc; d->u.port = (uint8_t)port; d->u.speed = speed;
    if (parent) { d->parent = parent; d->tier = (uint8_t)(parent->tier + 1); d->u.tier = d->tier; }
    d->ep0_mps = 8;
    d->page = dma_alloc(4096, 4096, &d->page_phys);
    if (!d->page) goto fail;
    mutex_lock(&c->lock);
    ring_init(&d->ctl, (struct ed *)d->page, d->page_phys, (struct td *)(d->page + CTL_TD0), d->page_phys + CTL_TD0, CTL_RING, ed_flags(d, 0, 8));
    ed_link(c->cskel, d->ctl.ed, d->page_phys);
    mutex_unlock(&c->lock);

    if (control(c, d, 0x80, 6, 0x0100, 0, 8) < 8) { kprintf("NTOS: ohci: port %u: no device descriptor\n", port + 1); goto fail; }
    if (d->page[CTL_DATA + 7]) d->ep0_mps = d->page[CTL_DATA + 7];
    int addr = 0;
    mutex_lock(&c->lock);
    for (int a = 1; a < 128; a++) if (!c->addr_used[a]) { c->addr_used[a] = 1; addr = a; break; }
    mutex_unlock(&c->lock);
    if (!addr) goto fail;
    if (control(c, d, 0x00, 5, (uint16_t)addr, 0, 0) < 0) { c->addr_used[addr] = 0; kprintf("NTOS: ohci: port %u: set address failed\n", port + 1); goto fail; }
    d->addr = addr;
    sleep_ms(2);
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
        if (d->tier >= MAX_TIER) { kprintf("NTOS: ohci: port %u: hub too deep\n", port + 1); return d; }
        if (hub_setup(c, d, cfgv) < 0) goto fail;
        kprintf("NTOS: ohci hub ok port=%u tier=%u dev=%04x:%04x ports=%u\n", port + 1, d->tier, d->u.vid, d->u.pid, d->nports);
        return d;
    }
    d->u.cfg = kzalloc(total);
    if (!d->u.cfg) goto fail;
    memcpy(d->u.cfg, d->page + CTL_DATA, total);
    d->u.cfg_len = total; d->u.cfg_value = cfgv;
    if (control(c, d, 0x00, 9, cfgv, 0, 0) < 0) { kprintf("NTOS: ohci: port %u: set configuration failed\n", port + 1); goto fail; }
    kprintf("NTOS: ohci: port %u: device %04x:%04x %s speed\n", port + 1, d->u.vid, d->u.pid, speed == 2 ? "low" : "full");
    int nb = usb_bind(&d->u);
    if (nb < 0) goto fail;
    if (!nb) kprintf("NTOS: ohci: port %u: device %04x:%04x class %02x, no driver for it (ignored)\n", port + 1, d->u.vid, d->u.pid, cls);
    return d;
fail:
    dev_free(c, d);
    return 0;
}

/* ---- hubs ------------------------------------------------------------------------------------------------------- */
enum { HUB_PORT_RESET = 4, HUB_PORT_POWER = 8, HUB_C_PORT_CONNECTION = 16, HUB_C_PORT_RESET = 20 };

static int hub_feature(struct ohci *c, struct odev *h, uint8_t req, uint16_t feature, uint32_t port)
{
    return control(c, h, 0x23, req, feature, (uint16_t)port, 0);
}

static int hub_port_status(struct ohci *c, struct odev *h, uint32_t port, uint16_t *st, uint16_t *chg)
{
    if (control(c, h, 0xA3, 0, 0, (uint16_t)port, 4) < 4) return -1;
    const uint8_t *b = h->page + CTL_DATA;
    *st = (uint16_t)(b[0] | b[1] << 8); *chg = (uint16_t)(b[2] | b[3] << 8);
    return 0;
}

static int hub_setup(struct ohci *c, struct odev *d, uint8_t config_value)
{
    if (control(c, d, 0x00, 9, config_value, 0, 0) < 0) return -1;
    if (control(c, d, 0xA0, 6, 0x2900, 0, 9) < 7) { kprintf("NTOS: ohci: port %u: no hub descriptor\n", d->port + 1); return -1; }
    const uint8_t *b = d->page + CTL_DATA;
    uint8_t n = b[2], pwr = b[5];
    d->is_hub = 1;
    d->nports = n > MAX_HUB_PORTS ? MAX_HUB_PORTS : n;
    for (int p = 1; p <= d->nports; p++) hub_feature(c, d, 3, HUB_PORT_POWER, (uint32_t)p);
    sleep_ms(pwr * 2u > 100 ? pwr * 2u : 100);
    return 0;
}

static void hub_scan(struct ohci *c, struct odev *h)
{
    for (uint32_t p = 1; p <= (uint32_t)h->nports; p++) {
        uint16_t st, chg;
        if (hub_port_status(c, h, p, &st, &chg) < 0) return;
        if (chg & 1) hub_feature(c, h, 1, HUB_C_PORT_CONNECTION, p);
        struct odev *ch = h->child[p];
        if (!(st & 1)) {
            if (ch) { kprintf("NTOS: ohci: device removed from hub port %u\n", p); dev_free(c, ch); h->child[p] = 0; }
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
            if (++h->child_fail[p] == 3) kprintf("NTOS: ohci: hub port %u: reset failed, giving up until re-plugged\n", p);
            continue;
        }
        ch = enumerate(c, h, (uint32_t)h->port, (st & (1u << 9)) ? 2 : 1);
        if (ch) h->child[p] = ch;
        else if (++h->child_fail[p] == 3) kprintf("NTOS: ohci: hub port %u: giving up on this device until it is re-plugged\n", p);
    }
}

/* ---- root hub --------------------------------------------------------------------------------------------------- */
static void scan_ports(struct ohci *c)
{
    for (uint32_t p = 0; p < c->nports; p++) {
        uint32_t v = rd(c, R_PORT(p));
        if (v & PORT_CHG) wr(c, R_PORT(p), v & PORT_CHG);                  /* writing 0 elsewhere changes nothing */
        struct odev *d = c->port_dev[p];
        if (d && (!(v & PORT_CCS) || (v & PORT_CSC))) {
            kprintf("NTOS: ohci: port %u: device removed\n", p + 1);
            dev_free(c, d); c->port_dev[p] = d = 0;
        }
        if (!(v & PORT_CCS)) { c->port_fail[p] = 0; continue; }
        if (d || c->port_fail[p] >= 3) continue;
        sleep_ms(100);                                                     /* connect debounce */
        wr(c, R_PORT(p), PORT_PRS);
        int ok = 0;
        for (int i = 0; i < 50 && !ok; i++) { sleep_ms(2); if (rd(c, R_PORT(p)) & PORT_PRSC) ok = 1; }
        wr(c, R_PORT(p), PORT_PRSC);
        sleep_ms(10);
        v = rd(c, R_PORT(p));
        if (!ok || !(v & PORT_PES)) {
            if (++c->port_fail[p] == 3) kprintf("NTOS: ohci: port %u: reset failed, giving up until re-plugged\n", p + 1);
            continue;
        }
        if (v & PORT_CHG) wr(c, R_PORT(p), v & PORT_CHG);
        c->port_dev[p] = enumerate(c, 0, p, (v & PORT_LSDA) ? 2 : 1);
        if (!c->port_dev[p] && ++c->port_fail[p] == 3) kprintf("NTOS: ohci: port %u: giving up on this device until it is re-plugged\n", p + 1);
    }
    for (uint32_t p = 0; p < c->nports; p++)
        if (c->port_dev[p] && c->port_dev[p]->is_hub) hub_scan(c, c->port_dev[p]);
}

static struct ohci *ohci_list[8];
static int nohci;

int ohci_probing(void)
{
    for (int i = 0; i < nohci; i++) if (ohci_list[i]->scans < 4) return 1;
    return 0;
}

static void ohci_thread(void *arg)
{
    struct ohci *c = arg;
    sleep_ms(500);                                                         /* EHCI first: it hands full/low-speed devices over */
    uint64_t next_scan = 0;
    for (;;) {
        ohci_poll(&c->hc);
        uint64_t now = time_ms();
        if (now >= next_scan) { scan_ports(c); next_scan = now + 250; if (c->scans < 4) c->scans++; }
        usb_hid_poll();
        sleep_ms(2);
    }
}

/* ---- bring-up --------------------------------------------------------------------------------------------------- */
static int ohci_start(struct ohci *c)
{
    if ((rd(c, R_REV) & 0xFF) != 0x10) return -1;                          /* OHCI 1.0 */
    wr(c, R_INTDIS, INT_ALL);
    if (rd(c, R_CTRL) & CTRL_IR) {                                         /* firmware owns it: ask for it */
        wr(c, R_CMDSTS, CMD_OCR);
        for (int i = 0; i < 500 && (rd(c, R_CTRL) & CTRL_IR); i++) sleep_ms(1);
        if (rd(c, R_CTRL) & CTRL_IR) kprintf("NTOS: ohci: firmware did not release the controller, taking it anyway\n");
    }
    uint32_t fi = rd(c, R_FMINTV) & 0x3FFF;
    if (fi < 0x2E00 || fi > 0x2FFF) fi = 0x2EDF;                           /* 12000 bit times a frame */
    wr(c, R_CTRL, 0);                                                      /* USBRESET */
    sleep_ms(20);
    wr(c, R_CMDSTS, CMD_HCR);
    int ok = 0;
    for (int i = 0; i < 100 && !ok; i++) { if (!(rd(c, R_CMDSTS) & CMD_HCR)) ok = 1; else udelay(10); }
    if (!ok) return -2;
    /* now in USBSUSPEND: must be made operational within 2 ms */
    paddr_t sp;
    uint8_t *sk = dma_alloc(4096, 4096, &sp);
    if (!sk) return -3;
    c->hcca = sk; c->hcca_phys = sp;                                       /* HCCA (256 bytes) at 0, skeleton EDs after it */
    c->cskel = (struct ed *)(sk + 256); c->cskel_phys = sp + 256;
    c->bskel = (struct ed *)(sk + 272); c->bskel_phys = sp + 272;
    c->iskel = (struct ed *)(sk + 288); c->iskel_phys = sp + 288;
    struct ed *sks[3] = { c->cskel, c->bskel, c->iskel };
    for (int i = 0; i < 3; i++) { sks[i]->flags = ED_SKIP; sks[i]->tail = 0; sks[i]->head = 0; sks[i]->next = 0; }
    for (int i = 0; i < 32; i++) ((volatile uint32_t *)c->hcca)[i] = (uint32_t)c->iskel_phys;
    wr(c, R_HCCA, (uint32_t)c->hcca_phys);
    wr(c, R_CTRLHEAD, (uint32_t)c->cskel_phys); wr(c, R_CTRLCUR, 0);
    wr(c, R_BULKHEAD, (uint32_t)c->bskel_phys); wr(c, R_BULKCUR, 0);
    wr(c, R_FMINTV, ((((fi - 210) * 6 / 7) & 0x7FFF) << 16) | fi);         /* largest data packet, frame interval */
    wr(c, R_PERSTART, fi * 9 / 10);
    wr(c, R_LSTHRESH, 0x628);
    wr(c, R_INTSTS, INT_ALL);
    wr(c, R_CTRL, CTRL_CBSR3 | CTRL_PLE | CTRL_CLE | CTRL_BLE | CTRL_OPER);
    sleep_ms(2);
    if ((rd(c, R_CTRL) & CTRL_HCFS) != CTRL_OPER) return -4;
    uint32_t da = rd(c, R_RHDESCA);
    c->nports = da & 0xFF;
    if (c->nports > MAX_PORTS) c->nports = MAX_PORTS;
    if (!c->nports) return -5;
    wr(c, R_RHSTS, RHS_LPSC);                                              /* power: all ports (global switching) */
    for (uint32_t p = 0; p < c->nports; p++) wr(c, R_PORT(p), PORT_PPS);   /* and each port (per-port switching) */
    uint32_t pot = ((da >> 24) & 0xFF) * 2u;
    sleep_ms(pot < 20 ? 20 : pot > 500 ? 500 : pot);
    return 0;
}

static int ohci_probe(struct ntos_pci_dev *pd)
{
    if (pd->bar_is_io[0] || !pd->bar[0]) return -NTOS_EINVAL;
    struct ohci *c = kzalloc(sizeof *c);
    if (!c) return -NTOS_ENOMEM;
    c->pci = pd;
    c->hc.ops = &ohci_ops; c->hc.priv = c;
    struct mutex m0 = MUTEX_INIT;
    c->lock = m0;
    usb_core_init();
    pci_write32(pd, 0x04, pci_read32(pd, 0x04) | 0x6);
    pci_enable_bus_master(pd);
    c->r = mmio_map(pd->bar[0], pd->bar_size[0] ? pd->bar_size[0] : 0x1000);
    if (!c->r) { kfree(c); return -NTOS_ENOMEM; }
    int r = ohci_start(c);
    if (r) { kprintf("NTOS: ohci %02x:%02x.%u start failed (%d)\n", pd->bus, pd->slot, pd->func, r); return -NTOS_EIO; }
    pd->driver_data = c;
    kprintf("NTOS: usb ohci ok %02x:%02x.%u ports=%u\n", pd->bus, pd->slot, pd->func, c->nports);
    if (nohci < 8) ohci_list[nohci++] = c;
    thread_create("ohci", ohci_thread, c);
    return 0;
}

static const struct ntos_pci_id ohci_ids[] = {
    { 0, 0, 0x0C, 0x03, 0x10, 1 },                                        /* serial bus / USB / OHCI */
    { 0, 0, 0, 0, 0, 0 },
};

static const struct ntos_driver ohci_driver = { "ohci", ohci_ids, ohci_probe, 0 };
NTOS_DRIVER(ohci_driver);
