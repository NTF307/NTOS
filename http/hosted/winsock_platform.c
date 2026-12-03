/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Hosted Winsock shim: see winsock_platform.h. Never part of the OS image. */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <time.h>
#include "winsock_platform.h"

static int ws_connect(void *ctx, const char *host, uint16_t port)
{
    struct winsock_platform *p = ctx;
    static int started;
    if (!started) { WSADATA d; if (WSAStartup(MAKEWORD(2, 2), &d)) return -1; started = 1; }
    struct addrinfo hints = {0}, *res = 0;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    char ps[8]; snprintf(ps, sizeof ps, "%u", port);
    if (getaddrinfo(p->force_ip ? p->force_ip : host, ps, &hints, &res) != 0 || !res) return -1;
    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) { freeaddrinfo(res); return -1; }
    DWORD to = (DWORD)(p->timeout_ms ? p->timeout_ms : 15000);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof to);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&to, sizeof to);
    if (connect(s, res->ai_addr, (int)res->ai_addrlen) != 0) { closesocket(s); freeaddrinfo(res); return -1; }
    freeaddrinfo(res);
    return (int)s;
}
static long ws_recv(void *ctx, int h, void *buf, size_t len)
{
    (void)ctx;
    int r = recv((SOCKET)h, buf, (int)(len > 0x40000000 ? 0x40000000 : len), 0);
    return r < 0 ? -1 : r;
}
static long ws_send(void *ctx, int h, const void *buf, size_t len)
{
    (void)ctx;
    int r = send((SOCKET)h, buf, (int)(len > 0x40000000 ? 0x40000000 : len), 0);
    return r <= 0 ? -1 : r;
}
static void ws_close(void *ctx, int h) { (void)ctx; closesocket((SOCKET)h); }
static uint64_t ws_time(void *ctx)
{
    struct winsock_platform *p = ctx;
    return p->fake_time ? p->fake_time : (uint64_t)time(NULL);
}
static int ws_random(void *ctx, void *buf, size_t len)
{
    (void)ctx;
    return BCryptGenRandom(NULL, buf, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 ? 0 : -1;
}

void winsock_platform_init(struct winsock_platform *p)
{
    memset(p, 0, sizeof *p);
    p->base.ctx = p;
    p->base.connect = ws_connect; p->base.recv = ws_recv; p->base.send = ws_send; p->base.close = ws_close;
    p->base.unix_time = ws_time; p->base.random = ws_random;
}
