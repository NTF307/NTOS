/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* key=value settings text (see include/prefs.h). No allocation, no libc beyond string.h. */
#include <string.h>
#include "include/prefs.h"

static int sp(char c) { return c == ' ' || c == '\t' || c == '\r'; }

/* find the line holding key: *ls = line start, *le = line end (at '\n' or NUL), *vs, *ve = trimmed value */
static int find(const char *t, const char *key, const char **ls, const char **le, const char **vs, const char **ve)
{
    size_t kl = strlen(key);
    for (const char *p = t; *p; ) {
        const char *s = p, *e = p;
        while (*e && *e != '\n') e++;
        const char *k = s;
        while (k < e && sp(*k)) k++;
        if (k < e && *k != '#' && (size_t)(e - k) > kl && !strncmp(k, key, kl)) {
            const char *q = k + kl;
            while (q < e && sp(*q)) q++;
            if (q < e && *q == '=') {
                q++;
                while (q < e && sp(*q)) q++;
                const char *z = e;
                while (z > q && sp(z[-1])) z--;
                *ls = s; *le = e; *vs = q; *ve = z;
                return 0;
            }
        }
        p = *e ? e + 1 : e;
    }
    return -1;
}

int ntos_pref_get(const char *text, const char *key, char *out, size_t out_size)
{
    const char *ls, *le, *vs, *ve;
    if (!out_size) return -1;
    out[0] = 0;
    if (!text || find(text, key, &ls, &le, &vs, &ve)) return -1;
    size_t n = (size_t)(ve - vs);
    if (n >= out_size) n = out_size - 1;
    memcpy(out, vs, n);
    out[n] = 0;
    return 0;
}

int ntos_pref_int(const char *text, const char *key, int lo, int hi, int def)
{
    char b[16];
    if (ntos_pref_get(text, key, b, sizeof b)) return def;
    const char *p = b;
    int neg = 0;
    if (*p == '+' || *p == '-') neg = *p++ == '-';
    if (*p < '0' || *p > '9') return def;
    long v = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p++ - '0'); if (v > 1000000000L) return def; }
    if (*p) return def;
    if (neg) v = -v;
    return v < lo || v > hi ? def : (int)v;
}

int ntos_pref_set(char *text, size_t cap, const char *key, const char *value)
{
    const char *ls, *le, *vs, *ve;
    size_t tl = strlen(text), kl = strlen(key), vl = strlen(value);
    if (!find(text, key, &ls, &le, &vs, &ve)) {                       /* replace the value in place */
        size_t old = (size_t)(ve - vs);
        if (tl - old + vl + 1 > cap) return -1;
        char *v = text + (vs - text);
        memmove(v + vl, v + old, tl - (size_t)(v - text) - old + 1);
        memcpy(v, value, vl);
        return 0;
    }
    int nl = tl && text[tl - 1] != '\n';
    if (tl + (size_t)nl + kl + 1 + vl + 2 > cap) return -1;
    char *p = text + tl;
    if (nl) *p++ = '\n';
    memcpy(p, key, kl); p += kl;
    *p++ = '=';
    memcpy(p, value, vl); p += vl;
    *p++ = '\n';
    *p = 0;
    return 0;
}

int ntos_pref_set_int(char *text, size_t cap, const char *key, int value)
{
    char b[16], *p = b + sizeof b;
    unsigned u = value < 0 ? 0u - (unsigned)value : (unsigned)value;
    *--p = 0;
    do { *--p = (char)('0' + u % 10); u /= 10; } while (u);
    if (value < 0) *--p = '-';
    return ntos_pref_set(text, cap, key, p);
}
