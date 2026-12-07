/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Form controls of the page in the browser window. The page is laid out (and painted) as plain boxes; this file keeps the live
 * state of each control (typed text in a textedit, ticked boxes, the picked option), draws it over the boxes, routes the mouse
 * and keys to the focused control, and turns a submit into a request (browser/form.c). Control colours come from the theme. */
#include <stdio.h>
#include <string.h>
#include "browser_priv.h"

#define MAXCTL 128
#define POP_ROWS 8
#define MAXOPT 256
#define D_FILE_PICK 7102                       /* the system file dialog of an <input type=file> */

struct field {
    const struct b_node *node;
    uint8_t kind, checked, number, changed;      /* changed: typed since the last "change" event of the page script */
    int maxlen;
    const struct b_node *opt;               /* select: the option the user picked (NULL = the document's choice) */
    struct textedit te;
    char path[400];                         /* file input: the file the user picked ("" = none) */
    uint8_t *data; size_t dlen;             /* file input: its contents, loaded only while a submission is built */
};

struct bf {
    struct b_ctlbox cb[MAXCTL];
    int ncb;
    struct field f[MAXCTL];
    int nf;
    const struct b_node *cur;               /* focused control */
    int pressed;                            /* button under the mouse button (index into cb) or -1 */
    int drag;                               /* a text field is being dragged in */
    const struct b_node *popup;             /* open <select> */
    int popup_hot, popup_top;
    char find[24]; int find_n; uint64_t find_at;   /* type-to-find in the open popup */
    const struct b_node *pick;              /* the file input whose dialog is open */
    char lastdir[256];                      /* where the file dialog opens next */
};

static struct bf *BF(const struct app *a) { return B(a)->bf; }

static int is_text(int k) { return k == B_CK_TEXT || k == B_CK_PASSWORD || k == B_CK_AREA; }
static int is_button(int k) { return k == B_CK_SUBMIT || k == B_CK_RESET || k == B_CK_BUTTON; }

/* ---- events for the page's scripts (only while its script process wants them: b->js_mask) ------------------------------------ */
static void js_emit(struct app *a, int kind, uint32_t id, const char *text)
{
    struct br *b = B(a);
    if ((b->js_mask & 2) && br_backend->event) br_backend->event(br_backend->ctx, kind, id, text);
}

static void sel_value(const struct field *fl, char *buf, size_t cap);
static struct field *find_field(struct bf *f, const struct b_node *n);
static void set_checked_q(struct app *a, struct field *fl, int on);

static void notify(struct app *a, struct field *fl, int kind)                 /* kind 'i' (input) or 'g' (change) */
{
    if (!(B(a)->js_mask & 2)) return;
    static char big[16384];
    if (is_text(fl->kind)) {
        size_t n = 0;
        const char *t = te_flatten(&fl->te, &n);
        if (n >= sizeof big) n = sizeof big - 1;
        if (t && n) memcpy(big, t, n);
        big[n] = 0;
        js_emit(a, kind, fl->node->id, big);
    } else if (fl->kind == B_CK_CHECK || fl->kind == B_CK_RADIO) js_emit(a, 'g', fl->node->id, fl->checked ? "1" : "0");
    else if (fl->kind == B_CK_SELECT) { sel_value(fl, big, 512); js_emit(a, 'g', fl->node->id, big); }
    else if (fl->kind == B_CK_FILE) {                                          /* the script sees C:\\fakepath\\name, never the folder */
        const char *base = fl->path;
        for (const char *p = fl->path; *p; p++) if (*p == '/') base = p + 1;
        if (fl->path[0]) snprintf(big, sizeof big, "C:\\fakepath\\%s", base); else big[0] = 0;
        js_emit(a, 'g', fl->node->id, big);
    }
}

static void flush_change(struct app *a)                                        /* the focused field loses focus: its "change" event */
{
    struct bf *f = BF(a);
    struct field *fl = f && f->cur ? find_field(f, f->cur) : 0;
    if (fl && fl->changed) { fl->changed = 0; notify(a, fl, 'g'); }
}

/* ---- options of a <select> ----------------------------------------------------------------------------------------- */
static int options_of(const struct b_node *sel, const struct b_node **out, int max)
{
    int n = 0;
    for (const struct b_node *o = sel->first; o; o = o->next) {
        const struct b_node *c = o->tag == B_T_optgroup ? o->first : o;
        for (; c; c = o->tag == B_T_optgroup ? c->next : 0)
            if (c->type == B_NODE_ELEMENT && c->tag == B_T_option && n < max) out[n++] = c;
    }
    return n;
}

static const struct b_node *chosen(const struct field *f)
{
    const struct b_node *o[MAXOPT];
    int n = options_of(f->node, o, MAXOPT);
    if (f->opt) return f->opt;
    for (int i = 0; i < n; i++) if (b_attr(o[i], "selected")) return o[i];
    return n ? o[0] : 0;
}

static void option_label(const struct b_node *o, char *buf, size_t cap)
{
    char t[256];
    size_t n = b_text_content(o, t, sizeof t), k = 0;
    int sp = 1;
    for (size_t i = 0; i < n && k + 1 < cap; i++) {
        if (b_isspace((unsigned char)t[i])) { if (!sp) buf[k++] = ' '; sp = 1; } else { buf[k++] = t[i]; sp = 0; }
    }
    while (k && buf[k - 1] == ' ') k--;
    buf[k] = 0;
}

/* ---- fields -------------------------------------------------------------------------------------------------------- */
static void sel_value(const struct field *fl, char *buf, size_t cap)          /* the value of the chosen option: its value attribute, else its label */
{
    const struct b_node *o = chosen(fl);
    const char *v = o ? b_attr(o, "value") : 0;
    if (v) snprintf(buf, cap, "%s", v);
    else if (o) option_label(o, buf, cap);
    else buf[0] = 0;
}

static struct field *find_field(struct bf *f, const struct b_node *n)
{
    for (int i = 0; i < f->nf; i++) if (f->f[i].node == n) return &f->f[i];
    return 0;
}

