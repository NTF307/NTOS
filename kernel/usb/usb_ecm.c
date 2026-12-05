/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB CDC Ethernet (ECM) class driver on the USB core: USB network adapters, QEMU `usb-net`. The control interface (class 02,
 * subclass 06) names the data interface in its Union descriptor; the data interface's alternate setting 1 has the bulk IN/OUT
 * pair that carries one Ethernet frame per transfer. The MAC address is the iMACAddress string. The device registers as an
 * ntos_netdev; unplugging unregisters it (the stack moves to another NIC). Receive keeps NRX buffers queued; transmit copies
 * the frame into one of NTX buffers. A frame that would end on a packet boundary gets one padding byte (no zero-length packet
 * needed). Notifications (link, speed) are not used: link is up while the device is there. */
#include "usb.h"
#include <ntos/netdev.h>
#include "../vfs.h"                                 /* random_bytes */

#define NRX    8
#define NTX    8
#define BUFSZ  2048

struct ecm {
    struct usb_dev *d;
    struct ntos_netdev nd;
    struct usb_pipe *in, *out;
    uint8_t ctl_if, data_if;
    volatile int gone, registered;
    uint8_t *buf; paddr_t buf_phys;                /* NRX receive buffers, then NTX transmit buffers */
    uint32_t rx_next, tx_next;
    volatile int tx_inflight;
    ntos_spinlock txlock;
    uint32_t errors;
};

/* ---- receive / transmit ---------------------------------------------------------------------------------------------- */
static void rx_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct ecm *e = p->ctx;
    if (e->gone || !e->registered) return;
    uint32_t i = e->rx_next;
    e->rx_next = (i + 1) % NRX;
    if (status == USB_OK && len >= 14 && len <= BUFSZ) netdev_rx(&e->nd, e->buf + (size_t)i * BUFSZ, len);
    else if (status != USB_OK) e->errors++;
    usb_submit(p, e->buf_phys + (paddr_t)i * BUFSZ, BUFSZ);
}

