/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * Hosted test harness for net/: virtual clock, a lossy virtual wire joining two stack
 * instances (A, B) and a fake infrastructure host S (ARP, DHCP, DNS server).
 * Header-only, used by test_net.c. Deterministic: everything derives from one PRNG seed.
 */
#ifndef SIMNET_H
#define SIMNET_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "../net.h"
#include "../net_priv.h"

/* ------------------------------------------------------------ checks */
static int g_checks, g_failed, g_tests, g_tests_failed;
static int g_test_fail_mark;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { g_failed++; printf("    FAIL %s:%d: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

/* ------------------------------------------------------------ PRNG */
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

/* ------------------------------------------------------------ nodes */
#define SIM_MAX_EV 8192
#define MAC(n) {0x02, 0, 0, 0, 0, (n)}
enum { NODE_A = 0, NODE_B = 1, NODE_S = 2, NODES = 3 };

struct sim_node {
    struct ntos_netdev dev;
    net_t *stack;
    long live_allocs;
    uint64_t allocs;
    uint64_t sent, recv_cnt;
};

struct sim_ev { bool used; uint64_t t, seq; int dst; size_t len; uint8_t data[1514]; };

struct sim_dns_rec { const char *name; uint32_t ip; const char *cname; };

struct sim {
    uint64_t now;
    struct sim_node node[NODES];
    struct sim_ev ev[SIM_MAX_EV];
    /* wire impairments (per delivery), permille */
    int loss_pm, dup_pm;
    int delay_ms, jitter_ms;
    bool blackhole;                                   /* drop everything */
    bool (*filter)(struct sim *, int from, const uint8_t *f, size_t len);   /* return true to drop */
    /* fake server */
    uint32_t s_ip;
    uint32_t lease_s;
    int dhcp_discovers, dhcp_requests, dhcp_unicast_requests, dhcp_offers_sent;
    bool dhcp_silent;
    int dns_queries, dns_drop_first;
    const struct sim_dns_rec *dns_table; int dns_n;
    bool dns_silent;
    uint64_t wire_frames, wire_dropped, wire_dups, ev_seq;
    bool in_fuzz;
};

static struct sim *g_sim;

/* ------------------------------------------------------------ backend */
static void *be_alloc(void *ctx, size_t n) { struct sim_node *s = ctx; s->live_allocs++; s->allocs++; return malloc(n); }
static void be_free(void *ctx, void *p) { struct sim_node *s = ctx; if (p) { s->live_allocs--; free(p); } }
static uint64_t be_now(void *ctx) { (void)ctx; return g_sim->now; }
static uint32_t be_random(void *ctx) { (void)ctx; return rnd(); }

static void wire_send(struct sim *s, int from, const uint8_t *f, size_t len);
static int dev_xmit(struct ntos_netdev *d, const void *frame, size_t len)
{
    int from = (int)(intptr_t)d->priv;
    g_sim->node[from].sent++;
    wire_send(g_sim, from, frame, len);
    return 0;
}
static const struct ntos_netdev_ops g_ops = { dev_xmit, 0 };

/* ------------------------------------------------------------ wire */
static void ev_add(struct sim *s, int dst, const uint8_t *f, size_t len, uint64_t t)
{
    for (int i = 0; i < SIM_MAX_EV; i++) {
        if (s->ev[i].used) continue;
        s->ev[i].used = true; s->ev[i].t = t; s->ev[i].seq = s->ev_seq++; s->ev[i].dst = dst; s->ev[i].len = len;
        memcpy(s->ev[i].data, f, len);
        return;
    }
    s->wire_dropped++;       /* queue overflow = loss */
}
static void wire_send(struct sim *s, int from, const uint8_t *f, size_t len)
{
    s->wire_frames++;
    if (len < 14 || len > 1514) return;
    if (s->blackhole || (s->filter && s->filter(s, from, f, len))) { s->wire_dropped++; return; }
    for (int d = 0; d < NODES; d++) {
        if (d == from) continue;
        bool mc = f[0] & 1;
        if (!mc && memcmp(f, s->node[d].dev.mac, 6) != 0) continue;
        int copies = 1;
        if ((int)(rnd() % 1000) < s->dup_pm) { copies = 2; s->wire_dups++; }
        for (int c = 0; c < copies; c++) {
            if ((int)(rnd() % 1000) < s->loss_pm) { s->wire_dropped++; continue; }
            uint64_t t = s->now + (uint64_t)s->delay_ms + (s->jitter_ms ? rnd() % (uint32_t)(s->jitter_ms + 1) : 0);
            ev_add(s, d, f, len, t);
        }
    }
}

/* ------------------------------------------------------------ fake server S */
static void ip_hdr(uint8_t *ip, size_t plen, uint8_t proto, uint32_t src, uint32_t dst)
{
    ip[0] = 0x45; ip[1] = 0; wr16(ip + 2, (uint16_t)(20 + plen)); wr16(ip + 4, (uint16_t)rnd());
    wr16(ip + 6, 0x4000); ip[8] = 64; ip[9] = proto; wr16(ip + 10, 0); wr32(ip + 12, src); wr32(ip + 16, dst);
    wr16(ip + 10, (uint16_t)~net_csum(ip, 20, 0));
}
static void s_send_udp(struct sim *s, const uint8_t *dmac, uint32_t dip, uint16_t sport, uint16_t dport, const uint8_t *d, size_t dl)
{
    uint8_t f[1514];
    memcpy(f, dmac, 6); memcpy(f + 6, s->node[NODE_S].dev.mac, 6); wr16(f + 12, 0x0800);
    uint8_t *u = f + 34;
    wr16(u, sport); wr16(u + 2, dport); wr16(u + 4, (uint16_t)(8 + dl)); wr16(u + 6, 0);
    memcpy(u + 8, d, dl);
    uint16_t c = net_l4_csum(s->s_ip, dip, IPPROTO_UDP, u, 8 + dl);
    wr16(u + 6, c ? c : 0xFFFF);
    ip_hdr(f + 14, 8 + dl, IPPROTO_UDP, s->s_ip, dip);
    wire_send(s, NODE_S, f, 34 + 8 + dl);
}

static void s_dhcp(struct sim *s, const uint8_t *src_mac, const uint8_t *d, size_t dl)
{
    if (s->dhcp_silent || dl < 240 || d[0] != 1) return;
    int type = 0; uint32_t req_ip = 0;
    for (size_t i = 240; i < dl;) {
        uint8_t c = d[i++]; if (c == 255) break; if (c == 0) continue;
        uint8_t l = d[i++]; if (i + l > dl) break;
        if (c == 53) type = d[i];
        if (c == 50 && l == 4) req_ip = rd32(d + i);
        i += l;
    }
    uint32_t yi = 0x0A000064u + (src_mac[5] & 7);
    uint32_t ciaddr = rd32(d + 12);
    uint8_t m[400]; memset(m, 0, sizeof m);
    int rtype;
    if (type == 1) { s->dhcp_discovers++; rtype = 2; s->dhcp_offers_sent++; }
    else if (type == 3) {
        s->dhcp_requests++;
        if (ciaddr) s->dhcp_unicast_requests++;
        rtype = (req_ip && req_ip != yi) || (ciaddr && ciaddr != yi) ? 6 : 5;
    } else return;
    m[0] = 2; m[1] = 1; m[2] = 6; memcpy(m + 4, d + 4, 4);
    if (rtype != 6) wr32(m + 16, yi);
    wr32(m + 20, s->s_ip);
    memcpy(m + 28, d + 28, 6);
    wr32(m + 236, 0x63825363u);
    uint8_t *o = m + 240;
    *o++ = 53; *o++ = 1; *o++ = (uint8_t)rtype;
    *o++ = 54; *o++ = 4; wr32(o, s->s_ip); o += 4;
    if (rtype != 6) {
        *o++ = 1; *o++ = 4; wr32(o, 0xFFFFFF00u); o += 4;
        *o++ = 3; *o++ = 4; wr32(o, s->s_ip); o += 4;
        *o++ = 6; *o++ = 8; wr32(o, s->s_ip); wr32(o + 4, s->s_ip + 1); o += 8;
        *o++ = 51; *o++ = 4; wr32(o, s->lease_s); o += 4;
    }
    *o++ = 255;
    static const uint8_t bc[6] = {255, 255, 255, 255, 255, 255};
    if (ciaddr) s_send_udp(s, src_mac, ciaddr, 67, 68, m, (size_t)(o - m));
    else s_send_udp(s, bc, 0xFFFFFFFFu, 67, 68, m, (size_t)(o - m));
}

static void s_dns(struct sim *s, const uint8_t *src_mac, uint32_t src_ip, uint16_t sport, const uint8_t *q, size_t ql)
{
    s->dns_queries++;
    if (s->dns_silent) return;
    if (s->dns_drop_first > 0) { s->dns_drop_first--; return; }
    if (ql < 17) return;
    char name[128]; size_t o = 12, k = 0;
    while (o < ql && q[o]) {
        uint8_t l = q[o++]; if (o + l > ql || k + l + 2 > sizeof name) return;
        if (k) name[k++] = '.';
        memcpy(name + k, q + o, l); k += l; o += l;
    }
    name[k] = 0; o++;
    size_t qend = o + 4;
    if (qend > ql) return;
    const struct sim_dns_rec *r = 0;
    for (int i = 0; i < s->dns_n; i++) {
        const char *a = s->dns_table[i].name, *b = name; int eq = 1;
        for (; *a || *b; a++, b++) { char x = *a, y = *b; if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; if (x != y) { eq = 0; break; } }
        if (eq) { r = &s->dns_table[i]; break; }
    }
    uint8_t m[512]; memset(m, 0, 12);
    memcpy(m, q, 2); wr16(m + 2, r ? 0x8180 : 0x8183); wr16(m + 4, 1);
    memcpy(m + 12, q + 12, qend - 12);
    size_t w = qend;
    if (r) {
        if (r->cname) {                      /* CNAME with a compression pointer, then A for the target */
            wr16(m + 6, 2);
            wr16(m + w, 0xC00C); wr16(m + w + 2, 5); wr16(m + w + 4, 1); wr32(m + w + 6, 300);
            size_t rl = 0, rp = w + 12; const char *c = r->cname;
            while (*c) { const char *e = c; while (*e && *e != '.') e++; m[rp++] = (uint8_t)(e - c); memcpy(m + rp, c, (size_t)(e - c)); rp += (size_t)(e - c); rl += 1 + (size_t)(e - c); c = *e ? e + 1 : e; }
            m[rp++] = 0; rl++;
            wr16(m + w + 10, (uint16_t)rl); w = rp;
        } else wr16(m + 6, 1);
        wr16(m + w, 0xC00C); wr16(m + w + 2, 1); wr16(m + w + 4, 1); wr32(m + w + 6, 60); wr16(m + w + 10, 4); wr32(m + w + 12, r->ip);
        w += 16;
    }
    s_send_udp(s, src_mac, src_ip, 53, sport, m, w);
}

static void s_rx(struct sim *s, const uint8_t *f, size_t len)
{
    if (len < 14) return;
    uint16_t et = rd16(f + 12);
    if (et == 0x0806 && len >= 42 && rd16(f + 20) == 1 && rd32(f + 38) == s->s_ip) {
        uint8_t r[42];
        memcpy(r, f + 6, 6); memcpy(r + 6, s->node[NODE_S].dev.mac, 6); wr16(r + 12, 0x0806);
        memcpy(r + 14, f + 14, 6); wr16(r + 20, 2);
        memcpy(r + 22, s->node[NODE_S].dev.mac, 6); wr32(r + 28, s->s_ip);
        memcpy(r + 32, f + 22, 6); wr32(r + 38, rd32(f + 28));
        wire_send(s, NODE_S, r, 42);
        return;
    }
    if (et != 0x0800 || len < 14 + 28 || f[23] != 17) return;
    uint16_t dport = rd16(f + 14 + 20 + 2), sport = rd16(f + 14 + 20);
    const uint8_t *d = f + 14 + 28; size_t dl = len - 42;
    if (dport == 67) s_dhcp(s, f + 6, d, dl);
    else if (dport == 53 && rd32(f + 30) == s->s_ip) s_dns(s, f + 6, rd32(f + 26), sport, d, dl);
}

/* ------------------------------------------------------------ lifecycle / stepping */
static void sim_init(struct sim *s, const struct net_config *cfg_a, const struct net_config *cfg_b)
{
    memset(s, 0, sizeof *s);
    g_sim = s;
    s->now = 1000;
    s->s_ip = 0x0A000001; s->lease_s = 3600;
    for (int i = 0; i < NODES; i++) {
        struct sim_node *nd = &s->node[i];
        uint8_t mac[6] = MAC(i + 1);
        memcpy(nd->dev.mac, mac, 6);
        strcpy(nd->dev.name, i == 0 ? "simA" : i == 1 ? "simB" : "simS");
        nd->dev.mtu = 1500; nd->dev.link_up = true; nd->dev.ops = &g_ops; nd->dev.priv = (void *)(intptr_t)i;
        if (i == NODE_S) continue;
        struct net_backend be = { nd, be_alloc, be_free, be_now, be_random, 0 };
        struct net_config cfg; memset(&cfg, 0, sizeof cfg);
        const struct net_config *src = i == 0 ? cfg_a : cfg_b;
        if (src) cfg = *src;
        nd->stack = net_create(&be, &nd->dev, &cfg);
    }
}
static uint32_t IP4(int a, int b, int c, int d)         /* -> API ip_be */
{
    uint8_t x[4] = {(uint8_t)a, (uint8_t)b, (uint8_t)c, (uint8_t)d};
    uint32_t v; memcpy(&v, x, 4); return v;
}
static uint32_t HOST_IP(int a, int b, int c, int d) { return ((uint32_t)a << 24) | (b << 16) | (c << 8) | d; }
static void sim_static(struct sim *s)
{
    net_set_static(s->node[NODE_A].stack, IP4(10, 0, 0, 3), IP4(255, 255, 255, 0), IP4(10, 0, 0, 1), IP4(10, 0, 0, 1), 0);
    net_set_static(s->node[NODE_B].stack, IP4(10, 0, 0, 2), IP4(255, 255, 255, 0), IP4(10, 0, 0, 1), IP4(10, 0, 0, 1), 0);
}
static int sim_leaks(struct sim *s)
{
    int leaks = 0;
    for (int i = 0; i < NODES; i++) {
        if (s->node[i].stack) { net_destroy(s->node[i].stack); s->node[i].stack = 0; }
        leaks += (int)(s->node[i].live_allocs != 0);
    }
    return leaks;
}

/* Advance the simulation to the next interesting instant, but not beyond now+max_ms. */
static void sim_step(struct sim *s, uint32_t max_ms)
{
    /* deliver everything due */
    bool delivered = false;
    uint32_t gen0[2] = { net_generation(s->node[0].stack), net_generation(s->node[1].stack) };
    for (;;) {                               /* deliver in (time, send order): equal timestamps stay FIFO */
        struct sim_ev *e = 0;
        for (int i = 0; i < SIM_MAX_EV; i++) {
            struct sim_ev *c = &s->ev[i];
            if (!c->used || c->t > s->now) continue;
            if (!e || c->t < e->t || (c->t == e->t && c->seq < e->seq)) e = c;
        }
        if (!e) break;
        e->used = false; delivered = true;
        uint8_t buf[1514]; size_t len = e->len; memcpy(buf, e->data, len);
        if (e->dst == NODE_S) s_rx(s, buf, len);
        else { s->node[e->dst].recv_cnt++; net_rx(s->node[e->dst].stack, buf, len); }
    }
    for (int i = 0; i < NODE_S; i++) net_poll(s->node[i].stack);
    for (int i = 0; i < 2; i++) if (net_generation(s->node[i].stack) != gen0[i]) delivered = true;
    if (delivered) return;                   /* let the application observe the new state first */
    uint64_t next = s->now + max_ms;
    for (int i = 0; i < SIM_MAX_EV; i++) if (s->ev[i].used && s->ev[i].t < next) next = s->ev[i].t;
    for (int i = 0; i < NODE_S; i++) {
        uint32_t t = net_next_timer(s->node[i].stack);
        if (t != 0xFFFFFFFFu && s->now + t < next) next = s->now + t;
    }
    if (next <= s->now) next = s->now + (max_ms ? 0 : 0);
    if (next > s->now) s->now = next;
    else {                                   /* events at the current instant: loop again w/o advancing */
        bool pending = false;
        for (int i = 0; i < SIM_MAX_EV; i++) if (s->ev[i].used && s->ev[i].t <= s->now) pending = true;
        if (!pending) s->now++;
    }
}

#define WAIT_UNTIL(s, cond, ms) ({ uint64_t _dl = (s)->now + (ms); while (!(cond) && (s)->now < _dl) sim_step((s), (uint32_t)(_dl - (s)->now)); (bool)(cond); })
static void sim_advance(struct sim *s, uint32_t ms)
{
    uint64_t dl = s->now + ms;
    while (s->now < dl) sim_step(s, (uint32_t)(dl - s->now));
}

#define NA(s) ((s)->node[NODE_A].stack)
#define NB(s) ((s)->node[NODE_B].stack)

#endif
