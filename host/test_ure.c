/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host test for the RTL8152/RTL8153 USB Ethernet framing (drivers/net/ure_frame.c) and id table (ure_ids.h): building a transmit
 * transfer, parsing receive transfers (well formed, many packets in one transfer, every kind of malformed header) and a fuzz run
 * over exactly-sized heap buffers. Built with ASan/UBSan by host/run_tests.py, so any read outside the buffer fails the run. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../drivers/net/ure_frame.h"
#include "../drivers/net/ure_ids.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t g_rng = 12345;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* append one receive packet (header + frame + FCS) at *at; returns the new end (not aligned) */
static uint32_t add_pkt(uint8_t *buf, uint32_t at, uint32_t flen, uint8_t seed)
{
    memset(buf + at, 0, URE_RXHDR_LEN);
    put32(buf + at, flen + 4);
    for (uint32_t i = 0; i < flen + 4; i++) buf[at + URE_RXHDR_LEN + i] = (uint8_t)(seed + i);
    return at + URE_RXHDR_LEN + flen + 4;
}
static uint32_t align8(uint32_t v) { return (v + 7) & ~7u; }

int main(void)
{
    /* ids */
    CHECK(URE_NIDS > 40);
    for (int i = 0; i < URE_NIDS; i++) {
        CHECK(ure_ids_tab[i].name && ure_ids_tab[i].name[0]);
        for (int j = i + 1; j < URE_NIDS; j++) CHECK(!(ure_ids_tab[i].vid == ure_ids_tab[j].vid && ure_ids_tab[i].pid == ure_ids_tab[j].pid));
        CHECK(!(ure_ids_tab[i].vid == 0x0bda && (ure_ids_tab[i].pid == 0x8156 || ure_ids_tab[i].pid == 0x8157 || ure_ids_tab[i].pid == 0x8159)));
    }
    CHECK(ure_lookup(0x0bda, 0x8152) && ure_lookup(0x0bda, 0x8153) && ure_lookup(0x0bda, 0x8050));
    CHECK(ure_lookup(0x17ef, 0x3062) && ure_lookup(0x045e, 0x07c6) && ure_lookup(0x17ef, 0xa387));
    CHECK(!ure_lookup(0x0bda, 0x8156) && !ure_lookup(0x0b95, 0x1790) && !ure_lookup(0, 0));

    /* transmit */
    uint8_t tx[4096], fr[1514];
    for (int i = 0; i < 1514; i++) fr[i] = (uint8_t)(i * 7 + 1);
    uint32_t n = ure_tx_build(tx, sizeof tx, fr, 60, 512);
    CHECK(n == 68 && tx[0] == 60 && tx[1] == 0 && tx[3] == 0xC0 && tx[4] == 0 && !memcmp(tx + 8, fr, 60));
    n = ure_tx_build(tx, sizeof tx, fr, 61, 512);                       /* 8 + 61 = 69 -> 72 */
    CHECK(n == 72 && tx[8 + 60] == fr[60] && tx[69] == 0 && tx[71] == 0);
    n = ure_tx_build(tx, sizeof tx, fr, 504, 512);                      /* 8 + 504 = 512: ends on a packet boundary -> 4 extra bytes */
    CHECK(n == 516 && tx[512] == 0 && tx[515] == 0 && tx[0] == 0xF8 && tx[1] == 1);
    n = ure_tx_build(tx, sizeof tx, fr, 1016, 1024);
    CHECK(n == 1028);
    n = ure_tx_build(tx, sizeof tx, fr, 504, 0);                        /* maxpkt unknown: no extra */
    CHECK(n == 512);
    CHECK(ure_tx_build(tx, sizeof tx, fr, 0, 512) == 0);
    CHECK(ure_tx_build(tx, 67, fr, 60, 512) == 0 && ure_tx_build(tx, 68, fr, 60, 512) == 68);
    CHECK(ure_tx_build(tx, sizeof tx, fr, 70000, 512) == 0);
    for (uint32_t len = 1; len <= 1514; len++) {                        /* every length: header, data, zero padding, never past cap, never on a boundary */
        uint8_t big[2048];
        memset(big, 0xAA, sizeof big);
        uint32_t m = ure_tx_build(big, 1600, fr, len, 512);
        CHECK(m >= 8 + len && m % 4 == 0 && m % 512 != 0 && m <= 1600 && big[1600] == 0xAA);
        if (m < 8 + len || memcmp(big + 8, fr, len)) { CHECK(0); break; }
        for (uint32_t i = 8 + len; i < m; i++) if (big[i]) { CHECK(0); break; }
    }

    /* receive: well formed, several packets */
    uint8_t buf[32768];
    uint32_t at = 0, sizes[] = { 60, 1514, 14, 99, 600, 61 };
    for (int i = 0; i < 6; i++) { uint32_t e = add_pkt(buf, at, sizes[i], (uint8_t)(i * 31)); at = i == 5 ? e : align8(e); }
    uint32_t pos = 0, flen, drops = 0;
    const uint8_t *f;
    for (int i = 0; i < 6; i++) {
        int r = ure_rx_next(buf, at, &pos, &f, &flen, &drops);
        CHECK(r == 1 && flen == sizes[i] && f == buf + (f - buf) && f[0] == (uint8_t)(i * 31) && f[flen - 1] == (uint8_t)(i * 31 + flen - 1));
    }
    CHECK(ure_rx_next(buf, at, &pos, &f, &flen, &drops) == 0 && drops == 0);
    CHECK(ure_rx_next(buf, at, &pos, &f, &flen, &drops) == 0);          /* stays at the end */

    /* the last packet exactly at the end of the buffer without the alignment padding is fine (done above: i == 5) */

    /* many packets in one transfer: as many 60-byte frames as fit */
    {
        uint32_t cnt = 0, p = 0;
        while (p + URE_RXHDR_LEN + 64 <= sizeof buf) { uint32_t e = add_pkt(buf, p, 60, (uint8_t)cnt); p = align8(e); cnt++; }
        uint32_t got = 0, ps = 0;
        int r;
        while ((r = ure_rx_next(buf, p, &ps, &f, &flen, &drops)) == 1) { CHECK(flen == 60 && f[0] == (uint8_t)got); got++; }
        CHECK(r == 0 && got == cnt && cnt > 300);
    }

    /* malformed */
    memset(buf, 0, sizeof buf);
    pos = 0; CHECK(ure_rx_next(buf, 0, &pos, &f, &flen, &drops) == 0);                     /* empty transfer */
    pos = 0; CHECK(ure_rx_next(buf, 23, &pos, &f, &flen, &drops) == -1);                   /* header cut short */
    pos = 0; CHECK(ure_rx_next(buf, 24, &pos, &f, &flen, &drops) == -1);                   /* zero length */
    add_pkt(buf, 0, 60, 1);
    pos = 0; CHECK(ure_rx_next(buf, 24 + 63, &pos, &f, &flen, &drops) == -1);              /* length one past the buffer */
    pos = 0; CHECK(ure_rx_next(buf, 24 + 64, &pos, &f, &flen, &drops) == 1 && flen == 60);
    put32(buf, 0x7fff);
    pos = 0; CHECK(ure_rx_next(buf, sizeof buf, &pos, &f, &flen, &drops) == -1);           /* maximum length on a 32 KB buffer that cannot hold it */
    pos = 0; CHECK(ure_rx_next(buf, 100, &pos, &f, &flen, &drops) == -1);
    put32(buf, 0xffff8000u | 64);                                                          /* flag bits above bit 14 do not change the length */
    pos = 0; CHECK(ure_rx_next(buf, 24 + 64, &pos, &f, &flen, &drops) == 1 && flen == 60);
    add_pkt(buf, 0, 60, 1);
    {   /* a good packet, then garbage: the first is delivered, then -1 */
        add_pkt(buf, 0, 60, 1);
        memset(buf + 88, 0xff, 8);
        pos = 0; CHECK(ure_rx_next(buf, 96, &pos, &f, &flen, &drops) == 1);
        CHECK(ure_rx_next(buf, 96, &pos, &f, &flen, &drops) == -1);
        memset(buf + 88, 0, 16);                                                           /* then a zero header */
        pos = 0; CHECK(ure_rx_next(buf, 104, &pos, &f, &flen, &drops) == 1);
        CHECK(ure_rx_next(buf, 104, &pos, &f, &flen, &drops) == -1);
    }
    {   /* runt (FCS + 13 bytes) and oversize (2049) packets are skipped and counted, the good one after them still arrives */
        uint32_t p = 0, d0 = drops;
        p = align8(add_pkt(buf, p, 13, 0));
        p = align8(add_pkt(buf, p, 2049, 0));
        p = align8(add_pkt(buf, p, 0, 0));        /* length 4 = FCS only */
        uint32_t good = p;
        p = add_pkt(buf, p, 100, 9);
        pos = 0;
        CHECK(ure_rx_next(buf, p, &pos, &f, &flen, &drops) == 1 && flen == 100 && f == buf + good + 24 && drops == d0 + 3);
        CHECK(ure_rx_next(buf, p, &pos, &f, &flen, &drops) == 0);
    }
    {   /* a start position past the end */
        pos = 5000;
        CHECK(ure_rx_next(buf, 100, &pos, &f, &flen, &drops) == 0);
    }

    /* fuzz: exactly sized heap buffers (ASan sees any read past the end), random contents and mutated valid transfers */
    uint32_t frames = 0, bad = 0;
    for (int it = 0; it < 300000; it++) {
        uint32_t total = rnd() % 700;
        uint8_t *b = malloc(total ? total : 1);
        if (rnd() & 1) {
            for (uint32_t i = 0; i < total; i++) b[i] = (uint8_t)rnd();
        } else {                                                                        /* a valid chain, then flipped bytes */
            uint32_t p = 0;
            memset(b, 0, total);
            while (p + URE_RXHDR_LEN + 20 <= total) { uint32_t fl = 14 + rnd() % 80; if (p + URE_RXHDR_LEN + fl + 4 > total) break; p = align8(add_pkt(b, p, fl, (uint8_t)rnd())); }
            for (uint32_t k = rnd() % 6; k && total; k--) b[rnd() % total] = (uint8_t)rnd();
        }
        uint32_t ps = 0, steps = 0;
        int r;
        while ((r = ure_rx_next(b, total, &ps, &f, &flen, &drops)) == 1) {
            if (!(f >= b && flen >= 14 && flen <= 2048 && f + flen + 4 <= b + total)) { CHECK(0); break; }
            volatile uint8_t sink = f[0] ^ f[flen - 1];                              /* touch the first and last byte */
            (void)sink;
            frames++;
            if (++steps > total / 24 + 1) { CHECK(0); break; }                         /* it must make progress */
        }
        if (r < 0) bad++;
        CHECK(ps <= total);
        free(b);
    }
    CHECK(frames > 1000 && bad > 1000);

    printf("ure: %d ids, %u frames and %u malformed transfers fuzzed, %d passed, %d failed\n", URE_NIDS, frames, bad, g_pass, g_fail);
    return g_fail != 0;
}
