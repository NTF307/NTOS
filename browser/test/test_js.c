/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../jsbridge.h"

static struct b_doc *parse(const char *html) { return b_html_parse(&bt_mem, (const uint8_t *)html, strlen(html), 0, 0); }

struct sink { char out[4096]; size_t n; };
static void collect(void *u, const char *l, size_t n) { struct sink *s = u; if (s->n + n < sizeof s->out) { memcpy(s->out + s->n, l, n); s->n += n; s->out[s->n] = 0; } }

static struct b_node *by_id(struct b_node *n, const char *id)
{
    for (; n; n = n->next) {
        const char *v = n->type == B_NODE_ELEMENT ? b_attr(n, "id") : 0;
        if (v && !strcmp(v, id)) return n;
        struct b_node *r = n->first ? by_id(n->first, id) : 0;
        if (r) return r;
    }
    return 0;
}

static int line(struct b_doc *d, const char *s, struct b_js_msg *m)
{
    char t[512];
    snprintf(t, sizeof t, "%s", s);
    return b_js_line(d, t, m);
}

void test_js(void)
{
    struct b_doc *d = parse("<body><div id=a class='x y'>hi there<script>var q=1;</script></div><p id=b>t</p>"
                            "<script src=app.js></script><script type=module>m</script><script type=text/javascript>1</script></body>");
    struct sink s = { {0}, 0 };
    int n = b_js_send_dom(d, collect, &s);
    CHECK(n >= 8 && strstr(s.out, "e 1 0 html") == s.out);
    CHECK(strstr(s.out, " div id a class x%20y\n") && strstr(s.out, " hi%20there\n"));
    CHECK(!strstr(s.out, "var%20q"));                                           /* script contents are not sent */
    const struct b_node *sc[8];
    CHECK(b_js_scripts(d, sc, 8) == 3 && b_attr(sc[0], "src") == 0 && b_attr(sc[1], "src"));
    CHECK(sc[0]->first && sc[0]->first->type == B_NODE_TEXT && !strcmp(sc[0]->first->text, "var q=1;"));
    {
        struct sink x = { {0}, 0 };
        b_js_send_script(sc[0], "a b\n%", 5, collect, &x);
        CHECK(!strncmp(x.out, "x ", 2) && strstr(x.out, " a%20b%0a%25\n"));
    }

    struct b_js_msg m = { {0}, 0 };
    struct b_node *a = by_id(d->root, "a"), *p = by_id(d->root, "b");
    char buf[64];
    snprintf(buf, sizeof buf, "a %u class x%%20z", a->id);
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && !strcmp(b_attr(a, "class"), "x z"));
    for (int i = 0; i < 50; i++) {                                              /* repeated changes reuse the storage */
        snprintf(buf, sizeof buf, "a %u class c%d", a->id, i);
        CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED);
    }
    CHECK(!strcmp(b_attr(a, "class"), "c49"));
    size_t before = d->arena.total;
    for (int i = 0; i < 200; i++) { snprintf(buf, sizeof buf, "a %u style left:%dpx", a->id, i); b_js_line(d, buf, &m); }
    size_t grown = d->arena.total - before;
    CHECK(!strcmp(b_attr(a, "style"), "left:199px") && grown < 4096);           /* new attribute once, then in place */
    snprintf(buf, sizeof buf, "a %u data-long %s", a->id, "0123456789abcdef0123456789abcdef0123456789");
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && strlen(b_attr(a, "data-long")) == 42);
    snprintf(buf, sizeof buf, "r %u class", a->id);
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && b_attr(a, "class") == 0 && b_attr(a, "style"));
    snprintf(buf, sizeof buf, "r %u nothere", a->id);
    CHECK(line(d, buf, &m) == B_JS_NONE);
    snprintf(buf, sizeof buf, "T %u new%%20text", p->id);
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && p->first && p->first->type == B_NODE_TEXT && !strcmp(p->first->text, "new text") && p->first->len == 8);
    snprintf(buf, sizeof buf, "T %u x", a->id);                                  /* several children: replaced by one text node */
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && a->first && !a->first->next && !strcmp(a->first->text, "x"));
    CHECK(line(d, "a 99999 class z", &m) == B_JS_NONE);                          /* unknown node */
    CHECK(line(d, "l hello%20world", &m) == B_JS_LOG && !strcmp(m.text, "hello world"));
    CHECK(line(d, "E boom", &m) == B_JS_ERROR && !strcmp(m.text, "boom"));
    CHECK(line(d, "h", &m) == B_JS_HANDLER && line(d, "R", &m) == B_JS_READY);
    CHECK(line(d, ". 1", &m) == B_JS_FLUSH && m.flags == 1 && line(d, ". 0", &m) == B_JS_FLUSH && m.flags == 0);
    CHECK(line(d, "zzz", &m) == B_JS_NONE && line(d, "", &m) == B_JS_NONE);
    b_doc_free(d);
}
