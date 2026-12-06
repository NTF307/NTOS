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

#define MSC_LUNS     4              /* logical units probed per device */
#define MSC_LSLOTS   8              /* block device structures per device: a card pulled while its volume is mounted keeps its slot */

/* Device quirks: flags per vendor:product. The built-in table is for devices found misbehaving on real hardware; the command line adds
 * more without a rebuild: usbquirk=VVVV:PPPP:flags[,VVVV:PPPP:flags...] (hex ids; flags: l1..l4 = probe that many LUNs whatever
 * GET MAX LUN says, n = never send GET MAX LUN, s = never send SYNCHRONIZE CACHE, p = no media polling), e.g. usbquirk=0781:5567:ls. */
#define Q_NO_MAXLUN  0x01
#define Q_NO_SYNC    0x02
#define Q_NO_POLL    0x04
struct quirk { uint16_t vid, pid; uint8_t flags, luns; };
static const struct quirk quirk_table[] = {
    { 0, 0, 0, 0 }                                   /* (empty: add entries as devices turn up) */
};

static uint8_t parse_hex(const char **s, uint32_t *v, int max)
{
    *v = 0;
    int n = 0;
    for (; n < max; n++) {
        char c = **s;
        int x = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (x < 0) break;
        *v = *v << 4 | (uint32_t)x;
        (*s)++;
    }
    return (uint8_t)n;
}

static struct quirk quirk_for(uint16_t vid, uint16_t pid)
{
    struct quirk q = { vid, pid, 0, 0 };
    for (unsigned i = 0; i < sizeof quirk_table / sizeof quirk_table[0]; i++)
        if (quirk_table[i].vid == vid && quirk_table[i].pid == pid && vid) { q = quirk_table[i]; break; }
    const char *s = cmdline_get("usbquirk");
    while (s && *s && *s != ' ') {
        uint32_t v, p;
        if (parse_hex(&s, &v, 4) == 4 && *s == ':') {
            s++;
            if (parse_hex(&s, &p, 4) == 4 && *s == ':') {
                s++;
                int hit = v == vid && p == pid;
                while (*s && *s != ',' && *s != ' ') {
                    char c = *s++;
                    if (!hit) continue;
                    if (c == 'l' && *s >= '1' && *s <= '0' + MSC_LUNS) q.luns = (uint8_t)(*s++ - '0');
                    else if (c == 'n') q.flags |= Q_NO_MAXLUN;
                    else if (c == 's') q.flags |= Q_NO_SYNC;
                    else if (c == 'p') q.flags |= Q_NO_POLL;
                }
            }
        }
        while (*s && *s != ',' && *s != ' ') s++;
        if (*s == ',') s++;
    }
    return q;
}

struct msc;
static void msc_eject(struct blkdev *b);
static void msc_lock(struct msc *m, int lun, int on);
struct msc_lun {
    struct blkdev blk;
    struct msc  *m;
    uint8_t      state;                 /* 0 free, 1 registered, 2 dead (medium gone while a volume still points at it: never reused) */
    volatile uint8_t absent;            /* medium removed: I/O fails at once */
    uint8_t      noevent;               /* GET EVENT STATUS NOTIFICATION failed once: not supported */
    uint8_t      optical;               /* INQUIRY device type 5: CD/DVD, read-only, mounted as ISO 9660 at /cdrom */
    uint8_t      rmb;                   /* INQUIRY: removable medium (card reader slot, CD): polled every second; fixed media every 5 s */
    uint64_t     next_poll;             /* time_ms() of the next media check */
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
    struct msc_lun lun[MSC_LSLOTS];
    uint8_t      maxlun;
    uint8_t      qflags;                /* Q_* */
    uint8_t      ejected;               /* bit per LUN: ejected from the desktop, stays unmounted until re-plug (or the card is pulled) */
    uint8_t      uas;                   /* 1: alternate setting 1 (UAS, bulk streams), else Bulk-Only; in/out are then the data pipes */
    struct { struct usb_pipe *p[4]; struct { volatile int done; int status; uint32_t len; } w[4]; } u;   /* UAS: command, status, data-in, data-out */
};
static struct msc msc_pool[MSC_MAX];
static struct mutex pool_mx = MUTEX_INIT;      /* slot allocation / release, and the media poller walking the pool */
static int poller_started;

