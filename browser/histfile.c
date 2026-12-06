/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "histfile.h"

static int bad(unsigned char c) { return c < 32 || c == 127; }

void b_hf_clean(char *dst, size_t cap, const char *src)
{
    size_t k = 0;
    if (!cap) return;
    for (; *src && k + 1 < cap; src++) dst[k++] = bad((unsigned char)*src) ? ' ' : *src;
    dst[k] = 0;
}

int b_hf_url_ok(const char *url)
{
    if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) return 0;
    size_t n = 0;
    for (; url[n]; n++) if (bad((unsigned char)url[n]) || url[n] == ' ') return 0;
    return n < B_HF_URL;
}

size_t b_hf_format(const struct b_hf_entry *e, int n, char *out, size_t cap)
{
    size_t o = 0;
    for (int i = 0; i < n; i++) {
        if (!b_hf_url_ok(e[i].url)) continue;
        char t[B_HF_TITLE];
        b_hf_clean(t, sizeof t, e[i].title);
        size_t ul = strlen(e[i].url), tl = strlen(t);
        if (o + ul + 1 + tl + 1 > cap) break;
        memcpy(out + o, e[i].url, ul); o += ul;
        out[o++] = '\t';
        memcpy(out + o, t, tl); o += tl;
        out[o++] = '\n';
    }
    return o;
}

int b_hf_parse(const char *buf, size_t len, struct b_hf_entry *out, int max)
{
    int n = 0;
    size_t i = 0;
    while (i < len && n < max) {
        size_t s = i;
        while (i < len && buf[i] != '\n') i++;
        size_t e = i;
        if (i < len) i++;                                           /* the LF */
        if (e > s && buf[e - 1] == '\r') e--;
        if (e - s > B_HF_LINE) continue;                             /* too long: not one of ours */
        size_t tab = s;
        while (tab < e && buf[tab] != '\t') tab++;
        if (tab == e || tab - s >= B_HF_URL) continue;
        char url[B_HF_URL];
        memcpy(url, buf + s, tab - s);
        url[tab - s] = 0;
        if (!b_hf_url_ok(url)) continue;                             /* also catches a NUL: the string ends early, and the rest is not a scheme-less address */
        for (size_t k = s; k < tab; k++) if (buf[k] == 0) { url[0] = 0; break; }
        if (!url[0]) continue;
        memcpy(out[n].url, url, tab - s + 1);
        size_t tl = e - tab - 1;
        if (tl >= B_HF_TITLE) tl = B_HF_TITLE - 1;
        for (size_t k = 0; k < tl; k++) { unsigned char c = (unsigned char)buf[tab + 1 + k]; out[n].title[k] = bad(c) ? ' ' : (char)c; }
        out[n].title[tl] = 0;
        n++;
    }
    return n;
}

int b_hf_zoom_parse(const char *buf, size_t zl, struct b_hf_zoom *out, int max, int zmin, int zmax)
{
    int nz = 0;
    for (size_t i = 0; i < zl && nz < max;) {
        size_t s0 = i;
        while (i < zl && buf[i] != 10) i++;
        size_t e1 = i++;
        size_t tab = s0;
        while (tab < e1 && buf[tab] != 9) tab++;
        if (tab == e1 || tab - s0 < 1 || tab - s0 >= B_HF_ZHOST || e1 - tab > 6) continue;
        int ok = 1, v = 0;
        for (size_t k = s0; k < tab; k++) if ((unsigned char)buf[k] <= 32 || (unsigned char)buf[k] >= 127 || buf[k] == '/') ok = 0;
        for (size_t k = tab + 1; k < e1; k++) { if (buf[k] < '0' || buf[k] > '9') { ok = 0; break; } v = v * 10 + (buf[k] - '0'); }
        if (e1 - tab < 2) ok = 0;                                   /* no digits */
        if (!ok || v < zmin || v > zmax || v == 100) continue;
        memcpy(out[nz].host, buf + s0, tab - s0);
        out[nz].host[tab - s0] = 0;
        out[nz].z = (unsigned short)v;
        nz++;
    }
    return nz;
}
