/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Small libc subset: stdio on file descriptors, malloc on SYS_MMAP, strtol, qsort, rand. */
#include <ntos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <kprintf.h>

/* ---- stdio ---------------------------------------------------------------------------------------------- */
static FILE f_in = { 0 }, f_out = { 1 }, f_err = { 2 };
FILE *const stdin = &f_in, *const stdout = &f_out, *const stderr = &f_err;

static void wr_all(int fd, const char *s, size_t n)
{
    while (n) {
        long r = sys_write(fd, s, n);
        if (r <= 0) return;
        s += r; n -= (size_t)r;
    }
}

int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap) { return kvsnprintf(buf, n, fmt, ap); }

int vdprintf(int fd, const char *fmt, va_list ap)
{
    char buf[512];
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;      /* output longer than 511 bytes is truncated */
    wr_all(fd, buf, (size_t)n);
    return n;
}

int dprintf(int fd, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vdprintf(fd, fmt, ap);
    va_end(ap);
    return n;
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vdprintf(1, fmt, ap);
    va_end(ap);
    return n;
}

int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vdprintf(f->fd, fmt, ap);
    va_end(ap);
    return n;
}

int snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = kvsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = kvsnprintf(buf, 1 << 20, fmt, ap);
    va_end(ap);
    return r;
}

int puts(const char *s) { wr_all(1, s, strlen(s)); wr_all(1, "\n", 1); return 0; }
int putchar(int c) { char ch = (char)c; wr_all(1, &ch, 1); return c; }
int fputs(const char *s, FILE *f) { wr_all(f->fd, s, strlen(s)); return 0; }
int fputc(int c, FILE *f) { char ch = (char)c; wr_all(f->fd, &ch, 1); return c; }

int getchar(void)
{
    char c;
    return sys_read(0, &c, 1) == 1 ? (unsigned char)c : EOF;
}

char *fgets(char *buf, int n, FILE *f)
{
    int i = 0;
    while (i < n - 1) {
        char c;
        if (sys_read(f->fd, &c, 1) != 1) break;
        buf[i++] = c;
        if (c == '\n') break;
    }
    if (!i) return 0;
    buf[i] = 0;
    return buf;
}

/* ---- malloc: first fit over address-ordered blocks, chunks come from SYS_MMAP -------------------------------- */
struct blk { size_t size; struct blk *next; int free; int big; };          /* header: 24 bytes, payload 16-aligned via padding */
#define HDR ((sizeof(struct blk) + 15) & ~(size_t)15)
#define CHUNK (256 * 1024)
#define BIG   (128 * 1024)
static struct blk *heap_head;
static ntos_mutex heap_mx;

static struct blk *blk_new(size_t payload, int big)
{
    size_t total = (payload + HDR + 4095) & ~(size_t)4095;
    struct blk *b = sys_mmap(0, total, NTOS_PROT_READ | NTOS_PROT_WRITE);
    if (!b) return 0;
    b->size = total - HDR;
    b->free = 1;
    b->big = big;
    b->next = 0;
    return b;
}

void *malloc(size_t n)
{
    if (!n) n = 1;
    n = (n + 15) & ~(size_t)15;
    if (n > (size_t)1 << 40) return 0;
    if (n >= BIG) {
        struct blk *b = blk_new(n, 1);
        if (!b) return 0;
        b->free = 0;
        return (char *)b + HDR;
    }
    ntos_mutex_lock(&heap_mx);
    struct blk *b;
    for (b = heap_head; b; b = b->next)
        if (b->free && b->size >= n) break;
    if (!b) {
        b = blk_new(CHUNK, 0);
        if (!b) { ntos_mutex_unlock(&heap_mx); return 0; }
        b->next = heap_head;
        heap_head = b;
    }
    if (b->size >= n + HDR + 32) {                       /* split */
        struct blk *r = (struct blk *)((char *)b + HDR + n);
        r->size = b->size - n - HDR;
        r->free = 1;
        r->big = 0;
        r->next = b->next;
        b->next = r;
        b->size = n;
    }
    b->free = 0;
    ntos_mutex_unlock(&heap_mx);
    return (char *)b + HDR;
}

