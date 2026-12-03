/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Private definitions shared by the net/ modules. Not a public interface. */
#ifndef NTOS_NET_PRIV_H
#define NTOS_NET_PRIV_H

#include <string.h>
#include "net.h"

#define NET_MAX_SOCKETS   32
#define NET_ARP_ENTRIES   16
#define NET_PENDING_PKTS  4
#define NET_DNS_CACHE     16
#define NET_DNS_QUERIES   4
#define NET_UDP_QUEUE     8
#define NET_UDP_MAX       1472
#define NET_OOO_RANGES    4
#define NET_HOST_MAX      64

#define ETH_HLEN 14
#define IP_HLEN  20
#define ETHERTYPE_IP  0x0800
#define ETHERTYPE_ARP 0x0806
#define IPPROTO_ICMP 1
#define IPPROTO_TCP  6
#define IPPROTO_UDP  17

/* tuning, in ms */
#define ARP_RETRY_MS     1000
#define ARP_RETRIES      3
#define ARP_TTL_MS       300000u
#define ARP_NEG_MS       5000
#define TCP_RTO_INIT     1000
#define TCP_RTO_MIN      200
#define TCP_RTO_MAX      60000
#define TCP_DELACK_MS    40
#define TCP_MAX_RETRIES  9
#define TCP_SYN_RETRIES  6
#define TCP_FINWAIT2_MS  60000
#define TCP_PERSIST_MIN  500

/* tcp states (also returned by net_tcp_state) */
enum {
    TCPS_CLOSED, TCPS_LISTEN, TCPS_SYN_SENT, TCPS_SYN_RCVD, TCPS_ESTABLISHED,
    TCPS_FIN_WAIT1, TCPS_FIN_WAIT2, TCPS_CLOSE_WAIT, TCPS_CLOSING, TCPS_LAST_ACK,
    TCPS_TIME_WAIT
};

/* socket flags */
#define SF_USER_CLOSED 0x01   /* user called close(); slot lingers until TCP is done */
#define SF_BOUND       0x02
#define SF_RD_SHUT     0x04
#define SF_FIN_QUEUED  0x08   /* user will send no more data; FIN follows the data */
#define SF_FIN_SENT    0x10
#define SF_RCVD_FIN    0x20   /* peer FIN delivered in order */
#define SF_ACCEPTQ     0x40   /* child waiting in a listener's accept queue */
#define SF_ACKNOW      0x80   /* ACK must go out */

struct udp_dgram {
    uint32_t ip;
    uint16_t port, len;
    uint8_t  data[NET_UDP_MAX];
};

struct ooo_range { uint32_t seq, len; };

struct net_sock {
    uint8_t  used, type, state, flags;
    int      err;                       /* pending error (positive errno) */
    uint32_t lip, rip;
    uint16_t lport, rport;
    int16_t  parent;                    /* listener index for accept-queue children, else -1 */
    uint16_t backlog;
    bool     connecting;                /* connect() was issued on this socket */
    uint32_t acc_seq;                   /* order in a listener's accept queue */
    /* UDP */
    struct udp_dgram *uq;
    uint8_t  uq_head, uq_cnt;
    /* TCP */
    uint32_t iss, snd_una, snd_nxt, snd_max, snd_wnd, snd_wl1, snd_wl2, snd_wnd_max;
    uint32_t irs, rcv_nxt, rcv_adv;
    uint32_t tx_base;                   /* seq of first byte in tx ring */
    uint32_t fin_seq;                   /* seq of our FIN once queued */
    uint32_t ofin_seq;                  /* peer FIN seq if it arrived out of order */
    bool     ofin_valid;
    uint8_t  snd_ws, rcv_ws;            /* shifts */
    bool     ws_ok;
    uint16_t mss;                       /* send MSS */
    uint16_t peer_mss;
    uint32_t cwnd, ssthresh, recover;
    bool     in_recovery;
    uint8_t  dupacks, rexmits;
    uint32_t srtt, rttvar, rto;         /* ms; srtt<<3, rttvar<<2 BSD style kept in ms*8 / ms*4 */
    bool     rtt_active, have_rtt;
    uint32_t rtt_seq; uint64_t rtt_time;
    uint64_t t_rexmit, t_delack, t_2msl;   /* absolute ms deadlines, 0 = off */
    bool     persist;
    uint8_t  unacked_segs;
    uint8_t *txb; uint32_t tx_size, tx_head, tx_len;
    uint8_t *rxb; uint32_t rx_size, rx_head, rx_len;
    struct ooo_range ooo[NET_OOO_RANGES];
};

