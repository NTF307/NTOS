/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* DNS stub resolver: A records over UDP, cache with TTL, retries across both servers. */
#include "net_priv.h"

#define DNS_TRIES 6                      /* total sends per query, alternating servers */
#define DNS_RETRY_MS(t) (1000u << ((t) / 2 < 3 ? (t) / 2 : 3))

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
static bool host_eq(const char *a, const char *b)
{
    while (*a && *b) { if (lc(*a) != lc(*b)) return false; a++; b++; }
    return *a == *b;
}
static bool parse_ip(const char *s, uint32_t *out)
{
    uint32_t ip = 0;
    for (int part = 0; part < 4; part++) {
        if (*s < '0' || *s > '9') return false;
        uint32_t v = 0; int digits = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (uint32_t)(*s++ - '0'); if (++digits > 3 || v > 255) return false; }
        ip = (ip << 8) | v;
        if (part < 3) { if (*s++ != '.') return false; }
    }
    if (*s) return false;
    *out = ip;
    return true;
}

static void send_query(struct net_stack *n, struct dns_query *q)
{
    uint8_t m[12 + NET_HOST_MAX + 6];
    memset(m, 0, 12);
    wr16(m, q->id); wr16(m + 2, 0x0100); wr16(m + 4, 1);
    size_t o = 12;
    const char *h = q->host;
    while (*h) {
        const char *e = h; while (*e && *e != '.') e++;
        size_t l = (size_t)(e - h);
        if (l == 0 || l > 63) { q->state = 3; q->err = NTOS_EINVAL; return; }
        m[o++] = (uint8_t)l; memcpy(m + o, h, l); o += l;
        h = *e ? e + 1 : e;
    }
    m[o++] = 0; wr16(m + o, 1); wr16(m + o + 2, 1); o += 4;
    uint32_t srv = n->dns[q->server & 1];
    if (!srv) srv = n->dns[0];
    if (!srv) { q->state = 3; q->err = NTOS_EHOSTUNREACH; return; }
    udp_send(n, 0, q->sport, srv, 53, m, o);
    n->st.dns_queries++;
}

static void finish(struct net_stack *n, struct dns_query *q, int err, uint32_t ip, uint32_t ttl)
{
    q->used = err ? 3 : 2; q->err = err; q->ip = ip; q->state = q->used;
    if (!err) {
        struct dns_cache_ent *c = 0;
        for (int i = 0; i < NET_DNS_CACHE; i++) {
            if (n->dcache[i].used && host_eq(n->dcache[i].host, q->host)) { c = &n->dcache[i]; break; }
            if (!c && !n->dcache[i].used) c = &n->dcache[i];
        }
        if (!c) {
            c = &n->dcache[0];
            for (int i = 1; i < NET_DNS_CACHE; i++) if (n->dcache[i].expires < c->expires) c = &n->dcache[i];
        }
        if (ttl > 3600) ttl = 3600;
        if (ttl < 1) ttl = 1;
        c->used = 1; c->ip = ip; c->expires = net_now(n) + (uint64_t)ttl * 1000;
        size_t l = strlen(q->host); memcpy(c->host, q->host, l + 1);
        q->used = 0;                       /* the cache now holds the answer */
    }
    net_changed(n);
}

/* Skip an encoded name; returns new offset or -1. */
static int skip_name(const uint8_t *p, size_t len, size_t o)
{
    for (int hops = 0; o < len && hops < 128; hops++) {
        uint8_t c = p[o];
        if (c == 0) return (int)o + 1;
        if ((c & 0xC0) == 0xC0) return o + 2 <= len ? (int)o + 2 : -1;
        if (c & 0xC0) return -1;
        o += 1u + c;
    }
    return -1;
}

