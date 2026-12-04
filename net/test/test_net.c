/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted tests for net/. Build + run: python host/build_net.py --test */
#include "simnet.h"

#define EAGAIN_ (-NTOS_EAGAIN)
static uint32_t A_IP, B_IP;   /* api ip_be */

static void fresh(struct sim *s, const struct net_config *ca, const struct net_config *cb)
{
    g_rng = 0x9E3779B97F4A7C15ull ^ ((uint64_t)g_tests * 0x1000193u);
    sim_init(s, ca, cb);
    sim_static(s);
    A_IP = IP4(10, 0, 0, 3); B_IP = IP4(10, 0, 0, 2);
}
static void done(struct sim *s) { CHECK_EQ(sim_leaks(s), 0); }

/* ---- blocking-style helpers on top of the virtual clock ---- */
static int t_connect(struct sim *s, int fd, uint32_t ip, uint16_t port, uint32_t ms)
{
    uint64_t dl = s->now + ms; int r;
    while ((r = net_connect(NA(s), fd, ip, port)) == EAGAIN_ && s->now < dl) sim_step(s, (uint32_t)(dl - s->now));
    return r;
}
static int t_accept(struct sim *s, int lfd, uint32_t ms)
{
    uint64_t dl = s->now + ms; int r;
    while ((r = net_accept(NB(s), lfd, 0, 0)) == EAGAIN_ && s->now < dl) sim_step(s, (uint32_t)(dl - s->now));
    return r;
}
static ssize_t t_recv(struct sim *s, net_t *n, int fd, void *buf, size_t len, uint32_t ms)
{
    uint64_t dl = s->now + ms; ssize_t r;
    while ((r = net_recv(n, fd, buf, len, 0)) == EAGAIN_ && s->now < dl) sim_step(s, (uint32_t)(dl - s->now));
    return r;
}
static int dns(struct sim *s, const char *h, uint32_t *ip, uint32_t ms)
{
    uint64_t dl = s->now + ms; int r;
    while ((r = net_dns_resolve(NA(s), h, ip)) == EAGAIN_ && s->now < dl) sim_step(s, (uint32_t)(dl - s->now));
    return r;
}
/* listener on B + connected pair. */
static bool pair(struct sim *s, uint16_t port, int *lf, int *ca, int *cb)
{
    *lf = net_socket(NB(s), NET_SOCK_TCP);
    if (net_bind(NB(s), *lf, 0, port) || net_listen(NB(s), *lf, 8)) return false;
    *ca = net_socket(NA(s), NET_SOCK_TCP);
    if (t_connect(s, *ca, B_IP, port, 10000) != 0) return false;
    *cb = t_accept(s, *lf, 10000);
    return *cb >= 0;
}

/* ================================================================== tests */
static void test_arp_ping(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    s->delay_ms = 5;
    CHECK_EQ(net_ping_send(NA(s), B_IP, 1, 32), 0);
    uint16_t seq = 0; uint32_t rtt = 0, from = 0; int r;
    uint64_t dl = s->now + 2000;
    while ((r = net_ping_result(NA(s), &seq, &rtt, &from)) == EAGAIN_ && s->now < dl) sim_step(s, 50);
    CHECK_EQ(r, 0); CHECK_EQ(seq, 1); CHECK_EQ(from, B_IP);
    CHECK(rtt >= 20 && rtt < 100);                       /* ARP round trip + echo round trip */
    CHECK_EQ(net_get_stats(NA(s))->arp_req_sent, 1);
    CHECK_EQ(net_ping_send(NA(s), B_IP, 2, 1400), 0);    /* cached ARP, large payload */
    dl = s->now + 2000;
    while ((r = net_ping_result(NA(s), &seq, &rtt, &from)) == EAGAIN_ && s->now < dl) sim_step(s, 50);
    CHECK_EQ(r, 0); CHECK_EQ(net_get_stats(NA(s))->arp_req_sent, 1);
    /* unanswered ARP: pending packet dropped, ping times out */
    CHECK_EQ(net_ping_send(NA(s), IP4(10, 0, 0, 77), 3, 8), 0);
    dl = s->now + 10000;
    while ((r = net_ping_result(NA(s), &seq, &rtt, &from)) == EAGAIN_ && s->now < dl) sim_step(s, 100);
    CHECK_EQ(r, -NTOS_ETIMEDOUT);
    CHECK_EQ(net_get_stats(NA(s))->arp_req_sent, 1 + ARP_RETRIES);
    /* ARP entry expires after 5 min */
    sim_advance(s, 301000);
    net_ping_send(NA(s), B_IP, 4, 8);
    sim_advance(s, 200);
    CHECK_EQ(net_get_stats(NA(s))->arp_req_sent, 2 + ARP_RETRIES);
    /* B learned A from A's request: it must not need to ARP back */
    CHECK_EQ(net_get_stats(NB(s))->arp_req_sent, 0);
    CHECK_EQ(net_ping_send(NA(s), B_IP, 5, 2000), -NTOS_EINVAL);
    done(s);
}