void free(void *p)
{
    if (!p) return;
    struct blk *b = (struct blk *)((char *)p - HDR);
    if (b->big) { sys_munmap(b, b->size + HDR); return; }
    ntos_mutex_lock(&heap_mx);
    b->free = 1;
    /* merge with the following block if it is adjacent and free (chunks are not address-sorted, so check) */
    for (struct blk *c = heap_head; c; c = c->next) {
        struct blk *nx = c->next;
        while (c->free && nx && nx->free && (char *)c + HDR + c->size == (char *)nx) {
            c->size += HDR + nx->size;
            c->next = nx->next;
            nx = c->next;
        }
    }
    ntos_mutex_unlock(&heap_mx);
}

void *calloc(size_t n, size_t sz)
{
    if (sz && n > (size_t)-1 / sz) return 0;
    void *p = malloc(n * sz);
    if (p) memset(p, 0, n * sz);
    return p;
}

void *realloc(void *p, size_t n)
{
    if (!p) return malloc(n);
    struct blk *b = (struct blk *)((char *)p - HDR);
    if (b->size >= n) return p;
    void *q = malloc(n);
    if (!q) return 0;
    memcpy(q, p, b->size);
    free(p);
    return q;
}

/* ---- process ---------------------------------------------------------------------------------------------------- */
NTOS_NORETURN void exit(int code) { sys_exit(code); }
NTOS_NORETURN void abort(void) { sys_exit(134); }

/* ---- numbers ---------------------------------------------------------------------------------------------------- */
unsigned long strtoul(const char *s, char **end, int base)
{
    const char *p = s;
    while (*p == ' ' || (*p >= 9 && *p <= 13)) p++;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { p += 2; base = 16; }
    else if (base == 0) base = p[0] == '0' ? 8 : 10;
    unsigned long v = 0;
    const char *start = p;
    for (;; p++) {
        int d;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (*p >= 'a' && *p <= 'z') d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'Z') d = *p - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * (unsigned long)base + (unsigned long)d;
    }
    if (end) *end = (char *)(p == start ? s : p);
    return neg ? -v : v;
}

long strtol(const char *s, char **end, int base) { return (long)strtoul(s, end, base); }
long long strtoll(const char *s, char **end, int base) { return (long long)strtoul(s, end, base); }
int atoi(const char *s) { return (int)strtol(s, 0, 10); }
long atol(const char *s) { return strtol(s, 0, 10); }
int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }

static unsigned rng_state = 1;
void srand(unsigned seed) { rng_state = seed ? seed : 1; }
int rand(void)
{
    rng_state = rng_state * 1103515245u + 12345u;
    return (int)((rng_state >> 1) & RAND_MAX);
}

/* ---- sorting ------------------------------------------------------------------------------------------------------ */
static void swap_bytes(char *a, char *b, size_t n)
{
    while (n--) { char t = *a; *a++ = *b; *b++ = t; }
}

/* heapsort: in place, O(n log n) worst case, no recursion */
static void sift(char *base, size_t size, size_t i, size_t n, int (*cmp)(const void *, const void *))
{
    for (;;) {
        size_t l = 2 * i + 1, big = i;
        if (l < n && cmp(base + l * size, base + big * size) > 0) big = l;
        if (l + 1 < n && cmp(base + (l + 1) * size, base + big * size) > 0) big = l + 1;
        if (big == i) return;
        swap_bytes(base + i * size, base + big * size, size);
        i = big;
    }
}

void qsort(void *vbase, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
    char *base = vbase;
    if (n < 2 || !size) return;
    for (size_t i = n / 2; i-- > 0;) sift(base, size, i, n, cmp);
    for (size_t e = n - 1; e > 0; e--) {
        swap_bytes(base, base + e * size, size);
        sift(base, size, 0, e, cmp);
    }
}

void *bsearch(const void *key, const void *vbase, size_t n, size_t size, int (*cmp)(const void *, const void *))
{
    const char *base = vbase;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = cmp(key, base + mid * size);
        if (!c) return (void *)(base + mid * size);
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return 0;
}
