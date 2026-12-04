/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* SNTP packets (see include/sntp.h). NTP time is seconds since 1900; 2208988800 s separate it from 1970. */
#include <string.h>
#include "include/sntp.h"

#define NTP_UNIX 2208988800ull

static void put64(uint8_t *p, uint64_t v) { for (int i = 7; i >= 0; i--) { p[i] = (uint8_t)v; v >>= 8; } }
static uint64_t get64(const uint8_t *p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }

void ntos_sntp_request(uint8_t pkt[NTOS_SNTP_LEN], uint64_t cookie)
{
    memset(pkt, 0, NTOS_SNTP_LEN);
    pkt[0] = (0 << 6) | (4 << 3) | 3;                 /* no leap warning, version 4, mode 3 (client) */
    put64(pkt + 40, cookie);                          /* transmit timestamp: the server copies it to "originate" */
}

int ntos_sntp_parse(const uint8_t *r, size_t n, uint64_t cookie, uint64_t *unix_out)
{
    if (!r || n < NTOS_SNTP_LEN) return -1;
    int li = r[0] >> 6, vn = (r[0] >> 3) & 7, mode = r[0] & 7, stratum = r[1];
    if (li == 3 || vn < 3 || vn > 4 || mode != 4) return -1;     /* 3 = clock not synchronised; 4 = server */
    if (stratum < 1 || stratum > 15) return -1;                  /* 0 = kiss-o'-death, 16 = unsynchronised */
    if (get64(r + 24) != cookie) return -1;                      /* not the answer to our request */
    uint64_t tx = get64(r + 40);
    uint64_t sec = tx >> 32;
    if ((tx & 0xFFFFFFFFull) >= 0x80000000ull) sec++;
    if (sec < NTP_UNIX + 946684800ull) sec += 1ull << 32;        /* era 1 (after 2036): the seconds field wrapped */
    *unix_out = sec - NTP_UNIX;
    return 0;
}
