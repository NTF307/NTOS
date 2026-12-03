/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#ifndef BROWSER_BTEST_H
#define BROWSER_BTEST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../mem.h"

extern int bt_checks, bt_fails;
#define CHECK(c) do { bt_checks++; if (!(c)) { bt_fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_STR(got, want) do { bt_checks++; if (strcmp((got), (want))) { bt_fails++; \
    printf("FAIL %s:%d:\n   got  %s\n   want %s\n", __FILE__, __LINE__, (got), (want)); } } while (0)

extern const struct b_mem bt_mem;                       /* malloc-backed */
#endif