static void tx_done(struct usb_pipe *p, int status, uint32_t len)
{
    struct ecm *e = p->ctx;
    (void)len;
    if (status != USB_OK) e->errors++;
    __atomic_fetch_sub(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
}

static int ecm_xmit(struct ntos_netdev *nd, const void *frame, size_t len)
{
    struct ecm *e = nd->priv;
    if (e->gone || len == 0 || len > NTOS_ETH_FRAME_MAX) { nd->tx_dropped++; return -NTOS_EAGAIN; }
    spin_lock(&e->txlock);
    if (__atomic_load_n(&e->tx_inflight, __ATOMIC_SEQ_CST) >= NTX) { spin_unlock(&e->txlock); nd->tx_dropped++; return -NTOS_EAGAIN; }
    uint32_t i = e->tx_next;
    e->tx_next = (i + 1) % NTX;
    uint8_t *dst = e->buf + (size_t)(NRX + i) * BUFSZ;
    memcpy(dst, frame, len);
    if (e->out->ep.maxpkt && len % e->out->ep.maxpkt == 0) dst[len++] = 0;       /* ends on a packet boundary: pad so the transfer ends short */
    __atomic_fetch_add(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
    int r = usb_submit(e->out, e->buf_phys + (paddr_t)(NRX + i) * BUFSZ, (uint32_t)len);
    if (r < 0) __atomic_fetch_sub(&e->tx_inflight, 1, __ATOMIC_SEQ_CST);
    spin_unlock(&e->txlock);
    if (r < 0) { nd->tx_dropped++; return -NTOS_EAGAIN; }
    nd->tx_packets++;
    return 0;
}
static const struct ntos_netdev_ops ecm_ops = { ecm_xmit, 0 };

/* ---- descriptors ----------------------------------------------------------------------------------------------------- */
static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

/* iMACAddress: a string descriptor of 12 hex digits (UTF-16LE); 0 on success */
static int read_mac(struct usb_dev *d, uint8_t idx, uint8_t *mac)
{
    uint8_t s[64];
    if (!idx) return -1;
    int n = usb_control(d, 0x80, 6, (uint16_t)(0x0300 | idx), 0x0409, s, sizeof s);
    if (n < 26 || s[1] != 3 || s[0] < 26) return -1;
    for (int i = 0; i < 6; i++) {
        int h = hexval(s[2 + 4 * i]), l = hexval(s[4 + 4 * i]);
        if (h < 0 || l < 0) return -1;
        mac[i] = (uint8_t)(h << 4 | l);
    }
    return 0;
}

/* ---- driver ---------------------------------------------------------------------------------------------------------- */
static int ecm_probe(struct usb_dev *d, const struct usb_iface *ifc, void **priv)
{
    uint8_t union_slave = 0, imac = 0;
    uint16_t mss = 0;
    int have_union = 0;
    for (uint32_t off = 0; off + 2 <= ifc->len; ) {
        const uint8_t *b = ifc->d + off;
        if (b[0] < 2 || off + b[0] > ifc->len) break;
        if (b[1] == 0x24 && b[0] >= 5 && b[2] == 6) { union_slave = b[4]; have_union = 1; }          /* Union: master, first slave */
        else if (b[1] == 0x24 && b[0] >= 13 && b[2] == 0x0F) { imac = b[3]; mss = (uint16_t)(b[8] | b[9] << 8); }   /* Ethernet Networking */
        off += b[0];
    }
    (void)mss;
    struct ecm *e = kzalloc(sizeof *e);
    if (!e) return -1;
    e->d = d;
    e->ctl_if = ifc->num;
    e->data_if = have_union ? union_slave : (uint8_t)(ifc->num + 1);
    struct usb_iface a;
    struct usb_ep ein, eout;
    if (usb_find_alt(d, e->data_if, 1, &a) < 0 || usb_find_ep(&a, 1, USB_EP_BULK, 0, &ein) || usb_find_ep(&a, 0, USB_EP_BULK, 0, &eout)) {
        kfree(e);
        return -1;
    }
    if (read_mac(d, imac, e->nd.mac) < 0) {                                  /* no usable string: a locally administered random address */
        random_bytes(e->nd.mac, 6);
        e->nd.mac[0] = (uint8_t)((e->nd.mac[0] & 0xFE) | 0x02);
    }
    e->buf = dma_alloc((size_t)(NRX + NTX) * BUFSZ, 4096, &e->buf_phys);
    e->in = usb_pipe_open(d, &ein, rx_done, e);
    e->out = usb_pipe_open(d, &eout, tx_done, e);
    if (!e->buf || !e->in || !e->out) {
        if (e->buf) dma_free(e->buf, (size_t)(NRX + NTX) * BUFSZ);
        kfree(e);
        return -1;
    }
    *priv = e;
    return 0;
}

static void ecm_start(struct usb_dev *d, const struct usb_iface *ifc, void *priv)
{
    struct ecm *e = priv;
    (void)ifc;
    if (usb_set_interface(d, e->data_if, 1) < 0) { kprintf("NTOS: usb net: SET_INTERFACE failed\n"); e->gone = 1; return; }
    usb_control(d, 0x21, 0x43, 0x000E, e->ctl_if, 0, 0);                    /* SET_ETHERNET_PACKET_FILTER: directed, broadcast, all multicast */
    e->nd.mtu = NTOS_ETH_MTU;
    e->nd.ops = &ecm_ops;
    e->nd.priv = e;
    e->nd.link_up = true;
    e->nd.speed_mbps = d->speed >= 4 ? 1000 : d->speed == 3 ? 480 : 100;
    e->registered = 1;
    if (netdev_register(&e->nd) < 0) { e->registered = 0; e->gone = 1; kprintf("NTOS: usb net: no free network device slot\n"); return; }
    for (uint32_t i = 0; i < NRX; i++) usb_submit(e->in, e->buf_phys + (paddr_t)i * BUFSZ, BUFSZ);
    kprintf("NTOS: usb net ok port=%u dev=%04x:%04x %s mac=%02x:%02x:%02x:%02x:%02x:%02x\n", d->port + 1, d->vid, d->pid, e->nd.name,
            e->nd.mac[0], e->nd.mac[1], e->nd.mac[2], e->nd.mac[3], e->nd.mac[4], e->nd.mac[5]);
}

static void ecm_disconnect(struct usb_dev *d, void *priv)
{
    struct ecm *e = priv;
    (void)d;
    e->gone = 1;
    if (e->in) e->in->done = 0;
    if (e->out) e->out->done = 0;
    if (e->registered) { e->registered = 0; netdev_unregister(&e->nd); }
    if (e->buf) dma_free(e->buf, (size_t)(NRX + NTX) * BUFSZ);
    kfree(e);
}

static const struct usb_driver ecm_driver = {
    .name = "cdc-ecm", .match = USB_M_CLASS | USB_M_SUB, .cls = 2, .sub = 6,
    .probe = ecm_probe, .start = ecm_start, .disconnect = ecm_disconnect,
};

void usb_ecm_register(void) { usb_register(&ecm_driver); }
