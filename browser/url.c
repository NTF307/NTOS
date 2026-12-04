/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "url.h"
#include "mem.h"
#include <string.h>

/* the freestanding lib has no strcspn */
static size_t span_not(const char *s, const char *set)
{
    size_t n = 0;
    while (s[n] && !strchr(set, s[n])) n++;
    return n;
}

static int has_scheme(const char *s, size_t *len)
{
    size_t i = 0;
    if (!b_isalpha((unsigned char)s[0])) return 0;
    while (b_isalnum((unsigned char)s[i]) || s[i] == '+' || s[i] == '-' || s[i] == '.') i++;
    if (s[i] != ':') return 0;
    *len = i;
    return 1;
}

int b_url_is_http(const char *url)
{
    return b_strneq_ci(url, "http://", 7) || b_strneq_ci(url, "https://", 8);
}

int b_url_is_file(const char *url)
{
    return b_strneq_ci(url, "file://", 7);
}

/* http(s) and file URLs share the scheme://authority/path shape (the authority of a file URL is empty) */
static int hier(const char *url) { return b_url_is_http(url) || b_url_is_file(url); }

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int b_url_file_path(const char *url, char *out, size_t cap)
{
    if (!b_url_is_file(url)) return -1;
    const char *p = url + 7;
    if (b_strneq_ci(p, "localhost/", 10)) p += 9;
    if (*p != '/') return -1;
    size_t o = 0;
    for (; *p && *p != '?' && *p != '#'; p++) {
        int c = (unsigned char)*p;
        if (c == '%' && hexv(p[1]) >= 0 && hexv(p[2]) >= 0) { c = hexv(p[1]) * 16 + hexv(p[2]); p += 2; }
        if (c == 0) return -1;
        if (o + 1 >= cap) return -1;
        out[o++] = (char)c;
    }
    out[o] = 0;
    return 0;
}

const char *b_url_fragment(const char *url)
{
    const char *h = strchr(url, '#');
    return h ? h + 1 : 0;
}

void b_url_strip_fragment(char *url)
{
    char *h = strchr(url, '#');
    if (h) *h = 0;
}

int b_url_host(const char *url, char *out, size_t cap)
{
    const char *p = strstr(url, "://");
    if (!p) return -1;
    p += 3;
    const char *e = p;
    while (*e && *e != '/' && *e != '?' && *e != '#' && *e != ':') e++;
    if (e == p || (size_t)(e - p) >= cap) return -1;
    memcpy(out, p, (size_t)(e - p));
    out[e - p] = 0;
    return 0;
}

/* remove "." and ".." segments from the path part of buf (in place); path starts at buf + pstart and ends before ?# */
static void dot_segments(char *buf, size_t pstart)
{
    char *p = buf + pstart;
    size_t plen = 0;
    while (p[plen] && p[plen] != '?' && p[plen] != '#') plen++;
    char tail[1100];
    size_t tl = strlen(p + plen);
    if (tl >= sizeof tail) return;
    memcpy(tail, p + plen, tl + 1);
    char out[1100];
    size_t o = 0, i = 0;
    if (plen >= sizeof out - 2) return;
    while (i < plen) {
        i++;                                                    /* the '/' that starts the segment */
        size_t s = i;
        while (i < plen && p[i] != '/') i++;
        size_t sl = i - s;
        int last = i >= plen;
        if (sl == 1 && p[s] == '.') { if (last) out[o++] = '/'; continue; }
        if (sl == 2 && p[s] == '.' && p[s + 1] == '.') {
            while (o > 0 && out[o - 1] != '/') o--;
            if (o > 0) o--;
            if (last) out[o++] = '/';
            continue;
        }
        out[o++] = '/';
        memcpy(out + o, p + s, sl);
        o += sl;
    }
    if (o == 0) out[o++] = '/';
    out[o] = 0;
    memcpy(p, out, o);
    memcpy(p + o, tail, tl + 1);
}

