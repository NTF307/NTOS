/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../form.h"
#include "../url.h"

static const struct b_node *by_id(const struct b_node *n, const char *id)
{
    for (const struct b_node *c = n; c; c = c->next) {
        if (c->type == B_NODE_ELEMENT) {
            const char *v = b_attr(c, "id");
            if (v && !strcmp(v, id)) return c;
        }
        const struct b_node *r = c->first ? by_id(c->first, id) : 0;
        if (r) return r;
    }
    return 0;
}

static struct b_doc *parse(const char *html) { return b_html_parse(&bt_mem, (const uint8_t *)html, strlen(html), 0, 0); }

static const char *enc(const char *s)
{
    static char o[256];
    return b_urlencode(s, strlen(s), o, sizeof o) == (size_t)-1 ? "FULL" : o;
}

static const char *body_of(const char *html, const char *form_id, const char *submitter_id, const struct b_form_state *st)
{
    static char o[B_FORM_BODY_MAX];
    struct b_doc *d = parse(html);
    const struct b_node *f = by_id(d->root, form_id), *s = submitter_id ? by_id(d->root, submitter_id) : 0;
    size_t n;
    if (!f || b_form_body(f, s, st, 0, 1, o, sizeof o, &n, 0, 0) != 0) strcpy(o, "ERR");
    b_doc_free(d);
    return o;
}

/* fake live state: the user typed into field "q", ticked box "cb2", picked the 3rd option */
static const struct b_node *g_pick;
static int st_text(void *u, const struct b_node *n, const char **v, size_t *len)
{
    (void)u;
    const char *id = b_attr(n, "id");
    if (id && !strcmp(id, "q")) { *v = "typed text"; *len = strlen(*v); return 1; }
    if (id && !strcmp(id, "ta")) { *v = "l1\nl2"; *len = strlen(*v); return 1; }
    return 0;
}
static int st_checked(void *u, const struct b_node *n)
{
    (void)u;
    const char *id = b_attr(n, "id");
    if (id && !strcmp(id, "cb2")) return 1;
    if (id && !strcmp(id, "cb1")) return 0;
    return -1;
}
static const struct b_node *st_option(void *u, const struct b_node *sel) { (void)u; return g_pick && g_pick->parent == sel ? g_pick : 0; }

/* fake picked files: field "up1" holds a path with folders, "up2" a name with quotes, "up3" nothing */
static int st_file(void *u, const struct b_node *n, const char **name, const uint8_t **data, size_t *len)
{
    (void)u;
    const char *id = b_attr(n, "id");
    static const uint8_t body1[] = "hello\r\nworld\x01\xff";
    if (id && !strcmp(id, "up1")) { *name = "/home/user/secret/report.txt"; *data = body1; *len = sizeof body1 - 1; return 1; }
    if (id && !strcmp(id, "up2")) { *name = "C:\\docs\\a\"b\r\nc.PNG"; *data = body1; *len = 3; return 1; }
    return 0;
}

static int has(const char *h, size_t n, const char *needle)
{
    size_t l = strlen(needle);
    for (size_t i = 0; i + l <= n; i++) if (!memcmp(h + i, needle, l)) return 1;
    return 0;
}

