/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "srcset.h"
#include "mem.h"
#include <string.h>

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

int b_img_type_ok(const char *type)
{
    static const char *const ok[] = { "image/png", "image/jpeg", "image/jpg", "image/pjpeg", "image/gif", "image/webp", "image/bmp", "image/svg+xml", "image/x-icon", "image/vnd.microsoft.icon" };
    if (!type) return 1;
    while (is_ws(*type)) type++;
    if (!*type) return 1;
    size_t n = 0;
    while (type[n] && type[n] != ';' && !is_ws(type[n])) n++;
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
        if (strlen(ok[i]) == n && b_strneq_ci(type, ok[i], n)) return 1;
    return 0;
}

int b_img_media_ok(const char *m, int vw)
{
    if (!m) return 1;
    while (is_ws(*m)) m++;
    if (!*m) return 1;
    while (*m) {
        while (is_ws(*m)) m++;
        if (b_strneq_ci(m, "and", 3) && is_ws(m[3])) { m += 3; continue; }
        if (*m++ != '(') return 0;
        while (is_ws(*m)) m++;
        int mx = b_strneq_ci(m, "max-width", 9);
        if (!mx && !b_strneq_ci(m, "min-width", 9)) return 0;
        m += 9;
        while (is_ws(*m)) m++;
        if (*m++ != ':') return 0;
        while (is_ws(*m)) m++;
        long v = 0;
        int dig = 0;
        while (*m >= '0' && *m <= '9') { if (v < 1000000) v = v * 10 + (*m - '0'); m++; dig++; }
        if (!dig || !b_strneq_ci(m, "px", 2)) return 0;
        m += 2;
        while (is_ws(*m)) m++;
        if (*m++ != ')') return 0;
        if (mx ? vw > v : vw < v) return 0;
        while (is_ws(*m)) m++;
    }
    return 1;
}

int b_srcset_pick(const char *s, int vw, char *out, size_t cap, int *dens)
{
    int have = 0, best = 0;                                     /* best density in 1/64, 0 = none yet */
    char bu[1024];
    if (!s || cap < 2) return 0;
    if (vw < 1) vw = 1;
    for (;;) {
        while (is_ws(*s) || *s == ',') s++;
        if (!*s) break;
        const char *u = s;
        while (*s && !is_ws(*s)) s++;
        size_t ul = (size_t)(s - u);
        int trailing = 0;
        while (ul && u[ul - 1] == ',') { ul--; trailing = 1; }  /* "a.png," ends its candidate */
        int d = 64;
        if (!trailing) {
            while (is_ws(*s)) s++;
            const char *q = s, *d0 = s;
            while (*s && *s != ',') s++;                        /* the descriptor */
            long v = 0, frac = 0, scale = 1;
            int dig = 0, dot = 0, valid = 0;
            for (; q < s; q++) {
                if (*q >= '0' && *q <= '9') {
                    dig++;
                    if (!dot) { if (v < 100000) v = v * 10 + (*q - '0'); }
                    else if (scale < 1000) { frac = frac * 10 + (*q - '0'); scale *= 10; }
                } else if (*q == '.' && !dot) dot = 1;
                else if ((*q == 'x' || *q == 'w') && dig) {
                    long long x1000 = (long long)v * 1000 + frac * (1000 / scale);
                    long long dd = *q == 'x' ? x1000 * 64 / 1000 : x1000 * 64 / 1000 / vw;
                    d = dd > 64 * 1000 ? 64 * 1000 : (int)dd;
                    valid = d > 0;
                    q++;
                    break;
                } else break;
            }
            while (q < s && is_ws(*q)) q++;
            if (!valid) { const char *r = d0; while (r < s && is_ws(*r)) r++; d = r == s ? 64 : 0; }   /* nothing at all is 1x; junk drops it */
            else if (q < s) d = 0;                              /* trailing junk */
        }
        if (ul && ul < sizeof bu && d > 0) {
            int better = !have || (best < 64 ? d > best : (d >= 64 && d < best));
            if (better) { memcpy(bu, u, ul); bu[ul] = 0; best = d; have = 1; }
        }
    }
    if (!have || strlen(bu) >= cap) return 0;
    strcpy(out, bu);
    if (dens) *dens = best;
    return 1;
}
