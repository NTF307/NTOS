/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ASIX AX88179 / AX88178A USB 3.0 gigabit Ethernet adapters on the USB core. Register meanings and the init sequence follow OpenBSD
 * axen(4) (ISC) and the register names of the vendor driver; the code is our own.
 * NOT TESTED ON HARDWARE (QEMU cannot emulate these chips): every init step logs a line so a failure shows where it stopped.
 *
 * Everything is vendor control requests: MAC registers (request 1, wValue = register, wIndex = length) and the internal gigabit PHY
 * (request 2, wValue = PHY address 3, wIndex = MII register). One bulk-in endpoint carries several received packets per transfer
 * (framing and its parser: drivers/net/axen_frame.c, fuzzed on the host), one bulk-out the frames to send, each with an 8-byte header.
 * Link is found by polling the PHY's status register twice a second. The device registers as an ntos_netdev; unplugging unregisters it.
 * Not covered: checksum/TSO offload (switched off, the stack checks), VLAN, multicast filtering (all multicast is accepted), the
 * AX88772D. */
#include "usb.h"
#include <ntos/netdev.h>
#include "../vfs.h"                                 /* random_bytes */
#include "../../drivers/net/axen_frame.h"
#include "../../drivers/net/axen_ids.h"

#define NRX    2
#define RXMAX  32768
#define NTX    4
#define TXSZ   2048
#define PHY_ID 3

/* MAC registers */
#define R_USB_UPLINK   0x02
#define R_GENSTATUS    0x03
#define R_UNK_05       0x05
#define R_MONITOR      0x24
#define R_UNK_28       0x28
#define R_PHYCLK       0x33
#define R_RX_COE       0x34
#define R_TX_COE       0x35
#define R_PAUSE_HIGH   0x54
#define R_PAUSE_LOW    0x55
#define R_RXCTL        0x0b
#define R_MEDIUM       0x22
#define R_PHYPWR       0x26
#define R_QCTRL        0x2e
#define R_NODE_ID      0x10
#define R_MCAST        0x16
#define R_EEPROM_STAT  0x43

struct axen {
    struct usb_dev *d;
    struct ntos_netdev nd;
    struct usb_pipe *in, *out;
    uint32_t rxsz;
    int trailer4;
    volatile int gone, registered, thread_started, thread_done, ioerr;
    uint8_t *rx; paddr_t rx_phys;
    uint8_t *tx; paddr_t tx_phys;
    uint32_t rx_next, tx_next;
    volatile int tx_inflight;
    ntos_spinlock txlock;
    uint32_t errors, rx_drops;
};

