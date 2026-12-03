/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "dump.h"
#include <string.h>

struct out { char *p; size_t cap, len; };

static void put(struct out *o, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) if (o->len + 1 < o->cap) o->p[o->len++] = s[i];
    if (o->cap) o->p[o->len] = 0;
}

static void dump(struct out *o, const struct b_node *n)
{
    if (n->type == B_NODE_TEXT) {
        put(o, "\"", 1);
        put(o, n->text, n->len);
        put(o, "\"", 1);
        return;
    }
    if (n->type == B_NODE_DOC) put(o, "#document", 9);
    if (n->type == B_NODE_ELEMENT) {
        put(o, n->name, strlen(n->name));
        if (n->attrs) {
            put(o, "[", 1);
            for (const struct b_attr *a = n->attrs; a; a = a->next) {
                put(o, a->name, strlen(a->name));
                if (a->value[0]) { put(o, "=", 1); put(o, a->value, strlen(a->value)); }
                if (a->next) put(o, ",", 1);
            }
            put(o, "]", 1);
        }
    }
    if (n->first) {
        put(o, "(", 1);
        for (const struct b_node *c = n->first; c; c = c->next) dump(o, c);
        put(o, ")", 1);
    } else if (n->type == B_NODE_ELEMENT) put(o, "()", 2);
}

size_t b_dump_dom(const struct b_node *n, char *buf, size_t cap)
{
    struct out o = { buf, cap, 0 };
    if (cap) buf[0] = 0;
    dump(&o, n);
    return o.len;
}