/* 0 = ok, -1 error/timeout, -2 gone, -3 stall (endpoint recovered) */
/* Panic dump (blkdev.panic_prep): interrupts are off and the other CPUs are stopped, so nothing may sleep or wait for a lock. Transfers
 * are polled without the pipe bookkeeping of usb_bulk(), and the per-device mutex is not taken. */
static volatile int panic_mode;

static int panic_bulk(struct msc *m, int out, paddr_t buf, uint32_t len, uint32_t *actual, uint32_t timeout_ms)
{
    struct usb_pipe *p = out ? m->out : m->in;
    struct usb_dev *d = p->dev;
    p->sync_done = 0;
    if (usb_submit(p, buf, len) < 0) return -1;
    uint64_t t0 = time_ms();
    for (;;) {
        d->hc->ops->poll(d->hc);
        if (p->sync_done) break;
        if (time_ms() - t0 > timeout_ms) return -1;
        udelay(20);
    }
    if (p->sync_status == USB_OK) { if (actual) *actual = p->sync_len; return 0; }
    return p->sync_status == USB_ESTALL ? -3 : -1;
}

static int msc_bulk(struct msc *m, int out, paddr_t buf, uint32_t len, uint32_t *actual, uint32_t timeout_ms)
{
    if (m->gone) return -2;
    if (panic_mode) return panic_bulk(m, out, buf, len, actual, timeout_ms);
    return usb_bulk(out ? m->out : m->in, buf, len, actual, timeout_ms);
}

static void msc_reset_recovery(struct msc *m)
{
    if (m->gone || panic_mode || m->uas) return;
    usb_control(m->d, 0x21, 0xFF, 0, m->iface, 0, 0);                            /* Bulk-Only Mass Storage Reset */
    usb_pipe_reset(m->in);
    usb_control(m->d, 0x02, 1, 0, m->in->ep.addr, 0, 0);
    usb_pipe_reset(m->out);
    usb_control(m->d, 0x02, 1, 0, m->out->ep.addr, 0, 0);
}

/* One SCSI command. data points into the DMA buffer at MSC_DATA_OFF (dir_in: device -> host). Returns 0 = good, 1 = command
 * failed (CHECK CONDITION: ask for sense), <0 = transport error. */
