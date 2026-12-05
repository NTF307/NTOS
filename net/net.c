/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Stack core: lifecycle, Ethernet, ARP, IPv4, ICMP echo, checksums, timers. */
#include "net_priv.h"

#define BCAST_IP 0xFFFFFFFFu

uint32_t net_rand(struct net_stack *n) { return n->be.random(n->be.ctx); }
void *net_alloc(struct net_stack *n, size_t sz) { return n->be.alloc(n->be.ctx, sz); }
void net_free(struct net_stack *n, void *p) { if (p) n->be.free(n->be.ctx, p); }

/* ---------------------------------------------------------------- checksums */
static uint32_t csum_add(const uint8_t *p, size_t len, uint32_t sum)
{
    while (len > 1) { sum += (uint32_t)((p[0] << 8) | p[1]); p += 2; len -= 2; }
    if (len) sum += (uint32_t)p[0] << 8;
    return sum;
}
static uint16_t csum_fold(uint32_t sum)
{
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)sum;
}
uint16_t net_csum(const void *data, size_t len, uint32_t init)
{
    return csum_fold(csum_add((const uint8_t *)data, len, init));
}
/* Final (inverted) L4 checksum over pseudo header + segment. Segment checksum field must be 0. */
uint16_t net_l4_csum(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *seg, size_t len)
{
    uint32_t s = (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + proto + (uint32_t)len;
    return (uint16_t)~csum_fold(csum_add(seg, len, s));
}

/* ---------------------------------------------------------------- addressing */
bool net_is_local(const struct net_stack *n, uint32_t ip)
{
    return n->configured && ip == n->ip;
}
static bool is_bcast(const struct net_stack *n, uint32_t ip)
{
    return ip == BCAST_IP || (n->configured && n->mask != 0xFFFFFFFFu && ip == (n->ip | ~n->mask));
}

void net_deconfigure(struct net_stack *n)
{
    n->configured = false; n->ip = n->mask = n->gw = 0; n->from_dhcp = false;
    memset(n->arp, 0, sizeof n->arp);
    net_changed(n);
}

/* ---------------------------------------------------------------- ARP */
static struct arp_entry *arp_find(struct net_stack *n, uint32_t ip)
{
    for (int i = 0; i < NET_ARP_ENTRIES; i++)
        if (n->arp[i].state && n->arp[i].ip == ip) return &n->arp[i];
    return 0;
}
static struct arp_entry *arp_new(struct net_stack *n, uint32_t ip, uint64_t now)
{
    struct arp_entry *best = 0;
    for (int i = 0; i < NET_ARP_ENTRIES; i++) {
        struct arp_entry *e = &n->arp[i];
        if (!e->state || (e->state == 2 && e->t <= now)) { best = e; break; }
        if (e->state != 1 && (!best || e->t < best->t)) best = e;
    }
    if (!best) best = &n->arp[net_rand(n) % NET_ARP_ENTRIES];
    memset(best, 0, sizeof *best);
    best->ip = ip;
    return best;
}
static void eth_header(uint8_t *f, const uint8_t *dst, const uint8_t *src, uint16_t type)
{
    memcpy(f, dst, 6); memcpy(f + 6, src, 6); wr16(f + 12, type);
}
static void xmit(struct net_stack *n, const uint8_t *frame, size_t len)
{
    if (n->dev->ops->xmit(n->dev, frame, len) == 0) n->st.tx_frames++;
    else n->dev->tx_dropped++;
}
static void arp_send(struct net_stack *n, uint16_t op, const uint8_t *dmac, uint32_t tip)
{
    static const uint8_t bc[6] = {255, 255, 255, 255, 255, 255};
    uint8_t f[ETH_HLEN + 28];
    eth_header(f, op == 1 ? bc : dmac, n->dev->mac, ETHERTYPE_ARP);
    uint8_t *a = f + ETH_HLEN;
    wr16(a, 1); wr16(a + 2, ETHERTYPE_IP); a[4] = 6; a[5] = 4; wr16(a + 6, op);
    memcpy(a + 8, n->dev->mac, 6); wr32(a + 14, n->ip);
    if (op == 1) memset(a + 18, 0, 6); else memcpy(a + 18, dmac, 6);
    wr32(a + 24, tip);
    xmit(n, f, sizeof f);
    if (op == 1) n->st.arp_req_sent++;
}
static void arp_flush(struct net_stack *n, uint32_t ip, const uint8_t *mac)
{
    for (int i = 0; i < NET_PENDING_PKTS; i++) {
        struct pending_pkt *p = &n->pend[i];
        if (p->used && p->nexthop == ip) {
            memcpy(p->frame, mac, 6);
            xmit(n, p->frame, p->len);
            p->used = false;
        }
    }
}
static void arp_learn(struct net_stack *n, uint32_t ip, const uint8_t *mac, bool create)
{
    uint64_t now = net_now(n);
    struct arp_entry *e = arp_find(n, ip);
    if (!e) { if (!create) return; e = arp_new(n, ip, now); }
    memcpy(e->mac, mac, 6); e->state = 2; e->t = now + ARP_TTL_MS; e->tries = 0;
    arp_flush(n, ip, mac);
}
void arp_input(struct net_stack *n, const uint8_t *p, size_t len)
{
    if (len < 28 || rd16(p) != 1 || rd16(p + 2) != ETHERTYPE_IP || p[4] != 6 || p[5] != 4) { n->st.rx_bad++; return; }
    uint16_t op = rd16(p + 6);
    uint32_t sip = rd32(p + 14), tip = rd32(p + 24);
    const uint8_t *smac = p + 8;
    if (sip == 0 || sip == BCAST_IP || (smac[0] & 1)) return;
    bool to_us = n->configured && tip == n->ip;
    if (op == 1) {
        if (!to_us) return;
        arp_learn(n, sip, smac, true);
        arp_send(n, 2, smac, sip);
    } else if (op == 2) {
        arp_learn(n, sip, smac, to_us);
    }
}
void arp_poll(struct net_stack *n, uint64_t now)
{
    for (int i = 0; i < NET_ARP_ENTRIES; i++) {
        struct arp_entry *e = &n->arp[i];
        if (e->state == 1 && e->t <= now) {
            if (e->tries < ARP_RETRIES) { e->tries++; e->t = now + ARP_RETRY_MS; arp_send(n, 1, 0, e->ip); }
            else {
                e->state = 3; e->t = now + ARP_NEG_MS;
                for (int k = 0; k < NET_PENDING_PKTS; k++)
                    if (n->pend[k].used && n->pend[k].nexthop == e->ip) n->pend[k].used = false;
            }
        } else if (e->state == 3 && e->t <= now) e->state = 0;
    }
}
uint64_t arp_next(struct net_stack *n)
{
    uint64_t m = ~0ull;
    for (int i = 0; i < NET_ARP_ENTRIES; i++)
        if ((n->arp[i].state == 1 || n->arp[i].state == 3) && n->arp[i].t < m) m = n->arp[i].t;
    return m;
}

/* ---------------------------------------------------------------- IPv4 output */
int ip_output_ex(struct net_stack *n, uint8_t proto, uint32_t src, uint32_t dst, size_t plen, bool force_bcast)
{
    static const uint8_t bc[6] = {255, 255, 255, 255, 255, 255};
    if (plen > TX_PAYLOAD_MAX || plen > (size_t)n->dev->mtu - IP_HLEN) return -NTOS_EINVAL;
    uint8_t *f = n->txbuf, *ip = f + ETH_HLEN;
    ip[0] = 0x45; ip[1] = 0; wr16(ip + 2, (uint16_t)(IP_HLEN + plen));
    wr16(ip + 4, n->ip_id++); wr16(ip + 6, 0x4000); ip[8] = 64; ip[9] = proto;
    wr16(ip + 10, 0); wr32(ip + 12, src); wr32(ip + 16, dst);
    wr16(ip + 10, (uint16_t)~net_csum(ip, IP_HLEN, 0));
    size_t total = ETH_HLEN + IP_HLEN + plen;
    eth_header(f, bc, n->dev->mac, ETHERTYPE_IP);
    if (force_bcast || is_bcast(n, dst)) { xmit(n, f, total); return 0; }
    if (!n->configured) return -NTOS_EHOSTUNREACH;
    uint32_t nh = dst;
    if ((dst ^ n->ip) & n->mask) { if (!n->gw) return -NTOS_EHOSTUNREACH; nh = n->gw; }
    uint64_t now = net_now(n);
    struct arp_entry *e = arp_find(n, nh);
    if (e && e->state == 2 && e->t > now) {
        memcpy(f, e->mac, 6);
        xmit(n, f, total);
        return 0;
    }
    if (e && e->state == 3) return -NTOS_EHOSTUNREACH;
    if (!e || e->state == 2) {      /* none, or stale */
        e = arp_new(n, nh, now);
        e->state = 1; e->tries = 1; e->t = now + ARP_RETRY_MS;
        arp_send(n, 1, 0, nh);
    }
    for (int i = 0; i < NET_PENDING_PKTS; i++) {
        struct pending_pkt *p = &n->pend[i];
        if (!p->used) { p->used = true; p->nexthop = nh; p->len = (uint16_t)total; memcpy(p->frame, f, total); return 0; }
    }
    return 0;    /* queue full: dropped, upper layers retransmit */
}
int ip_output(struct net_stack *n, uint8_t proto, uint32_t dst, size_t plen)
{
    return ip_output_ex(n, proto, n->ip, dst, plen, false);
}

/* ---------------------------------------------------------------- ICMP */
void icmp_input(struct net_stack *n, uint32_t src, uint32_t dst, const uint8_t *p, size_t len)
{
    if (len < 8 || net_csum(p, len, 0) != 0xFFFF) { n->st.rx_bad++; return; }
    if (p[0] == 8 && p[1] == 0) {                    /* echo request */
        if (len - 8 > TX_PAYLOAD_MAX - 8) return;
        uint8_t *o = TX_PAYLOAD(n);
        memcpy(o, p, len);
        o[0] = 0; wr16(o + 2, 0);
        wr16(o + 2, (uint16_t)~net_csum(o, len, 0));
        ip_output(n, IPPROTO_ICMP, src, len);
        (void)dst;
    } else if (p[0] == 0 && n->ping_state == 1 && rd16(p + 4) == n->ping_id && rd16(p + 6) == n->ping_seq
               && src == n->ping_dst) {
        n->ping_state = 2; n->ping_from = src;
        n->ping_rtt = (uint32_t)(net_now(n) - n->ping_t0);
        net_changed(n);
    } else if (p[0] == 3 && len >= 8 + IP_HLEN + 8) {
        const uint8_t *ip = p + 8;
        if ((ip[0] >> 4) != 4 || (ip[0] & 15) != 5) return;
        uint32_t osrc = rd32(ip + 12), odst = rd32(ip + 16);
        if (osrc != n->ip) return;
        const uint8_t *l4 = ip + IP_HLEN;
        uint16_t sp = rd16(l4), dp = rd16(l4 + 2);
        int err = (p[1] == 3 || p[1] == 2) ? NTOS_ECONNREFUSED : NTOS_EHOSTUNREACH;
        for (int i = 0; i < NET_MAX_SOCKETS; i++) {
            struct net_sock *s = &n->socks[i];
            if (!s->used || s->lport != sp || s->rport != dp || s->rip != odst) continue;
            if (ip[9] == IPPROTO_UDP && s->type == NET_SOCK_UDP && s->rip) { s->err = err; net_changed(n); }
            else if (ip[9] == IPPROTO_TCP && s->type == NET_SOCK_TCP && s->state == TCPS_SYN_SENT) {
                s->err = err; tcp_abort(n, s, false);
            }
        }
    }
}
void icmp_unreach(struct net_stack *n, uint32_t to, const uint8_t *ip_pkt, size_t len, uint8_t code)
{
    if (len < IP_HLEN) return;
    size_t cp = len < IP_HLEN + 8 ? len : IP_HLEN + 8;
    uint8_t *o = TX_PAYLOAD(n);
    o[0] = 3; o[1] = code; wr16(o + 2, 0); wr32(o + 4, 0);
    memcpy(o + 8, ip_pkt, cp);
    wr16(o + 2, (uint16_t)~net_csum(o, 8 + cp, 0));
    ip_output(n, IPPROTO_ICMP, to, 8 + cp);
}
void icmp_poll(struct net_stack *n, uint64_t now)
{
    if (n->ping_state == 1 && now - n->ping_t0 > 3000) { n->ping_state = 3; net_changed(n); }
}

int net_ping_send(net_t *n, uint32_t ip_be, uint16_t seq, uint16_t plen)
{
    if (plen > 1400) return -NTOS_EINVAL;
    if (!n->configured) return -NTOS_EHOSTUNREACH;
    n->ping_id = (uint16_t)net_rand(n); n->ping_seq = seq;
    n->ping_dst = ip_from_be(ip_be); n->ping_t0 = net_now(n); n->ping_state = 1;
    uint8_t *o = TX_PAYLOAD(n);
    o[0] = 8; o[1] = 0; wr16(o + 2, 0); wr16(o + 4, n->ping_id); wr16(o + 6, seq);
    for (int i = 0; i < plen; i++) o[8 + i] = (uint8_t)i;
    wr16(o + 2, (uint16_t)~net_csum(o, 8u + plen, 0));
    int r = ip_output(n, IPPROTO_ICMP, n->ping_dst, 8u + plen);
    if (r < 0) n->ping_state = 0;
    return r;
}
int net_ping_result(net_t *n, uint16_t *seq, uint32_t *rtt, uint32_t *from)
{
    if (n->ping_state == 2) {
        if (seq) *seq = n->ping_seq;
        if (rtt) *rtt = n->ping_rtt;
        if (from) *from = ip_to_be(n->ping_from);
        n->ping_state = 0; return 0;
    }
    if (n->ping_state == 3 || (n->ping_state == 1 && net_now(n) - n->ping_t0 > 3000)) { n->ping_state = 0; return -NTOS_ETIMEDOUT; }
    return n->ping_state == 1 ? -NTOS_EAGAIN : -NTOS_EINVAL;
}

/* ---------------------------------------------------------------- RX */
void net_rx(net_t *n, const void *frame, size_t len)
{
    const uint8_t *f = (const uint8_t *)frame;
    n->st.rx_frames++;
    if (len < ETH_HLEN) { n->st.rx_bad++; return; }
    const uint8_t *dmac = f;
    bool for_us = memcmp(dmac, n->dev->mac, 6) == 0;
    bool bcast = (dmac[0] & 1) != 0;
    if (!for_us && !bcast) return;
    uint16_t et = rd16(f + 12);
    const uint8_t *p = f + ETH_HLEN;
    size_t plen = len - ETH_HLEN;
    if (et == ETHERTYPE_ARP) { arp_input(n, p, plen); return; }
    if (et != ETHERTYPE_IP) return;

    if (plen < IP_HLEN || (p[0] >> 4) != 4) { n->st.rx_bad++; return; }
    size_t ihl = (size_t)(p[0] & 15) * 4, tot = rd16(p + 2);
    if (ihl < IP_HLEN || tot < ihl || tot > plen) { n->st.rx_bad++; return; }
    if (net_csum(p, ihl, 0) != 0xFFFF) { n->st.rx_bad++; return; }
    if (rd16(p + 6) & 0x3FFF) { n->st.rx_frag_dropped++; return; }     /* MF set or offset != 0 */
    uint32_t src = rd32(p + 12), dst = rd32(p + 16);
    bool ours = n->configured && dst == n->ip;
    bool bc = dst == BCAST_IP || (n->configured && is_bcast(n, dst));
    if (!ours && !bc && !(n->configured == false && n->dhcp_state != 0)) return;
    if (src == BCAST_IP || (src >> 28) == 0xE) return;
    const uint8_t *l4 = p + ihl;
    size_t l4len = tot - ihl;
    switch (p[9]) {
    case IPPROTO_ICMP: if (ours || bc) icmp_input(n, src, dst, l4, l4len); break;
    case IPPROTO_UDP:  udp_input(n, src, dst, l4, l4len, p, tot); break;
    case IPPROTO_TCP:  if (ours) tcp_input(n, src, dst, l4, l4len); break;
    default: break;
    }
}

/* ---------------------------------------------------------------- lifecycle */
net_t *net_create(const struct net_backend *be, struct ntos_netdev *dev, const struct net_config *cfg)
{
    struct net_stack *n = (struct net_stack *)be->alloc(be->ctx, sizeof *n);
    if (!n) return 0;
    memset(n, 0, sizeof *n);
    n->be = *be; n->dev = dev;
    if (cfg) n->cfg = *cfg;
    if (!n->cfg.tcp_rcvbuf) n->cfg.tcp_rcvbuf = 131070;
    if (!n->cfg.tcp_sndbuf) n->cfg.tcp_sndbuf = 131070;
    if (!n->cfg.time_wait_ms) n->cfg.time_wait_ms = 30000;
    n->ip_id = (uint16_t)net_rand(n);
    n->next_port = (uint16_t)(49152 + net_rand(n) % 16000);
    return n;
}
void net_destroy(net_t *n)
{
    for (int i = 0; i < NET_MAX_SOCKETS; i++) if (n->socks[i].used) sock_release(n, &n->socks[i]);
    n->be.free(n->be.ctx, n);
}
void net_up(net_t *n)
{
    if (!n->cfg.no_dhcp) dhcp_start(n);
}
void net_set_static(net_t *n, uint32_t ip, uint32_t mask, uint32_t gw, uint32_t d1, uint32_t d2)
{
    n->dhcp_state = 0;
    n->ip = ip_from_be(ip); n->mask = ip_from_be(mask); n->gw = ip_from_be(gw);
    n->dns[0] = ip_from_be(d1); n->dns[1] = ip_from_be(d2);
    n->configured = n->ip != 0; n->from_dhcp = false;
    net_changed(n);
}
void net_set_dev(net_t *n, struct ntos_netdev *dev)
{
    n->dev = dev;
    memset(n->arp, 0, sizeof n->arp);
    for (int i = 0; i < NET_PENDING_PKTS; i++) n->pend[i].used = false;
    n->ip = n->mask = n->gw = 0;
    n->dns[0] = n->dns[1] = 0;
    n->configured = false; n->from_dhcp = false; n->dhcp_state = 0;
    net_changed(n);
}

void net_use_dhcp(net_t *n)
{
    n->dhcp_state = 0;
    n->ip = n->mask = n->gw = 0;
    n->dns[0] = n->dns[1] = 0;
    n->configured = false; n->from_dhcp = false;
    n->cfg.no_dhcp = false;
    net_changed(n);
    dhcp_start(n);
}

void net_poll(net_t *n)
{
    uint64_t now = net_now(n);
    arp_poll(n, now);
    dhcp_poll(n, now);
    dns_poll(n, now);
    tcp_poll(n, now);
    icmp_poll(n, now);
}
uint32_t net_next_timer(net_t *n)
{
    uint64_t m = arp_next(n), t;
    if ((t = dhcp_next(n)) < m) m = t;
    if ((t = dns_next(n)) < m) m = t;
    if ((t = tcp_next(n)) < m) m = t;
    if (n->ping_state == 1 && (t = n->ping_t0 + 3001) < m) m = t;
    if (m == ~0ull) return 0xFFFFFFFFu;
    uint64_t now = net_now(n);
    return m <= now ? 0 : (uint32_t)(m - now);
}
uint32_t net_generation(const net_t *n) { return n->gen; }
const struct net_stats *net_get_stats(const net_t *n) { return &n->st; }

int net_info_get(net_t *n, struct ntos_net_info *o)
{
    memset(o, 0, sizeof *o);
    o->ip_be = ip_to_be(n->ip); o->mask_be = ip_to_be(n->mask); o->gateway_be = ip_to_be(n->gw);
    o->dns_be[0] = ip_to_be(n->dns[0]); o->dns_be[1] = ip_to_be(n->dns[1]);
    memcpy(o->mac, n->dev->mac, 6);
    o->configured = n->configured; o->dhcp = n->from_dhcp;
    if (n->from_dhcp && n->dhcp_state >= 3) {
        uint64_t el = (net_now(n) - n->dhcp_bound_at) / 1000;
        o->lease_left_s = el < n->dhcp_lease_s ? (uint32_t)(n->dhcp_lease_s - el) : 0;
    }
    return 0;
}