static void load_defaults(struct app *a, struct field *fl)
{
    const struct b_node *n = fl->node;
    if (fl->kind == B_CK_CHECK || fl->kind == B_CK_RADIO) { fl->checked = b_attr(n, "checked") != 0; return; }
    if (fl->kind == B_CK_FILE) { fl->path[0] = 0; return; }
    if (fl->kind == B_CK_AREA) {
        char t[4096];
        size_t k = b_text_content(n, t, sizeof t);
        te_set_text(&fl->te, t, k);
    } else if (fl->kind == B_CK_TEXT || fl->kind == B_CK_PASSWORD) {
        const char *v = b_attr(n, "value");
        te_set_text(&fl->te, v ? v : "", v ? strlen(v) : 0);
    }
    (void)a;
}

static struct field *get_field(struct app *a, const struct b_node *n)
{
    struct bf *f = BF(a);
    struct field *fl = find_field(f, n);
    if (fl) return fl;
    if (f->nf >= MAXCTL) return 0;
    int kind = b_ctl_kind(n);
    if (kind == B_CK_NONE || kind == B_CK_HIDDEN || kind == B_CK_OTHER || kind == B_CK_SUMMARY) return 0;
    fl = &f->f[f->nf++];
    memset(fl, 0, sizeof *fl);
    fl->node = n; fl->kind = (uint8_t)kind;
    const char *t = n->tag == B_T_input ? b_attr(n, "type") : 0;
    fl->number = t && b_streq_ci(t, "number");
    const char *ml = b_attr(n, "maxlength");
    fl->maxlen = ml ? 0 : 0;
    if (ml) { int v = 0; for (; *ml >= '0' && *ml <= '9'; ml++) v = v * 10 + (*ml - '0'); fl->maxlen = v; }
    if (is_text(kind)) {
        te_init(&fl->te, te_ra, a, a->env->clip, kind == B_CK_AREA ? TE_WRAP : TE_SINGLE);
        if (b_attr(n, "readonly")) te_set_flags(&fl->te, (kind == B_CK_AREA ? TE_WRAP : TE_SINGLE) | TE_READONLY);
    }
    load_defaults(a, fl);
    return fl;
}

static void free_fields(struct app *a)
{
    struct bf *f = BF(a);
    if (!f) return;
    for (int i = 0; i < f->nf; i++) if (is_text(f->f[i].kind)) te_free(&f->f[i].te);
    f->nf = 0;
}

static struct bf *ensure(struct app *a)
{
    struct br *b = B(a);
    if (!b->bf) {
        b->bf = app_alloc(a, sizeof *b->bf);
        if (b->bf) { memset(b->bf, 0, sizeof *b->bf); b->bf->pressed = -1; }
    }
    return b->bf;
}

void bf_free(struct app *a)
{
    struct br *b = B(a);
    free_fields(a);
    if (b->bf) { app_free(a, b->bf); b->bf = 0; }
}

void bf_new_doc(struct app *a)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    if (!f) return;
    free_fields(a);
    f->cur = 0; f->popup = 0; f->pressed = -1; f->drag = 0; f->ncb = 0; f->pick = 0;
    if (b->focus == F_CTL) b->focus = F_PAGE;
}

void bf_layout(struct app *a)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    if (!b->lay) { if (f) f->ncb = 0; return; }
    f = ensure(a);
    if (!f) return;
    f->ncb = b_layout_controls(b->lay, f->cb, MAXCTL);
    int keep = 0;
    for (int i = 0; i < f->ncb; i++) if (f->cb[i].node == f->cur) keep = 1;
    if (!keep) { f->cur = 0; f->popup = 0; if (b->focus == F_CTL) b->focus = F_PAGE; }
}

uint32_t bf_cur_id(const struct app *a) { return BF(a) && BF(a)->cur ? BF(a)->cur->id : 0; }

int bf_has_controls(const struct app *a) { return BF(a) && BF(a)->ncb > 0; }

void bf_blur(struct app *a)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    if (!f) return;
    flush_change(a);
    f->cur = 0; f->popup = 0; f->drag = 0;
    if (b->focus == F_CTL) b->focus = F_PAGE;
    app_invalidate(a);
}

static int cb_index(const struct bf *f, const struct b_node *n)
{
    for (int i = 0; i < f->ncb; i++) if (f->cb[i].node == n) return i;
    return -1;
}

static void focus_node(struct app *a, const struct b_node *n)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    if (f->cur && f->cur != n) flush_change(a);
    b->focus = F_CTL;
    f->cur = n;
    if (f->popup && f->popup != n) f->popup = 0;
    app_invalidate(a);
}

/* scroll the page so the control is visible */
static void reveal(struct app *a, int i)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    const struct b_ctlbox *c = &f->cb[i];
    if (c->y < b->scroll) set_scroll(b, c->y - 20);
    else if (c->y + c->h > b->scroll + b->view_h) set_scroll(b, c->y + c->h - b->view_h + 20);
}

/* ---- live values for form.c ---------------------------------------------------------------------------------------- */
static int st_text(void *u, const struct b_node *n, const char **v, size_t *len)
{
    struct bf *f = BF(u);
    struct field *fl = f ? find_field(f, n) : 0;
    if (!fl || !is_text(fl->kind)) return 0;
    *v = te_flatten(&fl->te, len);
    return *v != 0;
}
static int st_file(void *u, const struct b_node *n, const char **name, const uint8_t **data, size_t *len)
{
    struct bf *f = BF(u);
    struct field *fl = f ? find_field(f, n) : 0;
    if (!fl || fl->kind != B_CK_FILE || !fl->path[0] || !fl->data) return 0;
    *name = fl->path; *data = fl->data; *len = fl->dlen;
    return 1;
}
static int st_checked(void *u, const struct b_node *n)
{
    struct bf *f = BF(u);
    struct field *fl = f ? find_field(f, n) : 0;
    return fl && (fl->kind == B_CK_CHECK || fl->kind == B_CK_RADIO) ? fl->checked : -1;
}
static const struct b_node *st_option(void *u, const struct b_node *sel)
{
    struct bf *f = BF(u);
    struct field *fl = f ? find_field(f, sel) : 0;
    return fl && fl->kind == B_CK_SELECT ? fl->opt : 0;
}