static int uas_cmd(struct msc *m, int lun, const uint8_t *cdb, uint8_t cdblen, int dir_in, uint32_t len, uint32_t *got);
static int msc_cmd(struct msc *m, int lun, const uint8_t *cdb, uint8_t cdblen, int dir_in, uint32_t len, uint32_t *got)
{
    if (m->uas) return uas_cmd(m, lun, cdb, cdblen, dir_in, len, got);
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

/* READ/WRITE of `blocks` device blocks at block number `blk` through the DMA buffer: the 10-byte forms below 2^32 blocks,
 * the 16-byte forms beyond (disks over 2 TB). 0 = ok */
static int msc_blocks(struct msc_lun *lu, uint64_t blk, uint32_t blocks, uint32_t bsz, int write)
{
    struct msc *m = lu->m;
    uint8_t cdb[16];
    uint8_t len;
    memset(cdb, 0, sizeof cdb);
    if (blk + blocks > 0x100000000ull) {
        cdb[0] = write ? 0x8A : 0x88;
        for (int k = 0; k < 8; k++) cdb[2 + k] = (uint8_t)(blk >> (56 - 8 * k));
        for (int k = 0; k < 4; k++) cdb[10 + k] = (uint8_t)(blocks >> (24 - 8 * k));
        len = 16;
    } else {
        cdb[0] = write ? 0x2A : 0x28;
        for (int k = 0; k < 4; k++) cdb[2 + k] = (uint8_t)(blk >> (24 - 8 * k));
        cdb[7] = (uint8_t)(blocks >> 8); cdb[8] = (uint8_t)blocks;
        len = 10;
    }
    int r = -1;
    for (int tries = 0; tries < 3 && r; tries++) {
        if (m->gone || lu->absent) return -1;
        uint32_t got = 0;
        r = msc_cmd(m, lu->lun, cdb, len, !write, blocks * bsz, &got);
        if (r == 0 && got != blocks * bsz) r = -1;
        if (r == 1) {                                                            /* clear the condition, then try again */
            uint8_t key = 0, asc = 0;
            msc_request_sense(m, lu->lun, &key, &asc);
            r = -1;
            if (lu->optical && (key == 6 || (key == 2 && asc == 0x3A))) { lu->absent = 1; return -1; }   /* the disc was taken out or swapped: never read the new one under the old volume (the poller remounts) */
        }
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
    if (!panic_mode) mutex_lock(&m->mx);
    int rc = 0;
    while (n && !rc) {
        uint32_t sub = (uint32_t)(lba & (per - 1));                              /* 512-byte sectors into the first block */
        uint32_t max = (MSC_DATA / bsz) * per - sub;
        uint32_t c = n > max ? max : n;                                          /* sectors in this round */
        uint32_t blocks = (sub + c + per - 1) / per;
        uint64_t blk = lba >> lu->shift;
        uint8_t *data = m->buf + MSC_DATA_OFF;
        if (write) {
            if ((sub || (c % per)) && msc_blocks(lu, blk, blocks, bsz, 0)) { rc = -1; break; }   /* partial blocks: read-modify-write */
            memcpy(data + (size_t)sub * 512, p, (size_t)c * 512);
            if (msc_blocks(lu, blk, blocks, bsz, 1)) { rc = -1; break; }
        } else {
            if (msc_blocks(lu, blk, blocks, bsz, 0)) { rc = -1; break; }
            memcpy(p, data + (size_t)sub * 512, (size_t)c * 512);
        }
        p += (size_t)c * 512; lba += c; n -= c;
    }
    if (!panic_mode) mutex_unlock(&m->mx);
    return rc;
}

static int msc_panic_prep(struct blkdev *b)
{
    struct msc_lun *lu = b->drv;
    if (lu->m->gone || lu->absent || !lu->m->buf || lu->m->uas) return -1;        /* UAS: no polled panic path */
    panic_mode = 1;
    return 0;
}

static int msc_read(struct blkdev *b, uint64_t lba, uint32_t n, void *buf) { return msc_rw(b, lba, n, buf, 0); }
static int msc_write(struct blkdev *b, uint64_t lba, uint32_t n, const void *buf) { return msc_rw(b, lba, n, (void *)(uintptr_t)buf, 1); }

static int msc_flush(struct blkdev *b)
{
    struct msc_lun *lu = b->drv;
    struct msc *m = lu->m;
    static const uint8_t cdb[10] = { 0x35 };                                     /* SYNCHRONIZE CACHE(10): whole medium */
    mutex_lock(&m->mx);
    int r = m->gone || lu->absent ? -2 : (m->qflags & Q_NO_SYNC) ? 0 : msc_cmd(m, lu->lun, cdb, 10, 0, 0, 0);
    if (r == 1) { msc_request_sense(m, lu->lun, 0, 0); r = 0; }                  /* "not supported": the stick has no cache to flush */
    mutex_unlock(&m->mx);
    return r < 0 ? -1 : 0;
}


/* ---- USB Attached SCSI (UAS) -------------------------------------------------------------------------------------------
 * Alternate setting 1 of the storage interface (class 08, subclass 06, protocol 62): four bulk pipes instead of two. Commands go out on the command pipe as 32-byte
 * Command IUs; the status IU (and Read/Write Ready IUs) come back on the status pipe, and data moves on the data pipes. The status and data pipes use bulk
 * streams: the stream id is the command's tag, so the device can answer each command on its own stream. One command at a time here (the I/O path is serialised),
 * tags cycle 1..3. If the controller or the device has no streams, the device stays on alternate setting 0 (BOT, above): nothing is lost but speed. */
#define UAS_IU_COMMAND 0x01
#define UAS_IU_STATUS  0x03
#define UAS_IU_READY_R 0x06
#define UAS_IU_READY_W 0x07
enum { UW_CMD, UW_STAT, UW_DIN, UW_DOUT };

static void uas_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct msc *m = p->ctx;
    int i = p == m->u.p[UW_CMD] ? UW_CMD : p == m->u.p[UW_STAT] ? UW_STAT : p == m->u.p[UW_DIN] ? UW_DIN : UW_DOUT;
    m->u.w[i].status = status;
    m->u.w[i].len = len;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    m->u.w[i].done = 1;
}

/* Waits (polling the controller) until pipe i completed; 0 = done, -1 = timeout, -2 = device gone */
static int uas_wait(struct msc *m, int i, uint32_t timeout_ms)
{
    struct usb_dev *d = m->d;
    uint64_t t0 = time_ms();
    for (;;) {
        d->hc->ops->poll(d->hc);
        if (m->u.w[i].done) return 0;
        if (d->gone || m->gone) return -2;
        uint64_t dt = time_ms() - t0;
        if (dt > timeout_ms) return -1;
        if (dt < 3) udelay(30); else sleep_ms(1);
    }
}

static void uas_recover(struct msc *m)                                          /* after a timeout or an error: empty every pipe, drop whatever was queued */
{
    if (m->gone) return;
    for (int i = 0; i < 4; i++) {
        usb_pipe_reset(m->u.p[i]);
        usb_control(m->d, 0x02, 1, 0, m->u.p[i]->ep.addr, 0, 0);
    }
}

static int uas_cmd(struct msc *m, int lun, const uint8_t *cdb, uint8_t cdblen, int dir_in, uint32_t len, uint32_t *got)
{
    struct usb_dev *d = m->d;
    uint8_t *iu = m->buf, *st = m->buf + 64;
    if (cdblen > 16) return -1;
    __atomic_fetch_add(&d->busy, 1, __ATOMIC_SEQ_CST);
    int rc = -1;
    uint32_t tag = 1 + (m->tag++ % 3);
    int di = dir_in ? UW_DIN : UW_DOUT;
    for (int i = 0; i < 4; i++) m->u.w[i].done = 0;
    memset(iu, 0, 32);
    iu[0] = UAS_IU_COMMAND;
    iu[2] = (uint8_t)(tag >> 8); iu[3] = (uint8_t)tag;
    iu[9] = (uint8_t)lun;                                                          /* single-level LUN: byte 1 of the 8 */
    memcpy(iu + 16, cdb, cdblen);
    memset(st, 0, 64);
    if (usb_submit_stream(m->u.p[UW_STAT], tag, m->buf_phys + 64, 64) < 0) goto out;      /* the status first, like the device may answer at once */
    if (usb_submit(m->u.p[UW_CMD], m->buf_phys, 32) < 0) goto out;
    if (len && usb_submit_stream(m->u.p[di], tag, m->buf_phys + MSC_DATA_OFF, len) < 0) goto out;
    int r;
    for (;;) {                                                                     /* the status IU; Read/Write Ready IUs on the way are only flow control */
        r = uas_wait(m, UW_STAT, 8000);
        if (r) { if (r == -1) { kprintf("NTOS: usb storage: UAS command %02x timed out\n", cdb[0]); uas_recover(m); } rc = r == -2 ? -2 : -1; goto out; }
        if (m->u.w[UW_STAT].status != USB_OK) { uas_recover(m); goto out; }
        uint8_t id = st[0];
        uint32_t rtag = (uint32_t)st[2] << 8 | st[3];
        if (rtag != tag) { uas_recover(m); goto out; }
        if (id == UAS_IU_READY_R || id == UAS_IU_READY_W) {
            m->u.w[UW_STAT].done = 0;
            if (usb_submit_stream(m->u.p[UW_STAT], tag, m->buf_phys + 64, 64) < 0) goto out;
            continue;
        }
        if (id != UAS_IU_STATUS) { uas_recover(m); goto out; }
        break;
    }
    uint8_t status = st[6];
    uint32_t n = 0;
    if (len) {                                                                     /* the data stage has completed or never started (error status) */
        r = uas_wait(m, di, status ? 100 : 8000);
        if (r == 0) n = m->u.w[di].status == USB_OK ? m->u.w[di].len : 0;
        else if (r == -2) { rc = -2; goto out; }
        else if (status == 0) { kprintf("NTOS: usb storage: UAS data stage timed out\n"); uas_recover(m); goto out; }
        else uas_recover(m);                                                       /* error status and no data: drop the queued data TRB */
    }
    if (got) *got = n;
    rc = status == 0 ? 0 : 1;
out:
    __atomic_fetch_sub(&d->busy, 1, __ATOMIC_SEQ_CST);
    return rc;
}

/* Opens the four UAS pipes of interface alt (streams on the status and data pipes) and, when `select`, switches interface `num` to alternate setting 1.
 * 0 = on UAS (m->u filled, m->in/out set), <0 = not possible (nothing left open). */
static int uas_open(struct usb_dev *d, const struct usb_iface *alt_ifc, uint8_t num, struct msc *m, int select)
{
    const struct usb_iface alt = *alt_ifc;
    struct usb_ep ep[4];
    int have = 0;
    for (int n = 0; n < 8; n++) {
        struct usb_ep e;
        if (usb_find_ep(&alt, -1, USB_EP_BULK, n, &e)) break;
        if (e.pipe_id >= 1 && e.pipe_id <= 4 && !(have & (1 << e.pipe_id))) { ep[e.pipe_id - 1] = e; have |= 1 << e.pipe_id; }
    }
    if (have != 0x1E) return -1;
    const char *why = 0;
    for (int i = 1; i < 4 && !why; i++) if (ep[i].maxstreams < 2) why = "the device offers fewer than 4 streams";
    if (why) { kprintf("NTOS: usb storage: %04x:%04x speaks UAS but %s\n", d->vid, d->pid, why); return -1; }
    for (int i = 0; i < 4; i++) {
        m->u.p[i] = usb_pipe_open(d, &ep[i], uas_done, m);
        if (!m->u.p[i]) why = "no pipe";
        else if (i && usb_pipe_streams(m->u.p[i], 4)) why = "the controller has no bulk streams";
        if (why) break;
    }
    if (!why && select && usb_set_interface(d, num, 1) < 0) why = "SET_INTERFACE failed";
    if (why) {
        kprintf("NTOS: usb storage: %04x:%04x speaks UAS but %s\n", d->vid, d->pid, why);
        for (int i = 0; i < 4; i++) if (m->u.p[i]) { usb_pipe_close(m->u.p[i]); m->u.p[i] = 0; }
        return -1;
    }
    m->uas = 1;
    m->in = m->u.p[UW_DIN]; m->out = m->u.p[UW_DOUT];
    return 0;
}

/* A device with a Bulk-Only alternate setting 0 and a UAS alternate setting 1: use UAS when possible. */
static int uas_try(struct usb_dev *d, const struct usb_iface *ifc, struct msc *m)
{
    struct usb_iface alt;
    if (cmdline_has("nouas")) return -1;
    if (usb_find_alt(d, ifc->num, 1, &alt) || alt.cls != 8 || alt.sub != 6 || alt.proto != 0x62) return -1;
    return uas_open(d, &alt, ifc->num, m, 1);
}

static int msc_probe(struct usb_dev *d, const struct usb_iface *ifc, void **priv)
{
    struct usb_ep ein, eout;
    int uas_only = ifc->proto == 0x62;                                           /* alternate setting 0 is UAS itself (no Bulk-Only fallback exists) */
    if (uas_only ? cmdline_has("nouas") : (usb_find_ep(ifc, 1, USB_EP_BULK, 0, &ein) || usb_find_ep(ifc, 0, USB_EP_BULK, 0, &eout))) return -1;
    struct msc *m = 0;
    mutex_lock(&pool_mx);
    for (int i = 0; i < MSC_MAX && !m; i++)
        if (!msc_pool[i].used) { m = &msc_pool[i]; memset(m, 0, sizeof *m); m->used = 1; }
    mutex_unlock(&pool_mx);
    if (!m) { kprintf("NTOS: usb: port %u: too many storage devices\n", d->port + 1); return -1; }
    m->d = d;
    m->iface = ifc->num;
    struct quirk q = quirk_for(d->vid, d->pid);
    m->qflags = q.flags;
    m->maxlun = q.luns ? (uint8_t)(q.luns - 1) : 0;                              /* start(): forced LUN count */
    if (q.flags || q.luns) kprintf("NTOS: usb storage: %04x:%04x quirks: luns=%u flags=%x\n", d->vid, d->pid, q.luns, q.flags);
    m->buf = dma_alloc(65536, 65536, &m->buf_phys);
    if (uas_only) {
        if (!m->buf || uas_open(d, ifc, ifc->num, m, 0)) {                       /* UAS-only device without streams: nothing to fall back to */
            if (m->buf) dma_free(m->buf, 65536);
            m->buf = 0; m->used = 0;
            return -1;
        }
        kprintf("NTOS: usb storage: %04x:%04x on UAS (bulk streams)\n", d->vid, d->pid);
    } else if (m->buf && uas_try(d, ifc, m) == 0) kprintf("NTOS: usb storage: %04x:%04x on UAS (bulk streams)\n", d->vid, d->pid);
    else {
        m->in = usb_pipe_open(d, &ein, 0, m);
        m->out = usb_pipe_open(d, &eout, 0, m);
    }
    *priv = m;
    return 0;                                      /* a failed allocation is noticed in start(); disconnect() cleans up either way */
}

/* One logical unit: wait for the medium (long for LUN 0, short for further card-reader slots), read its size, register it.
 * Called with m->mx NOT held. Returns 1 when a block device was registered. */
static int msc_lun_start(struct usb_dev *d, struct msc *m, int lun, int quick)
{
    uint8_t key = 0, asc = 0, rmb = 1, optical = 0;                              /* unknown: treat as removable */
    int ready = 0;
    mutex_lock(&m->mx);
    if (!m->gone) {
        static const uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
        uint32_t n = 0;
        int r = msc_cmd(m, lun, inq, 6, 1, 36, &n);
        if (r == 0 && n >= 2) { rmb = (m->buf[MSC_DATA_OFF + 1] & 0x80) != 0; optical = (m->buf[MSC_DATA_OFF] & 0x1F) == 5; }
        else if (r == 1) msc_request_sense(m, lun, 0, 0);
    }
    for (int i = 0; i < (quick ? 1 : lun ? 3 : 15) && !ready && !m->gone; i++) {
        static const uint8_t tur[6] = { 0 };
        int r = msc_cmd(m, lun, tur, 6, 0, 0, 0);
        if (r == 0) { ready = 1; break; }
        if (r == 1) msc_request_sense(m, lun, &key, &asc);
        else if (r == -2) break;
        if (!quick) sleep_ms(lun ? 100 : 200);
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
                    blocks = l64 + 1;
                }
            }
        }
    }
    mutex_unlock(&m->mx);
    if (!ready) {
        if (!lun && !quick) kprintf("NTOS: usb storage: port %u %04x:%04x: no medium (sense %x/%02x)\n", d->port + 1, d->vid, d->pid, key, asc);
        return 0;
    }
    if (!blocks || bsz < 512 || bsz > 4096 || (bsz & (bsz - 1))) {
        kprintf("NTOS: usb storage: port %u %04x:%04x lun %d: block size %u not supported\n", d->port + 1, d->vid, d->pid, lun, bsz);
        return 0;
    }
    struct msc_lun *lu = 0;
    for (int i = 0; i < MSC_LSLOTS && !lu; i++) if (m->lun[i].state == 0) lu = &m->lun[i];
    if (!lu) return 0;
    memset(lu, 0, sizeof *lu);
    lu->m = m; lu->lun = (uint8_t)lun;
    lu->rmb = rmb;
    lu->optical = optical;
    lu->next_poll = time_ms() + (rmb ? 1000 : 5000);
    for (lu->shift = 0; (512u << lu->shift) < bsz; lu->shift++) {}
    lu->blk.drv = lu;
    lu->blk.nsect = blocks << lu->shift;
    lu->blk.removable = 1;
    lu->blk.read = msc_read; lu->blk.write = msc_write; lu->blk.flush = msc_flush; lu->blk.eject = msc_eject;
    lu->blk.panic_ok = 1; lu->blk.panic_prep = msc_panic_prep;
    if (optical) { lu->blk.write = 0; lu->blk.ro = 1; lu->blk.optical = 1; lu->blk.panic_ok = 0; lu->blk.panic_prep = 0; }   /* a CD: the volume is ISO 9660 */
    int idx = (int)(m - msc_pool);
    int k = 0;
    lu->blk.name[k++] = 'u'; lu->blk.name[k++] = 's'; lu->blk.name[k++] = 'b'; lu->blk.name[k++] = (char)('0' + idx);
    if (lun) { lu->blk.name[k++] = '.'; lu->blk.name[k++] = (char)('0' + lun); }
    lu->blk.name[k] = 0;
    kprintf("NTOS: usb storage ok port=%u dev=%04x:%04x speed=%u%s lun=%d block=%u%s\n", d->port + 1, d->vid, d->pid, d->speed,
            d->tier ? " (behind a hub)" : "", lun, bsz, bsz != 512 ? " (shown as 512-byte sectors)" : "");
    if (blk_register(&lu->blk)) return 0;
    lu->state = 1;
    if (optical) { mutex_lock(&m->mx); msc_lock(m, lun, 1); mutex_unlock(&m->mx); }
    media_inserted(&lu->blk);
    return 1;
}

