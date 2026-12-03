/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * NTOS TCP/IP stack (IPv4): Ethernet II, ARP, IPv4, ICMP echo, UDP, DHCP, DNS, TCP.
 *
 * Freestanding C11, no floats, no malloc: memory, time and randomness come from
 * struct net_backend. Only memcpy/memmove/memset/memcmp/strlen from <string.h>.
 *
 * THREADING MODEL
 *   The core is single-threaded. The kernel runs ONE network thread that:
 *     - drains the driver RX queue and calls net_rx() for every frame,
 *     - calls net_poll() when the timer returned by net_next_timer() expires.
 *   Every socket-API call (net_socket ... net_close, net_poll_fds) must also run
 *   on that thread or under the same lock: the kernel puts one mutex around
 *   {net_rx, net_poll, socket API}. netdev_rx() may be called from IRQ context;
 *   the kernel's implementation queues a copy of the frame and wakes the network
 *   thread, which then calls net_rx() with the lock held.
 *
 * SOCKET API
 *   One-to-one with SYS_SOCKET..SYS_POLL and SYS_DNS_RESOLVE, but never blocks.
 *   Calls that cannot complete return -NTOS_EAGAIN. The kernel's syscall layer
 *   blocks the caller on net_generation(): sleep until it changes (the backend
 *   wake() callback fires on every change), then retry. A socket "fd" here is a
 *   small integer index into the stack's table; the kernel maps process fds to it.
 *
 *   IP addresses at the API are "ip_be": a uint32 whose memory bytes are in
 *   network order (192.168.0.1 -> bytes C0 A8 00 01), exactly like SYS_CONNECT.
 *   Ports are plain host-order numbers. Internally addresses are host-order.
 *
 * Limits / documented behaviour
 *   - IPv4 fragments received are dropped (counted in stats.rx_frag_dropped).
 *     Nothing is fragmented on send; oversize UDP sends return -NTOS_EINVAL.
 *   - TCP: MSS + window scale options, NewReno congestion control, RFC 6298 RTO
 *     (min RTO 200 ms like Linux), fast retransmit, delayed ACK (40 ms), zero
 *     window probes, RST handling (RFC 5961 style), TIME_WAIT, listen backlog.
 *     No SACK, no timestamps, no Nagle (writes go out immediately), no keepalive.
 */
#ifndef NTOS_NET_H
#define NTOS_NET_H

#include <ntos/types.h>
#include <ntos/netdev.h>

#define NET_SOCK_TCP 1
#define NET_SOCK_UDP 2

/* Extra error codes (Linux values); NOT in the frozen types.h. See report. */
#define NET_ECONNRESET  104
#define NET_EPIPE       32
#define NET_ENOTCONN    107
#define NET_EISCONN     106
#define NET_EADDRINUSE  98
#define NET_EINPROGRESS NTOS_EAGAIN

/* poll events */
#define NET_POLLIN   0x01
#define NET_POLLOUT  0x04
#define NET_POLLERR  0x08
#define NET_POLLHUP  0x10

/* shutdown(how) */
#define NET_SHUT_RD   0
#define NET_SHUT_WR   1
#define NET_SHUT_RDWR 2

struct net_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

struct net_info {
    uint32_t ip_be, mask_be, gateway_be, dns_be[2];
    uint8_t  mac[6];
    uint8_t  configured;      /* has an IPv4 address */
    uint8_t  dhcp;            /* address came from DHCP */
    uint32_t lease_left_s;
};

struct net_stats {
    uint64_t rx_frames, tx_frames, rx_bad, rx_frag_dropped;
    uint64_t tcp_rexmit, tcp_fast_rexmit, tcp_rst_sent, tcp_rx_ooo, tcp_rx_segs, tcp_tx_segs;
    uint64_t arp_req_sent, dns_queries, dhcp_msgs;
};

