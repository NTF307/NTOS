/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef NTOS_JS_UNISTD_H
#define NTOS_JS_UNISTD_H
#include <stddef.h>
int getentropy(void *buf, size_t n);
#endif