/* TEST UNIT READY on one LUN: 0 ready, 1 no medium, 2 medium changed (unit attention), -1 anything else */
static int msc_media_state(struct msc *m, int lun)
{
    static const uint8_t tur[6] = { 0 };
    uint8_t key = 0, asc = 0;
    mutex_lock(&m->mx);
    int r = m->gone ? -2 : msc_cmd(m, lun, tur, 6, 0, 0, 0);
    if (r == 1) msc_request_sense(m, lun, &key, &asc);
    mutex_unlock(&m->mx);
    if (r == 0) return 0;
    if (r != 1) return -1;
    if (key == 2 && asc == 0x3A) return 1;                                       /* NOT READY: medium not present */
    if (key == 6 && asc == 0x28) return 2;                                       /* UNIT ATTENTION: not ready to ready, medium may have changed */
    return -1;
}

/* optical: PREVENT/ALLOW MEDIUM REMOVAL (m->mx held) */
static void msc_lock(struct msc *m, int lun, int on)
{
    uint8_t cdb[6] = { 0x1E, 0, 0, 0, (uint8_t)(on ? 1 : 0), 0 };
    msc_cmd(m, lun, cdb, 6, 0, 0, 0);
}

/* optical: GET EVENT STATUS NOTIFICATION (media class, polled): 1 = the eject button was pressed. Called with m->mx NOT held. */
static int msc_eject_event(struct msc *m, struct msc_lun *lu)
{
    uint8_t cdb[10] = { 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8, 0 };
    uint32_t got = 0;
    int ev = 0;
    if (lu->noevent) return 0;
    mutex_lock(&m->mx);
    if (!m->gone && msc_cmd(m, lu->lun, cdb, 10, 1, 8, &got) == 0 && got >= 4 + 4 && (m->buf[MSC_DATA_OFF + 2] & 7) == 4) ev = m->buf[MSC_DATA_OFF + 4] & 15;
    else lu->noevent = 1;
    mutex_unlock(&m->mx);
    return ev == 1;
}

