/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdlib.h>
#include <string.h>
#include "cl_json.h"

#define MAX_DEPTH 32

struct pctx { const char *s; size_t len, pos; struct cj_tok *t; int max, n; };

static void ws(struct pctx *c)
{
    while (c->pos < c->len && (c->s[c->pos] == ' ' || c->s[c->pos] == '\t' || c->s[c->pos] == '\n' || c->s[c->pos] == '\r')) c->pos++;
}

static int newtok(struct pctx *c, int type, int start)
{
    if (c->n >= c->max) return CJ_ERR_NOMEM;
    c->t[c->n] = (struct cj_tok){ (uint8_t)type, start, start, 0 };
    return c->n++;
}

static int parse_string(struct pctx *c)
{
    size_t i = c->pos + 1;
    while (i < c->len) {
        unsigned char ch = (unsigned char)c->s[i];
        if (ch == '"') {
            int k = newtok(c, CJ_STR, (int)c->pos + 1);
            if (k < 0) return k;
            c->t[k].end = (int)i;
            c->pos = i + 1;
            return k;
        }
        if (ch < 0x20) return CJ_ERR_SYNTAX;
        if (ch == '\\') {
            if (i + 1 >= c->len) return CJ_ERR_TRUNC;
            char e = c->s[i + 1];
            if (e == 'u') {
                if (i + 5 >= c->len) return CJ_ERR_TRUNC;
                for (int h = 2; h < 6; h++) {
                    char x = c->s[i + (size_t)h];
                    if (!((x >= '0' && x <= '9') || (x >= 'a' && x <= 'f') || (x >= 'A' && x <= 'F'))) return CJ_ERR_SYNTAX;
                }
                i += 6;
                continue;
            }
            if (!strchr("\"\\/bfnrt", e)) return CJ_ERR_SYNTAX;
            i += 2;
            continue;
        }
        i++;
    }
    return CJ_ERR_TRUNC;
}

static int parse_value(struct pctx *c, int depth);

static int parse_prim(struct pctx *c)
{
    size_t st = c->pos, i = st;
    while (i < c->len && !strchr(" \t\r\n,]}:", c->s[i]) && c->s[i] != '"' && c->s[i] != '[' && c->s[i] != '{') i++;
    if (i == st) return CJ_ERR_SYNTAX;
    const char *p = c->s + st;
    size_t n = i - st;
    int ok = 0;
    if ((n == 4 && !memcmp(p, "true", 4)) || (n == 5 && !memcmp(p, "false", 5)) || (n == 4 && !memcmp(p, "null", 4))) ok = 1;
    else {                                                       /* number: -?digits[.digits][e[+-]digits] */
        size_t k = 0;
        if (k < n && p[k] == '-') k++;
        size_t d0 = k;
        while (k < n && p[k] >= '0' && p[k] <= '9') k++;
        if (k == d0) ok = 0;
        else {
            ok = 1;
            if (k < n && p[k] == '.') { k++; size_t f = k; while (k < n && p[k] >= '0' && p[k] <= '9') k++; if (k == f) ok = 0; }
            if (ok && k < n && (p[k] == 'e' || p[k] == 'E')) {
                k++;
                if (k < n && (p[k] == '+' || p[k] == '-')) k++;
                size_t f = k;
                while (k < n && p[k] >= '0' && p[k] <= '9') k++;
                if (k == f) ok = 0;
            }
            if (k != n) ok = 0;
        }
    }
    if (!ok) {
        /* input that ends mid-literal ("tru", "-", "1.") is a cut-off stream; anything else is bad syntax */
        int prefix = 0;
        if (i == c->len) {
            static const char *const lit[3] = { "true", "false", "null" };
            for (int k = 0; k < 3; k++) if (n < strlen(lit[k]) && !memcmp(p, lit[k], n)) prefix = 1;
            int numlike = 1;
            for (size_t k = 0; k < n; k++) if (!strchr("-+.eE0123456789", p[k])) numlike = 0;
            if (numlike) prefix = 1;
        }
        return prefix ? CJ_ERR_TRUNC : CJ_ERR_SYNTAX;
    }
    int k = newtok(c, CJ_PRIM, (int)st);
    if (k < 0) return k;
    c->t[k].end = (int)i;
    c->pos = i;
    return k;
}

