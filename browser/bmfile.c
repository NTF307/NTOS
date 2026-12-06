/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "bmfile.h"
#include <stdio.h>
#include <string.h>

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int ci_prefix(const char *s, const char *end, const char *p)
{
    for (; *p; s++, p++) if (s >= end || lc((unsigned char)*s) != lc((unsigned char)*p)) return 0;
    return 1;
}

static size_t esc(char *o, size_t cap, const char *s)                    /* HTML-escaped copy, always NUL-terminated within cap; returns the length */
{
    size_t k = 0;
    for (; *s && k + 7 < cap; s++) {
        const char *r = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : *s == '"' ? "&quot;" : 0;
        if (r) { size_t l = strlen(r); memcpy(o + k, r, l); k += l; }
        else o[k++] = *s;
    }
    o[k] = 0;
    return k;
}

size_t b_bmf_export(const struct b_bmf_entry *e, int n, char *out, size_t cap)
{
    static const char head[] = "<!DOCTYPE NETSCAPE-Bookmark-file-1>\n<!-- This is an automatically generated file. -->\n"
                               "<META HTTP-EQUIV=\"Content-Type\" CONTENT=\"text/html; charset=UTF-8\">\n<TITLE>Bookmarks</TITLE>\n<H1>Bookmarks</H1>\n<DL><p>\n";
    static const char tail[] = "</DL><p>\n";
    size_t k = 0;
    if (cap < sizeof head + sizeof tail) return 0;
    memcpy(out, head, sizeof head - 1);
    k = sizeof head - 1;
    for (int i = 0; i < n; i++) {
        char u[B_BMF_URL * 6], t[B_BMF_TITLE * 6];
        esc(u, sizeof u, e[i].url);
        esc(t, sizeof t, e[i].title[0] ? e[i].title : e[i].url);
        int w = snprintf(out + k, cap - k, "    <DT><A HREF=\"%s\">%s</A>\n", u, t);
        if (w < 0 || k + (size_t)w + sizeof tail > cap) break;
        k += (size_t)w;
    }
    memcpy(out + k, tail, sizeof tail - 1);
    k += sizeof tail - 1;
    out[k] = 0;
    return k;
}

/* decode entities of s[0..n) into out (cap bytes), dropping control characters */
static void unesc(const char *s, size_t n, char *out, size_t cap, int *ctl)
{
    size_t k = 0;
    for (size_t i = 0; i < n && k + 1 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '&') {
            size_t j = i + 1;
            while (j < n && j - i < 9 && s[j] != ';') j++;
            if (j < n && s[j] == ';') {
                size_t l = j - i - 1;
                const char *e = s + i + 1;
                int ch = -1;
                if (l == 3 && !strncmp(e, "amp", 3)) ch = '&';
                else if (l == 2 && !strncmp(e, "lt", 2)) ch = '<';
                else if (l == 2 && !strncmp(e, "gt", 2)) ch = '>';
                else if (l == 4 && !strncmp(e, "quot", 4)) ch = '"';
                else if (l == 4 && !strncmp(e, "apos", 4)) ch = '\'';
                else if (l >= 2 && e[0] == '#') {
                    int v = 0, hex = e[1] == 'x' || e[1] == 'X';
                    size_t q = hex ? 2 : 1;
                    for (; q < l; q++) {
                        int d = e[q] >= '0' && e[q] <= '9' ? e[q] - '0' : hex && lc(e[q]) >= 'a' && lc(e[q]) <= 'f' ? lc(e[q]) - 'a' + 10 : -1;
                        if (d < 0) { v = -1; break; }
                        v = v * (hex ? 16 : 10) + d;
                    }
                    if (v > 0 && v < 128) ch = v;
                }
                if (ch >= 0) { if (ch == 9 || ch == 10 || ch == 13 || ch == 32) { if (k && out[k - 1] != ' ') out[k++] = ' '; } else if (ch >= 32 && ch != 127) out[k++] = (char)ch; else if (ctl) *ctl = 1; i = j; continue; }
            }
        }
        if (c == 9 || c == 10 || c == 13 || c == ' ') { if (k && out[k - 1] != ' ') out[k++] = ' '; continue; }
        if (c < 32 || c == 127) { if (ctl) *ctl = 1; continue; }
        out[k++] = (char)c;
    }
    out[k] = 0;
}