/* blkdev.eject: after an orderly eject from the desktop. The medium disappears like a pulled card but is not mounted again. */
static void msc_eject(struct blkdev *b)
{
    struct msc_lun *lu = b->drv;
    struct msc *m = lu->m;
    mutex_lock(&pool_mx);
    if (lu->state == 1) {
        if (lu->optical && !m->gone) {                                           /* open the tray */
            static const uint8_t ss[6] = { 0x1B, 0, 0, 0, 0x02, 0 };
            mutex_lock(&m->mx);
            msc_lock(m, lu->lun, 0);
            msc_cmd(m, lu->lun, ss, 6, 0, 0, 0);
            mutex_unlock(&m->mx);
        }
        if (!lu->optical) m->ejected |= (uint8_t)(1u << lu->lun);                /* a card stays in its slot; a disc really leaves the drive */
        lu->absent = 1;
        blk_unregister(&lu->blk);
        kprintf("NTOS: usb storage: %s ejected\n", lu->blk.name);
        lu->state = lu->blk.pinned ? 2 : 0;
    }
    mutex_unlock(&pool_mx);
}

static void msc_lun_remove(struct msc_lun *lu)
{
    lu->absent = 1;                                                              /* I/O on it fails at once */
    media_removed(&lu->blk);
    blk_unregister(&lu->blk);
    kprintf("NTOS: usb storage: %s medium removed\n", lu->blk.name);
    lu->state = lu->blk.pinned ? 2 : 0;                                          /* a mounted volume still points at the structure: it is never reused */
}

