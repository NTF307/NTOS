/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* SNTP (RFC 4330) client packets (lib/sntp.c): build a request, check and read a reply. The network part is the
 * caller's (lib/u/timesync.c on NTOS). Portable, host-tested. */
#ifndef NTOS_SNTP_H
#define NTOS_SNTP_H
#include <stddef.h>
#include <stdint.h>

#define NTOS_SNTP_LEN 48
#define NTOS_SNTP_PORT 123
#define NTOS_SNTP_SERVER "pool.ntp.org"

/* fills a client request; cookie (e.g. random) goes in the transmit timestamp, the reply must echo it */
void ntos_sntp_request(uint8_t pkt[NTOS_SNTP_LEN], uint64_t cookie);
/* 0 and *unix_out = server time (unix seconds, rounded) if r is a valid server reply to that request; else -1 */
int  ntos_sntp_parse(const uint8_t *r, size_t n, uint64_t cookie, uint64_t *unix_out);
#endif
