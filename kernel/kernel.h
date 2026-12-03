/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef NTOS_KERNEL_H
#define NTOS_KERNEL_H

#include <ntos/bootinfo.h>
#include <kprintf.h>

/* serial.c: COM1 115200 8N1 */
void serial_init(void);
void serial_putc(char c);
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* fb.c: placeholder splash until the real compositor exists */
void fb_splash(const struct ntos_framebuffer *fb, const char *text);

NTOS_NORETURN void halt_forever(void);

#endif
