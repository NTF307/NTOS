/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Host tests for the USB HID report parser (kernel/usb/hid.c). The descriptors are the ones real devices (and QEMU's) send. */
#include <stdio.h>
#include <string.h>
#include "../kernel/usb/hid.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static struct { int nkey; struct { uint8_t u; int down; } k[32]; int nrel, nabs; int dx, dy, wheel, x, y; uint8_t btn, prev; } ev;
static void s_key(void *c, uint8_t u, int d) { (void)c; if (ev.nkey < 32) { ev.k[ev.nkey].u = u; ev.k[ev.nkey].down = d; ev.nkey++; } }
static void s_rel(void *c, int dx, int dy, uint8_t b, uint8_t p, int w) { (void)c; ev.nrel++; ev.dx = dx; ev.dy = dy; ev.btn = b; ev.prev = p; ev.wheel = w; }
static void s_abs(void *c, int x, int y, uint8_t b, uint8_t p, int w) { (void)c; ev.nabs++; ev.x = x; ev.y = y; ev.btn = b; ev.prev = p; ev.wheel = w; }
static const struct hid_sink sink = { 0, s_key, s_rel, s_abs };
static void clear(void) { memset(&ev, 0, sizeof ev); }

/* boot keyboard (the classic 63-byte descriptor) */
static const uint8_t KBD[] = { 0x05,0x01,0x09,0x06,0xA1,0x01,0x05,0x07,0x19,0xE0,0x29,0xE7,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x08,0x81,0x02,
    0x95,0x01,0x75,0x08,0x81,0x01,0x95,0x05,0x75,0x01,0x05,0x08,0x19,0x01,0x29,0x05,0x91,0x02,0x95,0x01,0x75,0x03,0x91,0x01,
    0x95,0x06,0x75,0x08,0x15,0x00,0x25,0x65,0x05,0x07,0x19,0x00,0x29,0x65,0x81,0x00,0xC0 };
/* boot mouse with wheel */
static const uint8_t MOUSE[] = { 0x05,0x01,0x09,0x02,0xA1,0x01,0x09,0x01,0xA1,0x00,0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,0x95,0x03,0x75,0x01,0x81,0x02,
    0x95,0x01,0x75,0x05,0x81,0x01,0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,0x15,0x81,0x25,0x7F,0x75,0x08,0x95,0x03,0x81,0x06,0xC0,0xC0 };
/* QEMU usb-tablet: 3 buttons, absolute X/Y 0..0x7FFF, relative wheel */
static const uint8_t TABLET[] = { 0x05,0x01,0x09,0x02,0xA1,0x01,0x09,0x01,0xA1,0x00,0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,0x95,0x03,0x75,0x01,0x81,0x02,
    0x95,0x01,0x75,0x05,0x81,0x01,0x05,0x01,0x09,0x30,0x09,0x31,0x15,0x00,0x26,0xFF,0x7F,0x35,0x00,0x46,0xFF,0x7F,0x75,0x10,0x95,0x02,0x81,0x02,
    0x05,0x01,0x09,0x38,0x15,0x81,0x25,0x7F,0x35,0x00,0x45,0x00,0x75,0x08,0x95,0x01,0x81,0x06,0xC0,0xC0 };
/* gaming mouse: report ID 1, 5 buttons + 3 padding, 16-bit X and Y, wheel; report ID 2: consumer control (vol up/down, mute, play/pause as bits) */
static const uint8_t GAME[] = { 0x05,0x01,0x09,0x02,0xA1,0x01,0x85,0x01,0x09,0x01,0xA1,0x00,0x05,0x09,0x19,0x01,0x29,0x05,0x15,0x00,0x25,0x01,0x95,0x05,0x75,0x01,0x81,0x02,
    0x95,0x01,0x75,0x03,0x81,0x01,0x05,0x01,0x09,0x30,0x09,0x31,0x16,0x01,0x80,0x26,0xFF,0x7F,0x75,0x10,0x95,0x02,0x81,0x06,
    0x09,0x38,0x15,0x81,0x25,0x7F,0x75,0x08,0x95,0x01,0x81,0x06,0xC0,0xC0,
    0x05,0x0C,0x09,0x01,0xA1,0x01,0x85,0x02,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x04,0x09,0xE9,0x09,0xEA,0x09,0xE2,0x09,0xCD,0x81,0x02,0x95,0x04,0x81,0x01,0xC0 };
/* keyboard with report ID and a 16-bit consumer array (typical laptop media keys) */
static const uint8_t CONARR[] = { 0x05,0x0C,0x09,0x01,0xA1,0x01,0x85,0x03,0x15,0x00,0x26,0xFF,0x03,0x19,0x00,0x2A,0xFF,0x03,0x75,0x10,0x95,0x01,0x81,0x00,0xC0 };

static void t_keyboard(void)
{
    struct hid_desc d; struct hid_state st; memset(&st, 0, sizeof st);
    CHECK(hid_parse(KBD, sizeof KBD, &d) == 0 && d.keys && !d.pointer && !d.has_ids);
    uint8_t r1[8] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };                    /* left shift + A */
    clear(); CHECK(hid_report(&d, &st, r1, 8, &sink) == 0);
    CHECK(ev.nkey == 2 && ev.k[0].u == 0xE1 && ev.k[0].down && ev.k[1].u == 0x04 && ev.k[1].down);
    uint8_t r2[8] = { 0x02, 0, 0x04, 0x05, 0, 0, 0, 0 };                 /* + B */
    clear(); hid_report(&d, &st, r2, 8, &sink);
    CHECK(ev.nkey == 1 && ev.k[0].u == 0x05 && ev.k[0].down);
    uint8_t r3[8] = { 0, 0, 0x05, 0, 0, 0, 0, 0 };                       /* shift and A released */
    clear(); hid_report(&d, &st, r3, 8, &sink);
    CHECK(ev.nkey == 2 && !ev.k[0].down && !ev.k[1].down);
    uint8_t rr[8] = { 0, 0, 1, 1, 1, 1, 1, 1 };                          /* ErrorRollOver: no change */
    clear(); hid_report(&d, &st, rr, 8, &sink);
    CHECK(ev.nkey == 0);
    CHECK(hid_report(&d, &st, r1, 3, &sink) == 0);                       /* a short report just reads zeros past the end */
}