/* ---- actions ------------------------------------------------------------------------------------------------------- */
static void reset_form(struct app *a, const struct b_node *form)
{
    struct bf *f = BF(a);
    for (int i = 0; i < f->nf; i++) {
        struct field *fl = &f->f[i];
        if (b_form_owner(fl->node) != form) continue;
        fl->opt = 0;
        load_defaults(a, fl);
    }
    app_invalidate(a);
}

/* ---- file inputs ---------------------------------------------------------------------------------------------------- */
static void free_uploads(struct app *a)
{
    struct bf *f = BF(a);
    for (int i = 0; f && i < f->nf; i++) if (f->f[i].data) { br_backend->mem->free(br_backend->mem->ctx, f->f[i].data); f->f[i].data = 0; f->f[i].dlen = 0; }
}

/* Reads the files picked in the form's file inputs. 0 (with a status message) when one cannot be read or they are over 16 MB together. */
static int load_uploads(struct app *a, const struct b_node *form)
{
    struct bf *f = BF(a);
    if (!f || !br_backend->file_size || !br_backend->file_read) return 1;
    size_t total = 0;
    for (int i = 0; i < f->nf; i++) {
        struct field *fl = &f->f[i];
        if (fl->kind != B_CK_FILE || !fl->path[0] || b_form_owner(fl->node) != form || b_ctl_disabled(fl->node)) continue;
        long sz = br_backend->file_size(br_backend->ctx, fl->path);
        if (sz < 0) { br_say(a, "Cannot read the file you picked: it may have been moved or removed"); free_uploads(a); return 0; }
        total += (size_t)sz;
        if (total > B_FORM_UPLOAD_MAX) { br_say(a, "Not sent: the files are bigger than 16 MB, the most a form can upload"); free_uploads(a); return 0; }
        fl->data = br_backend->mem->alloc(br_backend->mem->ctx, sz ? (size_t)sz : 1);
        if (!fl->data) { br_say(a, "Out of memory: the file is too big to send"); free_uploads(a); return 0; }
        long got = sz ? br_backend->file_read(br_backend->ctx, fl->path, (char *)fl->data, (size_t)sz) : 0;
        if (got != sz) { br_say(a, "Cannot read the file you picked: it changed while it was being read"); free_uploads(a); return 0; }
        fl->dlen = (size_t)sz;
    }
    return 1;
}

static void do_submit(struct app *a, const struct b_node *form, const struct b_node *submitter, int script)
{
    struct br *b = B(a);
    static struct b_formreq rq;                                     /* 16 KB: not on the stack */
    struct b_form_state st = { a, st_text, st_checked, st_option, st_file };
    char base[URL_MAX];
    snprintf(base, sizeof base, "%s", b->url[0] ? b->url : b->pg ? b->pg->url : "");
    if (b->pg && b->pg->doc->base_href && *b->pg->doc->base_href) { char t[URL_MAX]; if (b_url_resolve(base, b->pg->doc->base_href, t, sizeof t) == 0) snprintf(base, sizeof base, "%s", t); }
    char *big = 0;
    int ok = load_uploads(a, form);                                 /* the picked files, read into memory (at most 16 MB together) */
    if (ok) {
        size_t extra = b_form_upload_size(form, &st);
        size_t cap = B_FORM_BODY_MAX + (extra == (size_t)-1 ? 0 : extra);
        if (extra && extra != (size_t)-1 && (big = br_backend->mem->alloc(br_backend->mem->ctx, cap)) == 0) { br_say(a, "Out of memory: the files are too big to send"); ok = 0; }
        else if (b_form_request_big(form, submitter, &st, base, (uint32_t)a->now, &rq, big ? big : rq.body, big ? cap : sizeof rq.body) != 0) { br_say(a, "This form cannot be sent (bad action address or too much data)"); ok = 0; }
    }
    if (!ok) { free_uploads(a); if (big) br_backend->mem->free(br_backend->mem->ctx, big); return; }
    if (script && (!b_url_is_http(b->url) || !b_url_is_http(rq.url) || !br_same_origin(rq.url, b->url))) {      /* form.submit() / requestSubmit() stay on the page's site, like location does */
        br_say(a, "Blocked: a script tried to leave this site");
        br_log("NTOS: browser blocked script form");
        return;
    }
    if (b_url_is_file(rq.url) && !b_url_is_file(b->url)) {          /* a web page may not talk to local files */
        br_say(a, "Blocked: web pages cannot send forms to local files");
        br_log("NTOS: browser blocked file form");
        return;
    }
    b->warn[0] = 0;
    if (b_strneq_ci(b->url, "https://", 8) && b_strneq_ci(rq.url, "http://", 7)) {
        snprintf(b->warn, sizeof b->warn, "Warning: this form from a secure page is sent over an insecure connection (http)");
        br_log("NTOS: browser form insecure");
    } else if (b_url_is_file(b->url) && b_url_is_http(rq.url)) {
        snprintf(b->warn, sizeof b->warn, "Warning: sending form data from a local page to the web");
        br_log("NTOS: browser form from file");
    }
    br_log(rq.post ? "NTOS: browser form post" : "NTOS: browser form get");     /* never the data: it may hold a password */
    struct b_req req = { 1, rq.bodyp, rq.len, rq.ctype };
    b->focus = F_PAGE;
    if (BF(a)) { BF(a)->cur = 0; BF(a)->popup = 0; }
    br_navigate(a, rq.url, rq.post ? &req : 0, 1, -1, 1);                  /* the backend copies the body before this returns */
    free_uploads(a);
    if (big) br_backend->mem->free(br_backend->mem->ctx, big);
}

void bf_submit_now(struct app *a, const struct b_node *form, const struct b_node *submitter) { do_submit(a, form, submitter, 0); }

static void submit(struct app *a, const struct b_node *form, const struct b_node *submitter)
{
    struct br *b = B(a);
    if (!form) { br_say(a, "This button is not inside a form"); return; }
    if ((b->js_mask & 8) && br_backend->event) {                    /* the page's scripts may veto it (preventDefault) */
        if (b->pend_form) return;
        b->pend_form = form; b->pend_sub = submitter; b->pend_form_at = a->now;
        br_backend->event(br_backend->ctx, 's', form->id, 0);
        return;
    }
    do_submit(a, form, submitter, 0);
}

