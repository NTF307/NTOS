/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef NTOS_JS_ALLOCA_H
#define NTOS_JS_ALLOCA_H
#define alloca(n) __builtin_alloca(n)
#endif