static void test_dhcp(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    memset(NA(s)->arp, 0, sizeof NA(s)->arp);
    net_destroy(NA(s)); s->node[NODE_A].stack = 0;      /* rebuild A without static config */
    {   struct net_backend be = { &s->node[NODE_A], be_alloc, be_free, be_now, be_random, 0 };
        s->node[NODE_A].stack = net_create(&be, &s->node[NODE_A].dev, 0); }
    s->lease_s = 60; s->delay_ms = 2;
    net_up(NA(s));
    struct ntos_net_info ni;
    bool bound = WAIT_UNTIL(s, (net_info_get(NA(s), &ni), ni.configured), 5000);
    CHECK(bound);
    CHECK_EQ(ni.ip_be, IP4(10, 0, 0, 101)); CHECK_EQ(ni.mask_be, IP4(255, 255, 255, 0));
    CHECK_EQ(ni.gateway_be, IP4(10, 0, 0, 1)); CHECK_EQ(ni.dns_be[0], IP4(10, 0, 0, 1)); CHECK_EQ(ni.dns_be[1], IP4(10, 0, 0, 2));
    CHECK(ni.dhcp); CHECK(ni.lease_left_s <= 60 && ni.lease_left_s > 55);
    CHECK_EQ(s->dhcp_discovers, 1); CHECK_EQ(s->dhcp_requests, 1);
    /* T1 = 30 s: unicast renew */
    sim_advance(s, 31000);
    CHECK(s->dhcp_unicast_requests >= 1);
    net_info_get(NA(s), &ni); CHECK(ni.configured); CHECK(ni.lease_left_s > 25);
    /* server disappears: rebind attempts, then lease expiry deconfigures */
    s->dhcp_silent = true;
    sim_advance(s, 100000);
    net_info_get(NA(s), &ni); CHECK(!ni.configured);
    /* server returns: DISCOVER cycle gets the lease back */
    s->dhcp_silent = false;
    CHECK(WAIT_UNTIL(s, (net_info_get(NA(s), &ni), ni.configured), 60000));
    /* works through the lease: ping B (B static) */
    CHECK_EQ(net_ping_send(NA(s), IP4(10, 0, 0, 2), 1, 8), 0);
    uint16_t sq; uint32_t rt, fr; int r; uint64_t dl = s->now + 2000;
    while ((r = net_ping_result(NA(s), &sq, &rt, &fr)) == EAGAIN_ && s->now < dl) sim_step(s, 50);
    CHECK_EQ(r, 0);
    done(s);

    /* runtime switching (SYS_NET_CONFIG): static -> DHCP -> static -> DHCP */
    fresh(s, 0, 0);                                     /* A starts static */
    s->lease_s = 60; s->delay_ms = 2;
    net_info_get(NA(s), &ni); CHECK(ni.configured && !ni.dhcp);
    net_use_dhcp(NA(s));
    net_info_get(NA(s), &ni); CHECK(!ni.configured);    /* old address dropped at once */
    CHECK(WAIT_UNTIL(s, (net_info_get(NA(s), &ni), ni.configured), 5000));
    CHECK(ni.dhcp); CHECK_EQ(ni.ip_be, IP4(10, 0, 0, 101));
    net_set_static(NA(s), IP4(10, 0, 0, 77), IP4(255, 255, 255, 0), IP4(10, 0, 0, 1), IP4(10, 0, 0, 1), 0);
    sim_advance(s, 40000);                              /* past T1: a stale lease must not renew over the static address */
    net_info_get(NA(s), &ni); CHECK(ni.configured && !ni.dhcp); CHECK_EQ(ni.ip_be, IP4(10, 0, 0, 77));
    net_use_dhcp(NA(s));
    CHECK(WAIT_UNTIL(s, (net_info_get(NA(s), &ni), ni.configured && ni.dhcp), 5000));
    done(s);

    /* 30% loss each way: still binds */
    fresh(s, 0, 0);
    net_destroy(NA(s)); { struct net_backend be = { &s->node[NODE_A], be_alloc, be_free, be_now, be_random, 0 };
        s->node[NODE_A].stack = net_create(&be, &s->node[NODE_A].dev, 0); }
    s->loss_pm = 300; s->delay_ms = 3;
    net_up(NA(s));
    CHECK(WAIT_UNTIL(s, (net_info_get(NA(s), &ni), ni.configured), 120000));
    done(s);
}

static const struct sim_dns_rec DNS_TABLE[] = {
    { "example.test", 0x0A000002, 0 }, { "slow.test", 0x0A000002, 0 },
    { "www.alias.test", 0x0A000002, "example.test" }, { "ttl.test", 0x0A000002, 0 },
};

static void test_dns(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    s->dns_table = DNS_TABLE; s->dns_n = 4; s->delay_ms = 2;
    uint32_t ip = 0;
    CHECK_EQ(net_dns_resolve(NA(s), "example.test", &ip), EAGAIN_);
    CHECK_EQ(dns(s, "example.test", &ip, 5000), 0); CHECK_EQ(ip, B_IP);
    CHECK_EQ(s->dns_queries, 1);
    ip = 0; CHECK_EQ(net_dns_resolve(NA(s), "EXAMPLE.Test", &ip), 0); CHECK_EQ(ip, B_IP);   /* cache, case-insensitive */
    CHECK_EQ(s->dns_queries, 1);
    ip = 0; CHECK_EQ(dns(s, "www.alias.test", &ip, 5000), 0); CHECK_EQ(ip, B_IP);          /* CNAME + A */
    CHECK_EQ(dns(s, "nope.test", &ip, 5000), -NTOS_ENOENT);                                 /* NXDOMAIN */
    CHECK_EQ(net_dns_resolve(NA(s), "1.2.3.4", &ip), 0); CHECK_EQ(ip, IP4(1, 2, 3, 4));       /* literal */
    CHECK_EQ(net_dns_resolve(NA(s), "1.2.3.400", &ip), EAGAIN_);                             /* not a literal -> query */
    dns(s, "1.2.3.400", &ip, 5000);
    CHECK_EQ(net_dns_resolve(NA(s), "", &ip), -NTOS_EINVAL);
    /* retries: first two queries lost */
    int q0 = s->dns_queries; s->dns_drop_first = 2;
    uint64_t t0 = s->now;
    CHECK_EQ(dns(s, "slow.test", &ip, 20000), 0); CHECK_EQ(ip, B_IP);
    /* TTL (60 s) expiry */
    q0 = s->dns_queries; sim_advance(s, 61000);
    CHECK_EQ(dns(s, "example.test", &ip, 5000), 0); CHECK_EQ(s->dns_queries - q0, 1);
    /* server silent: ETIMEDOUT after the retry schedule */
    s->dns_silent = true; q0 = s->dns_queries; t0 = s->now;
    CHECK_EQ(dns(s, "ttl.test", &ip, 120000), -NTOS_ETIMEDOUT);
    CHECK_EQ(s->dns_queries - q0, 6); CHECK(s->now - t0 > 10000 && s->now - t0 < 40000);
    s->dns_silent = false;
    /* first server dead, second works */
    net_set_static(NA(s), A_IP, IP4(255, 255, 255, 0), IP4(10, 0, 0, 1), IP4(10, 0, 0, 99), IP4(10, 0, 0, 1));
    CHECK_EQ(dns(s, "ttl.test", &ip, 30000), 0); CHECK_EQ(ip, B_IP);
    done(s);
}

