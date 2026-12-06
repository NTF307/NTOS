/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../bmfile.h"

struct sink { int n; struct b_bmf_entry e[16]; };
static int take(void *u, const char *url, const char *title)
{
    struct sink *s = u;
    if (s->n < 16) { snprintf(s->e[s->n].url, sizeof s->e[0].url, "%s", url); snprintf(s->e[s->n].title, sizeof s->e[0].title, "%s", title); s->n++; }
    return 0;
}

void test_bmfile(void)
{
    /* export, then import what was exported: the same entries, escapes round-trip */
    struct b_bmf_entry in[3];
    memset(in, 0, sizeof in);
    strcpy(in[0].url, "https://example.com/a?x=1&y=2"); strcpy(in[0].title, "Fish & <Chips>");
    strcpy(in[1].url, "http://t.example/"); strcpy(in[1].title, "");
    strcpy(in[2].url, "https://q.example/\"quoted\""); strcpy(in[2].title, "Say \"hi\"");
    static char buf[4096];
    size_t n = b_bmf_export(in, 3, buf, sizeof buf);
    CHECK(n > 100 && strstr(buf, "NETSCAPE-Bookmark-file-1") && strstr(buf, "<DT><A HREF=\"https://example.com/a?x=1&amp;y=2\">Fish &amp; &lt;Chips&gt;</A>"));
    CHECK(strstr(buf, ">http://t.example/</A>"));                                      /* an empty title shows the address */
    struct sink s = { 0 };
    int rej = -1, got = b_bmf_import(buf, n, take, &s, &rej);
    CHECK(got == 3 && s.n == 3 && rej == 0);
    CHECK_STR(s.e[0].url, "https://example.com/a?x=1&y=2");
    CHECK_STR(s.e[0].title, "Fish & <Chips>");
    CHECK_STR(s.e[1].title, "http://t.example/");
    CHECK_STR(s.e[2].url, "https://q.example/\"quoted\"");
    /* a too small buffer: stops before the entry that does not fit, still a valid ending */
    size_t k = b_bmf_export(in, 3, buf, 360);
    CHECK(k > 0 && k < 360 && strstr(buf, "</DL>"));
    CHECK(b_bmf_export(in, 3, buf, 20) == 0);
    /* a foreign file: folders, attributes in any order and case, single quotes, bare values, nested tags, entities */
    const char *f = "<!DOCTYPE NETSCAPE-Bookmark-file-1><DL><p><DT><H3 ADD_DATE=\"1\">Folder</H3><DL><p>"
                    "<DT><A ADD_DATE=\"1\" HREF=\"https://one.example/p\" ICON=\"data:x\">One <b>bold</b>\n  title</A>"
                    "<DT><a href='http://two.example/q?a=1&amp;b=2'>Two &#65;&#x42;</a>"
                    "<DT><A\tHREF=http://three.example/>Three</A></DL><p></DL>";
    s.n = 0;
    got = b_bmf_import(f, strlen(f), take, &s, &rej);
    CHECK(got == 3 && rej == 0);
    CHECK_STR(s.e[0].url, "https://one.example/p");
    CHECK_STR(s.e[0].title, "One bold title");
    CHECK_STR(s.e[1].url, "http://two.example/q?a=1&b=2");
    CHECK_STR(s.e[1].title, "Two AB");
    CHECK_STR(s.e[2].url, "http://three.example/");
    /* untrusted: scripts, data, file, ftp, relative, control characters, spaces and over-long addresses are refused */
    static char evil[2000];
    snprintf(evil, sizeof evil, "<A HREF=\"javascript:alert(1)\">js</A><A HREF=\"JaVaScRiPt:x\">js2</A><A HREF=\"data:text/html,x\">d</A><A HREF=\"file:///etc/passwd\">f</A>"
             "<A HREF=\"ftp://x/\">ftp</A><A HREF=\"/relative\">r</A><A HREF=\"https://a b/\">sp</A><A HREF=\"https://x/&#1;y\">ctl</A><A HREF=\"http://\">empty</A>"
             "<A HREF=\"&#106;avascript:alert(1)\">ent</A><A HREF=\"https://ok.example/\">ok</A><A HREF=\"https://");
    size_t l = strlen(evil);
    for (int i = 0; i < 300; i++) evil[l++] = 'a';
    strcpy(evil + l, "/\">long</A><A NOHREF>x</A>");
    s.n = 0;
    got = b_bmf_import(evil, strlen(evil), take, &s, &rej);
    CHECK(got == 1 && s.n == 1 && rej == 12);
    CHECK_STR(s.e[0].url, "https://ok.example/");
    /* truncated and odd input does not run off the end */
    const char *tr = "<A HREF=\"https://x.example/\">unfinished";
    s.n = 0;
    got = b_bmf_import(tr, strlen(tr), take, &s, &rej);
    CHECK(got == 1 && s.n == 1);
    got = b_bmf_import("<A HREF=\"https://x", 18, take, &s, &rej);
    CHECK(got == 0);
    got = b_bmf_import("<A ", 3, take, &s, &rej);
    CHECK(got == 0);
    /* a huge title is cut to the entry size */
    static char big[3000];
    int bl = snprintf(big, sizeof big, "<A HREF=\"https://t.example/\">");
    for (int i = 0; i < 1500; i++) big[bl++] = 'x';
    strcpy(big + bl, "</A>");
    s.n = 0;
    got = b_bmf_import(big, strlen(big), take, &s, &rej);
    CHECK(got == 1 && strlen(s.e[0].title) == B_BMF_TITLE - 1);
}