/* Once a second: card readers (and removable-medium sticks) get cards inserted and pulled while the reader stays plugged in. */
static void msc_poller(void *arg)
{
    (void)arg;
    for (;;) {
        sleep_ms(1000);
        mutex_lock(&pool_mx);
        for (int i = 0; i < MSC_MAX; i++) {
            struct msc *m = &msc_pool[i];
            if (!m->used || m->gone || !m->d || !m->buf || !m->in || (m->qflags & Q_NO_POLL)) continue;
            for (int lun = 0; lun <= m->maxlun && !m->gone; lun++) {
                struct msc_lun *lu = 0;
                for (int s = 0; s < MSC_LSLOTS; s++) if (m->lun[s].state == 1 && m->lun[s].lun == lun) lu = &m->lun[s];
                if (lu && time_ms() < lu->next_poll) continue;                    /* fixed sticks: every 5 s only */
                int st = msc_media_state(m, lun);
                if (!lu && st == 1) m->ejected &= (uint8_t)~(1u << lun);          /* the card was pulled: a new one may be mounted */
                if (!lu && (m->ejected >> lun & 1)) continue;                    /* ejected: quiet until re-plug */
                if (lu) lu->next_poll = time_ms() + (lu->rmb ? 1000 : 5000);
                if (lu && lu->optical && !lu->absent && st == 0 && msc_eject_event(m, lu)) {   /* the eject button */
                    mutex_unlock(&pool_mx);
                    int e = media_eject_dev(&lu->blk);
                    kprintf("NTOS: media: %s eject button: %s\n", lu->blk.name, e ? "refused (a file is open)" : "ejected");
                    mutex_lock(&pool_mx);
                    break;
                }
                if (lu && lu->optical && lu->absent) st = 2;                      /* a read found the disc gone / swapped */
                if (st == -2 || st == -1) continue;
                if (lu && st != 0) {                                             /* removed, or swapped for another card */
                    msc_lun_remove(lu);
                    lu = 0;
                    if (st == 2) st = msc_media_state(m, lun) == 0 ? 0 : 1;      /* the new card's first ready state */
                }
                if (!lu && st == 0) msc_lun_start(m->d, m, lun, 1);              /* a card was inserted */
            }
        }
        mutex_unlock(&pool_mx);
    }
}