static void test_upload(void)
{
    static const char page[] = "<form id=f method=post enctype='multipart/form-data'><input name=t value=x><input type=file id=up1 name=doc><input type=file id=up2 name=pic>"
                               "<input type=file id=up3 name=none><input type=file id=up4><input type=file name=off disabled></form>";
    struct b_doc *d = parse(page);
    const struct b_node *f = by_id(d->root, "f");
    struct b_form_state st = { 0, 0, 0, 0, st_file };
    CHECK(b_ctl_kind(by_id(d->root, "up1")) == B_CK_FILE);
    CHECK(b_form_upload_size(f, &st) == 3 * B_FORM_FILE_EXTRA + 14 + 3);                    /* three named file inputs: the disabled and the unnamed do not count */
    CHECK(b_form_upload_size(f, 0) == 0);
    size_t cap = B_FORM_BODY_MAX + 3 * B_FORM_FILE_EXTRA + 100;
    char *buf = malloc(cap);
    struct b_formreq rq;
    CHECK(b_form_request_big(f, 0, &st, "http://s/", 5, &rq, buf, cap) == 0 && rq.post && rq.bodyp == buf);
    const char *bd = strstr(rq.ctype, "boundary=") + 9;
    char want[1200];
    int k = snprintf(want, sizeof want, "--%s\r\nContent-Disposition: form-data; name=\"t\"\r\n\r\nx\r\n", bd);
    k += snprintf(want + k, sizeof want - (size_t)k, "--%s\r\nContent-Disposition: form-data; name=\"doc\"; filename=\"report.txt\"\r\nContent-Type: text/plain\r\n\r\n", bd);
    memcpy(want + k, "hello\r\nworld\x01\xff", 14); k += 14;
    k += snprintf(want + k, sizeof want - (size_t)k, "\r\n--%s\r\nContent-Disposition: form-data; name=\"pic\"; filename=\"a%%22b%%0D%%0Ac.PNG\"\r\nContent-Type: image/png\r\n\r\n", bd);
    memcpy(want + k, "hel", 3); k += 3;
    k += snprintf(want + k, sizeof want - (size_t)k, "\r\n--%s\r\nContent-Disposition: form-data; name=\"none\"; filename=\"\"\r\nContent-Type: application/octet-stream\r\n\r\n\r\n--%s--\r\n", bd, bd);
    CHECK(rq.len == (size_t)k && memcmp(buf, want, (size_t)k) == 0);
    CHECK(!has(buf, rq.len, "secret") && !has(buf, rq.len, "/home") && !has(buf, rq.len, "docs"));           /* never a folder */
    /* the same form without multipart sends the file name alone */
    struct b_doc *d2 = parse("<form id=g method=post><input type=file id=up1 name=doc><input type=file id=up3 name=none></form>");
    CHECK(b_form_request_big(by_id(d2->root, "g"), 0, &st, "http://s/", 5, &rq, buf, B_FORM_BODY_MAX) == 0 && !strcmp(rq.bodyp, "doc=report.txt&none=") && rq.len == 20);
    /* a body buffer that is too small for the file: an error, never a cut file */
    CHECK(b_form_request_big(f, 0, &st, "http://s/", 5, &rq, buf, 300) == -1);
    /* without a provider the file inputs send empty parts */
    CHECK(b_form_request(f, 0, 0, "http://s/", 5, &rq) == 0 && strstr(rq.body, "filename=\"\"") != 0);
    free(buf);
    b_doc_free(d2);
    b_doc_free(d);
    {                                                      /* accept= -> the file dialog's extension filter */
        char fl[48];
        CHECK(b_accept_filter("image/*", fl, sizeof fl) > 0 && !strcmp(fl, "png,jpg,jpeg,gif,bmp,webp,svg,ico"));
        CHECK(b_accept_filter(".PDF, .txt ,application/pdf,text/plain", fl, sizeof fl) == 7 && !strcmp(fl, "pdf,txt"));          /* duplicates once, case folded */
        CHECK(b_accept_filter("image/png,.jpg", fl, sizeof fl) == 7 && !strcmp(fl, "png,jpg"));
        CHECK(b_accept_filter("application/x-weird", fl, sizeof fl) == 0 && !fl[0]);                 /* unknown: no filter */
        CHECK(b_accept_filter("image/png,application/x-weird", fl, sizeof fl) == 0 && !fl[0]);       /* one unknown entry drops it all: never hide files */
        CHECK(b_accept_filter(0, fl, sizeof fl) == 0 && !fl[0]);
        CHECK(b_accept_filter("", fl, sizeof fl) == 0 && !fl[0]);
        CHECK(b_accept_filter(".", fl, sizeof fl) == 0 && !fl[0]);
        CHECK(b_accept_filter("image/*,audio/*", fl, sizeof fl) == 0 && !fl[0]);                     /* does not fit 47 bytes */
        CHECK(b_accept_filter("image/*", fl, 5) == 0);                                                /* tiny buffers are safe */
        CHECK(b_accept_filter("image/*", fl, 0) == 0);
    }
}