/* A script set a control's value ('V': text, or the option whose value matches) or ticked box ('C'). */
static struct b_node *node_by_id(struct br *b, uint32_t id)
{
    struct b_node *n = b->pg->doc->root;
    while (n && n->id != id) {
        if (n->first) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (!n) break;
        n = n->next;
    }
    return n;
}

/* form.submit(): the form is sent now, without a submit event */
void bf_submit_id(struct app *a, uint32_t id)
{
    struct br *b = B(a);
    if (!b->pg || !b->got_first) return;
    struct b_node *n = node_by_id(b, id);
    if (n && n->type == B_NODE_ELEMENT && n->tag == B_T_form) do_submit(a, n, 0, 1);
}

void bf_set_value(struct app *a, uint32_t id, int kind, const char *text, size_t len)
{
    struct br *b = B(a);
    if (!b->pg || !ensure(a)) return;
    struct b_node *n = node_by_id(b, id);
    struct field *fl = n ? get_field(a, n) : 0;
    if (!fl) return;
    if (kind == 'C') set_checked_q(a, fl, text[0] == '1');
    else if (fl->kind == B_CK_FILE) { if (len == 0) fl->path[0] = 0; }          /* a script may clear the choice, never make one */
    else if (is_text(fl->kind)) { te_set_text(&fl->te, text, len); fl->changed = 0; }
    else if (fl->kind == B_CK_SELECT) {
        const struct b_node *o[MAXOPT];
        int cnt = options_of(n, o, MAXOPT);
        for (int i = 0; i < cnt; i++) {
            const char *v = b_attr(o[i], "value");
            char lab[128];
            if (!v) { option_label(o[i], lab, sizeof lab); v = lab; }
            if (!strcmp(v, text)) { fl->opt = o[i]; break; }
        }
    }
    app_invalidate(a);
}

static void activate(struct app *a, int i)
{
    struct bf *f = BF(a);
    const struct b_node *n = f->cb[i].node;
    int kind = b_ctl_kind(n);
    if (b_ctl_disabled(n)) return;
    if (kind == B_CK_SUBMIT) submit(a, b_form_owner(n), n);
    else if (kind == B_CK_RESET) reset_form(a, b_form_owner(n));
    else if (kind == B_CK_FILE) {                                  /* only a click or Enter/Space of the user gets here: the page's scripts cannot open the dialog */
        char filt[48];
        f->pick = n;
        b_accept_filter(b_attr(n, "accept"), filt, sizeof filt);       /* accept= narrows the dialog to those extensions */
        br_log("NTOS: browser file dialog open");
        app_file_dialog(a, D_FILE_PICK, 0, "Choose file", f->lastdir[0] ? f->lastdir : "/home", "", filt);
    }
}

/* the file dialog answered: keep the path (never sent to the page; scripts see only the name) after checking the size */
int bf_dialog_done(struct app *a, int id, int result, const char *path)
{
    if (id != D_FILE_PICK) return 0;
    struct bf *f = BF(a);
    const struct b_node *n = f ? f->pick : 0;
    if (f) f->pick = 0;
    struct field *fl = n ? find_field(f, n) : 0;
    if (!result || !path || !fl || fl->kind != B_CK_FILE) return 1;
    long sz = br_backend->file_size ? br_backend->file_size(br_backend->ctx, path) : -1;
    if (sz < 0 || strlen(path) >= sizeof fl->path) { br_say(a, "Cannot use that file"); return 1; }
    if ((unsigned long)sz > B_FORM_UPLOAD_MAX) { br_say(a, "That file is bigger than 16 MB, the most a form can upload"); return 1; }
    snprintf(fl->path, sizeof fl->path, "%s", path);
    br_log("NTOS: browser file picked");
    const char *sl = strrchr(path, '/');
    if (sl && sl > path && (size_t)(sl - path) < sizeof f->lastdir) { memcpy(f->lastdir, path, (size_t)(sl - path)); f->lastdir[sl - path] = 0; }
    notify(a, fl, 'g');
    app_invalidate(a);
    return 1;
}

static void set_checked_q(struct app *a, struct field *fl, int on)
{
    struct bf *f = BF(a);
    if (fl->kind == B_CK_RADIO && !on) fl->checked = 0;
    else if (fl->kind == B_CK_RADIO) {
        const char *name = b_attr(fl->node, "name");
        const struct b_node *form = b_form_owner(fl->node);
        for (int i = 0; i < f->ncb; i++) {                          /* the group: same form (or none) and the same name */
            const struct b_node *o = f->cb[i].node;
            if (o == fl->node || b_ctl_kind(o) != B_CK_RADIO || b_form_owner(o) != form) continue;
            const char *on_ = b_attr(o, "name");
            if (!name || !on_ || strcmp(name, on_)) continue;
            struct field *of = get_field(a, o);
            if (of) of->checked = 0;
        }
        fl->checked = 1;
    } else fl->checked = (uint8_t)on;
    app_invalidate(a);
}

static void set_checked(struct app *a, struct field *fl, int on)               /* by the user: the page's scripts hear of it */
{
    set_checked_q(a, fl, on);
    notify(a, fl, 'g');
}

/* ---- the <select> popup -------------------------------------------------------------------------------------------- */
static int row_h(void) { const struct ntos_font *f = ntos_font_get(NTOS_FONT_UI); return ntos_font_height(f) + 8; }

/* rows the popup may show: 8, fewer when the page area is shorter than that */
static int pop_cap(struct app *a)
{
    int fit = (r_vpage(a, B(a)).h - 4) / row_h();
    return fit < 1 ? 1 : fit < POP_ROWS ? fit : POP_ROWS;
}

