/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* USB HID report descriptor parser and report decoder. Portable (no kernel includes), unit-tested on Windows (host/test_hid.c).
 * Understands keyboards (modifier bits, key arrays, NKRO bitmaps), pointers (relative mice with any number of buttons and
 * 8/12/16-bit axes, absolute tablets) and consumer-page media keys, with or without report IDs. Everything else is ignored. */
#ifndef NTOS_HID_H
#define NTOS_HID_H
#include <stddef.h>
#include <stdint.h>

#define HID_MAX_FIELDS 32
#define HID_MAX_RIDS   4

/* Media keys are delivered as key events with these codes (above the USB keyboard-page modifiers); volume uses the
 * keyboard-page usages Mute 0x7F, Volume Up 0x80, Volume Down 0x81. */
#define HID_KEY_MUTE       0x7F
#define HID_KEY_VOLUP      0x80
#define HID_KEY_VOLDOWN    0x81
#define HID_KEY_PLAYPAUSE  0xE8
#define HID_KEY_STOP       0xE9
#define HID_KEY_PREV       0xEA
#define HID_KEY_NEXT       0xEB

enum { HF_KEYBITS = 1, HF_KEYARR, HF_CONBITS, HF_CONARR, HF_BTN, HF_X, HF_Y, HF_WHEEL };

struct hid_field {
    uint16_t bit;                 /* offset in bits from the start of the report data (after the report ID byte) */
    uint8_t  size, count;         /* bits per item, number of items */
    uint8_t  rid;                 /* index into hid_desc.rid */
    uint8_t  kind;
    uint8_t  rel;                 /* relative axis */
    uint16_t umin;                /* usage of the first item (bits) / usage of value lmin (arrays) */
    int32_t  lmin, lmax;
};

struct hid_desc {
    uint8_t  has_ids;             /* reports start with a report ID byte */
    uint8_t  nrid;
    uint8_t  rid[HID_MAX_RIDS];
    uint8_t  nf;
    uint8_t  keys, pointer, abs;  /* what the descriptor offers: keyboard/consumer keys, a pointer, and whether it is absolute */
    struct hid_field f[HID_MAX_FIELDS];
};

struct hid_state {
    uint8_t keys[HID_MAX_RIDS][32];    /* pressed key codes per report ID (bitmap) */
    uint8_t buttons;                   /* pointer buttons, bit 0 = primary */
};

struct hid_sink {
    void *ctx;
    void (*key)(void *ctx, uint8_t usage, int down);
    /* buttons: bit 0 primary, 1 secondary, 2 middle, 3 back, 4 forward. wheel: + is up. dy: + is down. */
    void (*rel)(void *ctx, int dx, int dy, uint8_t buttons, uint8_t prev, int wheel);
    /* x, y: 0..0xFFFF across the screen */
    void (*abs)(void *ctx, int x, int y, uint8_t buttons, uint8_t prev, int wheel);
};

/* 0 = usable (keyboard, pointer or media keys found); -1 = nothing we can use or malformed */
int hid_parse(const uint8_t *d, size_t n, struct hid_desc *out);
/* Decode one input report; returns -1 if it does not belong to the descriptor (unknown report ID, too short). */
int hid_report(const struct hid_desc *d, struct hid_state *st, const uint8_t *r, size_t n, const struct hid_sink *sink);

#endif
