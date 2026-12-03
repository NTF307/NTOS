/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* NTOS platform layers for the portable network libraries (tls/, http/) plus small address helpers.
 * Link lib/u/netplat.c (list it in the app's EXTRA file). */
#ifndef NTOS_U_NTOS_NET_H
#define NTOS_U_NTOS_NET_H

#include <ntos.h>
#include "tls.h"
#include "http.h"

/* "a.b.c.d" -> ip_be; 0 on success, -NTOS_EINVAL otherwise */
int  ntos_ip_parse(const char *s, uint32_t *ip_be);
void ntos_ip_fmt(char out[16], uint32_t ip_be);
/* numeric address or DNS name -> ip_be; 0 or -errno */
int  ntos_resolve(const char *host, uint32_t *ip_be);
/* TCP connection to host:port -> fd or -errno */
int  ntos_tcp_connect(const char *host, uint16_t port);

/* Receive timeout used by the platforms below (ms); default 30000 */
extern uint32_t ntos_net_recv_timeout_ms;

/* tls_platform over a connected socket fd (SYS_RECV/SYS_SEND, SYS_RTC_TIME, SYS_RANDOM) */
void ntos_tls_platform(struct tls_platform *tp, int *fd);
/* http_platform over sockets (the connection handle is the socket fd) */
const struct http_platform *ntos_http_platform(void);

#endif