static struct ntos_rect popup_rect(struct app *a, int *nrows)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    struct ntos_rect pr = r_vpage(a, b), none = { 0, 0, 0, 0 };
    int i = cb_index(f, f->popup);
    const struct b_node *o[MAXOPT];
    if (i < 0) return none;
    int n = options_of(f->popup, o, MAXOPT), rows = n < pop_cap(a) ? n : pop_cap(a);
    *nrows = rows;
    if (f->popup_top > n - rows) f->popup_top = n - rows;                  /* the window shrank while it was open */
    const struct b_ctlbox *c = &f->cb[i];
    int w = c->w < 120 ? 120 : c->w, h = rows * row_h() + 4;
    int x = pr.x + c->x, y = pr.y - b->scroll + c->y + c->h;
    if (y + h > pr.y + pr.h) y = pr.y - b->scroll + c->y - h;       /* no room below: open upwards */
    if (y < pr.y) y = pr.y;
    if (x + w > pr.x + pr.w - SB_W) x = pr.x + pr.w - SB_W - w;
    return ntos_rect_make(x, y, w, h);
}

static void popup_choose(struct app *a, int idx)
{
    struct bf *f = BF(a);
    const struct b_node *o[MAXOPT];
    struct field *fl = find_field(f, f->popup);
    int n = fl ? options_of(f->popup, o, MAXOPT) : 0;
    if (fl && idx >= 0 && idx < n && !b_attr(o[idx], "disabled")) { fl->opt = o[idx]; notify(a, fl, 'g'); }
    f->popup = 0;
    app_invalidate(a);
}

static void popup_open(struct app *a, const struct b_node *sel)
{
    struct bf *f = BF(a);
    struct field *fl = get_field(a, sel);
    if (!fl) return;
    const struct b_node *o[MAXOPT];
    int n = options_of(sel, o, MAXOPT), cur = 0;
    const struct b_node *ch = chosen(fl);
    for (int i = 0; i < n; i++) if (o[i] == ch) cur = i;
    f->popup = sel; f->popup_hot = cur;
    f->popup_top = cur >= pop_cap(a) ? cur - pop_cap(a) + 1 : 0;
    app_invalidate(a);
}

static void popup_scroll(struct app *a, int d)                    /* wheel: moves the window of rows, not the highlight */
{
    struct bf *f = BF(a);
    const struct b_node *o[MAXOPT];
    int n = options_of(f->popup, o, MAXOPT), t = f->popup_top + d;
    int mx = n > pop_cap(a) ? n - pop_cap(a) : 0;
    f->popup_top = t < 0 ? 0 : t > mx ? mx : t;
    app_invalidate(a);
}

static void popup_move(struct app *a, int d)
{
    struct bf *f = BF(a);
    const struct b_node *o[MAXOPT];
    int n = options_of(f->popup, o, MAXOPT);
    if (!n) return;
    int h = f->popup_hot + d;
    h = h < 0 ? 0 : h >= n ? n - 1 : h;
    f->popup_hot = h;
    if (h < f->popup_top) f->popup_top = h;
    if (h >= f->popup_top + pop_cap(a)) f->popup_top = h - pop_cap(a) + 1;
    app_invalidate(a);
}

/* ---- painting ------------------------------------------------------------------------------------------------------ */
/* Type-to-find: letters typed within a second of each other form a prefix; a single repeated letter cycles through its matches. */
static int find_option(struct app *a, const struct b_node **o, int n, int hot, uint32_t cp)
{
    struct bf *f = BF(a);
    if (!n || cp < 0x20 || cp > 0x7E) return -1;
    if (a->now - f->find_at > 1000) f->find_n = 0;
    f->find_at = a->now;
    if (f->find_n < (int)sizeof f->find - 1) f->find[f->find_n++] = (char)cp;
    int same = 1;
    for (int i = 1; i < f->find_n; i++) if (f->find[i] != f->find[0]) same = 0;
    int len = same ? 1 : f->find_n, start = same && f->find_n > 1 ? hot + 1 : (f->find_n == 1 ? hot + 1 : hot);
    for (int k = 0; k < n; k++) {
        int i = (start + k) % n;
        char lab[256];
        option_label(o[i], lab, sizeof lab);
        int ok = 1;
        for (int j = 0; j < len && ok; j++) {
            char c = lab[j], q = f->find[j];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (q >= 'A' && q <= 'Z') q = (char)(q + 32);
            ok = c && c == q;
        }
        if (ok && !b_attr(o[i], "disabled")) return i;
    }
    return -1;
}

static void popup_find(struct app *a, uint32_t cp)
{
    struct bf *f = BF(a);
    const struct b_node *o[MAXOPT];
    int n = options_of(f->popup, o, MAXOPT);
    int i = find_option(a, o, n, f->popup_hot, cp);
    if (i >= 0) popup_move(a, i - f->popup_hot);
}

static int code_points(const char *s, size_t n)
{
    int k = 0;
    for (size_t i = 0; i < n; i++) if (((unsigned char)s[i] & 0xC0) != 0x80) k++;
    return k;
}

static void paint_password(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, struct field *fl, const struct ntos_rect *r, const struct ntos_font *fnt, int focused)
{
    static const char DOT[] = "\xE2\x80\xA2";
    ntos_fill_rect(gc, r, th->surface);
    size_t len;
    const char *t = te_flatten(&fl->te, &len);
    int bw = ntos_font_width(fnt, DOT, 3);
    if (bw < 4) bw = 7;
    int caret_cp = code_points(t ? t : "", fl->te.caret > len ? len : fl->te.caret);
    int off = caret_cp * bw - r->w + 3;
    if (off < 0) off = 0;
    size_t s0, s1;
    int has = te_has_selection(&fl->te);
    te_selection(&fl->te, &s0, &s1);
    struct ntos_rect old = ntos_gc_push_clip(gc, r);
    int n = code_points(t ? t : "", len);
    if (has && focused) {
        struct ntos_rect sr = ntos_rect_make(r->x + code_points(t, s0) * bw - off, r->y, (code_points(t, s1) - code_points(t, s0)) * bw, r->h);
        ntos_fill_rect(gc, &sr, th->accent_soft);
    }
    int ty = r->y + (r->h - ntos_font_height(fnt)) / 2;
    for (int i = 0; i < n; i++) ntos_font_draw(gc, fnt, r->x + i * bw - off, ty, DOT, 3, th->text);
    if (focused && a->blink_on) ntos_vline(gc, r->x + caret_cp * bw - off, r->y + 1, r->h - 2, th->text);
    ntos_gc_restore_clip(gc, old);
}

