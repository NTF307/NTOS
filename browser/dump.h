/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Compact serialisation of the DOM, used by the conformance tests: name[attr=value,...](children) and "text". */
#ifndef BROWSER_DUMP_H
#define BROWSER_DUMP_H

#include "html.h"

/* Appends to buf (NUL-terminated, cap bytes); returns the length written. */
size_t b_dump_dom(const struct b_node *n, char *buf, size_t cap);

#endif
