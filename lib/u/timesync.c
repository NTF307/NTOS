/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Internet time: one SNTP query (lib/sntp.c) over UDP, then SYS_RTC_SET without NTOS_RTC_HW, so only NTOS's own
 * clock is corrected and the PC's hardware clock is left as it is. */
#include <ntos.h>
#include <sntp.h>

int ntos_time_sync(const char *server, int timeout_ms, int64_t *delta_out)
{
    uint32_t ip;
    if (!server) server = NTOS_SNTP_SERVER;
    int r = sys_dns_resolve(server, &ip);
    if (r < 0) return r;
    int fd = sys_socket(2);
    if (fd < 0) return fd;
    uint64_t cookie = 0;
    sys_random(&cookie, sizeof cookie);
    uint8_t pkt[NTOS_SNTP_LEN], rep[128];
    ntos_sntp_request(pkt, cookie);
    r = -NTOS_ETIMEDOUT;
    for (int attempt = 0; attempt < 3 && r == -NTOS_ETIMEDOUT; attempt++) {
        if (sys_sendto(fd, pkt, sizeof pkt, 0, ip, NTOS_SNTP_PORT) < 0) { r = -NTOS_EHOSTUNREACH; break; }
        uint64_t t0 = sys_time_ms();
        while (sys_time_ms() - t0 < (uint64_t)(timeout_ms / 3)) {
            struct ntos_pollfd p = { fd, NTOS_POLLIN, 0 };
            if (sys_poll(&p, 1, timeout_ms / 3) <= 0) continue;
            uint32_t from = 0;
            uint16_t port = 0;
            long n = sys_recvfrom(fd, rep, sizeof rep, 0, &from, &port);
            uint64_t now;
            if (n > 0 && from == ip && ntos_sntp_parse(rep, (size_t)n, cookie, &now) == 0) {
                int64_t before = (int64_t)sys_rtc_time();
                r = sys_rtc_set(now, 0);
                if (r == 0 && delta_out) *delta_out = (int64_t)now - before;
                break;
            }
        }
    }
    sys_close(fd);
    return r;
}
