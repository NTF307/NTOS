/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB mass storage class driver on the USB core: Bulk-Only Transport + SCSI (sticks, card readers).
 * One interface class 08 / subclass 06 / protocol 50 per device with up to MSC_LUNS logical units (card readers: one per slot
 * that holds a card). Every LUN with a medium is registered as a block device ("usb0", "usb0.1", ...) once TEST UNIT READY and
 * READ CAPACITY succeed. Block sizes 512, 1024, 2048 and 4096 are shown to the rest of the system as 512-byte sectors (writes
 * that do not cover whole blocks read-modify-write). All transfers go through one 64 KiB-aligned DMA buffer
 * (CBW/CSW at the start, up to 32 KiB of data behind them), serialised by m->mx. I/O runs in the caller's thread (usb_bulk polls
 * the controller itself). Unplugging sets dev->gone first: every wait fails within a millisecond, and disconnect() waits for
 * the mutex before it frees anything. */
#include "usb.h"
#include "../blk.h"

#define MSC_MAX      8
#define MSC_DATA     (32 * 1024)
#define MSC_DATA_OFF 4096
#define MSC_CSW_SIG  0x53425355u

#define MSC_LUNS     4

struct msc;
struct msc_lun {
    struct blkdev blk;
    struct msc  *m;
    uint8_t      lun;
    uint8_t      shift;                 /* log2(block size / 512) */
};

struct msc {
    int          used;
    volatile int gone;
    struct mutex mx;
    struct usb_dev *d;
    struct usb_pipe *in, *out;
    uint8_t      iface;
    uint8_t     *buf;  paddr_t buf_phys;
    uint32_t     tag;
    struct msc_lun lun[MSC_LUNS];
    int          nlun;                  /* LUN structures in use (registered or not) */
};
static struct msc msc_pool[MSC_MAX];

/* 0 = ok, -1 error/timeout, -2 gone, -3 stall (endpoint recovered) */
static int msc_bulk(struct msc *m, int out, paddr_t buf, uint32_t len, uint32_t *actual, uint32_t timeout_ms)
{
    if (m->gone) return -2;
    return usb_bulk(out ? m->out : m->in, buf, len, actual, timeout_ms);
}

static void msc_reset_recovery(struct msc *m)
{
    if (m->gone) return;
    usb_control(m->d, 0x21, 0xFF, 0, m->iface, 0, 0);                            /* Bulk-Only Mass Storage Reset */
    usb_pipe_reset(m->in);
    usb_control(m->d, 0x02, 1, 0, m->in->ep.addr, 0, 0);
    usb_pipe_reset(m->out);
    usb_control(m->d, 0x02, 1, 0, m->out->ep.addr, 0, 0);
}

/* One SCSI command. data points into the DMA buffer at MSC_DATA_OFF (dir_in: device -> host). Returns 0 = good, 1 = command
 * failed (CHECK CONDITION: ask for sense), <0 = transport error. */
static int msc_cmd(struct msc *m, int lun, const uint8_t *cdb, uint8_t cdblen, int dir_in, uint32_t len, uint32_t *got)
{
    uint8_t *cbw = m->buf, *csw = m->buf + 64;
    uint32_t n = 0;
    memset(cbw, 0, 31);
    uint32_t tag = ++m->tag;
    cbw[0] = 'U'; cbw[1] = 'S'; cbw[2] = 'B'; cbw[3] = 'C';
    cbw[4] = (uint8_t)tag; cbw[5] = (uint8_t)(tag >> 8); cbw[6] = (uint8_t)(tag >> 16); cbw[7] = (uint8_t)(tag >> 24);
    cbw[8] = (uint8_t)len; cbw[9] = (uint8_t)(len >> 8); cbw[10] = (uint8_t)(len >> 16); cbw[11] = (uint8_t)(len >> 24);
    cbw[12] = dir_in ? 0x80 : 0;
    cbw[13] = (uint8_t)lun;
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

static int msc_request_sense(struct msc *m, int lun, uint8_t *key, uint8_t *asc)
{
    static const uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 };
    uint32_t n = 0;
    int r = msc_cmd(m, lun, cdb, 6, 1, 18, &n);
    if (r < 0) return r;
    if (key) *key = n > 2 ? m->buf[MSC_DATA_OFF + 2] & 0xF : 0;
    if (asc) *asc = n > 12 ? m->buf[MSC_DATA_OFF + 12] : 0;
    return 0;
}

/* READ(10)/WRITE(10) of `blocks` device blocks at block number `blk` through the DMA buffer. 0 = ok */
static int msc_blocks(struct msc *m, int lun, uint32_t blk, uint32_t blocks, uint32_t bsz, int write)
{
    uint8_t cdb[10] = { write ? 0x2A : 0x28, 0, (uint8_t)(blk >> 24), (uint8_t)(blk >> 16), (uint8_t)(blk >> 8), (uint8_t)blk, 0,
                        (uint8_t)(blocks >> 8), (uint8_t)blocks, 0 };
    int r = -1;
    for (int tries = 0; tries < 3 && r; tries++) {
        if (m->gone) return -1;
        uint32_t got = 0;
        r = msc_cmd(m, lun, cdb, 10, !write, blocks * bsz, &got);
        if (r == 0 && got != blocks * bsz) r = -1;
        if (r == 1) { msc_request_sense(m, lun, 0, 0); r = -1; }                 /* clear the condition, then try again */
        if (r == -2) return -1;
    }
    return r ? -1 : 0;
}

