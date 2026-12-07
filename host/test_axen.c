/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host test for the AX88179/AX88178A USB Ethernet framing (drivers/net/axen_frame.c) and id table (axen_ids.h): building a transmit
 * transfer, parsing receive transfers (well formed, many packets in one transfer, error flags, dummy headers, every kind of malformed
 * header table) and a fuzz run over exactly-sized heap buffers. Built with ASan/UBSan by host/run_tests.py. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../drivers/net/axen_frame.h"
#include "../drivers/net/axen_ids.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t g_rng = 987654321;
static uint32_t rnd(void) { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t align8(uint32_t v) { return (v + 7) & ~7u; }

/* a transfer of n packets: frame lengths fl[i] (pad = 6 or 2), optional per-packet header flags; returns the total length */
static uint32_t build_rx(uint8_t *b, uint32_t n, const uint32_t *fl, const uint32_t *flags, uint32_t pad, uint32_t dummies)
{
    uint32_t p = 0, lens[512];
    memset(b, 0, 32768);
    for (uint32_t i = 0; i < n; i++) {
        lens[i] = fl[i] + pad;
        b[p] = b[p + 1] = 0xee;
        for (uint32_t k = 0; k < fl[i]; k++) b[p + 2 + k] = (uint8_t)(i * 13 + k);
        p += align8(lens[i]);
    }
    uint32_t hoff = p;
    for (uint32_t i = 0; i < n; i++) put32(b + hoff + 4 * i, (lens[i] << 16) | (flags ? flags[i] : 0));
    uint32_t cnt = n;
    for (uint32_t d = 0; d < dummies; d++) { put32(b + hoff + 4 * cnt, 0); cnt++; }
    put32(b + hoff + 4 * cnt, (hoff << 16) | cnt);
    return hoff + 4 * cnt + 4;
}

int main(void)
{
    CHECK(AXEN_NIDS >= 6);
    for (int i = 0; i < AXEN_NIDS; i++) {
        CHECK(axen_ids_tab[i].name && axen_ids_tab[i].name[0]);
        for (int j = i + 1; j < AXEN_NIDS; j++) CHECK(!(axen_ids_tab[i].vid == axen_ids_tab[j].vid && axen_ids_tab[i].pid == axen_ids_tab[j].pid));
    }
    CHECK(axen_lookup(0x0b95, 0x1790) && axen_lookup(0x17ef, 0x304b) && axen_lookup(0x0b95, 0x178a));
    CHECK(!axen_lookup(0x0bda, 0x8153) && !axen_lookup(0x0b95, 0x7720) && !axen_lookup(0, 0));

    /* transmit */
    uint8_t tx[4096], fr[1514];
    for (int i = 0; i < 1514; i++) fr[i] = (uint8_t)(i * 5 + 3);
    uint32_t n = axen_tx_build(tx, sizeof tx, fr, 60, 512);
    CHECK(n == 68 && tx[0] == 60 && tx[1] == 0 && tx[4] == 0 && !memcmp(tx + 8, fr, 60));
    n = axen_tx_build(tx, sizeof tx, fr, 504, 512);                     /* 8 + 504 = 512: a trailer header makes it end short */
    CHECK(n == 520 && tx[512] == 0 && tx[515] == 0 && tx[516] == 0 && tx[517] == 0x80 && tx[518] == 0x00 && tx[519] == 0x80 && tx[0] == 0xF8);
    CHECK(axen_tx_build(tx, sizeof tx, fr, 504, 0) == 512);
    CHECK(axen_tx_build(tx, sizeof tx, fr, 1016, 1024) == 1032);
    CHECK(axen_tx_build(tx, sizeof tx, fr, 0, 512) == 0 && axen_tx_build(tx, sizeof tx, fr, 0x2000, 512) == 0);
    CHECK(axen_tx_build(tx, 67, fr, 60, 512) == 0 && axen_tx_build(tx, 68, fr, 60, 512) == 68);
    CHECK(axen_tx_build(tx, 515, fr, 504, 512) == 0);
    for (uint32_t len = 1; len <= 1514; len++) {
        uint8_t big[2048];
        memset(big, 0xAA, sizeof big);
        uint32_t m = axen_tx_build(big, 1600, fr, len, 1024);
        CHECK(m >= 8 + len && m % 1024 != 0 && m <= 1600 && big[1600] == 0xAA && !memcmp(big + 8, fr, len) && big[0] == (uint8_t)len && big[1] == (uint8_t)(len >> 8));
    }

    /* receive */
    static uint8_t buf[32768];
    const uint8_t *f;
    uint32_t flen, drops = 0;
    struct axen_rx r;
    uint32_t fl[6] = { 60, 1514, 14, 99, 600, 61 }, total;
    for (int trailer = 0; trailer <= 1; trailer++) {
        uint32_t pad = trailer ? 6 : 2;
        total = build_rx(buf, 6, fl, 0, pad, 0);
        CHECK(axen_rx_begin(&r, buf, total, trailer) == 0);
        for (int i = 0; i < 6; i++) {
            CHECK(axen_rx_next(&r, &f, &flen, &drops) == 1 && flen == fl[i] && f[0] == (uint8_t)(i * 13) && f[flen - 1] == (uint8_t)(i * 13 + flen - 1));
        }
        CHECK(axen_rx_next(&r, &f, &flen, &drops) == 0 && axen_rx_next(&r, &f, &flen, &drops) == 0 && drops == 0);
    }
    /* dummy headers (AX88179A) between and after packets are skipped */
    total = build_rx(buf, 3, fl, 0, 2, 4);
    CHECK(axen_rx_begin(&r, buf, total, 0) == 0);
    CHECK(axen_rx_next(&r, &f, &flen, &drops) == 1 && axen_rx_next(&r, &f, &flen, &drops) == 1 && axen_rx_next(&r, &f, &flen, &drops) == 1 && axen_rx_next(&r, &f, &flen, &drops) == 0);
    /* error flags: drop and CRC packets are skipped and counted, the rest arrive */
    {
        uint32_t flg[4] = { 0, 0x20000000u, 0x80000000u, 0 }, f4[4] = { 60, 70, 80, 90 };
        total = build_rx(buf, 4, f4, flg, 6, 0);
        uint32_t d0 = drops;
        CHECK(axen_rx_begin(&r, buf, total, 1) == 0);
        CHECK(axen_rx_next(&r, &f, &flen, &drops) == 1 && flen == 60);
        CHECK(axen_rx_next(&r, &f, &flen, &drops) == 1 && flen == 90 && f[0] == (uint8_t)(3 * 13));
        CHECK(axen_rx_next(&r, &f, &flen, &drops) == 0 && drops == d0 + 2);
    }
    /* runt (12 byte frame) and oversize (2049) are skipped and counted */
    {
        uint32_t f3[3] = { 12, 2049, 100 };
        total = build_rx(buf, 3, f3, 0, 6, 0);
        uint32_t d0 = drops;
        CHECK(axen_rx_begin(&r, buf, total, 1) == 0 && axen_rx_next(&r, &f, &flen, &drops) == 1 && flen == 100 && drops == d0 + 2);
    }
    /* many packets in one transfer: 190 minimum frames (below the 200 limit), then more than the limit is refused */
    {
        uint32_t many[512];
        for (int i = 0; i < 512; i++) many[i] = 60;
        total = build_rx(buf, 190, many, 0, 6, 0);
        CHECK(axen_rx_begin(&r, buf, total, 1) == 0);
        uint32_t got = 0;
        while (axen_rx_next(&r, &f, &flen, &drops) == 1) { CHECK(flen == 60 && f[0] == (uint8_t)(got * 13)); got++; }
        CHECK(got == 190);
        total = build_rx(buf, 201, many, 0, 6, 0);
        CHECK(axen_rx_begin(&r, buf, total, 1) == -1);
        total = build_rx(buf, 200, many, 0, 6, 0);
        CHECK(axen_rx_begin(&r, buf, total, 1) == 0);
    }
    /* malformed transfers */
    CHECK(axen_rx_begin(&r, buf, 0, 1) == -1 && axen_rx_begin(&r, buf, 3, 1) == -1);
    put32(buf, 0); CHECK(axen_rx_begin(&r, buf, 4, 1) == 0 && axen_rx_next(&r, &f, &flen, &drops) == 0);       /* no packets */
    put32(buf, 0x0000ffffu); CHECK(axen_rx_begin(&r, buf, 4, 1) == -1);                                          /* count past the limit */
    put32(buf + 60, (100u << 16) | 1); CHECK(axen_rx_begin(&r, buf, 64, 1) == -1);                              /* header table starts past the end */
    put32(buf + 60, (60u << 16) | 1);  CHECK(axen_rx_begin(&r, buf, 64, 1) == -1);                              /* table overlaps the rx_hdr dword */
    put32(buf + 60, (56u << 16) | 1);  CHECK(axen_rx_begin(&r, buf, 64, 1) == 0);
    put32(buf + 60, (56u << 16) | 2);  CHECK(axen_rx_begin(&r, buf, 64, 1) == -1);                              /* two headers do not fit */
    {   /* packet length past the header table, then lost sync (no 0xee 0xee), then a good one */
        memset(buf, 0, 256);
        buf[0] = buf[1] = 0xee;
        put32(buf + 200, (60u << 16));
        put32(buf + 252, (200u << 16) | 1);
        CHECK(axen_rx_begin(&r, buf, 256, 0) == 0 && axen_rx_next(&r, &f, &flen, &drops) == 1 && flen == 58);
        put32(buf + 200, (201u << 16));                                  /* longer than the space before the table */
        CHECK(axen_rx_begin(&r, buf, 256, 0) == 0 && axen_rx_next(&r, &f, &flen, &drops) == -1);
        put32(buf + 200, (60u << 16));
        buf[1] = 0;                                                      /* pseudo header gone */
        CHECK(axen_rx_begin(&r, buf, 256, 0) == 0 && axen_rx_next(&r, &f, &flen, &drops) == -1);
        buf[1] = 0xee;
        put32(buf + 200, (1u << 16));                                    /* length 1: shorter than the pseudo header, counted as a runt */
        uint32_t d0 = drops;
        CHECK(axen_rx_begin(&r, buf, 256, 0) == 0 && axen_rx_next(&r, &f, &flen, &drops) == 0 && drops == d0 + 1);
    }

    /* fuzz: exactly sized heap buffers (ASan sees any read past the end) */
    uint32_t frames = 0, bad = 0;
    for (int it = 0; it < 300000; it++) {
        uint32_t t = 4 + rnd() % 900;
        uint8_t *b = malloc(t);
        if (rnd() & 1) {
            for (uint32_t i = 0; i < t; i++) b[i] = (uint8_t)rnd();
            if (rnd() & 1) { uint32_t cnt = rnd() % 8, ho = rnd() % t; put32(b + t - 4, (ho << 16) | cnt); }
        } else {                                                          /* a valid transfer, then flipped bytes */
            uint32_t k = 1 + rnd() % 6, flx[6];
            for (uint32_t i = 0; i < 6; i++) flx[i] = 14 + rnd() % 100;
            uint32_t tt = build_rx(buf, k, flx, 0, rnd() & 1 ? 6 : 2, rnd() % 3);
            free(b);
            t = tt;
            b = malloc(t);
            memcpy(b, buf, t);
            for (uint32_t m = rnd() % 6; m; m--) b[rnd() % t] = (uint8_t)rnd();
        }
        struct axen_rx rr;
        if (axen_rx_begin(&rr, b, t, rnd() & 1) < 0) { bad++; free(b); continue; }
        uint32_t steps = 0;
        int rv;
        while ((rv = axen_rx_next(&rr, &f, &flen, &drops)) == 1) {
            if (!(f >= b && flen >= 14 && flen <= 2048 && f + flen <= b + t)) { CHECK(0); break; }
            volatile uint8_t sink = f[0] ^ f[flen - 1];
            (void)sink;
            frames++;
            if (++steps > AXEN_MAX_PACKETS) { CHECK(0); break; }
        }
        if (rv < 0) bad++;
        free(b);
    }
    CHECK(frames > 1000 && bad > 1000);

    printf("axen: %d ids, %u frames and %u malformed transfers fuzzed, %d passed, %d failed\n", AXEN_NIDS, frames, bad, g_pass, g_fail);
    return g_fail != 0;
}