void bf_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *pr)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    if (!f || !b->lay) return;
    int ox = pr->x, oy = pr->y - b->scroll;
    for (int i = 0; i < f->ncb; i++) {
        const struct b_ctlbox *c = &f->cb[i];
        if (oy + c->y + c->h < pr->y || oy + c->y > pr->y + pr->h) continue;
        if (c->style && c->style->visibility != K_visible) continue;
        int kind = b_ctl_kind(c->node), focused = b->focus == F_CTL && f->cur == c->node && !a->nov;
        struct ntos_rect r = ntos_rect_make(ox + c->cx, oy + c->cy, c->cw, c->ch), br_ = ntos_rect_make(ox + c->x, oy + c->y, c->w, c->h);
        const struct ntos_font *fnt = c->style ? b_style_font(c->style) : ntos_font_get(NTOS_FONT_UI);
        if (kind == B_CK_SUMMARY) { if (focused) ntos_rect_outline(gc, &br_, th->accent); continue; }
        struct field *fl = (kind == B_CK_HIDDEN || is_button(kind)) ? 0 : get_field(a, c->node);
        int dis = b_ctl_disabled(c->node);
        if (fl && is_text(kind) && kind != B_CK_PASSWORD) {
            fl->te.font = fnt;
            te_set_view(&fl->te, &r);
            te_paint(&fl->te, gc, th, focused, a->blink_on);
            if (te_len(&fl->te) == 0 && !focused) {
                const char *ph = b_attr(c->node, "placeholder");
                if (ph && *ph) {
                    struct ntos_rect old = ntos_gc_push_clip(gc, &r);
                    ntos_font_draw(gc, fnt, r.x + 2, kind == B_CK_AREA ? r.y + 2 : r.y + (r.h - ntos_font_height(fnt)) / 2, ph, -1, th->text_dim);
                    ntos_gc_restore_clip(gc, old);
                }
            }
        } else if (fl && kind == B_CK_PASSWORD) {
            fl->te.font = fnt;
            te_set_view(&fl->te, &r);
            paint_password(a, gc, th, fl, &r, fnt, focused);
            if (te_len(&fl->te) == 0 && !focused) {
                const char *ph = b_attr(c->node, "placeholder");
                if (ph && *ph) ntos_font_draw(gc, fnt, r.x + 2, r.y + (r.h - ntos_font_height(fnt)) / 2, ph, -1, th->text_dim);
            }
        } else if (fl && (kind == B_CK_CHECK || kind == B_CK_RADIO)) {
            ntos_fill_rect(gc, &r, th->surface);
            if (fl->checked) {
                if (kind == B_CK_RADIO) {
                    struct ntos_rect d = ntos_rect_make(r.x + r.w / 4, r.y + r.h / 4, r.w - 2 * (r.w / 4), r.h - 2 * (r.h / 4));
                    ntos_round_rect(gc, &d, d.w / 2, th->accent, 0);
                } else {
                    int x0 = r.x + r.w / 5, y0 = r.y + r.h / 2, x1 = r.x + r.w * 2 / 5, y1 = r.y + r.h * 7 / 10, x2 = r.x + r.w * 4 / 5, y2 = r.y + r.h * 3 / 10;
                    for (int d = 0; d < 2; d++) { ntos_line(gc, x0, y0 + d, x1, y1 + d, th->accent); ntos_line(gc, x1, y1 + d, x2, y2 + d, th->accent); }
                }
            }
        } else if (fl && kind == B_CK_FILE) {
            ntos_fill_rect(gc, &r, th->surface);
            static const char BTN[] = "Choose file";
            int bw = ntos_font_width(fnt, BTN, (int)strlen(BTN)) + 16, ty = r.y + (r.h - ntos_font_height(fnt)) / 2;
            if (bw > r.w) bw = r.w;
            struct ntos_rect bt = ntos_rect_make(r.x, r.y, bw, r.h);
            ntos_fill_rect(gc, &bt, th->btn);
            ntos_rect_outline(gc, &bt, th->border);
            ntos_font_draw_ellipsis(gc, fnt, bt.x + 8, ty, BTN, -1, bt.w - 16, dis ? th->text_dim : th->text);
            const char *nm = fl->path;
            for (const char *p = fl->path; *p; p++) if (*p == '/') nm = p + 1;
            if (r.w > bw + 12) ntos_font_draw_ellipsis(gc, fnt, r.x + bw + 8, ty, fl->path[0] ? nm : "No file chosen", -1, r.w - bw - 12, fl->path[0] && !dis ? th->text : th->text_dim);
        } else if (fl && kind == B_CK_SELECT) {
            char lab[256];
            const struct b_node *o = chosen(fl);
            lab[0] = 0;
            if (o) option_label(o, lab, sizeof lab);
            ntos_fill_rect(gc, &r, th->surface);
            ntos_font_draw_ellipsis(gc, fnt, r.x, r.y + (r.h - ntos_font_height(fnt)) / 2, lab, -1, r.w, dis ? th->text_dim : th->text);
        }
        if (focused) { struct ntos_rect o = br_; ntos_rect_outline(gc, &o, th->accent); }
        if (dis && kind != B_CK_HIDDEN) ntos_rect_outline(gc, &br_, th->border);
    }
    if (f->popup) {                                                 /* the open <select> list, drawn last so it covers the page */
        int rows;
        struct ntos_rect pop = popup_rect(a, &rows);
        const struct b_node *o[MAXOPT];
        int n = options_of(f->popup, o, MAXOPT);
        const struct ntos_font *fui = ntos_font_get(NTOS_FONT_UI);
        ntos_fill_rect(gc, &pop, th->surface);
        ntos_rect_outline(gc, &pop, th->border);
        if (n > rows) {                                             /* scroll thumb along the right edge */
            int th_h = (pop.h - 4) * rows / n, ty = pop.y + 2 + (pop.h - 4 - th_h) * f->popup_top / (n - rows);
            struct ntos_rect tb = ntos_rect_make(pop.x + pop.w - 6, ty, 4, th_h < 6 ? 6 : th_h);
            ntos_fill_rect(gc, &tb, th->text_dim);
        }
        for (int k = 0; k < rows && f->popup_top + k < n; k++) {
            int idx = f->popup_top + k;
            struct ntos_rect rr = ntos_rect_make(pop.x + 2, pop.y + 2 + k * row_h(), pop.w - (n > rows ? 10 : 4), row_h());
            char lab[256];
            if (idx == f->popup_hot) ntos_fill_rect(gc, &rr, th->accent_soft);
            option_label(o[idx], lab, sizeof lab);
            ntos_font_draw_ellipsis(gc, fui, rr.x + 6, rr.y + 4, lab, -1, rr.w - 12, b_attr(o[idx], "disabled") ? th->text_dim : th->text);
        }
    }
}