static void test_udp(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    s->delay_ms = 1;
    int a = net_socket(NA(s), NET_SOCK_UDP), b = net_socket(NB(s), NET_SOCK_UDP), b2 = net_socket(NB(s), NET_SOCK_UDP);
    CHECK_EQ(net_bind(NB(s), b, 0, 7000), 0);
    CHECK_EQ(net_bind(NB(s), b2, 0, 7000), -NTOS_EADDRINUSE);
    CHECK_EQ(net_bind(NA(s), a, 0, 0), 0);
    CHECK_EQ(net_sendto(NA(s), a, "hello", 5, 0, B_IP, 7000), 5);
    char buf[64]; uint32_t rip; uint16_t rp;
    CHECK(WAIT_UNTIL(s, net_poll_fds(NB(s), &(struct ntos_pollfd){b, NTOS_POLLIN, 0}, 1) == 1, 2000));
    CHECK_EQ(net_recvfrom(NB(s), b, buf, 3, 0, &rip, &rp), 3);                 /* truncates */
    CHECK(memcmp(buf, "hel", 3) == 0); CHECK_EQ(rip, A_IP); CHECK(rp >= 49152);
    CHECK_EQ(net_recv(NB(s), b, buf, 64, 0), EAGAIN_);
    CHECK_EQ(net_sendto(NB(s), b, "reply", 5, 0, rip, rp), 5);
    CHECK_EQ(t_recv(s, NA(s), a, buf, 64, 2000), 5); CHECK(memcmp(buf, "reply", 5) == 0);
    /* limits */
    static char big[1500]; memset(big, 7, sizeof big);
    CHECK_EQ(net_sendto(NA(s), a, big, 1472, 0, B_IP, 7000), 1472);
    CHECK_EQ(net_sendto(NA(s), a, big, 1473, 0, B_IP, 7000), -NTOS_EINVAL);
    sim_advance(s, 20);
    CHECK_EQ(net_recv(NB(s), b, big, sizeof big, 0), 1472);
    for (int i = 0; i < 20; i++) net_sendto(NA(s), a, "x", 1, 0, B_IP, 7000);        /* queue holds 8 */
    sim_advance(s, 50);
    int got = 0; while (net_recv(NB(s), b, buf, 64, 0) > 0) got++;
    CHECK_EQ(got, NET_UDP_QUEUE);
    /* broadcast */
    CHECK_EQ(net_sendto(NA(s), a, "bc", 2, 0, IP4(255, 255, 255, 255), 7000), 2);
    sim_advance(s, 20); CHECK_EQ(net_recv(NB(s), b, buf, 64, 0), 2);
    /* connected socket gets ICMP port unreachable -> ECONNREFUSED */
    int c = net_socket(NA(s), NET_SOCK_UDP);
    CHECK_EQ(net_connect(NA(s), c, B_IP, 7777), 0);
    CHECK_EQ(net_send(NA(s), c, "x", 1, 0), 1);
    sim_advance(s, 50);
    CHECK_EQ(net_recv(NA(s), c, buf, 64, 0), -NTOS_ECONNREFUSED);
    /* connected filter: datagrams from other peers are ignored */
    int d = net_socket(NB(s), NET_SOCK_UDP); net_bind(NB(s), d, 0, 7100);
    int e = net_socket(NA(s), NET_SOCK_UDP); net_bind(NA(s), e, 0, 7200); net_connect(NA(s), e, B_IP, 7101);
    net_sendto(NB(s), d, "no", 2, 0, A_IP, 7200); sim_advance(s, 20);
    CHECK_EQ(net_recv(NA(s), e, buf, 64, 0), EAGAIN_);
    CHECK_EQ(net_close(NA(s), a), 0); CHECK_EQ(net_close(NA(s), a), -NTOS_EBADF);
    done(s);
}

