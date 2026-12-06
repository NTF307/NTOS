/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../cookie.h"

static struct b_jar J;
static const char *hdr(const char *url, uint64_t now)
{
    static char o[512];
    b_jar_header(&J, url, now, 0, o, sizeof o);
    return o;
}

void test_cookie(void)
{
    /* dates: 2026-10-21 07:28:00 UTC = 1792567680 */
    CHECK(b_http_date("Wed, 21 Oct 2026 07:28:00 GMT") == 1792567680ull);
    CHECK(b_http_date("Wed, 21-Oct-26 07:28:00 GMT") == 1792567680ull);
    CHECK(b_http_date("Thu, 01 Jan 1970 00:00:00 GMT") == 0);           /* the epoch itself reads as "unparsable": never expires, fine */
    CHECK(b_http_date("Mon, 29 Feb 2028 23:59:59 GMT") == 1835481599ull);
    CHECK(b_http_date("garbage") == 0);

    b_jar_init(&J);
    const uint64_t now = 1700000000ull;
    CHECK(b_jar_set(&J, "http://a.example/dir/page", "sid=abc123; Path=/", now, 0));
    CHECK_STR(hdr("http://a.example/x", now), "sid=abc123");
    CHECK_STR(hdr("http://b.example/x", now), "");                      /* another host */
    CHECK_STR(hdr("http://sub.a.example/x", now), "");                  /* host-only: not for subdomains */

    /* default path is the directory of the request path */
    CHECK(b_jar_set(&J, "http://a.example/dir/page", "d=1", now, 0));
    CHECK_STR(hdr("http://a.example/dir/other", now), "d=1; sid=abc123");
    CHECK_STR(hdr("http://a.example/dirx/other", now), "sid=abc123");   /* /dir does not match /dirx */
    CHECK_STR(hdr("http://a.example/", now), "sid=abc123");
    /* longer path first */
    CHECK_STR(hdr("http://a.example/dir/", now), "d=1; sid=abc123");

    /* overwrite */
    CHECK(b_jar_set(&J, "http://a.example/", "sid=new; Path=/", now, 0));
    CHECK_STR(hdr("http://a.example/q", now), "sid=new");

    /* Domain= covers subdomains; must match the host; not a bare TLD */
    CHECK(b_jar_set(&J, "http://www.shop.example/", "t=1; Domain=shop.example", now, 0));
    CHECK_STR(hdr("http://api.shop.example/", now), "t=1");
    CHECK_STR(hdr("http://shop.example/", now), "t=1");
    CHECK(!b_jar_set(&J, "http://www.shop.example/", "evil=1; Domain=other.example", now, 0));
    CHECK(!b_jar_set(&J, "http://www.shop.example/", "evil=1; Domain=example", now, 0));
    CHECK(!b_jar_set(&J, "http://a.example/", "evil=1; Domain=com", now, 0));
    CHECK_STR(hdr("http://other.example/", now), "");
    CHECK(!b_jar_set(&J, "http://10.0.0.1/", "ip=1; Domain=0.0.1", now, 0));
    CHECK(b_jar_set(&J, "http://10.0.0.1/", "ip=1; Domain=10.0.0.1", now, 0));
    CHECK_STR(hdr("http://10.0.0.1:8080/x", now), "ip=1");

    /* Secure: https only, and not settable from http */
    CHECK(!b_jar_set(&J, "http://s.example/", "k=1; Secure", now, 0));
    CHECK(b_jar_set(&J, "https://s.example/", "k=2; Secure", now, 0));
    CHECK_STR(hdr("http://s.example/", now), "");
    CHECK_STR(hdr("https://s.example/", now), "k=2");

    /* Max-Age and Expires */
    CHECK(b_jar_set(&J, "http://e.example/", "m=1; Max-Age=60", now, 0));
    CHECK_STR(hdr("http://e.example/", now + 59), "m=1");
    CHECK_STR(hdr("http://e.example/", now + 61), "");                  /* expired */
    CHECK(b_jar_set(&J, "http://e.example/", "x=1; Expires=Wed, 21 Oct 2026 07:28:00 GMT", 1792567000ull, 0));
    CHECK_STR(hdr("http://e.example/", 1792567100ull), "x=1");
    CHECK_STR(hdr("http://e.example/", 1792567700ull), "");
    CHECK(b_jar_set(&J, "http://e.example/", "p=1", now, 0));
    CHECK(b_jar_set(&J, "http://e.example/", "p=gone; Max-Age=0", now, 0));         /* deletion */
    CHECK_STR(hdr("http://e.example/", now), "");
    CHECK(b_jar_set(&J, "http://e.example/", "q=1", now, 0));
    CHECK(b_jar_set(&J, "http://e.example/", "q=1; Expires=Thu, 01 Jan 2001 00:00:00 GMT", now, 0));   /* in the past */
    CHECK_STR(hdr("http://e.example/", now), "");
    CHECK(b_jar_set(&J, "http://e.example/", "r=1", now, 0));
    CHECK(b_jar_set(&J, "http://e.example/", "r=1; Max-Age=0; Expires=Wed, 21 Oct 2099 07:28:00 GMT", now, 0));  /* Max-Age wins */
    CHECK_STR(hdr("http://e.example/", now), "");
    CHECK(b_jar_set(&J, "http://e.example/", "w=1; Max-Age=-5", now, 0) == 0);       /* nothing to delete */

    /* junk */
    CHECK(!b_jar_set(&J, "http://j.example/", "novalue", now, 0));
    CHECK(!b_jar_set(&J, "http://j.example/", "=x", now, 0));
    CHECK(!b_jar_set(&J, "ftp://j.example/", "a=b", now, 0));
    CHECK(b_jar_set(&J, "http://j.example/", "  sp = v v ; HttpOnly; SameSite=Lax", now, 0));
    CHECK_STR(hdr("http://j.example/", now), "sp=v v");

    /* SameSite */
    b_jar_clear(&J);
    const char *top = "https://www.shop.example/page", *ads = "https://tracker.example/pixel.gif", *cdn = "https://img.shop.example/a.png";
    CHECK(b_same_site(top, cdn) && !b_same_site(top, ads) && !b_same_site("http://a.co.uk/", "http://b.co.uk/") && b_same_site("http://x.a.co.uk/", "http://y.a.co.uk/"));
    CHECK(b_same_site("http://10.0.0.1/", "http://10.0.0.1:81/") && !b_same_site("http://10.0.0.1/", "http://10.0.0.2/") && b_same_site("http://localhost/", "http://localhost:8/"));
    CHECK(b_jar_set(&J, "https://tracker.example/", "lax=1", now, 0));                       /* the tracker's own page: stored (Lax by default) */
    CHECK(b_jar_set(&J, "https://tracker.example/", "strict=1; SameSite=Strict", now, 0));
    CHECK(b_jar_set(&J, "https://tracker.example/", "none=1; SameSite=None; Secure", now, 0));
    CHECK(!b_jar_set(&J, "https://tracker.example/", "badnone=1; SameSite=None", now, 0));    /* None needs Secure */
    CHECK_STR(hdr("https://tracker.example/x", now), "lax=1; strict=1; none=1");              /* top-level navigation: all */
    static char hb[256];
    b_jar_header(&J, "https://tracker.example/pixel.gif", now, top, hb, sizeof hb);
    CHECK_STR(hb, "none=1");                                                                   /* third-party subresource: None only */
    b_jar_header(&J, "https://tracker.example/pixel.gif", now, "https://tracker.example/home", hb, sizeof hb);
    CHECK_STR(hb, "lax=1; strict=1; none=1");                                                  /* first-party subresource: all */
    CHECK(!b_jar_set(&J, "https://tracker.example/", "set3p=1", now, top));                    /* a third party cannot set Lax ... */
    CHECK(b_jar_set(&J, "https://tracker.example/", "set3p=1; SameSite=None; Secure", now, top));   /* ... only None cookies */
    CHECK(b_jar_set(&J, "https://img.shop.example/", "own=1", now, top));                      /* same site, different host: fine */

    /* the jar is bounded: the oldest cookie is evicted */
    b_jar_clear(&J);
    for (int i = 0; i < B_JAR_MAX + 5; i++) {
        char c[32];
        snprintf(c, sizeof c, "c%d=%d", i, i);
        b_jar_set(&J, "http://f.example/", c, now, 0);
    }
    static char all[2048];
    b_jar_header(&J, "http://f.example/", now, 0, all, sizeof all);
    int eqs = 0;
    for (const char *q = all; *q; q++) eqs += *q == '=';
    CHECK(eqs == B_JAR_MAX && !strstr(all, "c0=0;") && !strncmp(all, "c5=5;", 5) && strstr(all, "c68=68"));
    b_jar_clear(&J);
    CHECK_STR(hdr("http://f.example/", now), "");
    /* scripts (document.cookie): no HttpOnly cookies visible, none settable, none replaceable or deletable */
    b_jar_init(&J);
    char sv[256];
    CHECK(b_jar_set(&J, "https://h.example/", "sid=secret; Path=/; HttpOnly; Secure", now, 0));
    CHECK(b_jar_set(&J, "https://h.example/", "pref=dark; Path=/", now, 0));
    CHECK(b_jar_script_header(&J, "https://h.example/", now, sv, sizeof sv) == 9 && !strcmp(sv, "pref=dark"));
    CHECK_STR(hdr("https://h.example/", now), "sid=secret; pref=dark");   /* the requests still carry both */
    CHECK(!b_jar_script_set(&J, "https://h.example/", "sid=evil; Path=/", now));
    CHECK(!b_jar_script_set(&J, "https://h.example/", "sid=; Path=/; Max-Age=0", now));
    CHECK(!b_jar_script_set(&J, "https://h.example/", "x=1; Path=/; HttpOnly", now));
    CHECK(b_jar_script_set(&J, "https://h.example/", "n=2; Path=/", now));
    CHECK_STR(hdr("https://h.example/", now), "sid=secret; pref=dark; n=2");
    CHECK(b_jar_script_set(&J, "https://h.example/", "pref=light; Path=/", now));
    CHECK(b_jar_script_header(&J, "https://h.example/", now, sv, sizeof sv) > 0 && !strcmp(sv, "n=2; pref=light"));
    CHECK(b_jar_script_set(&J, "https://h.example/", "n=; Path=/; Max-Age=0", now));
    CHECK(b_jar_script_header(&J, "https://h.example/", now, sv, sizeof sv) > 0 && !strcmp(sv, "pref=light"));
    CHECK(!b_jar_script_set(&J, "http://h.example/", "s=1; Secure", now));
    CHECK(b_jar_script_header(&J, "http://h.example/", now, sv, sizeof sv) == 0 || !strstr(sv, "sid"));
    CHECK(b_jar_script_header(&J, "http://other.example/", now, sv, sizeof sv) == 0);
}
