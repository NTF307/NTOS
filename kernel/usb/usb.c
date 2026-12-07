/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB core: class-driver registry, interface binding, and thin wrappers over the host controller ops (usb.h). */
#include "usb.h"
#include <ntos/sysconf.h>

#define MAX_DRIVERS 8
static const struct usb_driver *drivers[MAX_DRIVERS];
static int ndrivers;

int usb_register(const struct usb_driver *drv)
{
    if (ndrivers >= MAX_DRIVERS) return USB_ENOMEM;
    drivers[ndrivers++] = drv;
    return USB_OK;
}

void usb_core_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    usb_hid_register();
    usb_msc_register();
    usb_audio_register();
    usb_ecm_register();
    usb_ure_register();
    usb_axen_register();
}

/* ---- device list for SYS_DEV_LIST (Settings > Devices): every device the controllers handed to usb_bind ---------- */
#define MAX_KNOWN 32
static struct usb_dev *known[MAX_KNOWN];
static ntos_spinlock known_lock = SPINLOCK_INIT;

static void known_set(struct usb_dev *d, int add)
{
    spin_lock(&known_lock);
    int free = -1, at = -1;
    for (int i = 0; i < MAX_KNOWN; i++) { if (known[i] == d) at = i; if (!known[i] && free < 0) free = i; }
    if (add && at < 0 && free >= 0) known[free] = d;
    if (!add && at >= 0) known[at] = 0;
    spin_unlock(&known_lock);
}

int usb_dev_list(struct ntos_dev_info *out, int max)
{
    int n = 0;
    spin_lock(&known_lock);
    for (int i = 0; i < MAX_KNOWN && n < max; i++) {
        struct usb_dev *d = known[i];
        if (!d || d->gone) continue;
        struct ntos_dev_info *o = &out[n++];
        memset(o, 0, sizeof *o);
        o->kind = NTOS_DEV_USB;
        o->vendor = d->vid; o->device = d->pid;
        o->bus = (uint8_t)(d->port + 1); o->slot = d->tier; o->func = d->speed;
        for (uint32_t off = 0; off + 9 <= d->cfg_len; off += d->cfg[off]) {         /* the first interface */
            const uint8_t *b = d->cfg + off;
            if (b[0] < 2) break;
            if (b[1] == 4) { o->class_code = b[5]; o->subclass = b[6]; o->prog_if = b[7]; break; }
        }
        for (int k = 0; k < d->nbind; k++) {
            size_t l = strlen(o->driver);
            if (k && l + 2 < sizeof o->driver) { o->driver[l++] = ','; o->driver[l] = 0; }
            strncpy(o->driver + l, d->bind[k].drv->name, sizeof o->driver - 1 - l);
        }
    }
    spin_unlock(&known_lock);
    return n;
}

/* ---- wrappers ------------------------------------------------------------------------------------------------------ */
int usb_control(struct usb_dev *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len)
{
    __atomic_fetch_add(&d->busy, 1, __ATOMIC_SEQ_CST);
    int r = d->gone ? USB_EIO : d->hc->ops->control(d, rtype, req, value, index, data, len);
    __atomic_fetch_sub(&d->busy, 1, __ATOMIC_SEQ_CST);
    return r;
}

static void sync_done(struct usb_pipe *p, int status, uint32_t len)
{
    p->sync_status = status;
    p->sync_len = len;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    p->sync_done = 1;
}

struct usb_pipe *usb_pipe_open(struct usb_dev *d, const struct usb_ep *ep, void (*done)(struct usb_pipe *, int, uint32_t), void *ctx)
{
    struct usb_pipe *p = d->hc->ops->pipe_open(d, ep);
    if (p) { p->done = done ? done : sync_done; p->ctx = ctx; }
    return p;
}

int usb_submit(struct usb_pipe *p, paddr_t phys, uint32_t len)
{
    const struct usb_hc_ops *o = p->dev->hc->ops;
    p->reqlen = len;
    if (p->ep.type == USB_EP_ISOCH) return o->isoch ? o->isoch(p, phys, len) : USB_ENOTSUP;
    return o->submit(p, phys, len);
}

int usb_commit(struct usb_dev *d) { return d->hc->ops->commit(d); }

void usb_pipe_close(struct usb_pipe *p)
{
    if (p->open && p->dev->hc->ops->pipe_close) p->dev->hc->ops->pipe_close(p);
}

