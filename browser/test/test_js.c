/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../jsbridge.h"
#include "../css.h"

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
    {                                                                           /* generated ::before / ::after boxes are not part of the script's DOM */
        struct b_doc *g = parse("<body><div id=a>hi</div><p id=b>t</p><style>div::before{content:'GEN'}div::after,p::before{content:'GEN2'}</style></body>");
        struct b_styles gs;
        b_style_document(&gs, g, 400, 300, 0, 0, 0);
        struct sink x = { {0}, 0 };
        b_js_send_dom(g, collect, &x);
        CHECK(!strstr(x.out, "GEN") && !strstr(x.out, "before") && !strstr(x.out, "after"));
        struct b_node *ga = by_id(g->root, "a");
        CHECK(ga && ga->first && ga->first->synth == 1 && ga->last->synth == 2);                    /* but the style pass did build them */
        struct sink y = { {0}, 0 };
        b_js_send_children(g, ga->id, collect, &y);
        CHECK(!strstr(y.out, "GEN"));
        b_style_recompute(&gs);                                                                      /* a second pass does not add more */
        int k = 0;
        for (struct b_node *c = ga->first; c; c = c->next) k++;
        CHECK(k == 3);
        b_doc_free(g);
    }
    const struct b_node *sc[8];
    CHECK(b_js_scripts(d, sc, 8) == 3 && b_attr(sc[0], "src") == 0 && b_attr(sc[1], "src"));
    CHECK(sc[0]->first && sc[0]->first->type == B_NODE_TEXT && !strcmp(sc[0]->first->text, "var q=1;"));
    {
        struct sink x = { {0}, 0 };
        b_js_send_script(sc[0], "a b\n%", 5, collect, &x);
        CHECK(!strncmp(x.out, "x ", 2) && strstr(x.out, " a%20b%0a%25\n"));
    }

    struct b_js_msg m;
    memset(&m, 0, sizeof m);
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
    CHECK(line(d, "E Error:_a%0aN_0%25%19", &m) == B_JS_ERROR && !strcmp(m.text, "Error:_a\nN_0%\x19"));       /* what qjs now prints for a message with a newline, a % and a control byte */
    CHECK(line(d, "h", &m) == B_JS_HANDLER && line(d, "R", &m) == B_JS_READY);
    CHECK(line(d, ". 1", &m) == B_JS_FLUSH && m.flags == 1 && line(d, ". 0", &m) == B_JS_FLUSH && m.flags == 0);
    CHECK(line(d, "zzz", &m) == B_JS_NONE && line(d, "", &m) == B_JS_NONE);
    b_doc_free(d);

    /* DOM mutation: A (element), S (text), D (remove), H (innerHTML), T on a text node, <noscript> hiding */
    d = parse("<body><ul id=l><li id=x>1</li><li id=y>2</li></ul><div id=e></div><noscript><p>ns</p></noscript></body>");
    struct b_node *ul = by_id(d->root, "l"), *x = by_id(d->root, "x"), *y = by_id(d->root, "y"), *e = by_id(d->root, "e");
    snprintf(buf, sizeof buf, "A %u %u 16777217 li class z id new", ul->id, y->id);
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && ul->first == x && x->next->id == 16777217 && x->next->next == y && y->prev == x->next);
    CHECK(!strcmp(b_attr(x->next, "class"), "z") && !strcmp(b_attr(x->next, "id"), "new") && x->next->tag == B_T_li && x->next->parent == ul);
    snprintf(buf, sizeof buf, "S 16777217 0 16777218 hello%%20there");
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && x->next->first->type == B_NODE_TEXT && !strcmp(x->next->first->text, "hello there") && x->next->first->id == 16777218);
    snprintf(buf, sizeof buf, "A %u 0 16777219 my-tag", ul->id);                 /* unknown tag name is kept, appended last */
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && ul->last->id == 16777219 && !strcmp(ul->last->name, "my-tag") && ul->last->tag == B_T_OTHER);
    CHECK(line(d, "A 99999 0 16777220 p", &m) == B_JS_NONE && line(d, "A 1", &m) == B_JS_NONE);   /* unknown parent, short line */
    snprintf(buf, sizeof buf, "T 16777218 changed");                              /* a text node by its own id */
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && !strcmp(x->next->first->text, "changed"));
    snprintf(buf, sizeof buf, "D %u", x->next->id);
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && ul->first == x && x->next == y && y->prev == x);
    CHECK(line(d, "D 16777217", &m) == B_JS_NONE);                                /* already gone */
    snprintf(buf, sizeof buf, "D %u", d->body->id);
    CHECK(b_js_line(d, buf, &m) == B_JS_NONE && d->body->parent);                 /* the structure of the document stays */
    unsigned nn = d->nnodes;
    snprintf(buf, sizeof buf, "H %u <b>bold</b>%%20and%%20<i%%20title=t>it</i><my-el>", e->id);
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && m.reply == e->id && e->first && e->first->tag == B_T_b && e->first->id == nn + 1);
    CHECK(e->first->next->type == B_NODE_TEXT && !strcmp(e->first->next->text, " and ") && e->first->next->next->tag == B_T_i && !strcmp(b_attr(e->first->next->next, "title"), "t"));
    CHECK(!strcmp(e->last->name, "my-el") && e->last->tag == B_T_OTHER && e->last->parent == e);
    {
        struct sink r = { {0}, 0 };
        CHECK(b_js_send_children(d, e->id, collect, &r) >= 5 && strstr(r.out, "e ") == r.out && strstr(r.out, " b\n") && strstr(r.out, "bold") && strstr(r.out, " i title t\n"));
    }
    snprintf(buf, sizeof buf, "H %u", e->id);                                     /* empty: clears */
    CHECK(b_js_line(d, buf, &m) == B_JS_CHANGED && !e->first && !e->last);
    struct b_node *ns = by_id(d->root, "zz");
    CHECK(ns == 0);
    b_js_hide_noscript(d);
    {
        int hidden = 0;
        for (struct b_node *n = d->root; n; ) {
            if (n->type == B_NODE_ELEMENT && n->tag == B_T_noscript && b_attr(n, "hidden")) hidden++;
            if (n->first) { n = n->first; continue; }
            while (n && !n->next) n = n->parent;
            if (!n) break;
            n = n->next;
        }
        CHECK(hidden == 1);
    }
    /* content types a script may send */
    CHECK(b_js_ctype_ok("") && b_js_ctype_ok("text/plain") && b_js_ctype_ok("application/json; charset=utf-8") && b_js_ctype_ok("multipart/form-data; boundary=----x"));
    CHECK(!b_js_ctype_ok("text/plain\r\nCookie: x=1") && !b_js_ctype_ok("text/plain\n") && !b_js_ctype_ok("text/plain\r") && !b_js_ctype_ok("a/b\x01") && !b_js_ctype_ok("a/b\x7f"));
    CHECK(!b_js_ctype_ok("text") && !b_js_ctype_ok("/x") && !b_js_ctype_ok("text/") && !b_js_ctype_ok("te xt/plain") && !b_js_ctype_ok("text/plain\t"));
    {
        char big[200];
        memset(big, 'a', sizeof big); big[4] = '/'; big[96] = 0;
        CHECK(!b_js_ctype_ok(big));                                              /* 96 bytes */
        big[95] = 0;
        CHECK(b_js_ctype_ok(big));                                               /* 95 bytes */
    }
    {
        char l[300];
        struct b_js_msg fm;
        memset(&fm, 0, sizeof fm);
        snprintf(l, sizeof l, "F 7 POST /x text/plain%%0d%%0aCookie:%%20x=1 body");
        CHECK(b_js_line(d, l, &fm) == B_JS_FETCH && !b_js_ctype_ok(fm.fetch[3]) && !strcmp(fm.fetch[0], "7"));      /* the unescaped CR LF is what the check sees */
    }

    /* M4: navigation, pushState, form.submit, key and url lines */
    {
        struct b_js_msg nm;
        char nb[512];
#define LN(str, m) (snprintf(nb, sizeof nb, "%s", str), b_js_line(d, nb, m))
        memset(&nm, 0, sizeof nm);
        CHECK(LN("N 0 http://h/a%20b?x=1", &nm) == B_JS_NAV && nm.flags == 0 && !strcmp(nm.fetch[0], "http://h/a b?x=1"));
        CHECK(LN("N 2 ", &nm) == B_JS_NAV && nm.flags == 2 && !strcmp(nm.fetch[0], ""));
        CHECK(LN("N 3 -1", &nm) == B_JS_NAV && nm.flags == 3 && !strcmp(nm.fetch[0], "-1"));
        CHECK(LN("N", &nm) == B_JS_NONE);
        CHECK(LN("P 1 http://h/x#f 7", &nm) == B_JS_PUSH && nm.flags == 1 && !strcmp(nm.fetch[0], "http://h/x#f") && !strcmp(nm.fetch[1], "7"));
        CHECK(LN("P 0 /x", &nm) == B_JS_PUSH && !strcmp(nm.fetch[1], "0") && LN("P 0", &nm) == B_JS_NONE);
        CHECK(LN("W 12", &nm) == B_JS_FORM && !strcmp(nm.fetch[0], "12") && LN("W", &nm) == B_JS_NONE);
        CHECK(LN("h 16", &nm) == B_JS_HANDLER && nm.flags == 16);
        struct sink k = { {0}, 0 };
        b_js_send_key('K', 5, "a b", 6, collect, &k);
        CHECK(!strcmp(k.out, "K 5 a%20b 6\n"));
        k.n = 0; k.out[0] = 0;
        b_js_send_key('k', 0, "Enter", 255, collect, &k);
        CHECK(!strcmp(k.out, "k 0 Enter 15\n"));
        k.n = 0; k.out[0] = 0;
        b_js_send_url("http://h/a b?q=%", collect, &k);
        CHECK(!strcmp(k.out, "u http://h/a%20b?q=%25\n"));
        k.n = 0; k.out[0] = 0;
        b_js_send_cookies("a=1; b=x y", collect, &k);
        CHECK(!strcmp(k.out, "o a=1;%20b=x%20y\n"));
        k.n = 0; k.out[0] = 0;
        b_js_send_cookies("", collect, &k);
        CHECK(!strcmp(k.out, "o \n"));
        k.n = 0; k.out[0] = 0;
        b_js_send_box(4, 10, -20, 300, 40, collect, &k);
        CHECK(!strcmp(k.out, "b 4 10 -20 300 40\n"));
        k.n = 0; k.out[0] = 0;
        b_js_send_view(800, 600, 0, 120, 800, 2000, collect, &k);
        CHECK(!strcmp(k.out, "v 800 600 0 120 800 2000\n"));
        CHECK(LN("Y 12", &nm) == B_JS_WATCH && !strcmp(nm.fetch[0], "12") && LN("Y", &nm) == B_JS_NONE);
        CHECK(LN("O a=1;%20Path=/", &nm) == B_JS_COOKIE && !strcmp(nm.fetch[0], "a=1; Path=/"));
        CHECK(LN("Z 1", &nm) == B_JS_KEYA && nm.flags == 1 && LN("Z 0", &nm) == B_JS_KEYA && nm.flags == 0);
    #undef LN
    }