static void test_tcp_basic(void)
{
    static struct sim S; struct sim *s = &S; struct net_config cfg = { 0, 0, 5000, false }; fresh(s, &cfg, &cfg);
    s->delay_ms = 3;
    int lf, ca, cb; CHECK(pair(s, 8080, &lf, &ca, &cb));
    CHECK_EQ(net_tcp_state(NA(s), ca), TCPS_ESTABLISHED); CHECK_EQ(net_tcp_state(NB(s), cb), TCPS_ESTABLISHED);
    CHECK(net_tcp_wscale(NA(s), ca) >= 1);
    CHECK_EQ(net_connect(NA(s), ca, B_IP, 8080), 0);       /* repeat after success reports done */
    char buf[64];
    CHECK_EQ(net_send(NA(s), ca, "ping", 4, 0), 4);
    CHECK_EQ(t_recv(s, NB(s), cb, buf, 64, 2000), 4); CHECK(!memcmp(buf, "ping", 4));
    CHECK_EQ(net_send(NB(s), cb, "pong!", 5, 0), 5);
    CHECK_EQ(t_recv(s, NA(s), ca, buf, 64, 2000), 5);
    CHECK_EQ(net_close(NA(s), ca), 0);
    CHECK_EQ(t_recv(s, NB(s), cb, buf, 64, 2000), 0);       /* EOF */
    CHECK_EQ(net_tcp_state(NB(s), cb), TCPS_CLOSE_WAIT);
    CHECK_EQ(net_send(NB(s), cb, "late", 4, 0), 4);          /* still allowed in CLOSE_WAIT; peer will RST */
    sim_advance(s, 50);
    CHECK_EQ(net_close(NB(s), cb), 0);
    sim_advance(s, 100);
    CHECK(WAIT_UNTIL(s, net_sockets_in_use(NA(s)) == 0 && net_sockets_in_use(NB(s)) == 1, 20000));   /* TIME_WAIT expired; listener remains */
    CHECK_EQ(net_close(NB(s), lf), 0);
    CHECK_EQ(net_sockets_in_use(NB(s)), 0);
    /* RST to a closed port */
    int c = net_socket(NA(s), NET_SOCK_TCP);
    uint64_t t0 = s->now;
    CHECK_EQ(t_connect(s, c, B_IP, 9999, 5000), -NTOS_ECONNREFUSED); CHECK(s->now - t0 < 200);
    CHECK_EQ(net_close(NA(s), c), 0);
    CHECK(net_get_stats(NB(s))->tcp_rst_sent >= 1);
    done(s);
}

static void test_blackhole_timeout(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    int lf = net_socket(NB(s), NET_SOCK_TCP); net_bind(NB(s), lf, 0, 80); net_listen(NB(s), lf, 4);
    net_ping_send(NA(s), B_IP, 1, 8); sim_advance(s, 100);          /* warm ARP */
    s->blackhole = true;
    int c = net_socket(NA(s), NET_SOCK_TCP); uint64_t t0 = s->now;
    CHECK_EQ(t_connect(s, c, B_IP, 80, 400000), -NTOS_ETIMEDOUT);
    CHECK(s->now - t0 > 100000 && s->now - t0 < 150000);
    net_close(NA(s), c);
    /* established connection whose peer vanishes: data retransmits then ETIMEDOUT */
    s->blackhole = false;
    int l2, ca, cb; CHECK(pair(s, 81, &l2, &ca, &cb));
    s->blackhole = true;
    CHECK_EQ(net_send(NA(s), ca, "x", 1, 0), 1);
    char b[8]; t0 = s->now;
    CHECK_EQ(t_recv(s, NA(s), ca, b, 8, 2000000), -NTOS_ETIMEDOUT);
    CHECK(s->now - t0 > 60000);
    net_close(NA(s), ca); net_close(NB(s), cb);
    s->blackhole = false;
    sim_advance(s, 200000);
    done(s);
}

static void test_backlog(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    int lf = net_socket(NB(s), NET_SOCK_TCP); net_bind(NB(s), lf, 0, 90); net_listen(NB(s), lf, 2);
    int c[4];
    for (int i = 0; i < 4; i++) { c[i] = net_socket(NA(s), NET_SOCK_TCP); net_connect(NA(s), c[i], B_IP, 90); }
    sim_advance(s, 500);
    int up = 0; for (int i = 0; i < 4; i++) up += net_connect(NA(s), c[i], B_IP, 90) == 0;
    CHECK_EQ(up, 2);
    int acc[4], na = 0;
    acc[na++] = net_accept(NB(s), lf, 0, 0); acc[na++] = net_accept(NB(s), lf, 0, 0);
    CHECK(acc[0] >= 0 && acc[1] >= 0); CHECK_EQ(net_accept(NB(s), lf, 0, 0), EAGAIN_);
    /* SYN retransmissions of the other two now get in */
    CHECK(WAIT_UNTIL(s, ({ int u = 0; for (int i = 0; i < 4; i++) u += net_tcp_state(NA(s), c[i]) == TCPS_ESTABLISHED; u == 4; }), 30000));
    acc[na++] = t_accept(s, lf, 5000); acc[na++] = t_accept(s, lf, 5000);
    CHECK(acc[2] >= 0 && acc[3] >= 0);
    /* closing the listener resets children that were never accepted */
    int l2 = net_socket(NB(s), NET_SOCK_TCP); net_bind(NB(s), l2, 0, 91); net_listen(NB(s), l2, 4);
    int x = net_socket(NA(s), NET_SOCK_TCP); CHECK_EQ(t_connect(s, x, B_IP, 91, 5000), 0);
    net_close(NB(s), l2); sim_advance(s, 100);
    char b[4]; CHECK_EQ(net_recv(NA(s), x, b, 4, 0), -NTOS_ECONNRESET);
    { int u = net_socket(NB(s), NET_SOCK_UDP); CHECK_EQ(net_listen(NB(s), u, 1), -NTOS_EINVAL); net_close(NB(s), u); }
    for (int i = 0; i < 4; i++) { net_close(NA(s), c[i]); net_close(NB(s), acc[i]); }
    net_close(NA(s), x); net_close(NB(s), lf);
    sim_advance(s, 100000);
    CHECK_EQ(net_sockets_in_use(NA(s)) + net_sockets_in_use(NB(s)), 0);
    done(s);
}

