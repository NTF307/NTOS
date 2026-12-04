/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Network state and configuration records (SYS_NET_INFO, SYS_NET_CONFIG). Kept apart from syscall.h so portable
 * code (Settings, lib/netconf.c) can use them in hosted builds, where the C library defines SYS_OPEN etc. */
#ifndef NTOS_NETCFG_H
#define NTOS_NETCFG_H
#include <ntos/types.h>

struct ntos_net_info {
    uint32_t ip_be, mask_be, gateway_be, dns_be[2];
    uint8_t  mac[6];
    uint8_t  configured;      /* has an IPv4 address */
    uint8_t  dhcp;            /* address came from DHCP */
    uint32_t lease_left_s;
};

/* SYS_NET_CONFIG */
enum { NTOS_NET_DHCP = 0, NTOS_NET_STATIC = 1 };
struct ntos_net_config {
    uint32_t mode;            /* NTOS_NET_DHCP: everything below is ignored */
    uint32_t ip_be, mask_be, gateway_be, dns_be[2];   /* static: gateway and dns may be 0 */
};

#endif