/* hardening: ids outside the script's range or already used, nodes capped, <html> not emptied */
    struct b_node *hf = d->html->first, *hl = d->html->last;
    CHECK(line(d, "A 1 0 5 p", &m) == B_JS_NONE);                                 /* below 1<<24: the browser's own range */
    snprintf(buf, sizeof buf, "A %u 0 %u p", ul->id, 16777219u);
    CHECK(line(d, buf, &m) == B_JS_NONE);                                         /* 16777219 exists (my-tag) */
    snprintf(buf, sizeof buf, "S %u 0 %u t", ul->id, x->id);
    CHECK(line(d, buf, &m) == B_JS_NONE);                                         /* a browser id again */
    snprintf(buf, sizeof buf, "H %u x", d->html->id);
    CHECK(line(d, buf, &m) == B_JS_NONE && d->html->first == hf && d->html->last == hl);
    snprintf(buf, sizeof buf, "T %u x", d->html->id);
    CHECK(line(d, buf, &m) == B_JS_NONE && d->html->first == hf);
    snprintf(buf, sizeof buf, "a %u lang en", d->html->id);                       /* attributes on <html> stay allowed */
    CHECK(line(d, buf, &m) == B_JS_CHANGED && !strcmp(b_attr(d->html, "lang"), "en"));
    snprintf(buf, sizeof buf, "H %u <p>x</p>", d->body->id);                      /* body keeps its place, only the children change */
    CHECK(line(d, buf, &m) == B_JS_CHANGED && d->html->last == hl && d->body->first && d->body->first->tag == B_T_p);
    for (unsigned i = 0; i < 25000; i++) {
        snprintf(buf, sizeof buf, "A %u 0 %u i", d->body->id, 20000000u + i);
        if (line(d, buf, &m) == B_JS_NONE) { CHECK(i == 20000 - 3 && d->js_nodes == 20000); break; }
        if (i == 24999) CHECK(!"the node cap held");
    }
    b_doc_free(d);
}
