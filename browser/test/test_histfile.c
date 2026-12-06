/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../histfile.h"

void test_histfile(void)
{
    struct b_hf_entry e[4], r[300];
    memset(e, 0, sizeof e);
    /* a title with a TAB, CR, LF and a fake entry cannot add a line or a field */
    strcpy(e[0].url, "http://a.example/");
    strcpy(e[0].title, "x\thttp://evil.example/\ty\r\nhttp://evil2.example/\tz");
    strcpy(e[1].url, "https://b.example/p?q=1");
    strcpy(e[1].title, "Plain");
    strcpy(e[2].url, "http://bad.example/\nhttp://inj.example/");              /* an address with a newline is refused when writing */
    strcpy(e[2].title, "bad");
    strcpy(e[3].url, "ftp://c.example/"); strcpy(e[3].title, "ftp");           /* not http(s) */
    static char buf[4096];
    size_t n = b_hf_format(e, 4, buf, sizeof buf);
    int lines = 0;
    for (size_t i = 0; i < n; i++) lines += buf[i] == '\n';
    CHECK(lines == 2);
    CHECK(!strchr(buf, '\r'));
    int got = b_hf_parse(buf, n, r, 300);
    CHECK(got == 2);
    CHECK_STR(r[0].url, "http://a.example/");
    CHECK(!strchr(r[0].title, '\t') && !strchr(r[0].title, '\n') && !strchr(r[0].title, '\r'));
    CHECK(strstr(r[0].title, "evil") != 0);                                    /* the words stay, as text */
    CHECK_STR(r[1].url, "https://b.example/p?q=1");
    CHECK_STR(r[1].title, "Plain");

    /* reading a hostile file: extra TABs, CRLF, NUL, control bytes, a huge line, bad schemes, no TAB */
    static char evil[1 << 16];
    size_t o = 0;
    o += (size_t)snprintf(evil + o, sizeof evil - o, "http://ok.example/\tfine\r\n");
    o += (size_t)snprintf(evil + o, sizeof evil - o, "http://tabs.example/\ta\tb\tc\n");
    { static const char l1[] = "http://nul.example/\0x\tz\n"; memcpy(evil + o, l1, sizeof l1 - 1); o += sizeof l1 - 1; }          /* a NUL inside the address */
    { static const char l2[] = "http://t.example/\tti\0tle\x01\x7f\n"; memcpy(evil + o, l2, sizeof l2 - 1); o += sizeof l2 - 1; }    /* a NUL and control bytes inside the title */
    o += (size_t)snprintf(evil + o, sizeof evil - o, "javascript:alert(1)\tx\nfile:///etc/x\ty\nnotab\n\n\t\n");
    o += (size_t)snprintf(evil + o, sizeof evil - o, "http://long.example/");
    for (int i = 0; i < 3000; i++) evil[o++] = 'a';
    o += (size_t)snprintf(evil + o, sizeof evil - o, "\ty\n");
    o += (size_t)snprintf(evil + o, sizeof evil - o, "http://ok2.example/\t");
    for (int i = 0; i < 3000; i++) evil[o++] = 'T';                             /* a long title: the line is too long */
    o += (size_t)snprintf(evil + o, sizeof evil - o, "\nhttp://last.example/\tend");
    got = b_hf_parse(evil, o, r, 300);
    int saw_ok = 0, saw_tabs = 0, saw_t = 0, saw_last = 0, bad = 0;
    for (int i = 0; i < got; i++) {
        if (!strcmp(r[i].url, "http://ok.example/")) saw_ok = !strcmp(r[i].title, "fine");
        else if (!strcmp(r[i].url, "http://tabs.example/")) saw_tabs = !strchr(r[i].title, '\t') && !strcmp(r[i].title, "a b c");
        else if (!strcmp(r[i].url, "http://t.example/")) saw_t = !strchr(r[i].title, '\x01') && !strchr(r[i].title, '\x7f') && !strcmp(r[i].title, "ti tle  ");
        else if (!strcmp(r[i].url, "http://last.example/")) saw_last = !strcmp(r[i].title, "end");
        else bad++;
    }
    CHECK(saw_ok && saw_tabs && saw_last);
    CHECK(saw_t);                                                               /* NUL and control bytes become spaces */
    CHECK(bad == 0);
    CHECK(got == 4);

    /* the entry cap and the title/URL caps */
    static char many[1 << 16];
    size_t m = 0;
    for (int i = 0; i < 1000; i++) m += (size_t)snprintf(many + m, sizeof many - m, "http://h%d.example/\tT%d\n", i, i);
    got = b_hf_parse(many, m, r, 200);
    CHECK(got == 200);
    CHECK_STR(r[199].url, "http://h199.example/");
    struct b_hf_entry big;
    memset(&big, 0, sizeof big);
    memcpy(big.url, "http://", 7);
    memset(big.url + 7, 'u', sizeof big.url - 9);                               /* unterminated up to the last byte: 247 chars */
    memset(big.title, 'a', sizeof big.title - 1);
    n = b_hf_format(&big, 1, buf, sizeof buf);
    CHECK(n > 0 && n < sizeof buf);
    CHECK(b_hf_parse(buf, n, r, 300) == 1);
    CHECK(b_hf_format(e, 2, buf, 20) == 0);                                    /* nothing that does not fit */
    CHECK(b_hf_parse("", 0, r, 10) == 0);
    CHECK(b_hf_parse("http://x.example/\tt", 19, r, 0) == 0);
}
