/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "mem.h"
#include <string.h>

struct b_chunk { struct b_chunk *next; };
#define CHUNK 16384

void b_arena_init(struct b_arena *a, const struct b_mem *mem, size_t limit)
{
    memset(a, 0, sizeof *a);
    a->mem = mem;
    a->limit = limit;
}

void *b_alloc(struct b_arena *a, size_t n)
{
    n = (n + 7) & ~(size_t)7;
    if (n > a->left) {
        size_t want = n + sizeof(struct b_chunk) > CHUNK ? n + sizeof(struct b_chunk) : CHUNK;
        if (a->limit && a->total + want > a->limit) { a->oom = 1; return 0; }
        struct b_chunk *c = a->mem->alloc(a->mem->ctx, want);
        if (!c) { a->oom = 1; return 0; }
        a->total += want;
        c->next = a->chunks;
        a->chunks = c;
        a->cur = (uint8_t *)c + sizeof *c;
        a->left = want - sizeof *c;
    }
    void *p = a->cur;
    a->cur += n;
    a->left -= n;
    memset(p, 0, n);
    return p;
}

char *b_strndup(struct b_arena *a, const char *s, size_t n)
{
    char *p = b_alloc(a, n + 1);
    if (!p) return 0;
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *b_strdup(struct b_arena *a, const char *s) { return b_strndup(a, s, strlen(s)); }

void b_arena_free(struct b_arena *a)
{
    for (struct b_chunk *c = a->chunks; c;) {
        struct b_chunk *n = c->next;
        a->mem->free(a->mem->ctx, c);
        c = n;
    }
    a->chunks = 0; a->cur = 0; a->left = 0; a->total = 0;
}

int b_streq_ci(const char *a, const char *b)
{
    while (*a && b_lower((unsigned char)*a) == b_lower((unsigned char)*b)) { a++; b++; }
    return *a == *b;
}

int b_strneq_ci(const char *a, const char *b, size_t n)
{
    for (; n; n--, a++, b++) {
        if (b_lower((unsigned char)*a) != b_lower((unsigned char)*b)) return 0;
        if (!*a) return 1;
    }
    return 1;
}
