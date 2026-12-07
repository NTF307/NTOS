/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* AX88179 / AX88178A bulk framing: see axen_frame.h. */
#include "axen_frame.h"

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

int axen_rx_begin(struct axen_rx *r, const uint8_t *buf, uint32_t total, int trailer4)
{
    r->buf = buf; r->total = total; r->hdr_off = 0; r->count = 0; r->idx = 0; r->pos = 0;
    r->pad = trailer4 ? 6 : 2;
    if (total < 4) return -1;
    uint32_t rx = le32(buf + total - 4);
    r->count = rx & 0xffffu;
    r->hdr_off = rx >> 16;
    if (r->count > AXEN_MAX_PACKETS) return -1;
    if (r->hdr_off > total - 4 || (uint64_t)r->count * 4 > (uint64_t)(total - 4 - r->hdr_off)) return -1;     /* header table inside the buffer */
    return 0;
}

int axen_rx_next(struct axen_rx *r, const uint8_t **frame, uint32_t *flen, uint32_t *drops)
{
    while (r->idx < r->count) {
        uint32_t h = le32(r->buf + r->hdr_off + 4 * r->idx);
        r->idx++;
        uint32_t len = (h >> 16) & 0x1fffu;
        if (len == 0) continue;                                                  /* dummy header: no data, no advance */
        uint32_t at = r->pos;
        if (at > r->hdr_off || len > r->hdr_off - at) return -1;                 /* the packet would run into the header table */
        r->pos = at + ((len + 7) & ~7u);
        if (r->buf[at] != 0xee || r->buf[at + 1] != 0xee) return -1;             /* lost sync: nothing after this can be trusted */
        if (h & (0x80000000u | 0x20000000u)) { if (drops) (*drops)++; continue; }   /* drop / CRC error */
        if (len < r->pad + AXEN_FRAME_MIN || len - r->pad > AXEN_FRAME_MAX) { if (drops) (*drops)++; continue; }
        *frame = r->buf + at + 2;
        *flen = len - r->pad;
        return 1;
    }
    return 0;
}

uint32_t axen_tx_build(uint8_t *buf, uint32_t cap, const void *frame, uint32_t len, uint32_t maxpkt)
{
    if (len == 0 || len > 0x1fffu) return 0;
    uint32_t n = AXEN_TXHDR_LEN + len;
    int trailer = maxpkt && n % maxpkt == 0;
    if (trailer) n += AXEN_TXHDR_LEN;
    if (n > cap) return 0;
    put32(buf, len);
    put32(buf + 4, 0);
    const uint8_t *s = frame;
    for (uint32_t i = 0; i < len; i++) buf[AXEN_TXHDR_LEN + i] = s[i];
    if (trailer) { put32(buf + AXEN_TXHDR_LEN + len, 0); put32(buf + AXEN_TXHDR_LEN + len + 4, 0x80008000u); }
    return n;
}