struct arp_entry {
    uint32_t ip;
    uint8_t  mac[6];
    uint8_t  state;                      /* 0 free, 1 resolving, 2 valid, 3 failed */
    uint8_t  tries;
    uint64_t t;                          /* retry deadline / expiry */
};

struct pending_pkt {
    uint32_t nexthop;
    uint16_t len;
    bool     used;
    uint8_t  frame[1514];
};

struct dns_cache_ent { char host[NET_HOST_MAX]; uint32_t ip; uint64_t expires; uint8_t used; };
struct dns_query {
    uint8_t  used, state;                /* 1 in flight, 2 done ok, 3 done error */
    char     host[NET_HOST_MAX];
    uint16_t id, sport;
    uint8_t  server, tries;
    int      err;
    uint32_t ip;
    uint64_t deadline;
};

struct net_stack {
    struct net_backend be;
    struct net_config cfg;
    struct ntos_netdev *dev;
    uint32_t gen;
    /* addressing (host order) */
    uint32_t ip, mask, gw, dns[2];
    bool     configured, from_dhcp;
    /* dhcp */
    uint8_t  dhcp_state;                 /* 0 off, 1 selecting, 2 requesting, 3 bound, 4 renewing, 5 rebinding */
    uint32_t dhcp_xid, dhcp_server, dhcp_offer;
    uint32_t dhcp_lease_s, dhcp_t1_s, dhcp_t2_s;
    uint64_t dhcp_bound_at, dhcp_deadline;
    uint8_t  dhcp_tries;
    /* arp */
    struct arp_entry arp[NET_ARP_ENTRIES];
    struct pending_pkt pend[NET_PENDING_PKTS];
    /* dns */
    struct dns_cache_ent dcache[NET_DNS_CACHE];
    struct dns_query dq[NET_DNS_QUERIES];
    /* ping */
    uint8_t  ping_state;                 /* 0 idle 1 waiting 2 done */
    uint16_t ping_id, ping_seq;
    uint32_t ping_dst, ping_from; uint64_t ping_t0; uint32_t ping_rtt;
    uint16_t ip_id;
    uint16_t next_port;
    uint32_t acc_ctr;
    struct net_sock socks[NET_MAX_SOCKETS];
    struct net_stats st;
    uint8_t  txbuf[1536];
};

/* ---- byte helpers (network order, alignment-safe) ---- */
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
/* API ip_be <-> host order (memory bytes in network order, little-endian host) */
static inline uint32_t ip_from_be(uint32_t be) { return __builtin_bswap32(be); }
static inline uint32_t ip_to_be(uint32_t h)    { return __builtin_bswap32(h); }
static inline int32_t  seq_diff(uint32_t a, uint32_t b) { return (int32_t)(a - b); }
#define SEQ_LT(a, b)  (seq_diff((a), (b)) < 0)
#define SEQ_LEQ(a, b) (seq_diff((a), (b)) <= 0)
#define SEQ_GT(a, b)  (seq_diff((a), (b)) > 0)
#define SEQ_GEQ(a, b) (seq_diff((a), (b)) >= 0)
static inline uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }

static inline uint64_t net_now(const struct net_stack *n) { return n->be.now_ms(n->be.ctx); }
static inline void net_changed(struct net_stack *n) { n->gen++; if (n->be.wake) n->be.wake(n->be.ctx); }
uint32_t net_rand(struct net_stack *n);

