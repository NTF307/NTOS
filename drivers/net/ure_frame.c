/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* RTL8152/RTL8153 bulk framing: see ure_frame.h. */
#include "ure_frame.h"

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

int ure_rx_next(const uint8_t *buf, uint32_t total, uint32_t *pos, const uint8_t **frame, uint32_t *flen, uint32_t *drops)
{
    for (;;) {
        uint32_t p = *pos;
        if (p >= total) return 0;
        if (total - p < URE_RXHDR_LEN) return -1;                              /* a header that does not fit */
        uint32_t pl = le32(buf + p) & 0x7fffu;                                 /* packet length including the FCS */
        if (pl == 0 || pl > total - p - URE_RXHDR_LEN) return -1;              /* zero length, or the packet runs past the buffer */
        uint64_t next = (uint64_t)p + URE_RXHDR_LEN + ((pl + (URE_RX_ALIGN - 1)) & ~(URE_RX_ALIGN - 1));
        *pos = next > total ? total : (uint32_t)next;
        if (pl < 4 + URE_FRAME_MIN || pl - 4 > URE_FRAME_MAX) { if (drops) (*drops)++; continue; }
        *frame = buf + p + URE_RXHDR_LEN;
        *flen = pl - 4;
        return 1;
    }
}

uint32_t ure_tx_build(uint8_t *buf, uint32_t cap, const void *frame, uint32_t len, uint32_t maxpkt)
{
    if (len == 0 || len > 0xffffu - URE_TXHDR_LEN - 8) return 0;
    uint32_t n = (URE_TXHDR_LEN + len + 3) & ~3u;
    if (maxpkt && n % maxpkt == 0) n += 4;
    if (n > cap) return 0;
    put32(buf, len | 0x80000000u | 0x40000000u);
    put32(buf + 4, 0);
    const uint8_t *s = frame;
    for (uint32_t i = 0; i < len; i++) buf[URE_TXHDR_LEN + i] = s[i];
    for (uint32_t i = URE_TXHDR_LEN + len; i < n; i++) buf[i] = 0;
    return n;
}
