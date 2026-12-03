/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <ntos_net.h>

uint32_t ntos_net_recv_timeout_ms = 30000;

int ntos_ip_parse(const char *s, uint32_t *ip_be)
{
    uint8_t b[4];
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') return -NTOS_EINVAL;
        unsigned v = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (unsigned)(*s++ - '0'); if (++digits > 3 || v > 255) return -NTOS_EINVAL; }
        b[i] = (uint8_t)v;
        if (i < 3) { if (*s++ != '.') return -NTOS_EINVAL; }
    }
    if (*s) return -NTOS_EINVAL;
    uint32_t ip;
    __builtin_memcpy(&ip, b, 4);
    *ip_be = ip;
    return 0;
}

void ntos_ip_fmt(char out[16], uint32_t ip_be)
{
    const uint8_t *b = (const uint8_t *)&ip_be;
    for (int i = 0; i < 4; i++) {
        if (b[i] >= 100) *out++ = (char)('0' + b[i] / 100);
        if (b[i] >= 10) *out++ = (char)('0' + b[i] / 10 % 10);
        *out++ = (char)('0' + b[i] % 10);
        if (i < 3) *out++ = '.';
    }
    *out = 0;
}

int ntos_resolve(const char *host, uint32_t *ip_be)
{
    if (ntos_ip_parse(host, ip_be) == 0) return 0;
    return sys_dns_resolve(host, ip_be);
}

int ntos_tcp_connect(const char *host, uint16_t port)
{
    uint32_t ip;
    int r = ntos_resolve(host, &ip);
    if (r < 0) return r;
    int fd = sys_socket(1);
    if (fd < 0) return fd;
    r = sys_connect(fd, ip, port);
    if (r < 0) { sys_close(fd); return r; }
    return fd;
}

static long sock_recv(int fd, void *buf, size_t len)
{
    if (ntos_net_recv_timeout_ms) {
        struct ntos_pollfd p = { fd, NTOS_POLLIN, 0 };
        int r = sys_poll(&p, 1, ntos_net_recv_timeout_ms);
        if (r < 0) return r;
        if (r == 0) return -NTOS_ETIMEDOUT;
    }
    return sys_recv(fd, buf, len, 0);
}

static int tp_recv(void *ctx, void *buf, size_t len) { long r = sock_recv(*(int *)ctx, buf, len); return r > 0x7FFFFFFF ? 0x7FFFFFFF : (int)r; }
static int tp_send(void *ctx, const void *buf, size_t len) { long r = sys_send(*(int *)ctx, buf, len, 0); return (int)r; }
static uint64_t tp_time(void *ctx) { (void)ctx; return sys_rtc_time(); }
static int tp_random(void *ctx, void *buf, size_t len) { (void)ctx; return sys_random(buf, len) < 0 ? -1 : 0; }

void ntos_tls_platform(struct tls_platform *tp, int *fd)
{
    tp->ctx = fd; tp->recv = tp_recv; tp->send = tp_send; tp->unix_time = tp_time; tp->random = tp_random;
}

static int hp_connect(void *ctx, const char *host, uint16_t port) { (void)ctx; return ntos_tcp_connect(host, port); }
static long hp_recv(void *ctx, int h, void *buf, size_t len) { (void)ctx; return sock_recv(h, buf, len); }
static long hp_send(void *ctx, int h, const void *buf, size_t len) { (void)ctx; return sys_send(h, buf, len, 0); }
static void hp_close(void *ctx, int h) { (void)ctx; sys_close(h); }
static uint64_t hp_time(void *ctx) { (void)ctx; return sys_rtc_time(); }
static int hp_random(void *ctx, void *buf, size_t len) { (void)ctx; return sys_random(buf, len) < 0 ? -1 : 0; }

static const struct http_platform plat = { 0, hp_connect, hp_recv, hp_send, hp_close, hp_time, hp_random };
const struct http_platform *ntos_http_platform(void) { return &plat; }
