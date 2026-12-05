/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "jsbridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NODES 6000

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
    for (const struct b_node *c = n->first; c; c = c->next) send_node(b, c, n->type == B_NODE_ELEMENT ? n->id : 0, count);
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

static int set_text(struct b_doc *d, struct b_node *e, const char *v)
{
    size_t n = strlen(v);
    struct b_node *t = e->first;
    if (!(t && t->type == B_NODE_TEXT && !t->next)) {                   /* replace all children by one text node */
        t = b_alloc(&d->arena, sizeof *t);
        if (!t) return 0;
        t->type = B_NODE_TEXT; t->name = "#text"; t->parent = e; t->id = ++d->nnodes;
        e->first = e->last = t;
    }
    if (t->tcap && n < t->tcap) { memcpy((char *)t->text, v, n + 1); t->len = (uint32_t)n; return 1; }
    size_t cap = n + 1 < 32 ? 32 : n + 1;
    char *p = b_alloc(&d->arena, cap);
    if (!p) return 0;
    memcpy(p, v, n + 1);
    t->text = p; t->len = (uint32_t)n; t->tcap = (uint32_t)cap;
    return 1;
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

int b_js_line(struct b_doc *d, char *line, struct b_js_msg *m)
{
    char *tok[4];
    int n = 0;
    for (char *p = line; n < 4; ) {                                     /* up to 4 tokens at single spaces (id, name, value) */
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
        if (!e || e->type != B_NODE_ELEMENT) return B_JS_NONE;
        if (tok[0][0] == 'T') return set_text(d, e, n > 2 ? tok[2] : "") ? B_JS_CHANGED : B_JS_NONE;
        if (tok[0][0] == 'r') {
            for (struct b_attr **pp = &e->attrs; *pp; pp = &(*pp)->next) if (!strcmp((*pp)->name, tok[2])) { *pp = (*pp)->next; return B_JS_CHANGED; }
            return B_JS_NONE;
        }
        return set_attr(d, e, tok[2], n > 3 ? tok[3] : "") ? B_JS_CHANGED : B_JS_NONE;
    }
    case 'l': case 'E': {
        snprintf(m->text, sizeof m->text, "%s", n > 1 ? tok[1] : "");
        if (n > 2) { size_t l = strlen(m->text); snprintf(m->text + l, sizeof m->text - l, " %s", tok[2]); }
        return tok[0][0] == 'l' ? B_JS_LOG : B_JS_ERROR;
    }
    case 'h': return B_JS_HANDLER;
    case 'R': return B_JS_READY;
    case '.': m->flags = n > 1 ? atoi(tok[1]) : 0; return B_JS_FLUSH;
    }
    return B_JS_NONE;
}
