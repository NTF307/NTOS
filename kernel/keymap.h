/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Keyboard layouts: HID usage (+ shift, AltGr) -> Unicode (Latin-1 plus the euro sign). Pure data and functions,
 * no kernel dependencies, so the unit tests on Windows build it too. Every layout other than "us" is a short list
 * of the keys that differ from US (and may name a parent layout whose list is searched next). */
#ifndef NTOS_KERNEL_KEYMAP_H
#define NTOS_KERNEL_KEYMAP_H

#include <stdint.h>

/* keymap_char() returns these for dead keys; keymap_feed() turns them into accents or composed letters */
#define KM_DEAD_GRAVE  0x80
#define KM_DEAD_ACUTE  0x81
#define KM_DEAD_CIRC   0x82
#define KM_DEAD_DIAER  0x83
#define KM_DEAD_TILDE  0x84
#define KM_IS_DEAD(c)  ((c) >= 0x80 && (c) <= 0x84)

#define KBD_USAGES 0x68                                    /* usages below this are looked up */

int keymap_count(void);
const char *keymap_name(int idx);                          /* "us", "uk", "de", ... */
int keymap_find(const char *name);                         /* index, or -1; the name ends at NUL or a space */
int keymap_has_altgr(int idx);                             /* 1: the right Alt key is AltGr, not Alt */

/* The character (0 = none) a key produces. usage: HID page 7; shift: 0/1; altgr: 0/1. */
uint32_t keymap_char(int idx, uint8_t usage, int shift, int altgr);

/* Dead-key state machine. *dead: 0 or a pending KM_DEAD_*. cp: what keymap_char() gave (>= 0x20 or a dead code).
 * Writes the codepoints to emit to out[] and returns how many (0 = swallowed, now pending). */
int keymap_feed(uint8_t *dead, uint32_t cp, uint32_t out[2]);

/* One key press, start to end: Shift, Ctrl, AltGr and Caps Lock, control codes, dead keys. cps[] gets the codepoints to
 * report (return value: 0, 1 or 2; 2 = an accent that did not combine, then the key's own character). With Ctrl held,
 * *key is rewritten to the HID usage of the letter produced (Ctrl+Z follows the cap that says Z, whatever its position). */
int keymap_translate(uint8_t *dead, int layout, uint8_t usage, int shift, int ctrl, int altgr, int caps,
                     uint8_t *key, uint32_t cps[2]);

#endif