/* ---- register access ------------------------------------------------------------------------------------------------ */
static void ctl(struct axen *e, int wr, uint8_t req, uint16_t value, uint16_t index, void *buf, uint16_t len)
{
    if (usb_control(e->d, wr ? 0x40 : 0xC0, req, value, index, buf, len) < 0) e->ioerr = 1;
}
static uint8_t mrd1(struct axen *e, uint8_t reg) { uint8_t v = 0; ctl(e, 0, 1, reg, 1, &v, 1); return v; }
static void mwr1(struct axen *e, uint8_t reg, uint8_t v) { ctl(e, 1, 1, reg, 1, &v, 1); }
static uint16_t mrd2(struct axen *e, uint8_t reg) { uint8_t t[2] = { 0, 0 }; ctl(e, 0, 1, reg, 2, t, 2); return (uint16_t)(t[0] | t[1] << 8); }
static void mwr2(struct axen *e, uint8_t reg, uint16_t v) { uint8_t t[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; ctl(e, 1, 1, reg, 2, t, 2); }
static uint16_t phy_rd(struct axen *e, uint8_t reg) { uint8_t t[2] = { 0, 0 }; ctl(e, 0, 2, PHY_ID, reg, t, 2); return (uint16_t)(t[0] | t[1] << 8); }
static void phy_wr(struct axen *e, uint8_t reg, uint16_t v) { uint8_t t[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; ctl(e, 1, 2, PHY_ID, reg, t, 2); }

static void step(const char *what) { kprintf("NTOS: usb axen: %s\n", what); }

/* ---- bring-up (ax88179_init of OpenBSD, minus the OS plumbing) ------------------------------------------------------- */
static int chip_init(struct axen *e)
{
    uint8_t v;
    (void)mrd1(e, R_UNK_05);
    v = mrd1(e, R_GENSTATUS);
    kprintf("NTOS: usb axen: general status %02x (%s)\n", v, (v & 4) ? "UA2" : "UA1");
    step("PHY power-up");
    mwr2(e, R_PHYPWR, 0);
    mwr2(e, R_PHYPWR, 0x0020);                                         /* IPRL */
    sleep_ms(200);
    step("clock mode");
    mwr1(e, R_PHYCLK, 0x02 | 0x01);                                    /* ACS | BCS */
    sleep_ms(100);
    mwr1(e, R_MONITOR, 0);
    {                                                                  /* auto detach, if the EEPROM asks for it */
        uint8_t t[2] = { 0xff, 0xff };
        ctl(e, 0, 4, R_EEPROM_STAT, 2, t, 2);
        uint16_t ee = (uint16_t)(t[0] | t[1] << 8);
        if (ee != 0xffff && !(ee & 0x0100)) {
            step("enabling auto detach");
            mwr1(e, R_PHYCLK, 0);
            mwr1(e, R_PHYCLK, 0x08);                                   /* ULR */
            sleep_ms(100);
            mwr2(e, R_PHYPWR, mrd2(e, R_PHYPWR) | 0x1000);
            sleep_ms(200);
        }
    }
    step("bulk-in queue for the bus speed");
    v = mrd1(e, R_USB_UPLINK);
    uint8_t q[5];
    switch (v) {
    case 0x01: q[0] = 0x07; q[1] = 0xcc; q[2] = 0x4c; q[3] = 8 - 1;  q[4] = 0x08; e->rxsz = 8192; break;     /* full speed */
    case 0x02: q[0] = 0x07; q[1] = 0x02; q[2] = 0xa0; q[3] = 16 - 1; q[4] = 0xff; e->rxsz = 16384; break;    /* high speed */
    case 0x04: q[0] = 0x07; q[1] = 0x4f; q[2] = 0x00; q[3] = 24 - 1; q[4] = 0xff; e->rxsz = 24576; break;    /* super speed */
    default: kprintf("NTOS: usb axen: unknown uplink speed %02x\n", v); return -1;
    }
    ctl(e, 1, 1, R_QCTRL, 5, q, 5);
    step("MAC address");
    ctl(e, 1, 1, R_NODE_ID, 6, e->nd.mac, 6);
    mwr1(e, R_PAUSE_LOW, 0x34);
    mwr1(e, R_PAUSE_HIGH, 0x52);
    mwr1(e, R_RX_COE, 0);                                              /* checksum offload off: the stack verifies */
    mwr1(e, R_TX_COE, 0);
    step("receive control");
    uint8_t mc[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    ctl(e, 1, 1, R_MCAST, 8, mc, 8);
    mwr2(e, R_RXCTL, 0x0200 | 0x0100 | 0x0008 | 0x0020 | 0x0002 | 0x0010 | 0x0080);   /* IPE, drop CRC errors, auto bulk, phys+all multicast, broadcast, start */
    mwr1(e, R_MONITOR, 0x40 | 0x20 | 0x04);                            /* PMETYPE | PMEPOL | RWMP */
    mwr2(e, R_MEDIUM, 0x0001 | 0x0002 | 0x0004 | 0x0010 | 0x0020 | 0x0100);   /* provisional: gigabit, full duplex, flow control, receive on */
    sleep_ms(100);
    mwr1(e, R_UNK_28, 0x01);
    return 0;
}

static void phy_setup(struct axen *e)
{
    phy_wr(e, 0x1f, 0x0005);                                           /* the vendor's PHY tweak (OpenBSD "phy hack") */
    phy_wr(e, 0x0c, 0x0000);
    uint16_t v = phy_rd(e, 0x01);
    phy_wr(e, 0x01, v | 0x0080);
    phy_wr(e, 0x1f, 0x0000);
    phy_wr(e, 0x00, 0x8000);                                           /* BMCR reset */
    for (int i = 0; i < 100 && (phy_rd(e, 0x00) & 0x8000) && !e->ioerr; i++) sleep_ms(5);
    phy_wr(e, 0x04, 0x01e1 | 0x0400 | 0x0800);                         /* ANAR: 10/100, pause */
    phy_wr(e, 0x09, 0x0300);                                           /* gigabit full/half */
    phy_wr(e, 0x00, 0x1000 | 0x0200);                                  /* autoneg enable + restart */
}

/* PHY specific status (reg 0x11): link 0x0400, speed 0xc000 (0x8000 = 1000, 0x4000 = 100), full duplex 0x2000. -1 = unreadable */
static int link_state(struct axen *e, uint32_t *mbps, int *fdx)
{
    uint16_t s = phy_rd(e, 0x11);
    if (e->ioerr) return -1;
    *mbps = (s & 0xc000) == 0x8000 ? 1000 : (s & 0xc000) == 0x4000 ? 100 : 10;
    *fdx = (s & 0x2000) != 0;
    return (s & 0x0400) ? 1 : 0;
}

static void set_medium(struct axen *e, uint32_t mbps, int fdx)
{
    uint16_t m = 0x0100 | 0x0004 | 0x0010 | 0x0020;                    /* receive on, always-one, flow control */
    if (fdx) m |= 0x0002;
    if (mbps == 1000) m |= 0x0001 | 0x0008;
    else if (mbps == 100) m |= 0x0200;
    mwr2(e, R_MEDIUM, m);
}

/* ---- receive / transmit ---------------------------------------------------------------------------------------------- */
static void rx_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct axen *e = p->ctx;
    if (e->gone || !e->registered) return;
    uint32_t i = e->rx_next;
    e->rx_next = (i + 1) % NRX;
    uint8_t *buf = e->rx + (size_t)i * RXMAX;
    if (status == USB_OK && len <= e->rxsz) {
        struct axen_rx r;
        const uint8_t *f;
        uint32_t flen;
        if (axen_rx_begin(&r, buf, len, e->trailer4) < 0) e->errors++;
        else {
            int rv;
            while ((rv = axen_rx_next(&r, &f, &flen, &e->rx_drops)) == 1) netdev_rx(&e->nd, f, flen);
            if (rv < 0) e->errors++;
        }
    } else if (status != USB_OK) e->errors++;
    usb_submit(p, e->rx_phys + (paddr_t)i * RXMAX, e->rxsz);
}

static void tx_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct axen *e = p->ctx;
    (void)len;
    if (status != USB_OK) e->errors++;
    __atomic_fetch_sub(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
}

static int axen_xmit(struct ntos_netdev *nd, const void *frame, size_t len)
{
    struct axen *e = nd->priv;
    if (e->gone || len == 0 || len > NTOS_ETH_FRAME_MAX) { nd->tx_dropped++; return -NTOS_EAGAIN; }
    spin_lock(&e->txlock);
    if (__atomic_load_n(&e->tx_inflight, __ATOMIC_SEQ_CST) >= NTX) { spin_unlock(&e->txlock); nd->tx_dropped++; return -NTOS_EAGAIN; }
    uint32_t i = e->tx_next;
    e->tx_next = (i + 1) % NTX;
    uint32_t n = axen_tx_build(e->tx + (size_t)i * TXSZ, TXSZ, frame, (uint32_t)len, e->out->ep.maxpkt);
    if (!n) { spin_unlock(&e->txlock); nd->tx_dropped++; return -NTOS_EAGAIN; }
    __atomic_fetch_add(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
    int r = usb_submit(e->out, e->tx_phys + (paddr_t)i * TXSZ, n);
    if (r < 0) __atomic_fetch_sub(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
    spin_unlock(&e->txlock);
    if (r < 0) { nd->tx_dropped++; return -NTOS_EAGAIN; }
    nd->tx_packets++;
    return 0;
}
static const struct ntos_netdev_ops axen_ops = { axen_xmit, 0 };

/* link watcher: twice a second; ends when the device goes away */
static void axen_poll(void *arg)
{
    struct axen *e = arg;
    int last = -1;
    while (!e->gone) {
        for (int i = 0; i < 5 && !e->gone; i++) sleep_ms(100);
        if (e->gone) break;
        uint32_t mb;
        int fdx, l = link_state(e, &mb, &fdx);
        if (l < 0) { e->ioerr = 0; continue; }
        if (l != last && e->registered) {
            last = l;
            if (l) set_medium(e, mb, fdx);
            netdev_link_changed(&e->nd, l != 0, mb);
            kprintf("NTOS: usb axen: %s link %s %u Mbit/s\n", e->nd.name, l ? "up" : "down", l ? mb : 0u);
        }
    }
    e->thread_done = 1;
    thread_exit();
}

/* ---- driver ---------------------------------------------------------------------------------------------------------- */
static int axen_match(uint16_t vid, uint16_t pid) { return axen_lookup(vid, pid) != 0; }

static int axen_probe(struct usb_dev *d, const struct usb_iface *ifc, void **priv)
{
    struct usb_ep ein, eout;
    if (ifc->cls != 0xff || usb_find_ep(ifc, 1, USB_EP_BULK, 0, &ein) || usb_find_ep(ifc, 0, USB_EP_BULK, 0, &eout)) return -1;
    struct axen *e = kzalloc(sizeof *e);
    if (!e) return -1;
    e->d = d;
    e->rx = dma_alloc((size_t)NRX * RXMAX, RXMAX, &e->rx_phys);                 /* aligned: a transfer never crosses a 64 KiB boundary */
    e->tx = dma_alloc((size_t)NTX * TXSZ, 4096, &e->tx_phys);
    e->in = usb_pipe_open(d, &ein, rx_done, e);
    e->out = usb_pipe_open(d, &eout, tx_done, e);
    if (!e->rx || !e->tx || !e->in || !e->out) {
        if (e->rx) dma_free(e->rx, (size_t)NRX * RXMAX);
        if (e->tx) dma_free(e->tx, (size_t)NTX * TXSZ);
        kfree(e);
        return -1;
    }
    *priv = e;
    return 0;
}

static void fail(struct axen *e, const char *why) { kprintf("NTOS: usb axen: %s: giving up on this device\n", why); e->gone = 1; }

static void axen_start(struct usb_dev *d, const struct usb_iface *ifc, void *priv)
{
    struct axen *e = priv;
    (void)ifc;
    kprintf("NTOS: usb axen: port=%u dev=%04x:%04x speed=%u: starting\n", d->port + 1, d->vid, d->pid, d->speed);
    uint8_t dd[18] = { 0 };
    uint16_t bcd = 0;
    if (usb_control(d, 0x80, 6, 0x0100, 0, dd, 18) >= 14) bcd = (uint16_t)(dd[12] | dd[13] << 8);
    e->trailer4 = !(bcd == 0x0200 || bcd == 0x0300);                           /* the A revision does not pad each packet with 4 bytes */
    kprintf("NTOS: usb axen: bcdDevice %04x: %s\n", bcd, e->trailer4 ? "AX88179" : "AX88179A/178A revision");
    step("reading the MAC address");
    uint8_t m[6] = { 0, 0, 0, 0, 0, 0 };
    ctl(e, 0, 1, R_NODE_ID, 6, m, 6);
    int ok = 0;
    for (int i = 0; i < 6; i++) { e->nd.mac[i] = m[i]; if (m[i]) ok = 1; }
    if (!ok || (m[0] & 1) || e->ioerr) {
        e->ioerr = 0;
        step("no valid MAC address in the chip: using a random one");
        random_bytes(e->nd.mac, 6);
        e->nd.mac[0] = (uint8_t)((e->nd.mac[0] & 0xFE) | 0x02);
    }
    step("chip init");
    if (chip_init(e) < 0 || e->ioerr) { fail(e, e->ioerr ? "control transfer failed during chip init" : "chip init"); return; }
    step("PHY reset and autonegotiation");
    phy_setup(e);
    if (e->ioerr) { fail(e, "control transfer failed during PHY setup"); return; }
    e->nd.mtu = NTOS_ETH_MTU;
    e->nd.ops = &axen_ops;
    e->nd.priv = e;
    uint32_t mb = 100;
    int fdx = 1, l = link_state(e, &mb, &fdx);
    if (l > 0) set_medium(e, mb, fdx);
    e->nd.link_up = l > 0;
    e->nd.speed_mbps = mb;
    e->registered = 1;
    if (netdev_register(&e->nd) < 0) { e->registered = 0; fail(e, "no free network device slot"); return; }
    for (uint32_t i = 0; i < NRX; i++) usb_submit(e->in, e->rx_phys + (paddr_t)i * RXMAX, e->rxsz);
    e->thread_started = 1;
    thread_create("usb-axen", axen_poll, e);
    kprintf("NTOS: usb net ok port=%u dev=%04x:%04x %s mac=%02x:%02x:%02x:%02x:%02x:%02x link=%s\n", d->port + 1, d->vid, d->pid, e->nd.name,
            e->nd.mac[0], e->nd.mac[1], e->nd.mac[2], e->nd.mac[3], e->nd.mac[4], e->nd.mac[5], l > 0 ? "up" : "down");
}

static void axen_disconnect(struct usb_dev *d, void *priv)
{
    struct axen *e = priv;
    (void)d;
    e->gone = 1;
    if (e->in) e->in->done = 0;
    if (e->out) e->out->done = 0;
    if (e->registered) { e->registered = 0; netdev_unregister(&e->nd); }
    while (e->thread_started && !e->thread_done) sleep_ms(10);                 /* the link watcher leaves within 100 ms */
    if (e->rx) dma_free(e->rx, (size_t)NRX * RXMAX);
    if (e->tx) dma_free(e->tx, (size_t)NTX * TXSZ);
    kfree(e);
}

static const struct usb_driver axen_driver = {
    .name = "ax88179", .match = USB_M_IDFUNC | USB_M_CLASS, .cls = 0xff, .id_match = axen_match,
    .probe = axen_probe, .start = axen_start, .disconnect = axen_disconnect,
};

void usb_axen_register(void) { usb_register(&axen_driver); }
