/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* /config/network.conf text <-> struct ntos_net_config (lib/netconf.c):
 *     dhcp
 *     static IP[/LEN] [GATEWAY [DNS [DNS2]]]        (LEN defaults to 24) */
#ifndef NTOS_NETCONF_H
#define NTOS_NETCONF_H
#include <ntos/netcfg.h>

#define NTOS_NETCONF_MAX 96
int  ntos_netconf_parse(const char *s, struct ntos_net_config *c);   /* 0 or -NTOS_EINVAL */
void ntos_netconf_format(const struct ntos_net_config *c, char *out); /* out: NTOS_NETCONF_MAX bytes, ends in a newline */
int  ntos_netconf_ip(const char *s, uint32_t *ip_be);                 /* one dotted quad, nothing after it: 0 or -NTOS_EINVAL */
void ntos_netconf_ip_text(uint32_t ip_be, char out[16]);
#endif