/* checksums */
uint16_t net_csum(const void *data, size_t len, uint32_t init);          /* returns folded, not inverted sum */
uint16_t net_l4_csum(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *seg, size_t len);

/* net.c */
int  ip_output(struct net_stack *n, uint8_t proto, uint32_t dst, size_t payload_len);   /* payload already at txbuf+34 */
int  ip_output_ex(struct net_stack *n, uint8_t proto, uint32_t src, uint32_t dst, size_t payload_len, bool force_bcast);
#define TX_PAYLOAD(n)((n)->txbuf + ETH_HLEN + IP_HLEN)
#define TX_PAYLOAD_MAX (1514 - ETH_HLEN - IP_HLEN)
void arp_input(struct net_stack *n, const uint8_t *p, size_t len);
void arp_poll(struct net_stack *n, uint64_t now);
uint64_t arp_next(struct net_stack *n);
void icmp_input(struct net_stack *n, uint32_t src, uint32_t dst, const uint8_t *p, size_t len);
void icmp_unreach(struct net_stack *n, uint32_t to, const uint8_t *ip_pkt, size_t len, uint8_t code);
void icmp_poll(struct net_stack *n, uint64_t now);
void net_deconfigure(struct net_stack *n);
bool net_is_local(const struct net_stack *n, uint32_t ip);

/* udp.c */
void udp_input(struct net_stack *n, uint32_t src, uint32_t dst, const uint8_t *p, size_t len, const uint8_t *ip_pkt, size_t ip_len);
int  udp_send(struct net_stack *n, uint32_t sip, uint16_t sport, uint32_t dip, uint16_t dport, const void *data, size_t len);
int  udp_send_ex(struct net_stack *n, uint32_t sip, uint16_t sport, uint32_t dip, uint16_t dport, const void *data, size_t len, bool bcast);
struct net_sock *udp_find(struct net_stack *n, uint32_t dst, uint16_t dport);

/* dhcp.c / dns.c */
void dhcp_start(struct net_stack *n);
void dhcp_input(struct net_stack *n, const uint8_t *p, size_t len);
void dhcp_poll(struct net_stack *n, uint64_t now);
uint64_t dhcp_next(struct net_stack *n);
void dns_input(struct net_stack *n, uint16_t dport, const uint8_t *p, size_t len);
void dns_poll(struct net_stack *n, uint64_t now);
uint64_t dns_next(struct net_stack *n);

/* tcp.c */
void tcp_input(struct net_stack *n, uint32_t src, uint32_t dst, const uint8_t *p, size_t len);
void tcp_poll(struct net_stack *n, uint64_t now);
uint64_t tcp_next(struct net_stack *n);
int  tcp_connect(struct net_stack *n, struct net_sock *s);
int  tcp_listen(struct net_stack *n, struct net_sock *s, int backlog);
ssize_t tcp_send(struct net_stack *n, struct net_sock *s, const uint8_t *buf, size_t len);
ssize_t tcp_recv(struct net_stack *n, struct net_sock *s, uint8_t *buf, size_t len, bool peek);
void tcp_close(struct net_stack *n, struct net_sock *s);
void tcp_shutdown_wr(struct net_stack *n, struct net_sock *s);
void tcp_abort(struct net_stack *n, struct net_sock *s, bool send_rst);
void tcp_free_bufs(struct net_stack *n, struct net_sock *s);
int  tcp_alloc_bufs(struct net_stack *n, struct net_sock *s);

/* sock.c internals */
int  sock_alloc(struct net_stack *n, int type);
void sock_release(struct net_stack *n, struct net_sock *s);
uint16_t sock_ephemeral(struct net_stack *n, uint8_t type);
void *net_alloc(struct net_stack *n, size_t sz);
void net_free(struct net_stack *n, void *p);

#endif
