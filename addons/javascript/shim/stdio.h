/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef NTOS_JS_STDIO_H
#define NTOS_JS_STDIO_H
#include_next <stdio.h>
int vfprintf(FILE *f, const char *fmt, va_list ap);
#endif