void test_form(void)
{
    test_upload();
    /* urlencoding */
    CHECK_STR(enc("abc XYZ-09_.*"), "abc+XYZ-09_.*");
    CHECK_STR(enc("a&b=c+d"), "a%26b%3Dc%2Bd");
    CHECK_STR(enc("caf\xC3\xA9"), "caf%C3%A9");
    CHECK_STR(enc("l1\nl2\r\nl3\rl4"), "l1%0D%0Al2%0D%0Al3%0D%0Al4");
    CHECK_STR(enc(""), "");
    CHECK_STR(enc("~!@#$%^()/?"), "%7E%21%40%23%24%25%5E%28%29%2F%3F");
    {
        char small[4];
        CHECK(b_urlencode("abc", 3, small, sizeof small) == 3 && b_urlencode("abcd", 4, small, sizeof small) == (size_t)-1);
        CHECK(b_urlencode("\xFF", 1, small, 3) == (size_t)-1 && b_urlencode("\xFF", 1, small, 4) == 3);
    }

    /* kinds, owners, disabled */
    {
        struct b_doc *d = parse("<form id=f><input id=a><input id=b type=PASSWORD><input id=c type=checkbox><input id=d type=radio><input id=e type=submit>"
                                "<input id=g type=hidden><input id=h type=file><input id=i type=number><textarea id=j></textarea><select id=k></select>"
                                "<button id=l></button><button id=m type=button></button><button id=n type=reset></button></form><input id=out>"
                                "<fieldset disabled><input id=fs></fieldset><p id=p>x</p>");
        CHECK(b_ctl_kind(by_id(d->root, "a")) == B_CK_TEXT && b_ctl_kind(by_id(d->root, "b")) == B_CK_PASSWORD && b_ctl_kind(by_id(d->root, "c")) == B_CK_CHECK);
        CHECK(b_ctl_kind(by_id(d->root, "d")) == B_CK_RADIO && b_ctl_kind(by_id(d->root, "e")) == B_CK_SUBMIT && b_ctl_kind(by_id(d->root, "g")) == B_CK_HIDDEN);
        CHECK(b_ctl_kind(by_id(d->root, "h")) == B_CK_FILE && b_ctl_kind(by_id(d->root, "i")) == B_CK_TEXT && b_ctl_kind(by_id(d->root, "j")) == B_CK_AREA);
        CHECK(b_ctl_kind(by_id(d->root, "k")) == B_CK_SELECT && b_ctl_kind(by_id(d->root, "l")) == B_CK_SUBMIT && b_ctl_kind(by_id(d->root, "m")) == B_CK_BUTTON);
        CHECK(b_ctl_kind(by_id(d->root, "n")) == B_CK_RESET && b_ctl_kind(by_id(d->root, "p")) == B_CK_NONE && b_ctl_kind(0) == B_CK_NONE);
        CHECK(b_form_owner(by_id(d->root, "a")) == by_id(d->root, "f") && b_form_owner(by_id(d->root, "out")) == 0);
        CHECK(b_ctl_disabled(by_id(d->root, "fs")) && !b_ctl_disabled(by_id(d->root, "a")));
        b_doc_free(d);
    }

    /* entry list from attributes alone */
    const char *page =
        "<form id=f action=/s method=post>"
        "<input name=q id=q value='from attr'><input name=pw type=password value=sec><input type=hidden name=h value=hid>"
        "<input type=checkbox name=c1 id=cb1 value=v1 checked><input type=checkbox name=c2 id=cb2><input type=checkbox name=c3 checked>"
        "<input type=radio name=r value=a><input type=radio name=r value=b checked><input type=radio name=r value=c>"
        "<input name=off value=x disabled><input value=noname><input type=file name=up>"
        "<textarea name=ta id=ta>line1\nline2</textarea>"
        "<select name=s><option value=o1>One<option selected value=o2>Two<option value=o3>Three</select>"
        "<select name=s2><option>  Alpha  beta <option>Gamma</select>"
        "<select name=sm multiple><option selected>m1<option>m2<option selected>m3</select>"
        "<input type=submit id=go name=go value='Do it'><input type=submit id=other name=other value=Other><button id=bt name=bt value=B>b</button>"
        "<input type=reset name=rs><input type=button name=bn value=bn></form>";
    CHECK_STR(body_of(page, "f", "go", 0),
              "q=from+attr&pw=sec&h=hid&c1=v1&c3=on&r=b&up=&ta=line1%0D%0Aline2&s=o2&s2=Alpha+beta&sm=m1&sm=m3&go=Do+it");
    CHECK_STR(body_of(page, "f", "bt", 0),
              "q=from+attr&pw=sec&h=hid&c1=v1&c3=on&r=b&up=&ta=line1%0D%0Aline2&s=o2&s2=Alpha+beta&sm=m1&sm=m3&bt=B");
    CHECK_STR(body_of(page, "f", 0, 0),
              "q=from+attr&pw=sec&h=hid&c1=v1&c3=on&r=b&up=&ta=line1%0D%0Aline2&s=o2&s2=Alpha+beta&sm=m1&sm=m3");
    /* ... and with the user's changes */
    {
        struct b_doc *d = parse(page);
        const struct b_node *f = by_id(d->root, "f");
        g_pick = 0;
        for (const struct b_node *o = by_id(d->root, "q"); o; o = o->next) if (o->tag == B_T_select) { g_pick = o->first->next->next; break; }
        struct b_form_state st = { 0, st_text, st_checked, st_option, 0 };
        char out[B_FORM_BODY_MAX];
        size_t n;
        CHECK(b_form_body(f, 0, &st, 0, 1, out, sizeof out, &n, 0, 0) == 0);
        CHECK_STR(out, "q=typed+text&pw=sec&h=hid&c2=on&c3=on&r=b&up=&ta=l1%0D%0Al2&s=o3&s2=Alpha+beta&sm=m1&sm=m3");
        CHECK(n == strlen(out));
        char tiny[10];
        CHECK(b_form_body(f, 0, &st, 0, 1, tiny, sizeof tiny, &n, 0, 0) == -1);
        b_doc_free(d);
    }
    CHECK_STR(body_of("<form id=f><input name=a value=1></form><form id=g><input name=b value=2></form>", "g", 0, 0), "b=2");
    CHECK_STR(body_of("<form id=f><select name=s><option value=a disabled>A<option value=b>B</select></form>", "f", 0, 0), "s=b");

    /* requests */
    {
        struct b_formreq rq;
        struct b_doc *d = parse("<form id=g action='/find?old=1#frag' method=GET><input name=q value='a b&c'><input type=submit id=s name=go value=Go>"
                                "<input type=submit id=p formmethod=post formaction=other.php formenctype='multipart/form-data' name=pp value=P></form>"
                                "<form id=h method=post><input name=x value=1></form><form id=f2><input name=w value=9></form><form id=i action=''><input name=y value=2></form>"
                                "<form id=j action='http://other.example/in?k=1' method=post><input name=z value=3></form>"
                                "<form id=k action='javascript:alert(1)'><input name=z></form><form id=l action='file:///etc/x'><input name=z value=1></form>");
        const struct b_node *g = by_id(d->root, "g");
        const char *base = "http://site.example/dir/page.html?x=1";
        CHECK(b_form_request(g, by_id(d->root, "s"), 0, base, 7, &rq) == 0);
        CHECK_STR(rq.url, "http://site.example/find?q=a+b%26c&go=Go");                    /* the old query is replaced, the fragment dropped */
        CHECK(!rq.post && rq.len == 0 && !rq.body[0]);
        CHECK(b_form_request(g, 0, 0, base, 7, &rq) == 0 && !strcmp(rq.url, "http://site.example/find?q=a+b%26c"));
        CHECK(b_form_request(g, by_id(d->root, "p"), 0, base, 7, &rq) == 0);
        CHECK(rq.post && !strcmp(rq.url, "http://site.example/dir/other.php") && !strncmp(rq.ctype, "multipart/form-data; boundary=----NTOSFormBoundary", 49));
        {
            const char *b = strstr(rq.ctype, "boundary=") + 9;
            char want[400];
            snprintf(want, sizeof want, "--%s\r\nContent-Disposition: form-data; name=\"q\"\r\n\r\na b&c\r\n--%s\r\nContent-Disposition: form-data; name=\"pp\"\r\n\r\nP\r\n--%s--\r\n", b, b, b);
            CHECK_STR(rq.body, want);
            CHECK(rq.len == strlen(want));
        }
        CHECK(b_form_request(by_id(d->root, "h"), 0, 0, base, 7, &rq) == 0);
        CHECK(rq.post && !strcmp(rq.url, "http://site.example/dir/page.html?x=1") && !strcmp(rq.body, "x=1"));   /* no action: the document; POST keeps its query */
        CHECK(b_form_request(by_id(d->root, "f2"), 0, 0, base, 7, &rq) == 0 && !rq.post && !strcmp(rq.url, "http://site.example/dir/page.html?w=9"));   /* no method: GET */
        CHECK(b_form_request(by_id(d->root, "i"), 0, 0, base, 7, &rq) == 0 && !strcmp(rq.url, "http://site.example/dir/page.html?y=2"));
        CHECK(b_form_request(by_id(d->root, "j"), 0, 0, base, 7, &rq) == 0 && rq.post && !strcmp(rq.url, "http://other.example/in?k=1")
              && !strcmp(rq.body, "z=3") && !strcmp(rq.ctype, "application/x-www-form-urlencoded") && rq.len == 3);
        CHECK(b_form_request(by_id(d->root, "k"), 0, 0, base, 7, &rq) == -1);               /* javascript: is not an action */
        CHECK(b_form_request(by_id(d->root, "l"), 0, 0, base, 7, &rq) == 0 && !strcmp(rq.url, "file:///etc/x?z=1"));
        b_doc_free(d);
    }
}