static int parse_value(struct pctx *c, int depth)
{
    if (depth > MAX_DEPTH) return CJ_ERR_NOMEM;
    ws(c);
    if (c->pos >= c->len) return CJ_ERR_TRUNC;
    char ch = c->s[c->pos];
    if (ch == '"') return parse_string(c);
    if (ch == '{' || ch == '[') {
        int obj = ch == '{';
        int me = newtok(c, obj ? CJ_OBJ : CJ_ARR, (int)c->pos);
        if (me < 0) return me;
        c->pos++;
        ws(c);
        if (c->pos >= c->len) return CJ_ERR_TRUNC;
        if (c->s[c->pos] == (obj ? '}' : ']')) { c->pos++; c->t[me].end = (int)c->pos; return me; }
        for (;;) {
            if (obj) {
                ws(c);
                if (c->pos >= c->len) return CJ_ERR_TRUNC;
                if (c->s[c->pos] != '"') return CJ_ERR_SYNTAX;
                int k = parse_string(c);
                if (k < 0) return k;
                ws(c);
                if (c->pos >= c->len) return CJ_ERR_TRUNC;
                if (c->s[c->pos] != ':') return CJ_ERR_SYNTAX;
                c->pos++;
            }
            int v = parse_value(c, depth + 1);
            if (v < 0) return v;
            c->t[me].size++;
            ws(c);
            if (c->pos >= c->len) return CJ_ERR_TRUNC;
            char d = c->s[c->pos++];
            if (d == ',') continue;
            if (d == (obj ? '}' : ']')) { c->t[me].end = (int)c->pos; return me; }
            return CJ_ERR_SYNTAX;
        }
    }
    return parse_prim(c);
}

int cj_parse(const char *s, size_t len, struct cj_tok *toks, int max_toks)
{
    struct pctx c = { s, len, 0, toks, max_toks, 0 };
    int r = parse_value(&c, 0);
    if (r < 0) return r;
    ws(&c);
    if (c.pos != len) return CJ_ERR_SYNTAX;
    /* a bare number at the very end ("12" cut from "123") cannot be told apart: only containers/strings count as complete */
    if (toks[0].type == CJ_PRIM && c.n == 1) return c.n;
    return c.n;
}

int cj_skip(const struct cj_tok *t, int i)
{
    int n = i + 1;
    if (t[i].type == CJ_OBJ) for (int k = 0; k < t[i].size; k++) { n = cj_skip(t, n); n = cj_skip(t, n); }
    else if (t[i].type == CJ_ARR) for (int k = 0; k < t[i].size; k++) n = cj_skip(t, n);
    return n;
}

int cj_is(const char *s, const struct cj_tok *t, int i, const char *lit)
{
    size_t n = strlen(lit);
    return i >= 0 && (size_t)(t[i].end - t[i].start) == n && !memcmp(s + t[i].start, lit, n);
}

int cj_get(const char *s, const struct cj_tok *t, int obj, const char *key)
{
    if (obj < 0 || t[obj].type != CJ_OBJ) return -1;
    int i = obj + 1;
    for (int k = 0; k < t[obj].size; k++) {
        int v = cj_skip(t, i);
        if (t[i].type == CJ_STR && cj_is(s, t, i, key)) return v;      /* keys with escapes never match plain names */
        i = cj_skip(t, v);
    }
    return -1;
}

int cj_at(const struct cj_tok *t, int arr, int idx)
{
    if (arr < 0 || t[arr].type != CJ_ARR || idx < 0 || idx >= t[arr].size) return -1;
    int i = arr + 1;
    while (idx--) i = cj_skip(t, i);
    return i;
}

static int hexv(char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }

static size_t put_utf8(char *o, uint32_t cp)
{
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | cp >> 6); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | cp >> 12); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63)); return 3; }
    o[0] = (char)(0xF0 | cp >> 18); o[1] = (char)(0x80 | ((cp >> 12) & 63)); o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

long cj_str(const char *s, const struct cj_tok *t, int i, char *out, size_t cap)
{
    if (i < 0 || t[i].type != CJ_STR || !cap) return -1;
    size_t o = 0;
    for (int p = t[i].start; p < t[i].end;) {
        char tmp[4];
        size_t n;
        char c = s[p];
        if (c != '\\') { tmp[0] = c; n = 1; p++; }
        else {
            char e = s[p + 1];
            p += 2;
            switch (e) {
            case 'n': tmp[0] = '\n'; n = 1; break;
            case 't': tmp[0] = '\t'; n = 1; break;
            case 'r': tmp[0] = '\r'; n = 1; break;
            case 'b': tmp[0] = '\b'; n = 1; break;
            case 'f': tmp[0] = '\f'; n = 1; break;
            case 'u': {
                uint32_t cp = (uint32_t)(hexv(s[p]) << 12 | hexv(s[p + 1]) << 8 | hexv(s[p + 2]) << 4 | hexv(s[p + 3]));
                p += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && p + 5 < t[i].end + 1 && s[p] == '\\' && s[p + 1] == 'u') {
                    uint32_t lo = (uint32_t)(hexv(s[p + 2]) << 12 | hexv(s[p + 3]) << 8 | hexv(s[p + 4]) << 4 | hexv(s[p + 5]));
                    if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p += 6; }
                    else cp = 0xFFFD;
                } else if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;
                n = put_utf8(tmp, cp);
                break;
            }
            default: tmp[0] = e; n = 1;                       /* \" \\ \/ */
            }
        }
        if (o + n + 1 > cap) return -1;
        memcpy(out + o, tmp, n);
        o += n;
    }
    out[o] = 0;
    return (long)o;
}