static void test_close_variants(void)
{
    static struct sim S; struct sim *s = &S; struct net_config cfg = { 0, 0, 3000, false }; fresh(s, &cfg, &cfg);
    s->delay_ms = 4;
    int lf, ca, cb; char buf[32];
    /* half close */
    CHECK(pair(s, 100, &lf, &ca, &cb));
    CHECK_EQ(net_send(NA(s), ca, "req", 3, 0), 3);
    CHECK_EQ(net_shutdown(NA(s), ca, NTOS_SHUT_WR), 0);
    CHECK_EQ(net_send(NA(s), ca, "x", 1, 0), -NTOS_EPIPE);
    CHECK_EQ(t_recv(s, NB(s), cb, buf, 32, 1000), 3);
    CHECK_EQ(t_recv(s, NB(s), cb, buf, 32, 1000), 0);
    CHECK_EQ(net_send(NB(s), cb, "response", 8, 0), 8);
    CHECK_EQ(t_recv(s, NA(s), ca, buf, 32, 1000), 8);
    net_close(NB(s), cb);
    CHECK_EQ(t_recv(s, NA(s), ca, buf, 32, 1000), 0);
    net_close(NA(s), ca);
    CHECK(WAIT_UNTIL(s, net_sockets_in_use(NA(s)) == 0 && net_sockets_in_use(NB(s)) == 1, 20000));
    /* simultaneous close */
    net_close(NB(s), lf);
    CHECK(pair(s, 101, &lf, &ca, &cb));
    net_close(NA(s), ca); net_close(NB(s), cb);
    sim_advance(s, 30);
    CHECK(WAIT_UNTIL(s, net_sockets_in_use(NA(s)) <= 1 && net_sockets_in_use(NB(s)) <= 1, 20000));
    /* close with unread data -> RST */
    int lf2, c2, d2; CHECK(pair(s, 102, &lf2, &c2, &d2));
    net_send(NA(s), c2, "unread", 6, 0); sim_advance(s, 50);
    net_close(NB(s), d2); sim_advance(s, 50);
    CHECK_EQ(net_recv(NA(s), c2, buf, 32, 0), -NTOS_ECONNRESET);
    net_close(NA(s), c2);
    /* abort of an idle connection by a peer RST while we are reading */
    sim_advance(s, 120000);
    CHECK_EQ(net_sockets_in_use(NA(s)), 0);
    net_close(NB(s), lf); net_close(NB(s), lf2);
    done(s);
}

/* ------------------------------------------------------------ bulk transfer */
static uint8_t pat(int dir, uint64_t i) { return (uint8_t)(i * 167 + (i >> 8) * 13 + (i >> 17) * 5 + dir * 77); }
struct bulk { size_t want[2], sent[2], got[2]; uint64_t bad; };

/* dir 0: A->B (A sends on ca, B reads cb); dir 1: B->A */
static bool bulk_run(struct sim *s, int ca, int cb, struct bulk *b, uint64_t limit_ms)
{
    static uint8_t buf[16384];
    uint64_t dl = s->now + limit_ms;
    bool shut[2] = {false, false};
    while (s->now < dl) {
        for (int dir = 0; dir < 2; dir++) {
            net_t *tx = dir ? NB(s) : NA(s), *rx = dir ? NA(s) : NB(s);
            int tf = dir ? cb : ca, rf = dir ? ca : cb;
            while (b->sent[dir] < b->want[dir]) {
                size_t n = b->want[dir] - b->sent[dir]; if (n > sizeof buf) n = sizeof buf;
                for (size_t i = 0; i < n; i++) buf[i] = pat(dir, b->sent[dir] + i);
                ssize_t r = net_send(tx, tf, buf, n, 0);
                if (r <= 0) break;
                b->sent[dir] += (size_t)r;
            }
            if (b->sent[dir] == b->want[dir] && !shut[dir]) { net_shutdown(tx, tf, NTOS_SHUT_WR); shut[dir] = true; }
            for (;;) {
                ssize_t r = net_recv(rx, rf, buf, sizeof buf, 0);
                if (r <= 0) break;
                for (ssize_t i = 0; i < r; i++) if (buf[i] != pat(dir, b->got[dir] + (uint64_t)i)) b->bad++;
                b->got[dir] += (size_t)r;
            }
        }
        if (b->got[0] == b->want[0] && b->got[1] == b->want[1]) return true;
        sim_step(s, 20);
    }
    return false;
}

static void bulk_case(const char *name, size_t ab, size_t ba, int loss_pm, int dup_pm, int delay, int jitter,
                      const struct net_config *cfg, bool expect_clean)
{
    static struct sim S; struct sim *s = &S; fresh(s, cfg, cfg);
    s->loss_pm = loss_pm; s->dup_pm = dup_pm; s->delay_ms = delay; s->jitter_ms = jitter;
    int lf, ca, cb;
    bool up = pair(s, 5001, &lf, &ca, &cb);
    CHECK(up);
    if (!up) { done(s); return; }
    struct bulk b; memset(&b, 0, sizeof b); b.want[0] = ab; b.want[1] = ba;
    uint64_t t0 = s->now;
    bool ok = bulk_run(s, ca, cb, &b, 3000000);
    uint64_t el = s->now - t0;
    CHECK(ok); CHECK_EQ(b.bad, 0); CHECK_EQ(b.got[0], ab); CHECK_EQ(b.got[1], ba);
    /* both sides have shut down their write half: EOF must arrive on each */
    char x[4]; CHECK_EQ(t_recv(s, NB(s), cb, x, 4, 30000), 0); CHECK_EQ(t_recv(s, NA(s), ca, x, 4, 30000), 0);
    const struct net_stats *sa = net_get_stats(NA(s)), *sb = net_get_stats(NB(s));
    printf("    [%s] %zu+%zu bytes in %.1f s virtual, loss %.1f%% dup %.1f%%; rexmit A/B %llu/%llu, fast %llu/%llu, ooo %llu/%llu, wire frames %llu dropped %llu\n",
           name, ab, ba, (double)el / 1000.0, loss_pm / 10.0, dup_pm / 10.0,
           (unsigned long long)sa->tcp_rexmit, (unsigned long long)sb->tcp_rexmit,
           (unsigned long long)sa->tcp_fast_rexmit, (unsigned long long)sb->tcp_fast_rexmit,
           (unsigned long long)sa->tcp_rx_ooo, (unsigned long long)sb->tcp_rx_ooo,
           (unsigned long long)s->wire_frames, (unsigned long long)s->wire_dropped);
    if (expect_clean) CHECK_EQ(sa->tcp_rexmit + sb->tcp_rexmit, 0);
    else if (loss_pm) CHECK(sa->tcp_rexmit + sb->tcp_rexmit > 0);
    net_close(NA(s), ca); net_close(NB(s), cb); net_close(NB(s), lf);
    s->loss_pm = 0; s->dup_pm = 0; s->jitter_ms = 0;
    CHECK(WAIT_UNTIL(s, net_sockets_in_use(NA(s)) + net_sockets_in_use(NB(s)) == 0, 200000));
    done(s);
}

