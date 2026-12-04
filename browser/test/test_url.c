/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../url.h"

static const char *res(const char *base, const char *ref)
{
    static char o[1200];
    return b_url_resolve(base, ref, o, sizeof o) ? "ERR" : o;
}
static const char *inp(const char *in)
{
    static char o[1200];
    return b_url_from_input(in, o, sizeof o) ? "ERR" : o;
}

void test_url(void)
{
    const char *b = "http://a.example/d1/d2/page.html?x=1#top";
    CHECK_STR(res(b, "other.html"), "http://a.example/d1/d2/other.html");
    CHECK_STR(res(b, "./other.html"), "http://a.example/d1/d2/other.html");
    CHECK_STR(res(b, "../up.html"), "http://a.example/d1/up.html");
    CHECK_STR(res(b, "../../../way/up.html"), "http://a.example/way/up.html");
    CHECK_STR(res(b, "/root.html"), "http://a.example/root.html");
    CHECK_STR(res(b, "//cdn.example/x.css"), "http://cdn.example/x.css");
    CHECK_STR(res(b, "https://b.example/p"), "https://b.example/p");
    CHECK_STR(res(b, "?y=2"), "http://a.example/d1/d2/page.html?y=2");
    CHECK_STR(res(b, "#sec"), "http://a.example/d1/d2/page.html?x=1#sec");
    CHECK_STR(res(b, ""), "http://a.example/d1/d2/page.html?x=1");
    CHECK_STR(res(b, "sub/"), "http://a.example/d1/d2/sub/");
    CHECK_STR(res(b, "a/./b/../c"), "http://a.example/d1/d2/a/c");
    CHECK_STR(res(b, "."), "http://a.example/d1/d2/");
    CHECK_STR(res(b, ".."), "http://a.example/d1/");
    CHECK_STR(res(b, "  spaced.html  "), "http://a.example/d1/d2/spaced.html");
    CHECK_STR(res("http://a.example", "x"), "http://a.example/x");
    CHECK_STR(res("http://a.example:8080/p/q", "../r"), "http://a.example:8080/r");
    CHECK_STR(res(b, "mailto:x@y"), "mailto:x@y");
    CHECK_STR(res(b, "https://h"), "https://h/");
    CHECK_STR(res(b, "https://h?q=1"), "https://h/?q=1");
    CHECK_STR(res("notaurl", "x"), "ERR");
    {
        char small[8];
        CHECK(b_url_resolve(b, "this-is-too-long.html", small, sizeof small) == -1);
    }

    CHECK_STR(inp("example.com"), "https://example.com/");
    CHECK_STR(inp("  example.com/a b  "), "ERR");
    CHECK_STR(inp("example.com/path?q=1"), "https://example.com/path?q=1");
    CHECK_STR(inp("localhost"), "http://localhost/");
    CHECK_STR(inp("localhost:8000/x"), "http://localhost:8000/x");
    CHECK_STR(inp("10.0.2.2:8080"), "http://10.0.2.2:8080/");
    CHECK_STR(inp("192.168.1.1"), "http://192.168.1.1/");
    CHECK_STR(inp("http://example.com"), "http://example.com/");
    CHECK_STR(inp("HTTPS://Example.com/A"), "https://Example.com/A");
    CHECK_STR(inp("//cdn.example/x"), "https://cdn.example/x");
    CHECK_STR(inp("javascript:alert(1)"), "ERR");
    CHECK_STR(inp("file:///etc/passwd"), "ERR");
    CHECK_STR(inp(""), "ERR");
    CHECK_STR(inp("   "), "ERR");

    char h[64];
    CHECK(b_url_host("https://a.example:8443/x", h, sizeof h) == 0 && !strcmp(h, "a.example"));
    CHECK(b_url_host("nourl", h, sizeof h) == -1);
    CHECK(b_url_is_http("HTTP://x") && b_url_is_http("https://x") && !b_url_is_http("ftp://x") && !b_url_is_http("httpx://"));
    CHECK(!strcmp(b_url_fragment("http://x/y#z"), "z") && !b_url_fragment("http://x/y"));
    char u[64] = "http://x/y#z";
    b_url_strip_fragment(u);
    CHECK_STR(u, "http://x/y");
}