int b_url_resolve(const char *base, const char *ref, char *out, size_t cap)
{
    size_t sl;
    while (b_isspace((unsigned char)*ref)) ref++;
    size_t rl = strlen(ref);
    while (rl && b_isspace((unsigned char)ref[rl - 1])) rl--;
    char r[1100];
    if (rl >= sizeof r) return -1;
    memcpy(r, ref, rl);
    r[rl] = 0;
    char tmp[2200];
    if (has_scheme(r, &sl)) {
        if (strlen(r) >= cap) return -1;
        strcpy(out, r);
        for (size_t i = 0; i < sl; i++) out[i] = (char)b_lower((unsigned char)out[i]);
        if (hier(out)) {
            const char *a = strstr(out, "://") + 3;
            const char *slash = a + span_not(a, "/?#");
            if (!*slash) { if (strlen(out) + 2 > cap) return -1; strcat(out, "/"); }
            else if (*slash == '?' || *slash == '#') {                /* "http://h?q" -> "http://h/?q" */
                size_t at = (size_t)(slash - out), n = strlen(out);
                if (n + 2 > cap) return -1;
                memmove(out + at + 1, out + at, n - at + 1);
                out[at] = '/';
            }
            dot_segments(out, (size_t)(strstr(out, "://") + 3 - out) + span_not(strstr(out, "://") + 3, "/?#"));
        }
        return 0;
    }
    if (!base || !has_scheme(base, &sl) || !hier(base)) return -1;
    const char *auth = strstr(base, "://") + 3;
    size_t alen = span_not(auth, "/?#");
    size_t abs_end = (size_t)(auth - base) + alen;                       /* end of scheme://authority */
    if (r[0] == '/' && r[1] == '/') {
        if (strlen(r) + sl + 2 > sizeof tmp) return -1;
        memcpy(tmp, base, sl + 1);
        strcpy(tmp + sl + 1, r);
    } else if (r[0] == '/') {
        if (abs_end + strlen(r) + 1 > sizeof tmp) return -1;
        memcpy(tmp, base, abs_end);
        strcpy(tmp + abs_end, r);
    } else if (r[0] == '#' || r[0] == 0) {
        size_t bl = span_not(base, "#");
        if (bl + strlen(r) + 1 > sizeof tmp) return -1;
        memcpy(tmp, base, bl);
        strcpy(tmp + bl, r);
    } else if (r[0] == '?') {
        size_t bl = span_not(base, "?#");
        if (bl + strlen(r) + 1 > sizeof tmp) return -1;
        memcpy(tmp, base, bl);
        strcpy(tmp + bl, r);
    } else {
        size_t pe = span_not(base + abs_end, "?#") + abs_end;           /* end of the base path */
        size_t dir = abs_end;
        for (size_t i = pe; i > abs_end; i--) if (base[i - 1] == '/') { dir = i; break; }
        if (dir == abs_end) { memcpy(tmp, base, abs_end); tmp[abs_end] = '/'; dir = abs_end + 1; }
        else memcpy(tmp, base, dir);
        if (dir + strlen(r) + 1 > sizeof tmp) return -1;
        strcpy(tmp + dir, r);
    }
    {
        const char *ta = strstr(tmp, "://") + 3;
        dot_segments(tmp, (size_t)(ta - tmp) + span_not(ta, "/?#"));
    }
    if (strlen(tmp) >= cap) return -1;
    strcpy(out, tmp);
    return 0;
}

int b_url_from_input(const char *in, char *out, size_t cap)
{
    while (b_isspace((unsigned char)*in)) in++;
    size_t n = strlen(in);
    while (n && b_isspace((unsigned char)in[n - 1])) n--;
    if (!n || n >= 1000) return -1;
    for (size_t i = 0; i < n; i++) if (b_isspace((unsigned char)in[i])) return -1;
    char t[1024];
    memcpy(t, in, n);
    t[n] = 0;
    size_t sl;
    if (has_scheme(t, &sl) && strncmp(t + sl, "://", 3) == 0) {
        if (!hier(t)) return -1;
        return b_url_resolve(t, t, out, cap);
    }
    if (t[0] == '/' && t[1] != '/') {                            /* a plain path is a local file */
        char full[1100];
        if (n + 8 >= sizeof full) return -1;
        strcpy(full, "file://");
        strcat(full, t);
        return b_url_resolve(full, full, out, cap);
    }
    if (has_scheme(t, &sl) && !b_isdigit((unsigned char)t[sl + 1])) return -1;     /* javascript:, mailto:, data: ... */
    const char *scheme = "https://";
    size_t hl = span_not(t, "/?#");
    char host[256];
    if (hl >= sizeof host) return -1;
    memcpy(host, t, hl);
    host[hl] = 0;
    char *colon = strchr(host, ':');
    int ip = 1, dots = 0;
    for (size_t i = 0; host[i] && host[i] != ':'; i++) { if (host[i] == '.') dots++; else if (!b_isdigit((unsigned char)host[i])) ip = 0; }
    if (b_strneq_ci(host, "localhost", 9) || (ip && dots == 3) || colon) scheme = "http://";
    char full[1100];
    if (strlen(scheme) + n + 2 >= sizeof full) return -1;
    if (t[0] == '/' && t[1] == '/') { strcpy(full, "https:"); strcat(full, t); }
    else { strcpy(full, scheme); strcat(full, t); }
    return b_url_resolve(full, full, out, cap);
}