static size_t g_bulk_mb = 10;
static void test_bulk_clean(void) { bulk_case("clean 4MB+4MB, 1 ms", 4u << 20, 4u << 20, 0, 0, 1, 0, 0, true); }
static void test_bulk_lossy(void)
{
    bulk_case("5% loss + 2% dup + reorder", g_bulk_mb << 20, g_bulk_mb << 20, 50, 20, 5, 10, 0, false);
}
static void test_bulk_wscale(void)
{
    struct net_config cfg = { 1u << 20, 1u << 20, 0, false };
    static struct sim S; struct sim *s = &S; fresh(s, &cfg, &cfg);
    s->delay_ms = 25;
    int lf, ca, cb; CHECK(pair(s, 5002, &lf, &ca, &cb));
    CHECK_EQ(net_tcp_wscale(NA(s), ca), 5); CHECK_EQ(net_tcp_wscale(NB(s), cb), 5);
    struct bulk b; memset(&b, 0, sizeof b); b.want[0] = 16u << 20;
    uint64_t t0 = s->now;
    CHECK(bulk_run(s, ca, cb, &b, 600000));
    uint64_t el = s->now - t0;
    CHECK_EQ(b.bad, 0);
    printf("    [wscale] 16 MB over 50 ms RTT with 1 MB window in %.1f s virtual (%.1f MB/s)\n", el / 1000.0, 16.0 * 1000.0 / (double)el);
    CHECK(el < 15000);                  /* a 64 KB window would need ~ 12.8 s per 16 MB / 5 MB/s = 3 s min; sanity bound */
    net_close(NA(s), ca); net_close(NB(s), cb); net_close(NB(s), lf);
    sim_advance(s, 100000);
    done(s);
}
static void test_zero_window(void)
{
    struct net_config cb_cfg = { 4096, 0, 0, false };
    static struct sim S; struct sim *s = &S; fresh(s, 0, &cb_cfg);
    s->delay_ms = 2;
    int lf, ca, cb; CHECK(pair(s, 5003, &lf, &ca, &cb));
    static uint8_t buf[8192]; size_t sent = 0;
    for (;;) {
        size_t n = 100000 - sent; if (n > 8192) n = 8192;
        for (size_t i = 0; i < n; i++) buf[i] = pat(0, sent + i);
        ssize_t r = net_send(NA(s), ca, buf, n, 0);
        if (r <= 0) break; sent += (size_t)r;
        if (sent >= 100000) break;
    }
    sim_advance(s, 20000);                        /* B is not reading: window closes, A probes */
    while (sent < 100000) {
        size_t n = 100000 - sent; if (n > 8192) n = 8192;
        for (size_t i = 0; i < n; i++) buf[i] = pat(0, sent + i);
        ssize_t r = net_send(NA(s), ca, buf, n, 0); if (r <= 0) break; sent += (size_t)r;
    }
    char peek[8192];
    ssize_t held = net_recv(NB(s), cb, peek, sizeof peek, 2 /*PEEK*/);
    CHECK_EQ(held, 4096);                                     /* exactly the advertised window arrived */
    size_t got = 0; uint64_t bad = 0, dl = s->now + 300000;
    while (got < 100000 && s->now < dl) {
        for (;;) {
            ssize_t r = net_recv(NB(s), cb, buf, 1000, 0); if (r <= 0) break;
            for (ssize_t i = 0; i < r; i++) bad += buf[i] != pat(0, got + (uint64_t)i);
            got += (size_t)r;
        }
        while (sent < 100000) {
            size_t n = 100000 - sent; if (n > 8192) n = 8192;
            for (size_t i = 0; i < n; i++) buf[i] = pat(0, sent + i);
            ssize_t r = net_send(NA(s), ca, buf, n, 0); if (r <= 0) break; sent += (size_t)r;
        }
        sim_step(s, 100);
    }
    CHECK_EQ(got, 100000); CHECK_EQ(bad, 0);
    net_close(NA(s), ca); net_close(NB(s), cb); net_close(NB(s), lf);
    sim_advance(s, 100000);
    done(s);
}

static void test_fragments(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    uint8_t f[14 + 20 + 16]; memset(f, 0, sizeof f);
    memcpy(f, NA(s)->dev->mac, 6); memcpy(f + 6, NB(s)->dev->mac, 6); wr16(f + 12, 0x0800);
    ip_hdr(f + 14, 16, 17, HOST_IP(10, 0, 0, 2), HOST_IP(10, 0, 0, 3));
    wr16(f + 14 + 6, 0x2000);                                 /* MF */
    wr16(f + 14 + 10, 0); wr16(f + 14 + 10, (uint16_t)~net_csum(f + 14, 20, 0));
    net_rx(NA(s), f, sizeof f);
    CHECK_EQ(net_get_stats(NA(s))->rx_frag_dropped, 1);
    wr16(f + 14 + 6, 0x0010);                                 /* offset != 0 */
    wr16(f + 14 + 10, 0); wr16(f + 14 + 10, (uint16_t)~net_csum(f + 14, 20, 0));
    net_rx(NA(s), f, sizeof f);
    CHECK_EQ(net_get_stats(NA(s))->rx_frag_dropped, 2);
    done(s);
}

