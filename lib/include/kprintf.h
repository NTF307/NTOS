/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Small printf-style formatter for the kernel and loaders.
 * Conversions: %s %c %d %i %u %x %X %p %%   Flags: '-' '0'   Width: N or *
 * Length: l ll z (so %lu %llx %zu work).  No floats, no precision except
 * %.*s / %.Ns (max chars). Names are k-prefixed: no clash with a hosted libc. */
#ifndef NTOS_LIB_KPRINTF_H
#define NTOS_LIB_KPRINTF_H

#include <stdarg.h>
#include <stddef.h>

typedef void (*kputc_fn)(char c, void *ctx);

/* Core: formats to a character sink. Returns the number of characters produced. */
int kvformat(kputc_fn put, void *ctx, const char *fmt, va_list ap);

/* snprintf-style: always NUL-terminates when n > 0; returns the length the full
 * output would have (like C99 snprintf). */
int kvsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int ksnprintf(char *buf, size_t n, const char *fmt, ...);

#endif