void dns_input(struct net_stack *n, uint16_t dport, const uint8_t *p, size_t len)
{
    if (len < 12) return;
    struct dns_query *q = 0;
    for (int i = 0; i < NET_DNS_QUERIES; i++)
        if (n->dq[i].used == 1 && n->dq[i].sport == dport && n->dq[i].id == rd16(p)) q = &n->dq[i];
    if (!q) return;
    uint16_t flags = rd16(p + 2), qd = rd16(p + 4), an = rd16(p + 6);
    if (!(flags & 0x8000) || qd != 1) return;
    int rcode = flags & 15;
    if (rcode == 3) { finish(n, q, NTOS_ENOENT, 0, 0); return; }
    if (rcode != 0) { finish(n, q, NTOS_EHOSTUNREACH, 0, 0); return; }
    int o = skip_name(p, len, 12);
    if (o < 0 || (size_t)o + 4 > len) return;
    o += 4;
    for (int i = 0; i < an; i++) {
        o = skip_name(p, len, (size_t)o);
        if (o < 0 || (size_t)o + 10 > len) break;
        uint16_t type = rd16(p + o), cls = rd16(p + o + 2), rl = rd16(p + o + 8);
        uint32_t ttl = rd32(p + o + 4);
        o += 10;
        if ((size_t)o + rl > len) break;
        if (type == 1 && cls == 1 && rl == 4) { finish(n, q, 0, rd32(p + o), ttl); return; }
        o += rl;
    }
    finish(n, q, NTOS_ENOENT, 0, 0);       /* NOERROR but no A record */
}

void dns_poll(struct net_stack *n, uint64_t now)
{
    for (int i = 0; i < NET_DNS_QUERIES; i++) {
        struct dns_query *q = &n->dq[i];
        if (q->used == 1 && q->deadline <= now) {
            if (q->tries >= DNS_TRIES) { finish(n, q, NTOS_ETIMEDOUT, 0, 0); continue; }
            q->server = q->tries & 1; q->tries++;
            q->deadline = now + DNS_RETRY_MS(q->tries);
            send_query(n, q);
            if (q->state == 3) { q->used = 3; net_changed(n); }
        }
    }
}
uint64_t dns_next(struct net_stack *n)
{
    uint64_t m = ~0ull;
    for (int i = 0; i < NET_DNS_QUERIES; i++)
        if (n->dq[i].used == 1 && n->dq[i].deadline < m) m = n->dq[i].deadline;
    return m;
}

int net_dns_resolve(net_t *n, const char *host, uint32_t *ip_be)
{
    size_t hl = strlen(host);
    if (hl == 0 || hl >= NET_HOST_MAX) return -NTOS_EINVAL;
    uint32_t ip;
    if (parse_ip(host, &ip)) { *ip_be = ip_to_be(ip); return 0; }
    uint64_t now = net_now(n);
    for (int i = 0; i < NET_DNS_CACHE; i++) {
        struct dns_cache_ent *c = &n->dcache[i];
        if (c->used && host_eq(c->host, host)) {
            if (c->expires > now) { *ip_be = ip_to_be(c->ip); return 0; }
            c->used = 0;
        }
    }
    for (int i = 0; i < NET_DNS_QUERIES; i++) {
        struct dns_query *q = &n->dq[i];
        if (q->used && host_eq(q->host, host)) {
            if (q->used == 1) return -NTOS_EAGAIN;
            int err = q->err; uint32_t r = q->ip; q->used = 0;
            if (err) return -err;
            *ip_be = ip_to_be(r); return 0;
        }
    }
    if (!n->configured || (!n->dns[0] && !n->dns[1])) return -NTOS_EHOSTUNREACH;
    struct dns_query *q = 0;
    for (int i = 0; i < NET_DNS_QUERIES; i++) if (!n->dq[i].used) { q = &n->dq[i]; break; }
    if (!q) return -NTOS_EBUSY;
    memset(q, 0, sizeof *q);
    memcpy(q->host, host, hl + 1);
    q->used = 1; q->id = (uint16_t)net_rand(n); q->sport = sock_ephemeral(n, 0);
    q->tries = 1; q->deadline = now + DNS_RETRY_MS(1);
    send_query(n, q);
    if (q->state == 3) { int e = q->err; q->used = 0; return -e; }
    return -NTOS_EAGAIN;
}
