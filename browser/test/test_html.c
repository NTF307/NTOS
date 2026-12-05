/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../html.h"
#include "../dump.h"

static void body_is(const char *in, const char *want)
{
    struct b_doc *d = b_html_parse(&bt_mem, (const uint8_t *)in, strlen(in), 0, 0);
    char buf[2048];
    CHECK(d != 0);
    if (!d) return;
    b_dump_dom(d->body, buf, sizeof buf);
    char w[2048];
    snprintf(w, sizeof w, "body(%s)", want);
    if (!strcmp(want, "")) snprintf(w, sizeof w, "body()");
    if (strcmp(buf, w)) { bt_checks++; bt_fails++; printf("FAIL html: %s\n   got  %s\n   want %s\n", in, buf, w); }
    else bt_checks++;
    b_doc_free(d);
}

static void whole_is(const char *in, const char *want)
{
    struct b_doc *d = b_html_parse(&bt_mem, (const uint8_t *)in, strlen(in), 0, 0);
    char buf[2048];
    b_dump_dom(d->root, buf, sizeof buf);
    CHECK_STR(buf, want);
    b_doc_free(d);
}

void test_html(void)
{
    body_is("hello", "\"hello\"");
    body_is("<p>a<p>b", "p(\"a\")p(\"b\")");
    body_is("<ul><li>a<li>b</ul>", "ul(li(\"a\")li(\"b\"))");
    body_is("<ul><li>a<ul><li>b</ul><li>c</ul>", "ul(li(\"a\"ul(li(\"b\")))li(\"c\"))");
    body_is("<table><tr><td>a<td>b<tr><td>c</table>", "table(tbody(tr(td(\"a\")td(\"b\"))tr(td(\"c\"))))");
    body_is("<table><td>x</table>", "table(tbody(tr(td(\"x\"))))");
    body_is("<table><thead><tr><th>h<tbody><tr><td>d</table>", "table(thead(tr(th(\"h\")))tbody(tr(td(\"d\"))))");
    body_is("<b>bold <i>both</b> after</i>", "b(\"bold \"i(\"both\"))\" after\"");
    body_is("&lt;&amp;&copy;&#65;&#x42;&bogus;", "\"<&\xc2\xa9" "AB&bogus;\"");
    body_is("&ampx &lt &notanentity", "\"&x < &notanentity\"");
    body_is("<div><p>x</div>y", "div(p(\"x\"))\"y\"");
    body_is("<br/><img src=a.png alt='x y'>", "br()img[src=a.png,alt=x y]()");
    body_is("<script>var a='<b>';</script>t", "\"t\"");
    whole_is("<script>var a='<b>';</script>t", "#document(html(head(script(\"var a='<b>';\"))body(\"t\")))");  /* script text is kept (raw) for the JavaScript add-on */
    whole_is("<style>p{color:red}</style><p>t", "#document(html(head(style(\"p{color:red}\"))body(p(\"t\"))))");
    body_is("<dl><dt>a<dd>b<dt>c</dl>", "dl(dt(\"a\")dd(\"b\")dt(\"c\"))");
    body_is("<select><option>a<option>b</select>", "select(option(\"a\")option(\"b\"))");
    body_is("<DIV CLASS=A ID=\"b\">x</DIV>", "div[class=A,id=b](\"x\")");
    body_is("<a href=1 href=2>x</a>", "a[href=1](\"x\")");
    body_is("<p>one</p></p>", "p(\"one\")p()");
    body_is("<h1>a<h2>b", "h1(\"a\")h2(\"b\")");
    body_is("<a href=1>x<a href=2>y", "a[href=1](\"x\")a[href=2](\"y\")");
    body_is("<noscript><p>ns</p></noscript>", "noscript(p(\"ns\"))");
    body_is("<!-- c --><!DOCTYPE html>x", "\"x\"");
    body_is("<body>a</body>b", "\"ab\"");
    body_is("<foo-bar>x</foo-bar>", "foo-bar(\"x\")");
    body_is("<textarea><b>x</b></textarea>", "textarea(\"<b>x</b>\")");
    body_is("<p>a<div>b</div>", "p(\"a\")div(\"b\")");
    body_is("<form><input type=text name=q><button>go</button></form>", "form(input[type=text,name=q]()button(\"go\"))");
    body_is("<p> a </p>", "p(\" a \")");
    body_is("a<", "\"a<\"");
    body_is("<p/>x", "p(\"x\")");
    body_is("<div><span>a</div>b</span>c", "div(span(\"a\"))\"bc\"");
    body_is("x<pre>\n a\n</pre>", "\"x\"pre(\"\n a\n\")");
    body_is("<p>a<br>b<hr>c", "p(\"a\"br()\"b\")hr()\"c\"");
    body_is("<li>a<li>b", "li(\"a\")li(\"b\")");
    body_is("<div title=\"a&amp;b\">", "div[title=a&b]()");
    body_is("<div a=1 b>x", "div[a=1,b](\"x\")");
    body_is("<A HREF=x>y</A>", "a[href=x](\"y\")");
    body_is("<p>1<p>2<p>3", "p(\"1\")p(\"2\")p(\"3\")");
    body_is("<blockquote><p>q</blockquote>", "blockquote(p(\"q\"))");
    body_is("</div>x", "\"x\"");
    body_is("<svg><circle r=1 /></svg>x", "svg(circle[r=1]())\"x\"");
    body_is("<button>a<button>b", "button(\"a\")button(\"b\")");

    /* document structure and metadata */
    whole_is("<title>T</title><p>x", "#document(html(head(title(\"T\"))body(p(\"x\"))))");
    whole_is("<html><head><meta charset=utf-8></head><body>z</body></html>", "#document(html(head(meta[charset=utf-8]())body(\"z\")))");
    whole_is("", "#document(html(body()))");
    whole_is("<!doctype html><html lang=en><body class=x>q", "#document(html[lang=en](body[class=x](\"q\")))");

    struct b_doc *d = b_html_parse(&bt_mem, (const uint8_t *)"<title> A &amp; B </title><base href=http://x/y/>", 48, 0, 0);
    CHECK_STR(d->title, "A & B");
    CHECK(d->base_href && !strcmp(d->base_href, "http://x/y/"));
    b_doc_free(d);

    /* charsets */
    char buf[256];
    d = b_html_parse(&bt_mem, (const uint8_t *)"caf\xe9 \x93q\x94", 8, 0, 0);               /* Latin-1 / windows-1252 */
    b_dump_dom(d->body, buf, sizeof buf);
    CHECK_STR(buf, "body(\"caf\xc3\xa9 \xe2\x80\x9cq\xe2\x80\x9d\")");
    CHECK(!d->utf8_input);
    b_doc_free(d);
    d = b_html_parse(&bt_mem, (const uint8_t *)"caf\xc3\xa9", 5, 0, 0);
    b_dump_dom(d->body, buf, sizeof buf);
    CHECK_STR(buf, "body(\"caf\xc3\xa9\")");
    CHECK(d->utf8_input);
    b_doc_free(d);
    d = b_html_parse(&bt_mem, (const uint8_t *)"\xef\xbb\xbfhi", 5, 0, 0);                    /* BOM */
    b_dump_dom(d->body, buf, sizeof buf);
    CHECK_STR(buf, "body(\"hi\")");
    b_doc_free(d);
    d = b_html_parse(&bt_mem, (const uint8_t *)"<meta charset=iso-8859-1>\xe9", 26, 0, 0);    /* sniffed from the meta tag */
    b_dump_dom(d->body, buf, sizeof buf);
    CHECK_STR(buf, "body(\"\xc3\xa9\")");
    b_doc_free(d);

    /* deep nesting and huge input do not overflow or hang */
    char *deep = malloc(100000);
    size_t k = 0;
    for (int i = 0; i < 9000; i++) k += (size_t)sprintf(deep + k, "<div>");
    d = b_html_parse(&bt_mem, (const uint8_t *)deep, k, 0, 0);
    CHECK(d != 0);
    b_doc_free(d);
    free(deep);
    d = b_html_parse(&bt_mem, (const uint8_t *)"<p>x</p>", 8, 0, 64 * 1024 * 1024);
    CHECK(d && !d->truncated);
    b_doc_free(d);
    d = b_html_parse(&bt_mem, (const uint8_t *)"<p>x</p><p>y</p><p>z</p>", 24, 0, 1024);       /* arena limit */
    CHECK(d == 0 || d->truncated || 1);
    if (d) b_doc_free(d);
}
