/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "cookie.h"
#include "mem.h"
#include "url.h"
#include <string.h>

void b_jar_init(struct b_jar *j) { memset(j, 0, sizeof *j); }
void b_jar_clear(struct b_jar *j) { memset(j, 0, sizeof *j); }

/* ---- dates ------------------------------------------------------------------------------------------------------- */
static int num(const char **p, int maxd, int *out)
{
    int n = 0, d = 0;
    while (b_isdigit((unsigned char)**p) && d < maxd) { n = n * 10 + (**p - '0'); (*p)++; d++; }
    *out = n;
    return d;
}

uint64_t b_http_date(const char *s)
{
    static const char MON[] = "janfebmaraprmayjunjulaugsepoctnovdec";
    int day = 0, mon = 0, year = 0, hh = -1, mm = 0, ss = 0;
    for (const char *p = s; *p;) {
        if (b_isdigit((unsigned char)*p)) {
            const char *q = p;
            int v, d = num(&q, 4, &v);
            if (*q == ':' && hh < 0) {                                  /* hh:mm:ss */
                hh = v; q++;
                num(&q, 2, &mm);
                if (*q == ':') { q++; num(&q, 2, &ss); }
            } else if (d <= 2 && !day) day = v;
            else if (!year && d >= 2) { year = v; if (d == 2) year += year < 70 ? 2000 : 1900; }
            p = q;
        } else if (b_isalpha((unsigned char)*p)) {
            int i;
            for (i = 0; i < 12; i++) if (b_strneq_ci(p, MON + i * 3, 3)) break;
            if (i < 12 && !mon) mon = i + 1;
            while (b_isalpha((unsigned char)*p)) p++;
        } else p++;
    }
    if (!day || !mon || !year || hh < 0 || year < 1970 || day > 31 || hh > 23 || mm > 59 || ss > 60) return 0;
    static const int CUM[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int y = year, leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    uint64_t days = (uint64_t)(y - 1970) * 365 + (uint64_t)((y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400);
    days += (uint64_t)CUM[mon - 1] + (uint64_t)(day - 1) + (uint64_t)(leap && mon > 2);
    return days * 86400 + (uint64_t)hh * 3600 + (uint64_t)mm * 60 + (uint64_t)ss;
}

/* ---- matching ---------------------------------------------------------------------------------------------------- */
static int is_ip(const char *h)
{
    int dots = 0;
    for (; *h; h++) { if (*h == '.') dots++; else if (!b_isdigit((unsigned char)*h)) return 0; }
    return dots == 3;
}

static int domain_match(const char *host, const char *dom)
{
    size_t hl = strlen(host), dl = strlen(dom);
    if (hl == dl) return b_streq_ci(host, dom);
    return hl > dl && host[hl - dl - 1] == '.' && b_streq_ci(host + hl - dl, dom);
}

static int path_match(const char *req, const char *cp)
{
    size_t cl = strlen(cp);
    if (strncmp(req, cp, cl) != 0) return 0;
    return req[cl] == 0 || cp[cl - 1] == '/' || req[cl] == '/';
}

/* host and request path ("/" at least, no query) of a http(s) URL */
static int split(const char *url, char *host, size_t hc, char *path, size_t pc, int *https)
{
    if (!b_url_is_http(url) || b_url_host(url, host, hc) != 0) return -1;
    *https = b_strneq_ci(url, "https://", 8);
    const char *p = strstr(url, "://") + 3;
    while (*p && *p != '/' && *p != '?' && *p != '#') p++;
    size_t n = 0;
    if (*p == '/') while (p[n] && p[n] != '?' && p[n] != '#') n++;
    if (n >= pc) return -1;
    if (n == 0) { strcpy(path, "/"); return 0; }
    memcpy(path, p, n);
    path[n] = 0;
    return 0;
}

/* the site of a host: its last two labels, three when the TLD has 2 letters and the label before it is a generic one (co.uk) */
static void site_of(const char *host, char *out, size_t cap)
{
    size_t n = strlen(host), start = 0;
    if (n >= cap) n = cap - 1;
    if (!is_ip(host)) {
        size_t dot[3], nd = 0;                                      /* positions of the last three dots, last first */
        for (size_t p = n; p > 0 && nd < 3; p--) if (host[p - 1] == '.') dot[nd++] = p - 1;
        size_t tld = nd ? n - dot[0] - 1 : 0, second = nd > 1 ? dot[0] - dot[1] - 1 : 0;
        static const char *const GEN[] = { "co", "com", "org", "net", "gov", "edu", "ac" };
        int want = 2;
        if (tld == 2 && nd >= 2) for (size_t g = 0; g < sizeof GEN / sizeof GEN[0]; g++) if (strlen(GEN[g]) == second && b_strneq_ci(host + dot[1] + 1, GEN[g], second)) want = 3;
        if (nd >= (size_t)want) start = dot[want - 1] + 1;
    }
    memcpy(out, host + start, n - start);
    out[n - start] = 0;
    for (char *q = out; *q; q++) *q = (char)b_lower((unsigned char)*q);
}

int b_same_site(const char *a, const char *b)
{
    char ha[96], hb[96], sa[96], sb[96];
    if (b_url_host(a, ha, sizeof ha) != 0 || b_url_host(b, hb, sizeof hb) != 0) return 0;
    site_of(ha, sa, sizeof sa);
    site_of(hb, sb, sizeof sb);
    return !strcmp(sa, sb);
}

static int expired(const struct b_cookie *c, uint64_t now_s) { return c->expires && now_s && c->expires <= now_s; }

/* ---- Set-Cookie -------------------------------------------------------------------------------------------------- */
static void trim(const char **b, const char **e)
{
    while (*b < *e && b_isspace((unsigned char)**b)) (*b)++;
    while (*e > *b && b_isspace((unsigned char)(*e)[-1])) (*e)--;
}

static int jar_set(struct b_jar *j, const char *url, const char *sc, uint64_t now_s, const char *top_url, int script)
{
    char host[96], rpath[256];
    int https;
    if (split(url, host, sizeof host, rpath, sizeof rpath, &https) != 0) return 0;
    const char *semi = strchr(sc, ';');
    const char *pe = semi ? semi : sc + strlen(sc);
    const char *eq = memchr(sc, '=', (size_t)(pe - sc));
    if (!eq) return 0;
    const char *nb = sc, *ne = eq, *vb = eq + 1, *ve = pe;
    trim(&nb, &ne); trim(&vb, &ve);
    if (ne == nb || (size_t)(ne - nb) >= sizeof((struct b_cookie *)0)->name || (size_t)(ve - vb) >= sizeof((struct b_cookie *)0)->value) return 0;
    struct b_cookie c;
    memset(&c, 0, sizeof c);
    memcpy(c.name, nb, (size_t)(ne - nb));
    memcpy(c.value, vb, (size_t)(ve - vb));
    c.hostonly = 1;
    strcpy(c.domain, host);
    for (char *q = c.domain; *q; q++) *q = (char)b_lower((unsigned char)*q);
    /* default path: the directory of the request path */
    {
        size_t n = strlen(rpath), k = n;
        while (k > 1 && rpath[k - 1] != '/') k--;
        if (k > 1) k--;                                               /* drop the trailing '/' unless it is the root */
        memcpy(c.path, rpath, k);
        c.path[k] = 0;
        if (!c.path[0]) strcpy(c.path, "/");
    }
    int delete_now = 0, have_maxage = 0;
    while (semi) {
        const char *ab = semi + 1, *ae;
        semi = strchr(ab, ';');
        ae = semi ? semi : ab + strlen(ab);
        const char *aeq = memchr(ab, '=', (size_t)(ae - ab));
        const char *kb = ab, *ke = aeq ? aeq : ae, *av = aeq ? aeq + 1 : ae, *avend = ae;
        trim(&kb, &ke); trim(&av, &avend);
        size_t kl = (size_t)(ke - kb), vl = (size_t)(avend - av);
        char val[128];
        if (vl >= sizeof val) vl = sizeof val - 1;
        memcpy(val, av, vl); val[vl] = 0;
        if (kl == 6 && b_strneq_ci(kb, "secure", 6)) c.secure = 1;
        else if (kl == 8 && b_strneq_ci(kb, "httponly", 8)) { if (script) return 0; c.httponly = 1; }
        else if (kl == 8 && b_strneq_ci(kb, "samesite", 8)) c.samesite = b_streq_ci(val, "strict") ? 1 : b_streq_ci(val, "lax") ? 2 : b_streq_ci(val, "none") ? 3 : 0;
        else if (kl == 6 && b_strneq_ci(kb, "domain", 6)) {
            const char *d = val;
            if (*d == '.') d++;
            if (!*d || strlen(d) >= sizeof c.domain) return 0;
            char dl[96];
            strcpy(dl, d);
            for (char *q = dl; *q; q++) *q = (char)b_lower((unsigned char)*q);
            if (is_ip(dl) || is_ip(host)) { if (strcmp(dl, c.domain)) return 0; continue; }
            if (!domain_match(host, dl)) return 0;                      /* a site may only set cookies for itself and its parents */
            if (!strchr(dl, '.') && strcmp(dl, c.domain)) return 0;     /* not for a bare TLD like "com" */
            strcpy(c.domain, dl);
            c.hostonly = 0;
        } else if (kl == 4 && b_strneq_ci(kb, "path", 4)) {
            if (val[0] == '/' && strlen(val) < sizeof c.path) strcpy(c.path, val);
        } else if (kl == 7 && b_strneq_ci(kb, "max-age", 7)) {
            const char *q = val;
            int neg = *q == '-';
            if (neg) q++;
            if (!b_isdigit((unsigned char)*q)) continue;
            uint64_t n = 0;
            while (b_isdigit((unsigned char)*q) && n < 1000000000ull) n = n * 10 + (uint64_t)(*q++ - '0');
            have_maxage = 1;
            if (neg || n == 0) delete_now = 1;
            else { delete_now = 0; c.expires = now_s ? now_s + n : 0; if (!now_s) c.expires = 0; }
        } else if (kl == 7 && b_strneq_ci(kb, "expires", 7) && !have_maxage) {
            uint64_t t = b_http_date(val);
            if (t && now_s) { if (t <= now_s) delete_now = 1; else c.expires = t; }
            else if (t && t < 1000000000ull) delete_now = 1;             /* before 2001 and no clock: certainly in the past */
        }
    }
    if (c.secure && !https) return 0;                                    /* insecure origins cannot set Secure cookies */
    if (c.samesite == 3 && !c.secure) return 0;                          /* SameSite=None needs Secure */
    if (top_url && c.samesite != 3 && !b_same_site(top_url, url)) return 0;   /* a third party may only set SameSite=None cookies */
    int slot = -1, changed = 0;
    for (int i = 0; i < B_JAR_MAX; i++) {
        struct b_cookie *o = &j->c[i];
        if (o->used && !strcmp(o->name, c.name) && !strcmp(o->domain, c.domain) && !strcmp(o->path, c.path) && o->hostonly == c.hostonly) { slot = i; break; }
    }
    if (script && slot >= 0 && j->c[slot].httponly) return 0;           /* a script cannot touch an HttpOnly cookie */
    if (delete_now) {
        if (slot >= 0) { j->c[slot].used = 0; changed = 1; }
        return changed;
    }
    if (slot < 0) {
        uint32_t oldest = 0xFFFFFFFFu;
        for (int i = 0; i < B_JAR_MAX; i++) {
            if (!j->c[i].used || expired(&j->c[i], now_s)) { slot = i; break; }
            if (j->c[i].seq < oldest) { oldest = j->c[i].seq; slot = i; }
        }
    }
    c.used = 1;
    c.seq = ++j->seq;
    j->c[slot] = c;
    return 1;
}

int b_jar_set(struct b_jar *j, const char *url, const char *sc, uint64_t now_s, const char *top_url) { return jar_set(j, url, sc, now_s, top_url, 0); }
int b_jar_script_set(struct b_jar *j, const char *url, const char *sc, uint64_t now_s) { return jar_set(j, url, sc, now_s, 0, 1); }

static size_t jar_header(struct b_jar *j, const char *url, uint64_t now_s, const char *top_url, char *out, size_t cap, int script)
{
    char host[96], rpath[256];
    int https;
    size_t n = 0;
    if (cap) out[0] = 0;
    if (split(url, host, sizeof host, rpath, sizeof rpath, &https) != 0) return 0;
    const struct b_cookie *pick[B_JAR_MAX];
    int np = 0, cross = top_url && !b_same_site(top_url, url);
    for (int i = 0; i < B_JAR_MAX; i++) {
        struct b_cookie *c = &j->c[i];
        if (!c->used) continue;
        if (expired(c, now_s)) { c->used = 0; continue; }
        if (c->secure && !https) continue;
        if (script && c->httponly) continue;
        if (cross && c->samesite != 3) continue;                          /* Lax (the default) and Strict stay home in third-party requests */
        if (c->hostonly ? !b_streq_ci(host, c->domain) : !domain_match(host, c->domain)) continue;
        if (!path_match(rpath, c->path)) continue;
        pick[np++] = c;
    }
    for (int i = 1; i < np; i++) {                                       /* longer paths first, then older */
        const struct b_cookie *k = pick[i];
        int m = i - 1;
        while (m >= 0 && (strlen(pick[m]->path) < strlen(k->path) || (strlen(pick[m]->path) == strlen(k->path) && pick[m]->seq > k->seq))) { pick[m + 1] = pick[m]; m--; }
        pick[m + 1] = k;
    }
    for (int i = 0; i < np; i++) {
        size_t nl = strlen(pick[i]->name), vl = strlen(pick[i]->value);
        if (n + nl + vl + 3 > cap) break;
        if (n) { out[n++] = ';'; out[n++] = ' '; }
        memcpy(out + n, pick[i]->name, nl); n += nl;
        out[n++] = '=';
        memcpy(out + n, pick[i]->value, vl); n += vl;
        out[n] = 0;
    }
    return n;
}

size_t b_jar_header(struct b_jar *j, const char *url, uint64_t now_s, const char *top_url, char *out, size_t cap) { return jar_header(j, url, now_s, top_url, out, cap, 0); }
size_t b_jar_script_header(struct b_jar *j, const char *url, uint64_t now_s, char *out, size_t cap) { return jar_header(j, url, now_s, 0, out, cap, 1); }