static int url_ok(const char *u)
{
    size_t n = strlen(u);
    if (!n || n >= B_BMF_URL) return 0;
    int https = !strncmp(u, "https://", 8) || !strncmp(u, "HTTPS://", 8) || (lc(u[0]) == 'h' && lc(u[1]) == 't' && lc(u[2]) == 't' && lc(u[3]) == 'p' && lc(u[4]) == 's' && u[5] == ':' && u[6] == '/' && u[7] == '/');
    int http = lc(u[0]) == 'h' && lc(u[1]) == 't' && lc(u[2]) == 't' && lc(u[3]) == 'p' && u[4] == ':' && u[5] == '/' && u[6] == '/';
    if (!https && !http) return 0;
    for (size_t i = 0; i < n; i++) if ((unsigned char)u[i] <= 32 || u[i] == 127) return 0;
    return u[https ? 8 : 7] != 0;
}

int b_bmf_import(const char *html, size_t len, int (*add)(void *user, const char *url, const char *title), void *user, int *rejected)
{
    int got = 0, seen = 0, rej = 0;
    const char *end = html + (len > B_BMF_MAX_IN ? B_BMF_MAX_IN : len);
    for (const char *p = html; p < end && seen < B_BMF_MAX; p++) {
        if (*p != '<' || !(p + 2 < end && lc((unsigned char)p[1]) == 'a' && (p[2] == ' ' || p[2] == '\t' || p[2] == '\n' || p[2] == '\r'))) continue;
        const char *tag_end = p;
        char quote = 0;
        while (tag_end < end && (quote || *tag_end != '>')) { if (quote) { if (*tag_end == quote) quote = 0; } else if (*tag_end == '"' || *tag_end == '\'') quote = *tag_end; tag_end++; }
        if (tag_end >= end) break;
        /* the href attribute */
        const char *href = 0, *he = 0;
        for (const char *q = p + 2; q < tag_end; q++) {
            if ((q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\n' || q[-1] == '\r') && ci_prefix(q, tag_end, "href")) {
                const char *v = q + 4;
                while (v < tag_end && *v == ' ') v++;
                if (v >= tag_end || *v != '=') continue;
                v++;
                while (v < tag_end && *v == ' ') v++;
                if (v < tag_end && (*v == '"' || *v == '\'')) { char qc = *v++; href = v; while (v < tag_end && *v != qc) v++; he = v; }
                else { href = v; while (v < tag_end && *v != ' ' && *v != '\t' && *v != '\n') v++; he = v; }
                break;
            }
        }
        /* the link text: up to </a>, tags dropped */
        const char *t0 = tag_end + 1, *t1 = t0;
        while (t1 < end && !(*t1 == '<' && t1 + 3 < end && t1[1] == '/' && lc((unsigned char)t1[2]) == 'a' && t1[3] == '>')) t1++;
        seen++;
        if (href && he) {
            char url[B_BMF_URL + 8], raw[B_BMF_TITLE * 6], title[B_BMF_TITLE];
            if ((size_t)(he - href) >= B_BMF_URL * 2) { rej++; p = tag_end; continue; }
            int ctl = 0;
            unesc(href, (size_t)(he - href), url, sizeof url, &ctl);
            /* trim spaces around the address */
            char *u = url;
            while (*u == ' ') u++;
            size_t ul = strlen(u);
            while (ul && u[ul - 1] == ' ') u[--ul] = 0;
            if (ctl || !url_ok(u)) { rej++; p = tag_end; continue; }
            size_t rk = 0;
            for (const char *q = t0; q < t1 && rk + 1 < sizeof raw; ) {
                if (*q == '<') { while (q < t1 && *q != '>') q++; if (q < t1) q++; continue; }
                raw[rk++] = *q++;
            }
            unesc(raw, rk, title, sizeof title, 0);
            char *t = title;
            while (*t == ' ') t++;
            size_t tl = strlen(t);
            while (tl && t[tl - 1] == ' ') t[--tl] = 0;
            if (add(user, u, *t ? t : u)) { got++; break; }
            got++;
        } else rej++;
        p = tag_end;
    }
    if (rejected) *rejected = rej;
    return got;
}