static void t_mouse(void)
{
    struct hid_desc d; struct hid_state st; memset(&st, 0, sizeof st);
    CHECK(hid_parse(MOUSE, sizeof MOUSE, &d) == 0 && d.pointer && !d.abs);
    uint8_t r[4] = { 0x01, 5, 0xFB, 0xFF };                              /* left, dx=5, dy=-5, wheel=-1 */
    clear(); hid_report(&d, &st, r, 4, &sink);
    CHECK(ev.nrel == 1 && ev.dx == 5 && ev.dy == -5 && ev.wheel == -1 && ev.btn == 1 && ev.prev == 0);
    uint8_t r2[4] = { 0, 0, 0, 0 };
    clear(); hid_report(&d, &st, r2, 4, &sink);
    CHECK(ev.btn == 0 && ev.prev == 1);
}

static void t_tablet(void)
{
    struct hid_desc d; struct hid_state st; memset(&st, 0, sizeof st);
    CHECK(hid_parse(TABLET, sizeof TABLET, &d) == 0 && d.pointer && d.abs);
    uint8_t r[6] = { 0x01, 0x00, 0x40, 0xFF, 0x7F, 0x00 };               /* x=0x4000, y=0x7FFF */
    clear(); hid_report(&d, &st, r, 6, &sink);
    CHECK(ev.nabs == 1 && ev.nrel == 0 && ev.btn == 1);
    CHECK(ev.x >= 0x7FFD && ev.x <= 0x8001 && ev.y == 0xFFFF);
    uint8_t r0[6] = { 0, 0, 0, 0, 0, 0xFF };
    clear(); hid_report(&d, &st, r0, 6, &sink);
    CHECK(ev.x == 0 && ev.y == 0 && ev.wheel == -1);
}