int usb_set_interface(struct usb_dev *d, uint8_t num, uint8_t alt)
{
    return usb_control(d, 0x01, 0x0B, alt, num, 0, 0);
}

int usb_find_alt(const struct usb_dev *d, uint8_t num, uint8_t alt, struct usb_iface *out)
{
    int cur = 0;
    for (uint32_t off = 0; off + 2 <= d->cfg_len; ) {
        const uint8_t *b = d->cfg + off;
        if (b[0] < 2 || off + b[0] > d->cfg_len) break;
        if (b[1] == 4 && b[0] >= 9) {
            if (cur) { out->len = (uint16_t)(b - out->d); return 0; }
            if (b[2] == num && b[3] == alt) {
                out->num = b[2]; out->cls = b[5]; out->sub = b[6]; out->proto = b[7];
                out->d = b;
                out->len = (uint16_t)(d->cfg_len - off);
                cur = 1;
            }
        }
        off += b[0];
    }
    return cur ? 0 : -1;
}

void usb_pipe_reset(struct usb_pipe *p) { p->dev->hc->ops->reset_pipe(p); }

int usb_pipe_streams(struct usb_pipe *p, uint32_t n)
{
    const struct usb_hc_ops *o = p->dev->hc->ops;
    if (!o->pipe_streams || !o->submit_stream || p->ep.type != USB_EP_BULK || (1u << p->ep.maxstreams) < n) return USB_ENOTSUP;
    return o->pipe_streams(p, n);
}

int usb_submit_stream(struct usb_pipe *p, uint32_t id, paddr_t phys, uint32_t len)
{
    p->reqlen = len;
    return p->dev->hc->ops->submit_stream(p, id, phys, len);
}

static int bulk_wait(struct usb_pipe *p, paddr_t phys, uint32_t len, uint32_t *actual, uint32_t timeout_ms)
{
    struct usb_dev *d = p->dev;
    if (d->gone) return -2;
    p->sync_done = 0;
    if (usb_submit(p, phys, len) < 0) return -1;
    uint64_t t0 = time_ms();
    for (;;) {
        d->hc->ops->poll(d->hc);
        if (p->sync_done) break;
        if (d->gone) return -2;
        uint64_t dt = time_ms() - t0;
        if (dt > timeout_ms) { kprintf("NTOS: usb: transfer timed out\n"); return -1; }
        if (dt < 3) udelay(30); else sleep_ms(1);
    }
    if (p->sync_status == USB_OK) { if (actual) *actual = p->sync_len; return 0; }
    if (p->sync_status == USB_ESTALL) {
        usb_pipe_reset(p);
        usb_control(d, 0x02, 1, 0, p->ep.addr, 0, 0);                 /* CLEAR_FEATURE(ENDPOINT_HALT) */
        return -3;
    }
    return -1;
}

int usb_bulk(struct usb_pipe *p, paddr_t phys, uint32_t len, uint32_t *actual, uint32_t timeout_ms)
{
    __atomic_fetch_add(&p->dev->busy, 1, __ATOMIC_SEQ_CST);
    int r = bulk_wait(p, phys, len, actual, timeout_ms);
    __atomic_fetch_sub(&p->dev->busy, 1, __ATOMIC_SEQ_CST);
    return r;
}

/* ---- descriptor helpers -------------------------------------------------------------------------------------------- */
int usb_find_ep(const struct usb_iface *ifc, int dir_in, int type, int n, struct usb_ep *out)
{
    for (uint32_t off = 0; off + 2 <= ifc->len; ) {
        const uint8_t *b = ifc->d + off;
        uint8_t blen = b[0];
        if (blen < 2 || off + blen > ifc->len) break;
        if (b[1] == 5 && blen >= 7) {
            int in = (b[2] & 0x80) != 0, t = b[3] & 3;
            if ((dir_in < 0 || in == dir_in) && (!type || t == type) && n-- == 0) {
                out->addr = b[2];
                out->type = (uint8_t)t;
                out->interval = b[6];
                out->burst = (uint8_t)((((b[4] | b[5] << 8) >> 11) & 3));
                if (off + blen + 6 <= ifc->len && b[blen + 1] == 0x30) out->burst = b[blen + 2] & 0x0F;   /* SuperSpeed companion */
                out->maxpkt = (uint16_t)((b[4] | b[5] << 8) & 0x7FF);
                out->maxstreams = 0; out->pipe_id = 0;
                uint32_t nx = off + blen;
                if (nx + 6 <= ifc->len && ifc->d[nx + 1] == 0x30) {            /* SuperSpeed companion: bmAttributes[4:0] = MaxStreams (bulk) */
                    if (t == USB_EP_BULK) out->maxstreams = ifc->d[nx + 3] & 0x1F;
                    nx += ifc->d[nx];
                }
                if (nx + 4 <= ifc->len && ifc->d[nx + 1] == 0x24) out->pipe_id = ifc->d[nx + 2];     /* UAS pipe usage */
                return 0;
            }
        }
        off += blen;
    }
    return -1;
}

