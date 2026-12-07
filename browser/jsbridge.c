/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "jsbridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NODES 6000
#define JS_ID_BASE (1u << 24)                                   /* ids the script process may choose start here */
#define MAX_JS_NODES 20000                                      /* nodes scripts may create in one page */

struct buf { char *p; size_t n, cap; b_js_sink sink; void *user; };

static void flushb(struct buf *b) { if (b->n) b->sink(b->user, b->p, b->n); b->n = 0; }

static void put(struct buf *b, const char *s, size_t n, int esc)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        int bad = esc && (c <= 0x20 || c == '%' || c == 0x7F);
        if (b->n + 3 > b->cap) flushb(b);
        if (bad) { static const char hx[] = "0123456789abcdef"; b->p[b->n++] = '%'; b->p[b->n++] = hx[c >> 4]; b->p[b->n++] = hx[c & 15]; }
        else b->p[b->n++] = (char)c;
    }
}
static void puts_(struct buf *b, const char *s) { put(b, s, strlen(s), 0); }
static void putnum(struct buf *b, unsigned v) { char t[12]; int n = snprintf(t, sizeof t, "%u", v); put(b, t, (size_t)n, 0); }

static int send_node(struct buf *b, const struct b_node *n, unsigned parent, int *count)
{
    if (*count >= MAX_NODES) return 0;
    if (n->type == B_NODE_ELEMENT) {
        (*count)++;
        puts_(b, "e "); putnum(b, n->id); puts_(b, " "); putnum(b, parent); puts_(b, " "); put(b, n->name, strlen(n->name), 1);
        for (const struct b_attr *a = n->attrs; a; a = a->next) { puts_(b, " "); put(b, a->name, strlen(a->name), 1); puts_(b, " "); put(b, a->value, strlen(a->value), 1); }
        puts_(b, "\n");
        if (n->tag == B_T_script || n->tag == B_T_style) return 1;      /* no contents: the script process has no use for them */
    } else if (n->type == B_NODE_TEXT) {
        (*count)++;
        puts_(b, "t "); putnum(b, n->id); puts_(b, " "); putnum(b, parent); puts_(b, " "); put(b, n->text, n->len, 1); puts_(b, "\n");
        return 1;
    }
    for (const struct b_node *c = n->first; c; c = c->next) if (!c->synth) send_node(b, c, n->type == B_NODE_ELEMENT ? n->id : 0, count);        /* generated boxes are not the script's */
    return 1;
}

int b_js_send_dom(const struct b_doc *d, b_js_sink sink, void *user)
{
    char tmp[1024];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    int count = 0;
    send_node(&b, d->root, 0, &count);
    flushb(&b);
    return count;
}

static int is_js(const struct b_node *n)
{
    const char *t = b_attr(n, "type"), *l = b_attr(n, "language");
    if (t && *t) return b_streq_ci(t, "text/javascript") || b_streq_ci(t, "application/javascript") || b_streq_ci(t, "text/ecmascript");
    return !l || !*l || b_strneq_ci(l, "javascript", 10);
}

int b_js_scripts(const struct b_doc *d, const struct b_node **out, int max)
{
    int k = 0;
    const struct b_node *c = d->root;
    while (c && k < max) {
        if (c->type == B_NODE_ELEMENT && c->tag == B_T_script && is_js(c)) out[k++] = c;
        if (c->first) { c = c->first; continue; }
        while (c && !c->next) c = c->parent;
        if (!c) break;
        c = c->next;
    }
    return k;
}

void b_js_send_script(const struct b_node *n, const char *code, size_t len, b_js_sink sink, void *user)
{
    char tmp[1024];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    puts_(&b, "x "); putnum(&b, n->id); puts_(&b, " ");
    put(&b, code, len, 1);
    puts_(&b, "\n");
    flushb(&b);
}