struct net_backend {
    void    *ctx;
    void  *(*alloc)(void *ctx, size_t n);          /* zero not required */
    void   (*free)(void *ctx, void *p);
    uint64_t (*now_ms)(void *ctx);                 /* monotonic */
    uint32_t (*random)(void *ctx);                 /* unpredictable */
    void   (*wake)(void *ctx);                     /* optional: state changed */
};

struct net_config {
    uint32_t tcp_rcvbuf;      /* per-connection receive buffer (default 65535*2) */
    uint32_t tcp_sndbuf;      /* per-connection send buffer (default 65535*2) */
    uint32_t time_wait_ms;    /* default 30000 */
    bool     no_dhcp;         /* do not start DHCP in net_up() */
};

typedef struct net_stack net_t;

/* ---- lifecycle ---- */
net_t *net_create(const struct net_backend *be, struct ntos_netdev *dev, const struct net_config *cfg);
void   net_destroy(net_t *n);
/* Start DHCP (unless cfg.no_dhcp). Call once the link is up. */
void   net_up(net_t *n);
/* Static configuration (host-order-agnostic: *_be values). dns2 may be 0. */
void   net_set_static(net_t *n, uint32_t ip_be, uint32_t mask_be, uint32_t gw_be,
                      uint32_t dns1_be, uint32_t dns2_be);

/* ---- driving ---- */
void     net_rx(net_t *n, const void *frame, size_t len);
void     net_poll(net_t *n);                 /* run expired timers */
/* ms until net_poll() must run next (0 = now, 0xFFFFFFFF = nothing pending). */
uint32_t net_next_timer(net_t *n);
/* Bumped on every externally observable state change; block on it. */
uint32_t net_generation(const net_t *n);

/* ---- sockets (SYS_*) ---- */
int net_socket(net_t *n, int type);                                         /* -> fd */
int net_connect(net_t *n, int fd, uint32_t ip_be, uint16_t port);           /* 0 / -EAGAIN while connecting / -err */
int net_bind(net_t *n, int fd, uint32_t ip_be, uint16_t port);
int net_listen(net_t *n, int fd, int backlog);
int net_accept(net_t *n, int fd, uint32_t *ip_be, uint16_t *port);          /* -> new fd or -EAGAIN */
ssize_t net_send(net_t *n, int fd, const void *buf, size_t len, int flags);
ssize_t net_recv(net_t *n, int fd, void *buf, size_t len, int flags);       /* 0 = EOF (TCP) */
ssize_t net_sendto(net_t *n, int fd, const void *buf, size_t len, int flags, uint32_t ip_be, uint16_t port);
ssize_t net_recvfrom(net_t *n, int fd, void *buf, size_t len, int flags, uint32_t *ip_be, uint16_t *port);
int net_shutdown(net_t *n, int fd, int how);
int net_close(net_t *n, int fd);
/* Non-blocking: 0 + *ip_be on success, -EAGAIN while a query is in flight, -ENOENT
 * (NXDOMAIN / no A record), -ETIMEDOUT (no answer), -EHOSTUNREACH (no DNS server). */
int net_dns_resolve(net_t *n, const char *host, uint32_t *ip_be);
int net_info_get(net_t *n, struct net_info *out);
/* Non-blocking poll: fills revents, returns number of ready fds. */
int net_poll_fds(net_t *n, struct net_pollfd *fds, int nfds);

/* ---- ping client (single outstanding request) ---- */
int net_ping_send(net_t *n, uint32_t ip_be, uint16_t seq, uint16_t payload_len);
/* 0 = reply (rtt_ms, from_ip_be filled), -EAGAIN = waiting, -ETIMEDOUT = no reply in 3 s */
int net_ping_result(net_t *n, uint16_t *seq, uint32_t *rtt_ms, uint32_t *from_ip_be);

const struct net_stats *net_get_stats(const net_t *n);
/* Test/diagnostic: TCP state of fd (0 = closed ... see net_priv.h) and negotiated wscale. */
int net_tcp_state(net_t *n, int fd);
int net_tcp_wscale(net_t *n, int fd);
/* number of live socket slots (including lingering TCP) */
int net_sockets_in_use(const net_t *n);

#endif