/* ---- input --------------------------------------------------------------------------------------------------------- */
static int hit(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    struct ntos_rect pr = r_vpage(a, b);
    int px = e->x - pr.x, py = e->y - pr.y + b->scroll;
    if (e->x >= pr.x + pr.w - SB_W || e->y < pr.y || e->y >= pr.y + pr.h) return -1;
    for (int i = f->ncb - 1; i >= 0; i--) {
        const struct b_ctlbox *c = &f->cb[i];
        if (px >= c->x && px < c->x + c->w && py >= c->y && py < c->y + c->h && (!c->style || c->style->visibility == K_visible)) return i;
    }
    return -1;
}

static void set_view_of(struct app *a, struct field *fl, int i)
{
    struct br *b = B(a);
    const struct b_ctlbox *c = &BF(a)->cb[i];
    struct ntos_rect pr = r_vpage(a, b), r = ntos_rect_make(pr.x + c->cx, pr.y - b->scroll + c->cy, c->cw, c->ch);
    te_set_view(&fl->te, &r);
}

int bf_mouse(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    if (!f || !b->lay) return 0;
    if (f->popup) {
        int rows;
        struct ntos_rect pop = popup_rect(a, &rows);
        int inside = ntos_rect_contains(&pop, e->x, e->y);
        if (e->type == NTOS_EV_MOUSE_MOVE) {
            if (inside) { int row = f->popup_top + (e->y - pop.y - 2) / row_h(); if (row >= 0 && row != f->popup_hot) { f->popup_hot = row; app_invalidate(a); } }
            return inside;
        }
        if (e->type == NTOS_EV_MOUSE_DOWN && e->button == 1) {
            if (inside) popup_choose(a, f->popup_top + (e->y - pop.y - 2) / row_h());
            else { f->popup = 0; app_invalidate(a); }
            return 1;
        }
        if (e->type == NTOS_EV_MOUSE_UP) return inside;
        if (e->type == NTOS_EV_MOUSE_WHEEL && inside) { popup_scroll(a, e->wheel > 0 ? -3 : 3); return 1; }
        return 0;
    }
    int i = hit(a, e);
    struct field *fl = i >= 0 ? get_field(a, f->cb[i].node) : 0;
    if (e->type == NTOS_EV_MOUSE_MOVE) {
        if (f->drag && f->cur && (fl = find_field(f, f->cur))) {
            int ci = cb_index(f, f->cur);
            if (ci >= 0) { set_view_of(a, fl, ci); te_event(&fl->te, e, a->now); app_invalidate(a); }
            return 1;
        }
        return 0;
    }
    if (e->type == NTOS_EV_MOUSE_UP && e->button == 1) {
        if (f->drag && f->cur && (fl = find_field(f, f->cur))) {
            int ci = cb_index(f, f->cur);
            if (ci >= 0) { set_view_of(a, fl, ci); te_event(&fl->te, e, a->now); }
            f->drag = 0;
            app_invalidate(a);
            return 1;
        }
        if (f->pressed >= 0) {
            int p = f->pressed;
            f->pressed = -1;
            if (p == i) activate(a, i);
            return 1;
        }
        return 0;
    }
    if (e->type == NTOS_EV_MOUSE_WHEEL) {
        if (i >= 0 && fl && fl->kind == B_CK_AREA && f->cur == fl->node) { set_view_of(a, fl, i); return (te_event(&fl->te, e, a->now) & TE_HANDLED) != 0; }
        return 0;
    }
    if (e->type != NTOS_EV_MOUSE_DOWN || e->button != 1) return 0;
    if (i < 0) {
        if (b->focus == F_CTL) bf_blur(a);
        return 0;
    }
    const struct b_node *n = f->cb[i].node;
    int kind = b_ctl_kind(n);
    if (kind == B_CK_SUMMARY) { focus_node(a, n); return 0; }     /* the page handler toggles it on release; Tab continues from here */
    if (b_ctl_disabled(n)) return 1;
    if (kind == B_CK_HIDDEN || kind == B_CK_OTHER || kind == B_CK_NONE) return 1;
    focus_node(a, n);
    if (fl && is_text(kind)) {
        set_view_of(a, fl, i);
        te_event(&fl->te, e, a->now);
        f->drag = 1;
    } else if (fl && (kind == B_CK_CHECK || kind == B_CK_RADIO)) {
        set_checked(a, fl, kind == B_CK_RADIO ? 1 : !fl->checked);
    } else if (fl && kind == B_CK_SELECT) {
        popup_open(a, n);
    } else if (is_button(kind) || kind == B_CK_FILE) {
        f->pressed = i;
    }
    app_invalidate(a);
    return 1;
}

static int focusable(const struct b_ctlbox *c)
{
    int k = b_ctl_kind(c->node);
    if (k == B_CK_NONE || k == B_CK_HIDDEN || k == B_CK_OTHER || b_ctl_disabled(c->node)) return 0;
    return !c->style || c->style->visibility == K_visible;
}

static void tab_to(struct app *a, int dir)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    int cur = f->cur ? cb_index(f, f->cur) : (dir > 0 ? -1 : f->ncb);
    for (int i = cur + dir; i >= 0 && i < f->ncb; i += dir) {
        if (!focusable(&f->cb[i])) continue;
        focus_node(a, f->cb[i].node);
        reveal(a, i);
        app_invalidate(a);
        return;
    }
    bf_blur(a);                                                     /* walked off the end: back to the page */
    (void)b;
}