/* ---- lines from the script process ---------------------------------------------------------------------------------- */
static void unesc(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && s[1] && s[2]) {
            int h = (s[1] <= '9' ? s[1] - '0' : (s[1] | 32) - 'a' + 10) * 16 + (s[2] <= '9' ? s[2] - '0' : (s[2] | 32) - 'a' + 10);
            *o++ = (char)h; s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static struct b_node *find(struct b_node *n, unsigned id)
{
    while (n) {
        if (n->id == id) return n;
        if (n->first) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (!n) break;
        n = n->next;
    }
    return 0;
}

static int set_data(struct b_doc *d, struct b_node *t, const char *v)    /* the text of a text node, in place when it fits */
{
    size_t n = strlen(v);
    if (t->tcap && n < t->tcap) { memcpy((char *)t->text, v, n + 1); t->len = (uint32_t)n; return 1; }
    size_t cap = n + 1 < 32 ? 32 : n + 1;
    char *p = b_alloc(&d->arena, cap);
    if (!p) return 0;
    memcpy(p, v, n + 1);
    t->text = p; t->len = (uint32_t)n; t->tcap = (uint32_t)cap;
    return 1;
}

static void link_child(struct b_node *p, struct b_node *c, struct b_node *before)
{
    c->parent = p;
    if (before) {
        c->next = before; c->prev = before->prev;
        if (before->prev) before->prev->next = c; else p->first = c;
        before->prev = c;
    } else {
        c->prev = p->last; c->next = 0;
        if (p->last) p->last->next = c; else p->first = c;
        p->last = c;
    }
}

static void unlink_node(struct b_node *c)
{
    struct b_node *p = c->parent;
    if (!p) return;
    if (c->prev) c->prev->next = c->next; else p->first = c->next;
    if (c->next) c->next->prev = c->prev; else p->last = c->prev;
    c->parent = c->next = c->prev = 0;
}

static struct b_node *new_text(struct b_doc *d, uint32_t id, const char *v)
{
    struct b_node *t = b_alloc(&d->arena, sizeof *t);
    if (!t) return 0;
    t->type = B_NODE_TEXT; t->name = "#text"; t->id = id;
    if (!set_data(d, t, v)) return 0;
    return t;
}

static int set_text(struct b_doc *d, struct b_node *e, const char *v, uint32_t tid)
{
    struct b_node *t = e->first;
    if (!(t && t->type == B_NODE_TEXT && !t->next)) {                   /* replace all children by one text node */
        t = new_text(d, tid ? tid : ++d->nnodes, "");
        if (!t) return 0;
        e->first = e->last = 0;
        link_child(e, t, 0);
    } else if (tid) t->id = tid;
    return set_data(d, t, v);
}

static int set_attr(struct b_doc *d, struct b_node *e, const char *name, const char *v)
{
    struct b_attr *a = e->attrs;
    while (a && strcmp(a->name, name)) a = a->next;
    size_t n = strlen(v);
    if (a && a->cap && n < a->cap) { memcpy((char *)a->value, v, n + 1); return 1; }
    size_t cap = n + 1 < 32 ? 32 : n + 1;
    if (cap > 0xFFFF) return 0;
    char *p = b_alloc(&d->arena, cap);
    if (!p) return 0;
    memcpy(p, v, n + 1);
    if (!a) {
        a = b_alloc(&d->arena, sizeof *a);
        if (!a) return 0;
        a->name = b_strdup(&d->arena, name);
        if (!a->name) return 0;
        a->next = e->attrs; e->attrs = a;
    }
    a->value = p; a->cap = (uint16_t)cap;
    return 1;
}

/* Elements and text the script creates are given ids by the script process (from 1<<24 up, so they never clash with ours); the
 * nodes the browser creates itself (innerHTML) take the next document-order id and are sent back to the process. */
static struct b_node *make_element(struct b_doc *d, uint32_t id, const char *name)
{
    struct b_node *e = b_alloc(&d->arena, sizeof *e);
    if (!e) return 0;
    e->type = B_NODE_ELEMENT; e->id = id;
    e->tag = (uint8_t)b_tag_by_name(name);
    e->name = e->tag != B_T_OTHER ? b_tag_name(e->tag) : b_strdup(&d->arena, name);
    return e->name ? e : 0;
}

static int copy_tree(struct b_doc *d, const struct b_node *src, struct b_node *parent)       /* a node of another document, deep */
{
    if (d->nnodes >= 60000) return 0;
    struct b_node *c;
    if (src->type == B_NODE_TEXT) {
        c = new_text(d, ++d->nnodes, src->text);
        if (!c) return 0;
        link_child(parent, c, 0);
        return 1;
    }
    if (src->type != B_NODE_ELEMENT) return 1;
    c = make_element(d, ++d->nnodes, src->name);
    if (!c) return 0;
    struct b_attr **pp = &c->attrs;
    for (const struct b_attr *a = src->attrs; a; a = a->next) {
        struct b_attr *na = b_alloc(&d->arena, sizeof *na);
        if (!na) return 0;
        na->name = b_strdup(&d->arena, a->name); na->value = b_strdup(&d->arena, a->value);
        if (!na->name || !na->value) return 0;
        *pp = na; pp = &na->next;
    }
    link_child(parent, c, 0);
    for (const struct b_node *k = src->first; k; k = k->next) if (!copy_tree(d, k, c)) return 0;
    return 1;
}

static int set_inner_html(struct b_doc *d, struct b_node *e, const char *html)
{
    struct b_doc *t = b_html_parse(d->arena.mem, (const uint8_t *)html, strlen(html), "utf-8", 4u << 20);
    if (!t) return 0;
    e->first = e->last = 0;
    int ok = 1;
    if (t->head) for (const struct b_node *k = t->head->first; ok && k; k = k->next) ok = copy_tree(d, k, e);
    if (t->body) for (const struct b_node *k = t->body->first; ok && k; k = k->next) ok = copy_tree(d, k, e);
    b_doc_free(t);
    return ok;
}

int b_js_send_children(const struct b_doc *d, unsigned id, b_js_sink sink, void *user)
{
    const struct b_node *e = find((struct b_node *)d->root, id);
    if (!e) return 0;
    char tmp[1024];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    int count = 0;
    for (const struct b_node *c = e->first; c; c = c->next) if (!c->synth) send_node(&b, c, e->id, &count);
    flushb(&b);
    return count;
}

static int tchar(int c) { return b_isalnum(c) || (c && strchr("!#$%&'*+.^_`|~-", c)); }

int b_js_ctype_ok(const char *ct)
{
    size_t n = strlen(ct);
    if (n == 0) return 1;
    if (n > 95) return 0;
    for (size_t i = 0; i < n; i++) if ((unsigned char)ct[i] < 0x20 || (unsigned char)ct[i] > 0x7E) return 0;
    size_t i = 0;
    while (tchar((unsigned char)ct[i])) i++;
    if (i == 0 || ct[i] != '/') return 0;
    size_t j = ++i;
    while (tchar((unsigned char)ct[i])) i++;
    if (i == j) return 0;
    return ct[i] == 0 || ct[i] == ';' || ct[i] == ' ';
}

void b_js_send_event(int kind, unsigned id, const char *text, b_js_sink sink, void *user)
{
    char tmp[1024];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    char k[2] = { (char)kind, 0 };
    puts_(&b, k); puts_(&b, " "); putnum(&b, id);
    if (text) { puts_(&b, " "); put(&b, text, strlen(text), 1); }
    puts_(&b, "\n");
    flushb(&b);
}

void b_js_send_key(int kind, unsigned id, const char *key, unsigned mods, b_js_sink sink, void *user)
{
    char tmp[1024];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    char k[2] = { (char)kind, 0 };
    puts_(&b, k); puts_(&b, " "); putnum(&b, id); puts_(&b, " ");
    put(&b, key, strlen(key), 1);
    puts_(&b, " "); putnum(&b, mods & 15);
    puts_(&b, "\n");
    flushb(&b);
}

void b_js_send_url(const char *url, b_js_sink sink, void *user)
{
    char tmp[1024];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    puts_(&b, "u ");
    put(&b, url, strlen(url), 1);
    puts_(&b, "\n");
    flushb(&b);
}

void b_js_send_cookies(const char *cookies, b_js_sink sink, void *user)
{
    char tmp[2048];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    puts_(&b, "o ");
    put(&b, cookies, strlen(cookies), 1);
    puts_(&b, "\n");
    flushb(&b);
}

static void nums(b_js_sink sink, void *user, char tag, const int *v, int n)
{
    char l[160];
    int k = 0;
    l[k++] = tag;
    for (int i = 0; i < n; i++) k += snprintf(l + k, sizeof l - (size_t)k, " %d", v[i]);
    l[k++] = '\n';
    sink(user, l, (size_t)k);
}

void b_js_send_box(unsigned id, int x, int y, int w, int h, b_js_sink sink, void *user)
{
    int v[5] = { (int)id, x, y, w, h };
    nums(sink, user, 'b', v, 5);
}

void b_js_send_view(int w, int h, int sx, int sy, int dw, int dh, b_js_sink sink, void *user)
{
    int v[6] = { w, h, sx, sy, dw, dh };
    nums(sink, user, 'v', v, 6);
}

void b_js_send_fetch(unsigned id, int status, const char *ctype, const char *body, size_t len, b_js_sink sink, void *user)
{
    char tmp[1024];
    struct buf b = { tmp, 0, sizeof tmp, sink, user };
    puts_(&b, "f "); putnum(&b, id); puts_(&b, " "); putnum(&b, (unsigned)status); puts_(&b, " ");
    put(&b, ctype, strlen(ctype), 1); puts_(&b, " ");
    put(&b, body, len, 1);
    puts_(&b, "\n");
    flushb(&b);
}

void b_js_hide_noscript(struct b_doc *d)
{
    for (struct b_node *n = d->root; n; ) {
        if (n->type == B_NODE_ELEMENT && n->tag == B_T_noscript) set_attr(d, n, "hidden", "");
        if (n->first) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (!n) break;
        n = n->next;
    }
}

static int insert_line(struct b_doc *d, char **tok, int n)             /* A parent before id tag [name value]... / S parent before id text */
{
    if (n < 5) return 0;
    uint32_t id = (uint32_t)strtoul(tok[3], 0, 10);
    if (id < JS_ID_BASE || d->js_nodes >= MAX_JS_NODES || find(d->root, id)) return 0;     /* own range only, no duplicates, bounded */
    struct b_node *p = find(d->root, (unsigned)strtoul(tok[1], 0, 10));
    if (!p || p->type != B_NODE_ELEMENT) return 0;
    unsigned bid = (unsigned)strtoul(tok[2], 0, 10);
    struct b_node *before = 0;
    if (bid) for (before = p->first; before && before->id != bid; ) before = before->next;
    struct b_node *c;
    if (tok[0][0] == 'S') c = new_text(d, id, tok[4]);
    else {
        c = make_element(d, id, tok[4]);
        for (int i = 5; c && i + 1 < n; i += 2) if (!set_attr(d, c, tok[i], tok[i + 1])) c = 0;
    }
    if (!c) return 0;
    link_child(p, c, before);
    d->js_nodes++;
    return 1;
}

int b_js_line(struct b_doc *d, char *line, struct b_js_msg *m)
{
    char *tok[40];
    int n = 0, maxt = line[0] == 'A' || line[0] == 'S' ? 40 : line[0] == 'F' ? 6 : 4;
    m->reply = 0;
    m->fetch[0] = 0;
    for (char *p = line; n < maxt; ) {                                     /* up to 4 tokens at single spaces (id, name, value) */
        tok[n++] = p;
        char *sp = strchr(p, ' ');
        if (!sp) break;
        *sp = 0; p = sp + 1;
    }
    for (int i = 0; i < n; i++) unesc(tok[i]);
    switch (tok[0][0]) {
    case 'a': case 'r': case 'T': {
        if (n < 3 && tok[0][0] != 'T') return B_JS_NONE;
        struct b_node *e = find(d->root, (unsigned)strtoul(n > 1 ? tok[1] : "0", 0, 10));
        if (!e) return B_JS_NONE;
        if (tok[0][0] == 'T' && e->type == B_NODE_TEXT) return set_data(d, e, n > 2 ? tok[2] : "") ? B_JS_CHANGED : B_JS_NONE;
        if (e->type != B_NODE_ELEMENT) return B_JS_NONE;
        if (tok[0][0] == 'T') {
            uint32_t tid = n > 3 ? (uint32_t)strtoul(tok[3], 0, 10) : 0;
            if (e == d->html) return B_JS_NONE;                             /* <html> keeps its head and body */
            if (tid && (tid < JS_ID_BASE || find(d->root, tid))) tid = 0;
            return set_text(d, e, n > 2 ? tok[2] : "", tid) ? B_JS_CHANGED : B_JS_NONE;
        }
        if (tok[0][0] == 'r') {
            for (struct b_attr **pp = &e->attrs; *pp; pp = &(*pp)->next) if (!strcmp((*pp)->name, tok[2])) { *pp = (*pp)->next; return B_JS_CHANGED; }
            return B_JS_NONE;
        }
        return set_attr(d, e, tok[2], n > 3 ? tok[3] : "") ? B_JS_CHANGED : B_JS_NONE;
    }
    case 'F':                                                           /* F id method url content-type body */
        if (n < 4) return B_JS_NONE;
        for (int i = 0; i < 5; i++) m->fetch[i] = i + 1 < n ? tok[i + 1] : "";
        return B_JS_FETCH;
    case 'A': case 'S': return insert_line(d, tok, n) ? B_JS_CHANGED : B_JS_NONE;
    case 'D': {
        struct b_node *e = n > 1 ? find(d->root, (unsigned)strtoul(tok[1], 0, 10)) : 0;
        if (!e || !e->parent || e == d->html || e == d->head || e == d->body) return B_JS_NONE;
        unlink_node(e);
        return B_JS_CHANGED;
    }
    case 'H': {
        struct b_node *e = n > 1 ? find(d->root, (unsigned)strtoul(tok[1], 0, 10)) : 0;
        if (!e || e->type != B_NODE_ELEMENT || e == d->html) return B_JS_NONE;
        if (!set_inner_html(d, e, n > 2 ? tok[2] : "")) return B_JS_NONE;
        m->reply = e->id;
        return B_JS_CHANGED;
    }
    case 'l': case 'E': {
        snprintf(m->text, sizeof m->text, "%s", n > 1 ? tok[1] : "");
        if (n > 2) { size_t l = strlen(m->text); snprintf(m->text + l, sizeof m->text - l, " %s", tok[2]); }
        return tok[0][0] == 'l' ? B_JS_LOG : B_JS_ERROR;
    }
    case 'h': m->flags = n > 1 ? atoi(tok[1]) : 1; return B_JS_HANDLER;
    case 'V': case 'C':
        if (n < 2) return B_JS_NONE;
        m->flags = tok[0][0]; m->fetch[0] = tok[1]; m->fetch[1] = n > 2 ? tok[2] : "";
        return B_JS_VALUE;
    case 'N':                                                           /* N mode url: 0 assign, 1 replace, 2 reload, 3 history delta */
        if (n < 2) return B_JS_NONE;
        m->flags = atoi(tok[1]); m->fetch[0] = n > 2 ? tok[2] : "";
        return B_JS_NAV;
    case 'P':                                                           /* P mode url seq: pushState (0) / replaceState (1) */
        if (n < 3) return B_JS_NONE;
        m->flags = atoi(tok[1]); m->fetch[0] = tok[2]; m->fetch[1] = n > 3 ? tok[3] : "0";
        return B_JS_PUSH;
    case 'W':                                                           /* W id: form.submit() */
        if (n < 2) return B_JS_NONE;
        m->fetch[0] = tok[1];
        return B_JS_FORM;
    case 'Y': if (n < 2) return B_JS_NONE; m->fetch[0] = tok[1]; return B_JS_WATCH;                 /* Y id: the script read this element's layout */
    case 'O': m->fetch[0] = n > 1 ? tok[1] : ""; return B_JS_COOKIE;                                /* O string: document.cookie = string */
    case 'Z': m->flags = n > 1 ? atoi(tok[1]) : 0; return B_JS_KEYA;                                /* Z n: key down answered, n = 1 cancelled */
    case 'R': return B_JS_READY;
    case '.': m->flags = n > 1 ? atoi(tok[1]) : 0; return B_JS_FLUSH;
    }
    return B_JS_NONE;
}
