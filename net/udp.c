/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* UDP: send, receive demux, per-socket datagram queues. */
#include "net_priv.h"

int udp_send_ex(struct net_stack *n, uint32_t sip, uint16_t sport, uint32_t dip, uint16_t dport,
                const void *data, size_t len, bool bcast)
{
    if (len > NET_UDP_MAX || len > (size_t)n->dev->mtu - IP_HLEN - 8) return -NTOS_EINVAL;
    uint8_t *u = TX_PAYLOAD(n);
    wr16(u, sport); wr16(u + 2, dport); wr16(u + 4, (uint16_t)(8 + len)); wr16(u + 6, 0);
    memcpy(u + 8, data, len);
    uint16_t c = net_l4_csum(sip, dip, IPPROTO_UDP, u, 8 + len);
    wr16(u + 6, c ? c : 0xFFFF);
    return ip_output_ex(n, IPPROTO_UDP, sip, dip, 8 + len, bcast);
}
int udp_send(struct net_stack *n, uint32_t sip, uint16_t sport, uint32_t dip, uint16_t dport,
             const void *data, size_t len)
{
    return udp_send_ex(n, sip ? sip : n->ip, sport, dip, dport, data, len, false);
}

struct net_sock *udp_find(struct net_stack *n, uint32_t dst, uint16_t dport)
{
    struct net_sock *any = 0;
    for (int i = 0; i < NET_MAX_SOCKETS; i++) {
        struct net_sock *s = &n->socks[i];
        if (!s->used || s->type != NET_SOCK_UDP || !(s->flags & SF_BOUND) || s->lport != dport) continue;
        if (s->lip == dst) return s;
        if (s->lip == 0) any = s;
    }
    return any;
}

void udp_input(struct net_stack *n, uint32_t src, uint32_t dst, const uint8_t *p, size_t len,
               const uint8_t *ip_pkt, size_t ip_len)
{
    if (len < 8) { n->st.rx_bad++; return; }
    size_t ulen = rd16(p + 4);
    if (ulen < 8 || ulen > len) { n->st.rx_bad++; return; }
    if (rd16(p + 6) != 0) {
        /* verify: sum over pseudo header + datagram including the checksum field must fold to 0xFFFF */
        uint32_t s = (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + IPPROTO_UDP + (uint32_t)ulen;
        if (net_csum(p, ulen, s) != 0xFFFF) { n->st.rx_bad++; return; }
    }
    uint16_t sport = rd16(p), dport = rd16(p + 2);
    const uint8_t *d = p + 8; size_t dl = ulen - 8;

    if (dport == 68 && sport == 67 && n->dhcp_state) { dhcp_input(n, d, dl); return; }
    if (sport == 53) {
        for (int i = 0; i < NET_DNS_QUERIES; i++)
            if (n->dq[i].used == 1 && n->dq[i].sport == dport) { dns_input(n, dport, d, dl); return; }
    }
    if (!n->configured) return;
    struct net_sock *s = udp_find(n, dst, dport);
    if (!s) {
        if (dst == n->ip) icmp_unreach(n, src, ip_pkt, ip_len, 3);
        return;
    }
    if (s->rip && (s->rip != src || s->rport != sport)) return;     /* connected filter */
    if (s->uq_cnt >= NET_UDP_QUEUE || !s->uq || dl > NET_UDP_MAX) return;
    struct udp_dgram *g = &s->uq[(s->uq_head + s->uq_cnt) % NET_UDP_QUEUE];
    g->ip = src; g->port = sport; g->len = (uint16_t)dl;
    memcpy(g->data, d, dl);
    s->uq_cnt++;
    net_changed(n);
}
