/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../cookie.h"

static struct b_jar J;
static const char *hdr(const char *url, uint64_t now)
{
    static char o[512];
    b_jar_header(&J, url, now, o, sizeof o);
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
    CHECK(b_jar_set(&J, "http://a.example/dir/page", "sid=abc123; Path=/", now));
    CHECK_STR(hdr("http://a.example/x", now), "sid=abc123");
    CHECK_STR(hdr("http://b.example/x", now), "");                      /* another host */
    CHECK_STR(hdr("http://sub.a.example/x", now), "");                  /* host-only: not for subdomains */

    /* default path is the directory of the request path */
    CHECK(b_jar_set(&J, "http://a.example/dir/page", "d=1", now));
    CHECK_STR(hdr("http://a.example/dir/other", now), "d=1; sid=abc123");
    CHECK_STR(hdr("http://a.example/dirx/other", now), "sid=abc123");   /* /dir does not match /dirx */
    CHECK_STR(hdr("http://a.example/", now), "sid=abc123");
    /* longer path first */
    CHECK_STR(hdr("http://a.example/dir/", now), "d=1; sid=abc123");

    /* overwrite */
    CHECK(b_jar_set(&J, "http://a.example/", "sid=new; Path=/", now));
    CHECK_STR(hdr("http://a.example/q", now), "sid=new");

    /* Domain= covers subdomains; must match the host; not a bare TLD */
    CHECK(b_jar_set(&J, "http://www.shop.example/", "t=1; Domain=shop.example", now));
    CHECK_STR(hdr("http://api.shop.example/", now), "t=1");
    CHECK_STR(hdr("http://shop.example/", now), "t=1");
    CHECK(!b_jar_set(&J, "http://www.shop.example/", "evil=1; Domain=other.example", now));
    CHECK(!b_jar_set(&J, "http://www.shop.example/", "evil=1; Domain=example", now));
    CHECK(!b_jar_set(&J, "http://a.example/", "evil=1; Domain=com", now));
    CHECK_STR(hdr("http://other.example/", now), "");
    CHECK(!b_jar_set(&J, "http://10.0.0.1/", "ip=1; Domain=0.0.1", now));
    CHECK(b_jar_set(&J, "http://10.0.0.1/", "ip=1; Domain=10.0.0.1", now));
    CHECK_STR(hdr("http://10.0.0.1:8080/x", now), "ip=1");

    /* Secure: https only, and not settable from http */
    CHECK(!b_jar_set(&J, "http://s.example/", "k=1; Secure", now));
    CHECK(b_jar_set(&J, "https://s.example/", "k=2; Secure", now));
    CHECK_STR(hdr("http://s.example/", now), "");
    CHECK_STR(hdr("https://s.example/", now), "k=2");

    /* Max-Age and Expires */
    CHECK(b_jar_set(&J, "http://e.example/", "m=1; Max-Age=60", now));
    CHECK_STR(hdr("http://e.example/", now + 59), "m=1");
    CHECK_STR(hdr("http://e.example/", now + 61), "");                  /* expired */
    CHECK(b_jar_set(&J, "http://e.example/", "x=1; Expires=Wed, 21 Oct 2026 07:28:00 GMT", 1792567000ull));
    CHECK_STR(hdr("http://e.example/", 1792567100ull), "x=1");
    CHECK_STR(hdr("http://e.example/", 1792567700ull), "");
    CHECK(b_jar_set(&J, "http://e.example/", "p=1", now));
    CHECK(b_jar_set(&J, "http://e.example/", "p=gone; Max-Age=0", now));         /* deletion */
    CHECK_STR(hdr("http://e.example/", now), "");
    CHECK(b_jar_set(&J, "http://e.example/", "q=1", now));
    CHECK(b_jar_set(&J, "http://e.example/", "q=1; Expires=Thu, 01 Jan 2001 00:00:00 GMT", now));   /* in the past */
    CHECK_STR(hdr("http://e.example/", now), "");
    CHECK(b_jar_set(&J, "http://e.example/", "r=1", now));
    CHECK(b_jar_set(&J, "http://e.example/", "r=1; Max-Age=0; Expires=Wed, 21 Oct 2099 07:28:00 GMT", now));  /* Max-Age wins */
    CHECK_STR(hdr("http://e.example/", now), "");
    CHECK(b_jar_set(&J, "http://e.example/", "w=1; Max-Age=-5", now) == 0);       /* nothing to delete */

    /* junk */
    CHECK(!b_jar_set(&J, "http://j.example/", "novalue", now));
    CHECK(!b_jar_set(&J, "http://j.example/", "=x", now));
    CHECK(!b_jar_set(&J, "ftp://j.example/", "a=b", now));
    CHECK(b_jar_set(&J, "http://j.example/", "  sp = v v ; HttpOnly; SameSite=Lax", now));
    CHECK_STR(hdr("http://j.example/", now), "sp=v v");

    /* the jar is bounded: the oldest cookie is evicted */
    b_jar_clear(&J);
    for (int i = 0; i < B_JAR_MAX + 5; i++) {
        char c[32];
        snprintf(c, sizeof c, "c%d=%d", i, i);
        b_jar_set(&J, "http://f.example/", c, now);
    }
    static char all[2048];
    b_jar_header(&J, "http://f.example/", now, all, sizeof all);
    int eqs = 0;
    for (const char *q = all; *q; q++) eqs += *q == '=';
    CHECK(eqs == B_JAR_MAX && !strstr(all, "c0=0;") && !strncmp(all, "c5=5;", 5) && strstr(all, "c68=68"));
    b_jar_clear(&J);
    CHECK_STR(hdr("http://f.example/", now), "");
}