const uint8_t *usb_find_desc(const struct usb_iface *ifc, uint8_t type)
{
    for (uint32_t off = 0; off + 2 <= ifc->len; ) {
        const uint8_t *b = ifc->d + off;
        if (b[0] < 2 || off + b[0] > ifc->len) break;
        if (b[1] == type) return b;
        off += b[0];
    }
    return 0;
}

int usb_vendor_id_known(uint16_t vid, uint16_t pid)
{
    for (int k = 0; k < ndrivers; k++)
        if ((drivers[k]->match & USB_M_IDFUNC) && drivers[k]->id_match(vid, pid)) return 1;
    return 0;
}

/* ---- binding ------------------------------------------------------------------------------------------------------- */
static const struct usb_driver *match(const struct usb_dev *d, const struct usb_iface *i)
{
    const struct usb_driver *best = 0;
    for (int k = 0; k < ndrivers; k++) {
        const struct usb_driver *g = drivers[k];
        if ((g->match & USB_M_VIDPID) && (g->vid != d->vid || g->pid != d->pid)) continue;
        if ((g->match & USB_M_IDFUNC) && !g->id_match(d->vid, d->pid)) continue;
        if ((g->match & USB_M_CLASS) && g->cls != i->cls) continue;
        if ((g->match & USB_M_SUB) && g->sub != i->sub) continue;
        if ((g->match & USB_M_PROTO) && g->proto != i->proto) continue;
        if (g->match & (USB_M_VIDPID | USB_M_IDFUNC)) return g;
        if (!best) best = g;
    }
    return best;
}

int usb_bind(struct usb_dev *d)
{
    known_set(d, 1);
    struct usb_iface ifs[USB_MAX_BINDS];
    int n = 0, cur = -1;
    for (uint32_t off = 0; off + 2 <= d->cfg_len; ) {                               /* the interfaces, alternate setting 0 */
        const uint8_t *b = d->cfg + off;
        if (b[0] < 2 || off + b[0] > d->cfg_len) break;
        if (b[1] == 4 && b[0] >= 9) {
            if (cur >= 0) { ifs[cur].len = (uint16_t)(b - ifs[cur].d); cur = -1; }  /* the next interface descriptor ends the previous one */
            if (b[3] == 0 && n < USB_MAX_BINDS) {
                struct usb_iface *i = &ifs[n];
                i->num = b[2]; i->cls = b[5]; i->sub = b[6]; i->proto = b[7];
                i->d = b;
                i->len = (uint16_t)(d->cfg_len - off);
                cur = n++;
            }
        }
        off += b[0];
    }
    int bound[USB_MAX_BINDS], nb = 0;
    for (int k = 0; k < n && d->nbind < USB_MAX_BINDS; k++) {
        const struct usb_driver *g = match(d, &ifs[k]);
        void *priv = 0;
        if (!g || g->probe(d, &ifs[k], &priv) < 0) continue;
        d->bind[d->nbind].drv = g;
        d->bind[d->nbind].priv = priv;
        bound[nb++] = k;
        d->nbind++;
    }
    if (!nb) return 0;
    if (d->hc->ops->commit(d) < 0) { kprintf("NTOS: usb: port %u: device %04x:%04x: configure endpoint failed\n", d->port + 1, d->vid, d->pid); usb_unbind(d); return -1; }
    for (int k = 0; k < nb; k++)
        if (d->bind[k].drv->start) d->bind[k].drv->start(d, &ifs[bound[k]], d->bind[k].priv);
    return nb;
}

void usb_unbind(struct usb_dev *d)
{
    for (int k = 0; k < d->nbind; k++)
        if (d->bind[k].drv->disconnect) d->bind[k].drv->disconnect(d, d->bind[k].priv);
    d->nbind = 0;
    known_set(d, 0);
}
