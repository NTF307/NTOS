/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Kernel input event queue. Producers (PS/2 now, USB HID later) call
 * input_post(); the consumer (the text console now, the compositor later) calls
 * input_get(). Events use struct ntos_event from <ntos/gfx.h>: keys carry the USB
 * HID usage ID, modifier mask and a Unicode codepoint from the active layout;
 * mouse events carry the absolute pointer position clamped to the screen. */
#ifndef NTOS_KERNEL_INPUT_H
#define NTOS_KERNEL_INPUT_H

#include "kernel.h"
#include <ntos/gfx.h>
#include <ntos/syscall.h>

/* Keyboard layout (kernel/keymap.c): "us" (default), "uk", "de", "fr", "es", "it", "se", "no", "dk". Live; takes effect on the
 * next key press, for PS/2 and USB alike. layout=<name> on the kernel command line sets the boot default. */
int  input_set_layout(const char *name);               /* 0, or -1 for an unknown name */
const char *input_layout_name(void);

int  input_init(void);                                 /* PS/2 controller, keyboard, mouse; 0 if a keyboard was found */
void input_post(const struct ntos_event *ev);          /* any context */
void input_set_notify(void (*fn)(void));               /* called after every posted event (compositor wake-up) */
int  input_get(struct ntos_event *ev, int wait);       /* 1 = got one; wait != 0 blocks (thread context) */
void input_set_screen(int w, int h);
uint64_t input_idle_ms(void);                         /* ms since the last key/mouse event (SYS_INPUT_IDLE) */
void input_touch(void);                               /* count as input now (a video playing keeps the screen awake) */
int input_config(const struct ntos_input_config *set, struct ntos_input_config *get);   /* SYS_INPUT_CONFIG */
int input_dblclick_ms(void);                                                              /* for the compositor */

/* Input sources other than PS/2 (USB HID). Thread or IRQ context. */
void input_key(uint8_t usage, int down);              /* HID keyboard usage ID (page 0x07) */
/* Relative mouse in USB sense: +dy = down, +wheel = away from user (scroll up).
 * buttons: bit0 left, bit1 right, bit2 middle; pass the previous mask so presses/releases are derived. */
void input_mouse_rel(int dx, int dy, uint8_t buttons_now, uint8_t buttons_prev, int wheel);
void input_mouse_abs(int x16, int y16, uint8_t buttons_now, uint8_t buttons_prev, int wheel);   /* 0..0xFFFF across the screen */

/* console.c */
void console_init(void);
void console_write(const char *s, size_t n);
void tty_start(void);

#endif
