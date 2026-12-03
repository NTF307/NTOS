/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Browser engine memory: everything for one page lives in one arena that is freed at once.
 * The host supplies the allocator (malloc/free in tests, the app's heap on NTOS). */
#ifndef BROWSER_MEM_H
#define BROWSER_MEM_H

#include <stddef.h>
#include <stdint.h>

struct b_mem {
    void *ctx;
    void *(*alloc)(void *ctx, size_t n);        /* NULL on failure */
    void  (*free)(void *ctx, void *p);
};

struct b_chunk;
struct b_arena {
    const struct b_mem *mem;
    struct b_chunk *chunks;
    uint8_t *cur;
    size_t left;
    size_t total;                               /* bytes obtained from the allocator */
    size_t limit;                               /* 0 = unlimited; allocations fail beyond it */
    int oom;
};

void  b_arena_init(struct b_arena *a, const struct b_mem *mem, size_t limit);
void *b_alloc(struct b_arena *a, size_t n);                 /* zeroed, 8-byte aligned; NULL on failure (a->oom set) */
char *b_strndup(struct b_arena *a, const char *s, size_t n);
char *b_strdup(struct b_arena *a, const char *s);
void  b_arena_free(struct b_arena *a);

/* ASCII helpers (the engine never uses the C locale) */
static inline int b_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static inline int b_isspace(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
static inline int b_isdigit(int c) { return c >= '0' && c <= '9'; }
static inline int b_isalpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static inline int b_isalnum(int c) { return b_isalpha(c) || b_isdigit(c); }
int b_streq_ci(const char *a, const char *b);               /* case-insensitive equality */
int b_strneq_ci(const char *a, const char *b, size_t n);

#endif