char *cj_strdup(const char *s, const struct cj_tok *t, int i, size_t *len)
{
    if (i < 0 || t[i].type != CJ_STR) return 0;
    size_t cap = (size_t)(t[i].end - t[i].start) + 1;     /* unescaped is never longer than the escaped form */
    char *o = malloc(cap);
    if (!o) return 0;
    long n = cj_str(s, t, i, o, cap);
    if (n < 0) { free(o); return 0; }
    if (len) *len = (size_t)n;
    return o;
}

int cj_int(const char *s, const struct cj_tok *t, int i, long long *out)
{
    if (i < 0 || t[i].type != CJ_PRIM) return -1;
    const char *p = s + t[i].start, *e = s + t[i].end;
    int neg = 0;
    long long v = 0;
    if (p < e && *p == '-') { neg = 1; p++; }
    if (p == e) return -1;
    for (; p < e; p++) {
        if (*p < '0' || *p > '9') return -1;
        if (v > (long long)0x7FFFFFFFFFFFFFFLL / 10) return -1;
        v = v * 10 + (*p - '0');
    }
    *out = neg ? -v : v;
    return 0;
}

/* ---- output buffer ------------------------------------------------------------------------------------------------ */
void cj_buf_free(struct cj_buf *b) { free(b->p); b->p = 0; b->len = b->cap = 0; b->oom = 0; }
void cj_buf_reset(struct cj_buf *b) { b->len = 0; b->oom = 0; if (b->p) b->p[0] = 0; }

static int grow(struct cj_buf *b, size_t extra)
{
    if (b->oom) return 0;
    if (b->len + extra + 1 <= b->cap) return 1;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < b->len + extra + 1) nc *= 2;
    char *np = realloc(b->p, nc);
    if (!np) { b->oom = 1; return 0; }
    b->p = np; b->cap = nc;
    return 1;
}

void cj_put(struct cj_buf *b, const void *d, size_t n)
{
    if (!n || !grow(b, n)) return;
    memcpy(b->p + b->len, d, n);
    b->len += n;
    b->p[b->len] = 0;
}

void cj_puts(struct cj_buf *b, const char *s) { cj_put(b, s, strlen(s)); }
void cj_putc(struct cj_buf *b, char c) { cj_put(b, &c, 1); }

const char *cj_cstr(struct cj_buf *b)
{
    if (!b->p) grow(b, 0);
    if (b->p) b->p[b->len] = 0;
    return b->p ? b->p : "";
}

void cj_put_int(struct cj_buf *b, long long v)
{
    char t[24];
    int n = 0;
    unsigned long long u = v < 0 ? 0ull - (unsigned long long)v : (unsigned long long)v;
    do t[n++] = (char)('0' + u % 10); while (u /= 10);
    if (v < 0) cj_putc(b, '-');
    while (n) cj_putc(b, t[--n]);
}

void cj_put_str(struct cj_buf *b, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    cj_putc(b, '"');
    for (size_t i = 0; i < n;) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { char e[2] = { '\\', (char)c }; cj_put(b, e, 2); i++; }
        else if (c == '\n') { cj_put(b, "\\n", 2); i++; }
        else if (c == '\r') { cj_put(b, "\\r", 2); i++; }
        else if (c == '\t') { cj_put(b, "\\t", 2); i++; }
        else if (c < 0x20 || c == 0x7F) { char e[6] = { '\\', 'u', '0', '0', hex[c >> 4], hex[c & 15] }; cj_put(b, e, 6); i++; }
        else if (c < 0x80) { cj_putc(b, (char)c); i++; }
        else {                                                   /* validate one UTF-8 sequence, else U+FFFD for the bad byte */
            size_t need = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 0;
            if (c >= 0xF5) need = 0;
            int ok = need && i + need <= n;
            for (size_t k = 1; ok && k < need; k++) if (((unsigned char)s[i + k] & 0xC0) != 0x80) ok = 0;
            if (ok && need == 3) {                              /* no overlongs / surrogates */
                unsigned char c1 = (unsigned char)s[i + 1];
                if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0)) ok = 0;
            }
            if (ok && need == 4) {
                unsigned char c1 = (unsigned char)s[i + 1];
                if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) ok = 0;
            }
            if (ok) { cj_put(b, s + i, need); i += need; }
            else { cj_put(b, "\xEF\xBF\xBD", 3); i++; }
        }
    }
    cj_putc(b, '"');
}
