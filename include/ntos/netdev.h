/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS network device interface: between NIC drivers and the TCP/IP stack.
 * FROZEN interface.
 *
 * The stack never touches hardware; drivers never parse protocols.
 * Frames are raw Ethernet II (dst MAC, src MAC, ethertype, payload), no FCS.
 */
#ifndef NTOS_NETDEV_H
#define NTOS_NETDEV_H

#include <ntos/types.h>

#define NTOS_ETH_ALEN     6
#define NTOS_ETH_MTU      1500
#define NTOS_ETH_FRAME_MAX 1514

struct ntos_netdev;

struct ntos_netdev_ops {
    /* Queue one frame for transmit. May copy; buffer is free on return.
     * Returns 0, or -NTOS_EAGAIN if the TX ring is full. */
    int  (*xmit)(struct ntos_netdev *dev, const void *frame, size_t len);
    void (*set_promisc)(struct ntos_netdev *dev, bool on);   /* may be NULL */
};

struct ntos_netdev {
    char     name[16];                 /* "eth0", assigned by netdev_register */
    uint8_t  mac[NTOS_ETH_ALEN];
    uint16_t mtu;
    bool     link_up;
    uint32_t speed_mbps;
    const struct ntos_netdev_ops *ops;
    void    *priv;                     /* driver state */
    /* stats */
    uint64_t rx_packets, tx_packets, rx_dropped, tx_dropped;
    void    *stack_priv;               /* owned by the network stack */
};

/* driver -> stack */
int  netdev_register(struct ntos_netdev *dev);
void netdev_rx(struct ntos_netdev *dev, const void *frame, size_t len); /* any context; stack copies */
void netdev_link_changed(struct ntos_netdev *dev, bool up, uint32_t speed_mbps);
/* Hot-unplug (USB NICs): take a registered device away. dev must not be used after this returns: the stack no longer calls its
 * xmit (an xmit in flight has finished), netdev_rx for it is ignored, and if it carried the stack the stack moves to the next
 * device with link up (DHCP restarts there) or waits for one. Call from a thread that may sleep. */
void netdev_unregister(struct ntos_netdev *dev);

#endif
