/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef NTOS_JS_ASSERT_H
#define NTOS_JS_ASSERT_H
void abort(void);
#define assert(c) ((c) ? (void)0 : abort())
#endif