static int msc_rw(struct blkdev *b, uint64_t lba, uint32_t n, void *buf, int write)
{
    struct msc_lun *lu = b->drv;
    struct msc *m = lu->m;
    uint8_t *p = buf;
    uint32_t per = 1u << lu->shift, bsz = 512u * per;
    mutex_lock(&m->mx);
    int rc = 0;
    while (n && !rc) {
        uint32_t sub = (uint32_t)(lba & (per - 1));                              /* 512-byte sectors into the first block */
        uint32_t max = (MSC_DATA / bsz) * per - sub;
        uint32_t c = n > max ? max : n;                                          /* sectors in this round */
        uint32_t blocks = (sub + c + per - 1) / per;
        uint32_t blk = (uint32_t)(lba >> lu->shift);
        uint8_t *data = m->buf + MSC_DATA_OFF;
        if (write) {
            if ((sub || (c % per)) && msc_blocks(m, lu->lun, blk, blocks, bsz, 0)) { rc = -1; break; }   /* partial blocks: read-modify-write */
            memcpy(data + (size_t)sub * 512, p, (size_t)c * 512);
            if (msc_blocks(m, lu->lun, blk, blocks, bsz, 1)) { rc = -1; break; }
        } else {
            if (msc_blocks(m, lu->lun, blk, blocks, bsz, 0)) { rc = -1; break; }
            memcpy(p, data + (size_t)sub * 512, (size_t)c * 512);
        }
        p += (size_t)c * 512; lba += c; n -= c;
    }
    mutex_unlock(&m->mx);
    return rc;
}

static int msc_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf) { return msc_rw(b, lba, n, buf, 0); }
static int msc_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf) { return msc_rw(b, lba, n, (void *)(uintptr_t)buf, 1); }

static int msc_flush(struct blkdev *b)
{
    struct msc_lun *lu = b->drv;
    struct msc *m = lu->m;
    static const uint8_t cdb[10] = { 0x35 };                                     /* SYNCHRONIZE CACHE(10): whole medium */
    mutex_lock(&m->mx);
    int r = m->gone ? -2 : msc_cmd(m, lu->lun, cdb, 10, 0, 0, 0);
    if (r == 1) { msc_request_sense(m, lu->lun, 0, 0); r = 0; }                  /* "not supported": the stick has no cache to flush */
    mutex_unlock(&m->mx);
    return r < 0 ? -1 : 0;
}

static int msc_probe(struct usb_dev *d, const struct usb_iface *ifc, void **priv)
{
    struct usb_ep ein, eout;
    if (usb_find_ep(ifc, 1, USB_EP_BULK, 0, &ein) || usb_find_ep(ifc, 0, USB_EP_BULK, 0, &eout)) return -1;
    struct msc *m = 0;
    for (int i = 0; i < MSC_MAX && !m; i++)
        if (!msc_pool[i].used) { m = &msc_pool[i]; memset(m, 0, sizeof *m); m->used = 1; }
    if (!m) { kprintf("NTOS: usb: port %u: too many storage devices\n", d->port + 1); return -1; }
    m->d = d;
    m->iface = ifc->num;
    m->buf = dma_alloc(65536, 65536, &m->buf_phys);
    m->in = usb_pipe_open(d, &ein, 0, m);
    m->out = usb_pipe_open(d, &eout, 0, m);
    *priv = m;
    return 0;                                      /* a failed allocation is noticed in start(); disconnect() cleans up either way */
}

/* One logical unit: wait for the medium (long for LUN 0, short for further card-reader slots), read its size, register it.
 * Called with m->mx NOT held. Returns 1 when a block device was registered. */
