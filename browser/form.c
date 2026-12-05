/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "form.h"
#include "url.h"
#include <string.h>

static const char *attr_or(const struct b_node *n, const char *name, const char *def)
{
    const char *v = b_attr(n, name);
    return v ? v : def;
}

int b_ctl_kind(const struct b_node *n)
{
    if (!n || n->type != B_NODE_ELEMENT) return B_CK_NONE;
    switch (n->tag) {
    case B_T_textarea: return B_CK_AREA;
    case B_T_select: return B_CK_SELECT;
    case B_T_summary: {                                              /* the first <summary> of a <details> is a tab stop that toggles it */
        const struct b_node *p = n->parent, *c = p ? p->first : 0;
        while (c && c->tag != B_T_summary) c = c->next;
        return p && p->tag == B_T_details && c == n ? B_CK_SUMMARY : B_CK_NONE;
    }
    case B_T_button: {
        const char *t = b_attr(n, "type");
        if (t && b_streq_ci(t, "reset")) return B_CK_RESET;
        if (t && b_streq_ci(t, "button")) return B_CK_BUTTON;
        return B_CK_SUBMIT;
    }
    case B_T_input: {
        const char *t = attr_or(n, "type", "text");
        if (b_streq_ci(t, "hidden")) return B_CK_HIDDEN;
        if (b_streq_ci(t, "password")) return B_CK_PASSWORD;
        if (b_streq_ci(t, "checkbox")) return B_CK_CHECK;
        if (b_streq_ci(t, "radio")) return B_CK_RADIO;
        if (b_streq_ci(t, "submit") || b_streq_ci(t, "image")) return B_CK_SUBMIT;
        if (b_streq_ci(t, "reset")) return B_CK_RESET;
        if (b_streq_ci(t, "button")) return B_CK_BUTTON;
        if (b_streq_ci(t, "file") || b_streq_ci(t, "range") || b_streq_ci(t, "color")) return B_CK_OTHER;
        return B_CK_TEXT;
    }
    }
    return B_CK_NONE;
}

const struct b_node *b_form_owner(const struct b_node *ctl)
{
    for (const struct b_node *p = ctl ? ctl->parent : 0; p; p = p->parent)
        if (p->type == B_NODE_ELEMENT && p->tag == B_T_form) return p;
    return 0;
}

int b_ctl_disabled(const struct b_node *n)
{
    if (b_attr(n, "disabled")) return 1;
    for (const struct b_node *p = n->parent; p; p = p->parent) {
        if (p->type != B_NODE_ELEMENT) continue;
        if (p->tag == B_T_fieldset && b_attr(p, "disabled")) return 1;
        if (p->tag == B_T_form) break;
    }
    return 0;
}

/* ---- encoding ---------------------------------------------------------------------------------------------------- */
size_t b_urlencode(const char *s, size_t n, char *out, size_t cap)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (b_isalnum(c) || c == '*' || c == '-' || c == '.' || c == '_') {
            if (o + 2 > cap) return (size_t)-1;
            out[o++] = (char)c;
        } else if (c == ' ') {
            if (o + 2 > cap) return (size_t)-1;
            out[o++] = '+';
        } else {
            int crlf = 0;
            if (c == '\r') { if (i + 1 < n && s[i + 1] == '\n') i++; crlf = 1; }
            else if (c == '\n') crlf = 1;
            if (crlf) {
                if (o + 7 > cap) return (size_t)-1;
                memcpy(out + o, "%0D%0A", 6); o += 6;
            } else {
                if (o + 4 > cap) return (size_t)-1;
                out[o++] = '%'; out[o++] = HEX[c >> 4]; out[o++] = HEX[c & 15];
            }
        }
    }
    if (o + 1 > cap) return (size_t)-1;
    out[o] = 0;
    return o;
}

/* ---- entry list -------------------------------------------------------------------------------------------------- */
struct sink { char *out; size_t cap, n; int multipart; const char *boundary; int overflow, count; };

static void put(struct sink *k, const char *s, size_t n)
{
    if (k->n + n + 1 > k->cap) { k->overflow = 1; return; }
    memcpy(k->out + k->n, s, n);
    k->n += n;
    k->out[k->n] = 0;
}
static void puts_(struct sink *k, const char *s) { put(k, s, strlen(s)); }

static void put_crlf_text(struct sink *k, const char *v, size_t n)           /* multipart values: newlines as CRLF */
{
    for (size_t i = 0; i < n; i++) {
        if (v[i] == '\r') { if (i + 1 < n && v[i + 1] == '\n') i++; put(k, "\r\n", 2); }
        else if (v[i] == '\n') put(k, "\r\n", 2);
        else put(k, v + i, 1);
    }
}

