/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <kprintf.h>
#include <stdint.h>

struct snbuf { char *buf; size_t n, pos; };

static void sn_put(char c, void *ctx)
{
    struct snbuf *s = ctx;
    if (s->pos + 1 < s->n) s->buf[s->pos] = c;
    s->pos++;
}

static int emit_padded(kputc_fn put, void *ctx, const char *body, int len,
                       const char *prefix, int plen, int width, int left, int zero)
{
    int total = len + plen, out = 0;
    int pad = width > total ? width - total : 0;
    if (!left && !zero) for (int i = 0; i < pad; i++) { put(' ', ctx); out++; }
    for (int i = 0; i < plen; i++) { put(prefix[i], ctx); out++; }
    if (!left && zero) for (int i = 0; i < pad; i++) { put('0', ctx); out++; }
    for (int i = 0; i < len; i++) { put(body[i], ctx); out++; }
    if (left) for (int i = 0; i < pad; i++) { put(' ', ctx); out++; }
    return out;
}

int kvformat(kputc_fn put, void *ctx, const char *fmt, va_list ap)
{
    int out = 0;
    for (; *fmt; fmt++) {
        if (*fmt != '%') { put(*fmt, ctx); out++; continue; }
        fmt++;
        int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
        for (;; fmt++) {
            if (*fmt == '-') left = 1;
            else if (*fmt == '0') zero = 1;
            else break;
        }
        if (*fmt == '*') { width = va_arg(ap, int); if (width < 0) { left = 1; width = -width; } fmt++; }
        else while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        if (*fmt == '.') {
            fmt++; prec = 0;
            if (*fmt == '*') { prec = va_arg(ap, int); fmt++; }
            else while (*fmt >= '0' && *fmt <= '9') prec = prec * 10 + (*fmt++ - '0');
        }
        for (;; fmt++) {
            if (*fmt == 'l') lng++;
            else if (*fmt == 'z') lng = 2;
            else break;
        }
        char tmp[24];
        const char *body = tmp, *prefix = "";
        int len = 0, plen = 0;
        uint64_t v;
        switch (*fmt) {
        case '%': put('%', ctx); out++; continue;
        case 'c': tmp[0] = (char)va_arg(ap, int); len = 1; zero = 0; break;
        case 's':
            body = va_arg(ap, const char *);
            if (!body) body = "(null)";
            while (body[len] && (prec < 0 || len < prec)) len++;
            zero = 0;
            break;
        case 'd': case 'i': {
            int64_t sv = lng >= 2 ? va_arg(ap, int64_t) : lng == 1 ? (int64_t)va_arg(ap, long)
                                                                   : (int64_t)va_arg(ap, int);
            v = sv < 0 ? 0 - (uint64_t)sv : (uint64_t)sv;
            if (sv < 0) { prefix = "-"; plen = 1; }
            char *p = tmp + sizeof tmp;
            do { *--p = (char)('0' + v % 10); v /= 10; } while (v);
            body = p; len = (int)(tmp + sizeof tmp - p);
            if (left) zero = 0;
            break;
        }
        case 'u': case 'x': case 'X': case 'p': {
            unsigned base = (*fmt == 'u') ? 10 : 16;
            const char *digs = (*fmt == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
            if (*fmt == 'p') { v = (uintptr_t)va_arg(ap, void *); prefix = "0x"; plen = 2; if (!width) { width = 18; zero = 1; } }
            else v = lng >= 2 ? va_arg(ap, uint64_t) : lng == 1 ? (uint64_t)va_arg(ap, unsigned long)
                                                                : (uint64_t)va_arg(ap, unsigned);
            char *p = tmp + sizeof tmp;
            do { *--p = digs[v % base]; v /= base; } while (v);
            body = p; len = (int)(tmp + sizeof tmp - p);
            if (left) zero = 0;
            break;
        }
        default:   /* unknown conversion: print it verbatim */
            put('%', ctx); out++;
            if (!*fmt) return out;
            put(*fmt, ctx); out++;
            continue;
        }
        out += emit_padded(put, ctx, body, len, prefix, plen, width, left, zero);
    }
    return out;
}

int kvsnprintf(char *buf, size_t n, const char *fmt, va_list ap)
{
    struct snbuf s = { buf, n, 0 };
    int r = kvformat(sn_put, &s, fmt, ap);
    if (n) buf[s.pos < n ? s.pos : n - 1] = 0;
    return r;
}

int ksnprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = kvsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}