static int msc_lun_start(struct usb_dev *d, struct msc *m, int lun)
{
    uint8_t key = 0, asc = 0;
    int ready = 0;
    mutex_lock(&m->mx);
    for (int i = 0; i < (lun ? 3 : 15) && !ready && !m->gone; i++) {
        static const uint8_t tur[6] = { 0 };
        int r = msc_cmd(m, lun, tur, 6, 0, 0, 0);
        if (r == 0) { ready = 1; break; }
        if (r == 1) msc_request_sense(m, lun, &key, &asc);
        else if (r == -2) break;
        sleep_ms(lun ? 100 : 200);
    }
    uint64_t blocks = 0;
    uint32_t bsz = 0;
    if (ready) {
        static const uint8_t cap[10] = { 0x25 };
        uint32_t got = 0;
        if (msc_cmd(m, lun, cap, 10, 1, 8, &got) == 0 && got == 8) {
            const uint8_t *c = m->buf + MSC_DATA_OFF;
            uint32_t last = (uint32_t)c[0] << 24 | c[1] << 16 | c[2] << 8 | c[3];
            bsz = (uint32_t)c[4] << 24 | c[5] << 16 | c[6] << 8 | c[7];
            blocks = (uint64_t)last + 1;
            if (last == 0xFFFFFFFFu) {                                           /* more than 2^32 blocks: READ CAPACITY(16) */
                static const uint8_t cap16[16] = { 0x9E, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0 };
                if (msc_cmd(m, lun, cap16, 16, 1, 32, &got) == 0 && got >= 12) {
                    uint64_t l64 = 0;
                    for (int k = 0; k < 8; k++) l64 = l64 << 8 | c[k];
                    bsz = (uint32_t)c[8] << 24 | c[9] << 16 | c[10] << 8 | c[11];
                    blocks = l64 + 1 > 0xFFFFFFFFull ? 0xFFFFFFFFull : l64 + 1;  /* READ(10)/WRITE(10) address 2^32 blocks */
                }
            }
        }
    }
    mutex_unlock(&m->mx);
    if (!ready) {
        if (!lun) kprintf("NTOS: usb storage: port %u %04x:%04x: no medium (sense %x/%02x)\n", d->port + 1, d->vid, d->pid, key, asc);
        return 0;
    }
    if (!blocks || bsz < 512 || bsz > 4096 || (bsz & (bsz - 1))) {
        kprintf("NTOS: usb storage: port %u %04x:%04x lun %d: block size %u not supported\n", d->port + 1, d->vid, d->pid, lun, bsz);
        return 0;
    }
    struct msc_lun *lu = &m->lun[lun];
    lu->m = m; lu->lun = (uint8_t)lun;
    for (lu->shift = 0; (512u << lu->shift) < bsz; lu->shift++) {}
    lu->blk.drv = lu;
    lu->blk.nsect = blocks << lu->shift;
    lu->blk.removable = 1;
    lu->blk.read = msc_read; lu->blk.write = msc_write; lu->blk.flush = msc_flush;
    int idx = (int)(m - msc_pool);
    int k = 0;
    lu->blk.name[k++] = 'u'; lu->blk.name[k++] = 's'; lu->blk.name[k++] = 'b'; lu->blk.name[k++] = (char)('0' + idx);
    if (lun) { lu->blk.name[k++] = '.'; lu->blk.name[k++] = (char)('0' + lun); }
    lu->blk.name[k] = 0;
    kprintf("NTOS: usb storage ok port=%u dev=%04x:%04x speed=%u%s lun=%d block=%u%s\n", d->port + 1, d->vid, d->pid, d->speed,
            d->tier ? " (behind a hub)" : "", lun, bsz, bsz != 512 ? " (shown as 512-byte sectors)" : "");
    return blk_register(&lu->blk) == 0;
}

/* Pipes are live: find the logical units (GET MAX LUN) and bring each one up. */
static void msc_start(struct usb_dev *d, const struct usb_iface *ifc, void *priv)
{
    struct msc *m = priv;
    (void)ifc;
    if (!m->buf || !m->in || !m->out) return;
    uint8_t maxlun = 0;
    if (usb_control(d, 0xA1, 0xFE, 0, m->iface, &maxlun, 1) < 0 || maxlun >= MSC_LUNS) maxlun = maxlun >= MSC_LUNS ? MSC_LUNS - 1 : 0;
    const char *force = cmdline_get("usbluns");                                  /* quirk / test: probe this many LUNs whatever GET MAX LUN says */
    if (force && force[0] >= '1' && force[0] <= '0' + MSC_LUNS) maxlun = (uint8_t)(force[0] - '1');
    for (int lun = 0; lun <= maxlun && !m->gone; lun++) {
        if (msc_lun_start(d, m, lun)) m->nlun = lun + 1;
    }
}

/* On unplug: stop new I/O, wait for the one in flight, free the DMA memory. The block devices are unregistered; a mounted volume
 * keeps pointing at its structure (pinned: never reused), and its read/write/flush fail at once because m->gone is set. */
static void msc_disconnect(struct usb_dev *d, void *priv)
{
    struct msc *m = priv;
    (void)d;
    m->gone = 1;
    mutex_lock(&m->mx);
    if (m->buf) dma_free(m->buf, 65536);
    m->buf = 0; m->d = 0;
    mutex_unlock(&m->mx);
    int pinned = 0;
    for (int i = 0; i < m->nlun; i++) {
        struct msc_lun *lu = &m->lun[i];
        if (!lu->blk.name[0]) continue;
        blk_unregister(&lu->blk);
        kprintf("NTOS: usb storage: %s removed\n", lu->blk.name);
        pinned |= lu->blk.pinned;
    }
    if (!pinned) m->used = 0;                      /* no mounted volume points at it: the slot (and its names) can be reused */
}

static const struct usb_driver msc_driver = {
    .name = "msc", .match = USB_M_CLASS | USB_M_SUB | USB_M_PROTO, .cls = 8, .sub = 6, .proto = 0x50,
    .probe = msc_probe, .start = msc_start, .disconnect = msc_disconnect,
};

void usb_msc_register(void) { usb_register(&msc_driver); }