static void entry(struct sink *k, const char *name, const char *v, size_t vn)
{
    if (k->overflow) return;
    if (!k->multipart) {
        char tmp[B_FORM_BODY_MAX / 2];
        if (k->count) put(k, "&", 1);
        size_t l = b_urlencode(name, strlen(name), tmp, sizeof tmp);
        if (l == (size_t)-1) { k->overflow = 1; return; }
        put(k, tmp, l);
        put(k, "=", 1);
        l = b_urlencode(v, vn, tmp, sizeof tmp);
        if (l == (size_t)-1) { k->overflow = 1; return; }
        put(k, tmp, l);
    } else {
        puts_(k, "--"); puts_(k, k->boundary);
        puts_(k, "\r\nContent-Disposition: form-data; name=\"");
        for (const char *p = name; *p; p++) {                             /* quotes and newlines in names are percent-escaped */
            if (*p == '"') puts_(k, "%22"); else if (*p == '\r') puts_(k, "%0D"); else if (*p == '\n') puts_(k, "%0A"); else put(k, p, 1);
        }
        puts_(k, "\"\r\n\r\n");
        put_crlf_text(k, v, vn);
        puts_(k, "\r\n");
    }
    k->count++;
}

/* text of an <option>: its value attribute, else its text with white space collapsed */
static size_t option_value(const struct b_node *o, char *buf, size_t cap, const char **out)
{
    const char *v = b_attr(o, "value");
    if (v) { *out = v; return strlen(v); }
    char t[512];
    size_t n = b_text_content(o, t, sizeof t), k = 0;
    int sp = 1;
    for (size_t i = 0; i < n && k + 1 < cap; i++) {
        if (b_isspace((unsigned char)t[i])) { if (!sp) buf[k++] = ' '; sp = 1; } else { buf[k++] = t[i]; sp = 0; }
    }
    while (k && buf[k - 1] == ' ') k--;
    buf[k] = 0;
    *out = buf;
    return k;
}

static void select_entries(struct sink *k, const struct b_node *sel, const char *name, const struct b_form_state *st)
{
    const struct b_node *pick = st && st->option ? st->option(st->user, sel) : 0, *first = 0;
    int multi = b_attr(sel, "multiple") != 0, any = 0;
    char buf[512];
    const char *v;
    for (const struct b_node *o = sel->first; o; o = o->next) {
        const struct b_node *cand = o->tag == B_T_optgroup ? o->first : o;
        for (; cand; cand = o->tag == B_T_optgroup ? cand->next : 0) {
            if (cand->type != B_NODE_ELEMENT || cand->tag != B_T_option || b_attr(cand, "disabled")) continue;
            if (!first) first = cand;
            int on = pick ? cand == pick : b_attr(cand, "selected") != 0;
            if (on && (multi || !any)) { size_t n = option_value(cand, buf, sizeof buf, &v); entry(k, name, v, n); any = 1; }
        }
    }
    if (!any && !multi && first && !pick) { size_t n = option_value(first, buf, sizeof buf, &v); entry(k, name, v, n); }
}

static void collect(struct sink *k, const struct b_node *form, const struct b_node *n, const struct b_node *submitter, const struct b_form_state *st, int depth)
{
    if (depth > 200) return;
    for (const struct b_node *c = n->first; c; c = c->next) {
        if (c->type != B_NODE_ELEMENT) continue;
        int kind = b_ctl_kind(c);
        const char *name = b_attr(c, "name");
        if (kind != B_CK_NONE && name && *name && !b_ctl_disabled(c) && b_form_owner(c) == form) {
            const char *v;
            size_t vn;
            switch (kind) {
            case B_CK_TEXT: case B_CK_PASSWORD: case B_CK_HIDDEN:
                if (st && st->text && kind != B_CK_HIDDEN && st->text(st->user, c, &v, &vn)) entry(k, name, v, vn);
                else { v = attr_or(c, "value", ""); entry(k, name, v, strlen(v)); }
                break;
            case B_CK_AREA:
                if (st && st->text && st->text(st->user, c, &v, &vn)) entry(k, name, v, vn);
                else { char t[2048]; vn = b_text_content(c, t, sizeof t); entry(k, name, t, vn); }
                break;
            case B_CK_CHECK: case B_CK_RADIO: {
                int on = st && st->checked ? st->checked(st->user, c) : -1;
                if (on < 0) on = b_attr(c, "checked") != 0;
                if (on) { v = attr_or(c, "value", "on"); entry(k, name, v, strlen(v)); }
                break;
            }
            case B_CK_SELECT: select_entries(k, c, name, st); break;
            case B_CK_SUBMIT:
                if (c == submitter) {
                    const char *t = b_attr(c, "type");
                    if (c->tag == B_T_input && t && b_streq_ci(t, "image")) {            /* image buttons send their click position (we send 0,0) */
                        char nx[128], ny[128];
                        size_t l = strlen(name);
                        if (l + 3 < sizeof nx) { memcpy(nx, name, l); strcpy(nx + l, ".x"); memcpy(ny, name, l); strcpy(ny + l, ".y"); entry(k, nx, "0", 1); entry(k, ny, "0", 1); }
                    } else {
                        v = attr_or(c, "value", c->tag == B_T_input ? "Submit" : "");
                        entry(k, name, v, strlen(v));
                    }
                }
                break;
            default: break;
            }
        }
        if (c->tag != B_T_select && c->tag != B_T_textarea) collect(k, form, c, submitter, st, depth + 1);
    }
}