static void t_gaming(void)
{
    struct hid_desc d; struct hid_state st; memset(&st, 0, sizeof st);
    CHECK(hid_parse(GAME, sizeof GAME, &d) == 0 && d.has_ids && d.pointer && d.keys && !d.abs);
    uint8_t m[7] = { 1, 0x11, 0x2C, 0x01, 0xFF, 0x00, 0x00 };           /* id 1: buttons 1,5 + 3 pad, dx=0x012C... see below */
    m[1] = 0x11; m[2] = 0x2C; m[3] = 0x01; m[4] = 0x00; m[5] = 0x80; m[6] = 0x02;   /* dx = 300, dy = -32768, wheel 2 */
    clear(); CHECK(hid_report(&d, &st, m, 7, &sink) == 0);
    CHECK(ev.nrel == 1 && ev.dx == 300 && ev.dy == -32768 && ev.wheel == 2 && (ev.btn & 0x11) == 0x11);
    uint8_t c[2] = { 2, 0x05 };                                          /* id 2: volume up + mute */
    clear(); hid_report(&d, &st, c, 2, &sink);
    CHECK(ev.nkey == 2 && ev.k[0].u == HID_KEY_MUTE && ev.k[0].down && ev.k[1].u == HID_KEY_VOLUP && ev.k[1].down);
    uint8_t c2[2] = { 2, 0x00 };
    clear(); hid_report(&d, &st, c2, 2, &sink);
    CHECK(ev.nkey == 2 && !ev.k[0].down && !ev.k[1].down);
    uint8_t bad[2] = { 9, 0 };
    CHECK(hid_report(&d, &st, bad, 2, &sink) == -1);                     /* unknown report ID */
    struct hid_desc d2; struct hid_state st2; memset(&st2, 0, sizeof st2);
    CHECK(hid_parse(CONARR, sizeof CONARR, &d2) == 0 && d2.keys && d2.has_ids);
    uint8_t a[3] = { 3, 0xCD, 0x00 };                                    /* play/pause */
    clear(); hid_report(&d2, &st2, a, 3, &sink);
    CHECK(ev.nkey == 1 && ev.k[0].u == HID_KEY_PLAYPAUSE && ev.k[0].down);
    uint8_t a2[3] = { 3, 0, 0 };
    clear(); hid_report(&d2, &st2, a2, 3, &sink);
    CHECK(ev.nkey == 1 && !ev.k[0].down);
}

static void t_bad(void)
{
    struct hid_desc d;
    uint8_t junk[] = { 0x05 };                                           /* truncated item */
    CHECK(hid_parse(junk, sizeof junk, &d) == -1);
    CHECK(hid_parse(junk, 0, &d) == -1);
    uint8_t pad[] = { 0x05,0x08,0x09,0x01,0xA1,0x01,0x75,0x01,0x95,0x08,0x81,0x02,0xC0 };       /* LEDs page only: nothing usable */
    CHECK(hid_parse(pad, sizeof pad, &d) == -1);
    uint32_t s = 7;                                                      /* random bytes must never crash */
    for (int n = 0; n < 20000; n++) {
        uint8_t buf[64];
        size_t len = (s >> 8) % 64;
        for (size_t i = 0; i < sizeof buf; i++) { s = s * 1664525u + 1013904223u; buf[i] = (uint8_t)(s >> 24); }
        struct hid_state st; memset(&st, 0, sizeof st);
        if (hid_parse(buf, len, &d) == 0) { clear(); hid_report(&d, &st, buf, len, &sink); hid_report(&d, &st, buf, 0, &sink); }
    }
    g_pass++;
}

int test_hid_run(void)
{
    t_keyboard(); t_mouse(); t_tablet(); t_gaming(); t_bad();
    printf("hid: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail != 0;
}