/* ------------------------------------------------------------ fuzzing */
#define CORPUS_MAX 400
static uint8_t g_corpus[CORPUS_MAX][1514]; static size_t g_clen[CORPUS_MAX]; static int g_ncorpus;
static bool capture(struct sim *s, int from, const uint8_t *f, size_t len)
{
    (void)s; (void)from;
    if (g_ncorpus < CORPUS_MAX) { memcpy(g_corpus[g_ncorpus], f, len); g_clen[g_ncorpus++] = len; }
    return false;
}
static void fix_csums(uint8_t *f, size_t len)
{
    if (len < 34 || rd16(f + 12) != 0x0800 || (f[14] >> 4) != 4) return;
    size_t ihl = (size_t)(f[14] & 15) * 4, tot = rd16(f + 16);
    if (ihl < 20 || 14 + ihl > len) return;
    wr16(f + 24, 0); wr16(f + 24, (uint16_t)~net_csum(f + 14, ihl, 0));
    if (tot < ihl || 14 + tot > len) return;
    size_t l4 = tot - ihl; uint8_t *p = f + 14 + ihl; uint32_t src = rd32(f + 26), dst = rd32(f + 30);
    if (f[23] == 6 && l4 >= 20) { wr16(p + 16, 0); wr16(p + 16, net_l4_csum(src, dst, 6, p, l4)); }
    else if (f[23] == 17 && l4 >= 8) { wr16(p + 6, 0); uint16_t c = net_l4_csum(src, dst, 17, p, l4); wr16(p + 6, c ? c : 0xFFFF); }
    else if (f[23] == 1 && l4 >= 8) { wr16(p + 2, 0); wr16(p + 2, (uint16_t)~net_csum(p, l4, 0)); }
}
static size_t mutate(uint8_t *f, size_t len, const uint8_t *src, size_t slen)
{
    memcpy(f, src, slen); len = slen;
    int muts = 1 + (int)(rnd() % 4);
    for (int m = 0; m < muts; m++) {
        switch (rnd() % 8) {
        case 0: f[rnd() % len] ^= (uint8_t)(1u << (rnd() % 8)); break;
        case 1: f[rnd() % len] = (uint8_t)rnd(); break;
        case 2: len = 1 + rnd() % len; break;
        case 3: { size_t add = rnd() % 64; if (len + add > 1514) add = 1514 - len; for (size_t i = 0; i < add; i++) f[len + i] = (uint8_t)rnd(); len += add; } break;
        case 4: if (len > 40) { size_t o = 14 + rnd() % 30; if (o + 1 < len) wr16(f + o, (uint16_t)rnd()); } break;
        case 5: if (len > 20) f[14 + (rnd() % 20)] = (uint8_t)(rnd() % 3 ? 0xFF : 0); break;
        case 6: if (len > 60) { size_t o = 34 + rnd() % 26; f[o] = (uint8_t)rnd(); } break;
        default: memset(f + (len > 4 ? rnd() % (len - 4) : 0), (int)(rnd() & 0xFF), 4); break;
        }
    }
    if (len < 1) len = 1;
    if (rnd() % 2) fix_csums(f, len);
    return len;
}