int b_form_body(const struct b_node *form, const struct b_node *submitter, const struct b_form_state *st, int multipart,
                uint32_t seed, char *out, size_t cap, size_t *len, char *ctype, size_t ctype_cap)
{
    static const char HEX[] = "0123456789abcdef";
    char boundary[48];
    strcpy(boundary, "----NTOSFormBoundary");
    for (int i = 0; i < 12; i++) { boundary[20 + i] = HEX[(seed >> ((i % 8) * 4)) & 15]; seed = seed * 1664525u + 1013904223u; }
    boundary[32] = 0;
    struct sink k = { out, cap, 0, multipart, boundary, 0, 0 };
    if (cap) out[0] = 0;
    collect(&k, form, form, submitter, st, 0);
    if (multipart) { puts_(&k, "--"); puts_(&k, boundary); puts_(&k, "--\r\n"); }
    if (k.overflow) return -1;
    *len = k.n;
    if (ctype && ctype_cap) {
        if (multipart) { size_t pl = strlen("multipart/form-data; boundary="), bl = strlen(boundary); if (pl + bl + 1 > ctype_cap) return -1; memcpy(ctype, "multipart/form-data; boundary=", pl); strcpy(ctype + pl, boundary); }
        else { const char *u = "application/x-www-form-urlencoded"; if (strlen(u) + 1 > ctype_cap) return -1; strcpy(ctype, u); }
    }
    return 0;
}

int b_form_request(const struct b_node *form, const struct b_node *submitter, const struct b_form_state *st, const char *base_url,
                   uint32_t seed, struct b_formreq *rq)
{
    memset(rq, 0, sizeof *rq);
    const char *action = 0, *method = 0, *enctype = 0;
    if (submitter) { action = b_attr(submitter, "formaction"); method = b_attr(submitter, "formmethod"); enctype = b_attr(submitter, "formenctype"); }
    if (!action) action = b_attr(form, "action");
    if (!method) method = b_attr(form, "method");
    if (!enctype) enctype = b_attr(form, "enctype");
    char target[B_FORM_URL_MAX];
    if (!action || !*action) { if (strlen(base_url) >= sizeof target) return -1; strcpy(target, base_url); }       /* the document itself */
    else if (b_url_resolve(base_url, action, target, sizeof target) != 0) return -1;
    b_url_strip_fragment(target);
    if (!b_url_is_http(target) && !b_url_is_file(target)) return -1;
    rq->post = method && b_streq_ci(method, "post");
    int multipart = rq->post && enctype && b_streq_ci(enctype, "multipart/form-data");
    size_t n;
    if (b_form_body(form, submitter, st, multipart, seed, rq->body, sizeof rq->body, &n, rq->ctype, sizeof rq->ctype) != 0) return -1;
    rq->len = n;
    if (rq->post) {
        strcpy(rq->url, target);
    } else {                                                           /* GET: the query is replaced by the form data */
        char *q = strchr(target, '?');
        if (q) *q = 0;
        if (strlen(target) + 1 + n + 1 > sizeof rq->url) return -1;
        strcpy(rq->url, target);
        strcat(rq->url, "?");
        strcat(rq->url, rq->body);
        rq->body[0] = 0; rq->len = 0; rq->ctype[0] = 0;
    }
    return 0;
}
