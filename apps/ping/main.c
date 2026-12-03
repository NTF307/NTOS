/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* ping [-c count] <host>: ICMP echo through SYS_PING. */
#include <ntos.h>
#include <ntos_net.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    int count = 4;
    const char *host = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc) count = atoi(argv[++i]);
        else host = argv[i];
    }
    if (!host || count < 1) { printf("usage: ping [-c count] <host>\n"); return 2; }
    for (int i = 0; i < 200; i++) {                          /* wait up to 20 s for DHCP */
        struct ntos_net_info ni;
        if (sys_net_info(&ni) == 0 && ni.configured) break;
        sys_sleep_ms(100);
    }
    uint32_t ip;
    int r = ntos_resolve(host, &ip);
    if (r < 0) { printf("ping: cannot resolve %s (%d)\n", host, r); return 1; }
    char a[16];
    ntos_ip_fmt(a, ip);
    printf("PING %s (%s)\n", host, a);
    int got = 0;
    for (int i = 0; i < count; i++) {
        uint32_t rtt = 0;
        r = sys_ping(ip, (uint16_t)(i + 1), 32, 2000, &rtt);
        if (r == 0) { got++; printf("reply from %s: seq=%d time=%u ms\n", a, i + 1, (unsigned)rtt); }
        else printf("seq=%d: no reply (%d)\n", i + 1, r);
        if (i + 1 < count) sys_sleep_ms(500);
    }
    printf("%d sent, %d received\n", count, got);
    char msg[80];
    snprintf(msg, sizeof msg, "NTOS: ping %s sent=%d received=%d", a, count, got);
    sys_debug_log(msg);
    return got ? 0 : 1;
}