static size_t g_fuzz_n = 400000;
static void test_fuzz(void)
{
    static struct sim S; struct sim *s = &S; fresh(s, 0, 0);
    g_ncorpus = 0;
    s->filter = capture; s->delay_ms = 1;
    s->dns_table = DNS_TABLE; s->dns_n = 4;
    /* scripted traffic to build a corpus: ping, udp, dns, tcp with data + close, ARP, DHCP */
    net_destroy(NA(s)); { struct net_backend be = { &s->node[NODE_A], be_alloc, be_free, be_now, be_random, 0 };
        s->node[NODE_A].stack = net_create(&be, &s->node[NODE_A].dev, 0); }
    s->lease_s = 120;
    net_up(NA(s));
    struct ntos_net_info ni; CHECK(WAIT_UNTIL(s, (net_info_get(NA(s), &ni), ni.configured), 5000));
    uint32_t ip; dns(s, "example.test", &ip, 5000);
    net_ping_send(NA(s), B_IP, 1, 64); sim_advance(s, 100);
    int lf, ca, cb; CHECK(pair(s, 7777, &lf, &ca, &cb));
    static uint8_t data[20000]; for (size_t i = 0; i < sizeof data; i++) data[i] = pat(0, i);
    for (size_t off = 0; off < sizeof data;) { ssize_t r = net_send(NA(s), ca, data + off, sizeof data - off, 0); if (r > 0) off += (size_t)r; sim_step(s, 20); }
    sim_advance(s, 500);
    net_close(NA(s), ca); sim_advance(s, 100); net_close(NB(s), cb); sim_advance(s, 1000);
    int ua = net_socket(NA(s), NET_SOCK_UDP), ub = net_socket(NB(s), NET_SOCK_UDP); net_bind(NB(s), ub, 0, 5555);
    net_sendto(NA(s), ua, "fuzz", 4, 0, B_IP, 5555); net_sendto(NA(s), ua, "fuzz", 4, 0, B_IP, 5556); sim_advance(s, 100);
    s->filter = 0;
    printf("    corpus: %d frames\n", g_ncorpus);
    CHECK(g_ncorpus > 40);

    /* live state to be attacked: a DNS query in flight, an established connection with pending data,
     * a connecting socket, a bound UDP socket, a listener */
    int fa, fb, flf; CHECK(pair(s, 7778, &flf, &fa, &fb));
    uint32_t dummy; net_dns_resolve(NA(s), "slow.test", &dummy);
    int pend = net_socket(NA(s), NET_SOCK_TCP); net_connect(NA(s), pend, IP4(10, 0, 0, 2), 7778);
    static uint8_t f[1600];
    uint64_t t0 = s->now;
    static uint8_t rb[4096];
    for (size_t i = 0; i < g_fuzz_n; i++) {
        size_t len; int node = (rnd() & 1) ? NODE_A : NODE_B;
        uint32_t kind = rnd() % 16;
        if (kind == 0) { len = rnd() % 1514; for (size_t k = 0; k < len; k++) f[k] = (uint8_t)rnd(); }
        else if (kind == 1) {   /* random garbage behind a valid-looking IPv4/Ethernet header */
            len = 34 + rnd() % 200; for (size_t k = 0; k < len; k++) f[k] = (uint8_t)rnd();
            memcpy(f, s->node[node].dev.mac, 6); wr16(f + 12, 0x0800); f[14] = 0x45; wr16(f + 16, (uint16_t)(len - 14));
            f[23] = (uint8_t)(rnd() % 3 ? (rnd() % 2 ? 6 : 17) : 1); wr32(f + 30, node == NODE_A ? s->s_ip + 2 : HOST_IP(10, 0, 0, 2));
            if (node == NODE_A) wr32(f + 30, ni.ip_be ? ((ni.ip_be >> 24) | ((ni.ip_be >> 8) & 0xFF00) | ((ni.ip_be << 8) & 0xFF0000) | (ni.ip_be << 24)) : 0);
            fix_csums(f, len);
        } else {
            int k = (int)(rnd() % (uint32_t)g_ncorpus);
            len = mutate(f, g_clen[k], g_corpus[k], g_clen[k]);
        }
        net_rx(s->node[node].stack, f, len);
        if (i % 64 == 0) {                               /* keep the app side active */
            net_send(NA(s), fa, data, 1000, 0); net_recv(NB(s), fb, rb, sizeof rb, 0);
            net_recv(NA(s), fa, rb, sizeof rb, 0); net_send(NB(s), fb, data, 500, 0);
            net_accept(NB(s), flf, 0, 0);
            struct ntos_pollfd pf = { fa, NTOS_POLLIN | NTOS_POLLOUT, 0 }; net_poll_fds(NA(s), &pf, 1);
        }
        if (i % 500 == 0) sim_step(s, 5);
        if (i % 4000 == 0) sim_advance(s, 400);
        if (i % 20000 == 0 && i) { uint32_t d2; net_dns_resolve(NA(s), "example.test", &d2); }
    }
    printf("    fuzz: %zu frames injected, A rx_bad=%llu frag=%llu, B rx_bad=%llu, virtual time %.1f s\n", g_fuzz_n,
           (unsigned long long)net_get_stats(NA(s))->rx_bad, (unsigned long long)net_get_stats(NA(s))->rx_frag_dropped,
           (unsigned long long)net_get_stats(NB(s))->rx_bad, (double)(s->now - t0) / 1000.0);
    /* the stacks must still work after the barrage: let poisoned ARP/DNS state age out, then talk */
    net_close(NA(s), fa); net_close(NB(s), fb); net_close(NA(s), pend); net_close(NB(s), flf);
    for (int i = 0; i < NET_MAX_SOCKETS; i++) { net_close(NA(s), i); net_close(NB(s), i); }
    sim_advance(s, 900000);
    net_set_static(NA(s), A_IP, IP4(255, 255, 255, 0), IP4(10, 0, 0, 1), IP4(10, 0, 0, 1), 0);
    net_set_static(NB(s), B_IP, IP4(255, 255, 255, 0), IP4(10, 0, 0, 1), IP4(10, 0, 0, 1), 0);
    memset(NA(s)->arp, 0, sizeof NA(s)->arp); memset(NB(s)->arp, 0, sizeof NB(s)->arp);
    int l3, c3, d3; CHECK(pair(s, 7790, &l3, &c3, &d3));
    char b[16]; CHECK_EQ(net_send(NA(s), c3, "alive", 5, 0), 5); CHECK_EQ(t_recv(s, NB(s), d3, b, 16, 5000), 5);
    net_close(NA(s), c3); net_close(NB(s), d3); net_close(NB(s), l3);
    sim_advance(s, 200000);
    CHECK_EQ(net_sockets_in_use(NA(s)) + net_sockets_in_use(NB(s)), 0);
    done(s);
}

/* ================================================================== driver */
typedef void (*test_fn)(void);
static const struct { const char *name; test_fn fn; } TESTS[] = {
    { "arp_ping", test_arp_ping }, { "dhcp", test_dhcp }, { "dns", test_dns }, { "udp", test_udp },
    { "tcp_basic", test_tcp_basic }, { "blackhole_timeout", test_blackhole_timeout }, { "backlog", test_backlog },
    { "close_variants", test_close_variants }, { "fragments", test_fragments }, { "zero_window", test_zero_window },
    { "bulk_clean", test_bulk_clean }, { "bulk_wscale", test_bulk_wscale }, { "bulk_lossy", test_bulk_lossy },
    { "fuzz", test_fuzz },
};

int main(int argc, char **argv)
{
    const char *only = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bulk-mb") && i + 1 < argc) g_bulk_mb = (size_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--fuzz") && i + 1 < argc) g_fuzz_n = (size_t)atol(argv[++i]);
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
    }
    setvbuf(stdout, 0, _IONBF, 0);
    int n = (int)(sizeof TESTS / sizeof TESTS[0]);
    for (int i = 0; i < n; i++) {
        if (only && strcmp(only, TESTS[i].name)) continue;
        int f0 = g_failed;
        printf("[ RUN  ] %s\n", TESTS[i].name);
        g_tests++;
        TESTS[i].fn();
        if (g_failed != f0) { g_tests_failed++; printf("[ FAIL ] %s\n", TESTS[i].name); }
        else printf("[  OK  ] %s\n", TESTS[i].name);
    }
    printf("\nnet tests: %d passed, %d failed (%d tests), %d checks, %d check failures\n",
           g_tests - g_tests_failed, g_tests_failed, g_tests, g_checks, g_failed);
    return g_failed ? 1 : 0;
}