/* Pipes are live: find the logical units (GET MAX LUN) and bring each one up. */
static void msc_start(struct usb_dev *d, const struct usb_iface *ifc, void *priv)
{
    struct msc *m = priv;
    (void)ifc;
    if (!m->buf || !m->in || !m->out) return;
    uint8_t maxlun = m->maxlun;                                                  /* forced by a quirk, else 0 */
    if (!maxlun && !m->uas && !(m->qflags & Q_NO_MAXLUN)) {                       /* (GET MAX LUN is a Bulk-Only request) */
        if (usb_control(d, 0xA1, 0xFE, 0, m->iface, &maxlun, 1) < 0) maxlun = 0;
        if (maxlun >= MSC_LUNS) maxlun = MSC_LUNS - 1;
    }
    m->maxlun = maxlun;
    for (int lun = 0; lun <= maxlun && !m->gone; lun++) msc_lun_start(d, m, lun, 0);
    mutex_lock(&pool_mx);
    int start = !poller_started;
    poller_started = 1;
    mutex_unlock(&pool_mx);
    if (start) thread_create("usb-media", msc_poller, 0);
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
    for (int i = 0; i < MSC_LSLOTS; i++) {
        struct msc_lun *lu = &m->lun[i];
        pinned |= lu->state == 2;                                                /* medium pulled earlier, volume still mounted */
        if (lu->state != 1) continue;
        lu->absent = 1;
        media_removed(&lu->blk);
        blk_unregister(&lu->blk);
        kprintf("NTOS: usb storage: %s removed\n", lu->blk.name);
        pinned |= lu->blk.pinned;
    }
    mutex_lock(&pool_mx);
    if (!pinned) m->used = 0;                      /* no mounted volume points at it: the slot (and its names) can be reused */
    mutex_unlock(&pool_mx);
}

static const struct usb_driver uas_driver = {
    .name = "uas", .match = USB_M_CLASS | USB_M_SUB | USB_M_PROTO, .cls = 8, .sub = 6, .proto = 0x62,
    .probe = msc_probe, .start = msc_start, .disconnect = msc_disconnect,
};

static const struct usb_driver msc_driver = {
    .name = "msc", .match = USB_M_CLASS | USB_M_SUB | USB_M_PROTO, .cls = 8, .sub = 6, .proto = 0x50,
    .probe = msc_probe, .start = msc_start, .disconnect = msc_disconnect,
};

void usb_msc_register(void) { usb_register(&msc_driver); usb_register(&uas_driver); }