static int te_cp_count(struct textedit *t) { size_t n; const char *s = te_flatten(t, &n); return s ? code_points(s, n) : 0; }

static int number_char_ok(uint32_t cp) { return (cp >= '0' && cp <= '9') || cp == '+' || cp == '-' || cp == '.' || cp == 'e' || cp == 'E'; }

int bf_key(struct app *a, const struct ntos_event *e)
{
    struct br *b = B(a);
    struct bf *f = BF(a);
    if (!f) return 0;
    if (e->type == NTOS_EV_KEY_UP) {
        struct field *fl = f->cur ? find_field(f, f->cur) : 0;
        if (fl && is_text(fl->kind)) te_event(&fl->te, e, a->now);
        return 1;
    }
    if (e->type != NTOS_EV_KEY_DOWN) return 0;
    int shift = (e->mods & NTOS_MOD_SHIFT) != 0, ctrl = (e->mods & NTOS_MOD_CTRL) != 0, alt = (e->mods & NTOS_MOD_ALT) != 0;
    if (e->key == KEY_TAB && !ctrl && !alt) { f->popup = 0; tab_to(a, shift ? -1 : 1); return 1; }
    if (!f->cur) return 0;
    int ci = cb_index(f, f->cur);
    int kind = b_ctl_kind(f->cur);
    int enter = e->key == KEY_ENTER || e->key == 0x58, space = e->key == KEY_SPACE || e->codepoint == ' ';
    struct field *fl = find_field(f, f->cur);
    if (f->popup) {
        if (e->key == KEY_DOWN) popup_move(a, 1);
        else if (e->key == KEY_UP) popup_move(a, -1);
        else if (e->key == KEY_PGDN) popup_move(a, pop_cap(a) > 1 ? pop_cap(a) - 1 : 1);
        else if (e->key == KEY_PGUP) popup_move(a, pop_cap(a) > 1 ? -(pop_cap(a) - 1) : -1);
        else if (e->key == KEY_HOME) popup_move(a, -MAXOPT);
        else if (e->key == KEY_END) popup_move(a, MAXOPT);
        else if (enter || (space && a->now - f->find_at > 1000)) popup_choose(a, f->popup_hot);
        else if (e->key == KEY_ESC) { f->popup = 0; app_invalidate(a); }
        else if (!ctrl && !alt && e->codepoint >= 0x20) popup_find(a, e->codepoint);
        return 1;
    }
    if (e->key == KEY_ESC) { bf_blur(a); return 1; }
    if (kind == B_CK_SUMMARY) {
        if ((enter || space) && br_backend->toggle) { b->sum_id = f->cur->id; br_backend->toggle(br_backend->ctx, f->cur->id, b->view_w, b->view_h); return 1; }
        return 0;
    }
    if (b_ctl_disabled(f->cur)) return 1;
    if (fl && is_text(kind)) {
        if (enter && kind != B_CK_AREA) { flush_change(a); submit(a, b_form_owner(f->cur), 0); return 1; }
        if (!ctrl && !alt && e->codepoint >= 0x20 && e->codepoint != 0x7F) {
            if (fl->number && !number_char_ok(e->codepoint)) return 1;
            if (fl->maxlen > 0 && !te_has_selection(&fl->te) && te_cp_count(&fl->te) >= fl->maxlen) return 1;
        }
        te_event(&fl->te, e, a->now);
        if (fl->maxlen > 0) {                                       /* paste may overshoot */
            size_t len;
            const char *t = te_flatten(&fl->te, &len);
            if (t && code_points(t, len) > fl->maxlen) {
                size_t k = 0;
                int cp = 0;
                while (k < len && cp < fl->maxlen) { k++; while (k < len && ((unsigned char)t[k] & 0xC0) == 0x80) k++; cp++; }
                te_replace_range(&fl->te, k, len, "", 0);
            }
        }
        if (ci >= 0) { set_view_of(a, fl, ci); te_scroll_to_caret(&fl->te); }
        if ((b->js_mask & 2) && ((!ctrl && !alt && e->codepoint >= 0x20 && e->codepoint != 0x7F) || e->key == KEY_BACKSPACE || e->key == KEY_DELETE || (ctrl && (e->codepoint == 'v' || e->codepoint == 'x' || e->codepoint == 'z' || e->codepoint == 'y')))) {
            fl->changed = 1;
            notify(a, fl, 'i');
        }
        app_invalidate(a);
        return 1;
    }
    if (fl && (kind == B_CK_CHECK || kind == B_CK_RADIO)) {
        if (space) set_checked(a, fl, kind == B_CK_RADIO ? 1 : !fl->checked);
        return 1;
    }
    if (fl && kind == B_CK_SELECT) {
        const struct b_node *o[MAXOPT];
        int n = options_of(f->cur, o, MAXOPT), cur = 0;
        const struct b_node *ch = chosen(fl);
        for (int i = 0; i < n; i++) if (o[i] == ch) cur = i;
        int typing = !ctrl && !alt && e->codepoint > 0x20 && e->codepoint <= 0x7E;       /* type-to-select, as a closed <select> does */
        if (typing || (space && a->now - f->find_at <= 1000 && f->find_n)) {
            int i = find_option(a, o, n, cur, space ? ' ' : e->codepoint);
            if (i >= 0 && o[i] != ch) { fl->opt = o[i]; notify(a, fl, 'g'); }
            app_invalidate(a);
        }
        else if (enter || space || (alt && e->key == KEY_DOWN)) popup_open(a, f->cur);
        else if (e->key == KEY_DOWN && cur + 1 < n) { fl->opt = o[cur + 1]; notify(a, fl, 'g'); app_invalidate(a); }
        else if (e->key == KEY_UP && cur > 0) { fl->opt = o[cur - 1]; notify(a, fl, 'g'); app_invalidate(a); }
        return 1;
    }
    if (is_button(kind) || kind == B_CK_FILE) {
        if ((enter || space) && ci >= 0) activate(a, ci);
        return 1;
    }
    (void)b;
    return 0;
}
