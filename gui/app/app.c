/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "app.h"
#include "../icons.h"
#include "wallpaper.h"

#define MENU_ITEM_H 28
#define MENU_SEP_H  9
#define ID_OVERWRITE (-100)

/* ------------------------------------------------------------------ small helpers */
void *app_realloc(struct app *a, void *p, size_t n) { return a->env->realloc(a->env->ctx, p, n); }
void *app_alloc(struct app *a, size_t n) { return a->env->realloc(a->env->ctx, NULL, n); }
void app_free(struct app *a, void *p) { if (p) a->env->realloc(a->env->ctx, p, 0); }
uint64_t app_now(const struct app *a) { return a->now; }
void app_invalidate(struct app *a) { a->dirty = 1; }
void app_quit(struct app *a) { a->quit = 1; }
int  app_modal(const struct app *a) { return a->nov > 0; }

uint32_t app_theme_code(const struct app *a)
{
    return a->env->wm.get_theme ? a->env->wm.get_theme(a->env->wm.ctx) : 0;
}

void app_set_theme_code(struct app *a, uint32_t code)
{
    if (a->env->wm.set_theme) a->env->wm.set_theme(a->env->wm.ctx, code & NTOS_THEME_MASK);
}

int app_set_wallpaper(struct app *a, const char *path)
{
    struct ntos_screen_info si;
    memset(&si, 0, sizeof si);
    if (a->env->wm.screen_info) a->env->wm.screen_info(a->env->wm.ctx, &si);
    if (si.width < 1 || si.height < 1) { si.width = 1024; si.height = 768; }
    uint32_t serial = (uint32_t)(a->env->now_ms ? a->env->now_ms(a->env->ctx) : a->now) | 1u;
    int r = wallpaper_make(a->env->fs, a->env->realloc, a->env->ctx, path, si.width, si.height, serial);
    if (r < 0) return r;
    if (a->env->pref_set) a->env->pref_set(a->env->ctx, "desktop", "picture", path);
    uint32_t c = app_theme_code(a);
    app_set_theme_code(a, NTOS_THEME_CODE(NTOS_THEME_IS_DARK(c), NTOS_THEME_ACCENT(c), NTOS_WALL_PICTURE));
    app_invalidate(a);
    return 0;
}

void app_set_dark(struct app *a, int dark)
{
    app_set_theme_code(a, (app_theme_code(a) & ~1u) | (dark ? 1u : 0u));
}

int app_is_dark(const struct app *a) { return (int)NTOS_THEME_IS_DARK(app_theme_code(a)); }

const struct ntos_theme *app_theme(const struct app *a)
{
    return ntos_theme_for_code(app_theme_code(a));
}

int app_hot(const struct app *a, const struct ntos_rect *r)
{
    return !a->nov && a->focused >= 0 && ntos_rect_contains(r, a->mx, a->my);
}

void app_button(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                const char *label, uint32_t state)
{
    if (!(state & NTOS_UI_DISABLED) && app_hot(a, r)) state |= a->mdown ? NTOS_UI_PRESSED : NTOS_UI_HOVER;
    ntos_ui_button(gc, th, r, label, state);
}

static void *te_mem(void *ctx, void *p, size_t n) { struct app *a = ctx; return app_realloc(a, p, n); }

static size_t slen(const char *s) { return strlen(s); }
static void scpy(char *d, size_t cap, const char *s)
{
    size_t n = slen(s);
    if (n + 1 > cap) n = cap - 1;
    memcpy(d, s, n); d[n] = 0;
}

size_t app_u64(char *out, uint64_t v)
{
    char r[24]; size_t n = 0, k = 0;
    if (!v) r[n++] = '0';
    while (v) { r[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) out[k++] = r[--n];
    out[k] = 0;
    return k;
}

void app_copy(char *dst, size_t cap, const char *s) { scpy(dst, cap, s); }

const char *app_strchr(const char *s, int c)
{
    for (; *s; s++) if (*s == (char)c) return s;
    return 0;
}

void app_cat(char *dst, size_t cap, const char *s)
{
    size_t d = slen(dst);
    if (d + 1 >= cap) return;
    scpy(dst + d, cap - d, s);
}

void app_cat_u(char *dst, size_t cap, uint64_t v)
{
    char t[24];
    app_u64(t, v);
    app_cat(dst, cap, t);
}

const char *app_err_text(int err)
{
    if (err < 0) err = -err;
    switch (err) {
    case NTOS_EPERM: return "Permission denied (read-only location).";
    case NTOS_ENOENT: return "No such file or folder.";
    case NTOS_ENOMEM: return "Out of memory.";
    case NTOS_EEXIST: return "That name already exists.";
    case NTOS_ENOTDIR: return "Not a folder.";
    case NTOS_EISDIR: return "That is a folder.";
    case NTOS_EINVAL: return "Invalid name or argument.";
    case NTOS_ENOSPC: return "No space left on the device.";
    case NTOS_ENOTEMPTY: return "The folder is not empty.";
    case NTOS_ENOSYS: return "Not supported on this system yet.";
    default: return "The operation failed.";
    }
}

void app_set_title(struct app *a, const char *doc, int dirty)
{
    char *b = a->title_buf;
    size_t cap = 47, k = 0, name = slen(a->def->name);
    if (!doc || !doc[0]) { scpy(b, sizeof a->title_buf, a->def->name); }
    else {
        size_t fixed = 3 + name + (dirty ? 1 : 0);                  /* " - " + name + "*" */
        size_t room = cap > fixed ? cap - fixed : 0, dl = slen(doc);
        if (dirty) b[k++] = '*';
        if (dl <= room) { memcpy(b + k, doc, dl); k += dl; }
        else if (room > 3) { memcpy(b + k, doc, room - 3); k += room - 3; b[k++] = '.'; b[k++] = '.'; b[k++] = '.'; }
        memcpy(b + k, " - ", 3); k += 3;
        memcpy(b + k, a->def->name, name); k += name;
        b[k] = 0;
    }
    a->env->wm.set(a->env->wm.ctx, a->win, NTOS_WINP_TITLE, (uint64_t)(uintptr_t)b);
}

/* word-wrapped text; returns the y below the last line. gc == NULL only measures. */
static int wrap_text(struct ntos_gc *gc, const struct ntos_font *f, int x, int y, int w, const char *s, ntos_color col)
{
    int lh = ntos_font_line(f);
    const char *p = s;
    while (*p) {
        const char *line = p;
        const char *brk = 0;
        const char *q = p;
        while (*q && *q != '\n') {
            if (*q == ' ') brk = q;
            if (ntos_font_width(f, line, (int)(q + 1 - line)) > w && q > line) {
                if (brk && brk > line) q = brk;
                break;
            }
            q++;
        }
        int len = (int)(q - line);
        if (gc && len) ntos_font_draw(gc, f, x, y, line, len, col);
        y += lh;
        p = q;
        if (*p == '\n' || *p == ' ') p++;
    }
    return y;
}

/* ------------------------------------------------------------------ overlays: common */
static void ov_free(struct app *a, struct app_ov *o)
{
    if (o->te_live) { te_free(&o->te); o->te_live = 0; }
    if (o->ents.v) { app_free(a, o->ents.v); o->ents.v = 0; o->ents.n = 0; }
}

static struct app_ov *ov_push(struct app *a, int kind, int id)
{
    if (a->nov >= APP_MAX_OV) return NULL;
    struct app_ov *o = &a->ov[a->nov++];
    memset(o, 0, sizeof *o);
    o->kind = kind; o->id = id; o->bar_menu = -1; o->hover = -1;
    a->dirty = 1;
    return o;
}

static void ov_finish_file(struct app *a, int result);

/* pop the top overlay and report its result */
static void ov_done(struct app *a, int result, const char *text)
{
    struct app_ov *o = &a->ov[a->nov - 1];
    int id = o->id, kind = o->kind, cmd = 0;
    if (kind == OV_MENU && result >= 0) cmd = o->items[result].cmd;
    ov_free(a, o);
    a->nov--;
    a->dirty = 1;
    if (text) scpy(a->result_text, sizeof a->result_text, text); else a->result_text[0] = 0;
    if (kind == OV_MENU) { if (result >= 0 && a->def->command) a->def->command(a, cmd); return; }
    if (id == ID_OVERWRITE) { if (result == 0 && a->nov && a->ov[a->nov - 1].kind == OV_FILE) ov_finish_file(a, 1); return; }
    if (a->def->dialog_done) a->def->dialog_done(a, id, result, a->result_text);
}

/* ------------------------------------------------------------------ menus */
static unsigned item_state(struct app *a, const struct app_menu_item *it)
{
    return a->def->cmd_state ? a->def->cmd_state(a, it->cmd) : 0;
}

static int is_sep(const struct app_menu_item *it) { return it->label[0] == '-' && !it->label[1]; }

static void menu_size(struct app *a, const struct app_menu_item *items, int n, int *w, int *h)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    int mw = 120, mh = 2 * NTOS_MENU_PAD / 2 * 2;
    mh = 8;
    for (int i = 0; i < n; i++) {
        if (is_sep(&items[i])) { mh += MENU_SEP_H; continue; }
        int lw = ntos_font_width(f, items[i].label, -1) + 44;
        if (items[i].shortcut) lw += ntos_font_width(f, items[i].shortcut, -1) + 24;
        if (lw > mw) mw = lw;
        mh += MENU_ITEM_H;
    }
    (void)a;
    *w = mw; *h = mh;
}

static struct ntos_rect menu_rect(struct app *a, const struct app_ov *o)
{
    int w, h;
    menu_size(a, o->items, o->nitems, &w, &h);
    struct ntos_surface s;
    int sw = 4000, sh = 4000;
    if (!a->env->wm.surface(a->env->wm.ctx, a->win, &s)) { sw = s.width; sh = s.height; }
    int x = o->mx, y = o->my;
    if (x + w > sw - 4) x = sw - 4 - w;
    if (y + h > sh - 4) y = sh - 4 - h;
    if (x < 4) x = 4;
    if (y < 4) y = 4;
    return ntos_rect_make(x, y, w, h);
}

static int menu_item_at(struct app *a, const struct app_ov *o, int px, int py)
{
    struct ntos_rect r = menu_rect(a, o);
    if (!ntos_rect_contains(&r, px, py)) return -1;
    int y = r.y + 4;
    for (int i = 0; i < o->nitems; i++) {
        int h = is_sep(&o->items[i]) ? MENU_SEP_H : MENU_ITEM_H;
        if (py >= y && py < y + h) return is_sep(&o->items[i]) ? -1 : i;
        y += h;
    }
    return -1;
}

static void bar_rects(struct app *a, struct ntos_rect *out, int max)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    int x = 6;
    for (int i = 0; i < a->def->nmenus && i < max; i++) {
        int w = ntos_font_width(f, a->def->menus[i].title, -1) + 24;
        out[i] = ntos_rect_make(x, 2, w, APP_MENUBAR_H - 4);
        x += w;
    }
}

static void open_bar_menu(struct app *a, int idx)
{
    struct ntos_rect rc[8];
    bar_rects(a, rc, 8);
    struct app_ov *o = ov_push(a, OV_MENU, 0);
    if (!o) return;
    o->items = a->def->menus[idx].items; o->nitems = a->def->menus[idx].n;
    o->mx = rc[idx].x; o->my = APP_MENUBAR_H - 1; o->bar_menu = idx;
}

void app_popup_menu(struct app *a, int x, int y, const struct app_menu_item *items, int n)
{
    struct app_ov *o = ov_push(a, OV_MENU, 0);
    if (!o) return;
    o->items = items; o->nitems = n; o->mx = x; o->my = y;
}

static void paint_menu(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, struct app_ov *o)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *c = ntos_font_get(NTOS_FONT_CAPTION);
    struct ntos_rect r = menu_rect(a, o);
    ntos_shadow(gc, &r, 12, 0, 4, th->shadow, &r);
    ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS + 2, th->menu_bg, th->menu_border);
    int y = r.y + 4;
    for (int i = 0; i < o->nitems; i++) {
        const struct app_menu_item *it = &o->items[i];
        if (is_sep(it)) { ntos_hline(gc, r.x + 10, y + MENU_SEP_H / 2, r.w - 20, th->border); y += MENU_SEP_H; continue; }
        unsigned st = item_state(a, it);
        struct ntos_rect row = ntos_rect_make(r.x + 4, y, r.w - 8, MENU_ITEM_H);
        int dis = (st & APP_CMD_DISABLED) != 0;
        if (i == o->hover && !dis) ntos_round_rect(gc, &row, NTOS_CTRL_RADIUS, th->accent_soft, 0);
        ntos_color col = dis ? th->text_disabled : th->text;
        if (st & APP_CMD_CHECKED) {
            int cx = row.x + 12, cy = y + MENU_ITEM_H / 2;
            ntos_line_aa(gc, cx - 4, cy, cx - 1, cy + 3, col);
            ntos_line_aa(gc, cx - 1, cy + 3, cx + 5, cy - 4, col);
            ntos_line_aa(gc, cx - 4, cy + 1, cx - 1, cy + 4, col);
            ntos_line_aa(gc, cx - 1, cy + 4, cx + 5, cy - 3, col);
        }
        ntos_font_draw(gc, f, row.x + 26, y + (MENU_ITEM_H - ntos_font_height(f)) / 2, it->label, -1, col);
        if (it->shortcut) {
            int w = ntos_font_width(c, it->shortcut, -1);
            ntos_font_draw(gc, c, row.x + row.w - 12 - w, y + (MENU_ITEM_H - ntos_font_height(c)) / 2, it->shortcut, -1,
                           dis ? th->text_disabled : th->text_dim);
        }
        y += MENU_ITEM_H;
    }
}

static int menu_step(struct app *a, struct app_ov *o, int from, int dir)
{
    int i = from;
    for (int k = 0; k < o->nitems; k++) {
        i += dir;
        if (i < 0) i = o->nitems - 1;
        if (i >= o->nitems) i = 0;
        if (!is_sep(&o->items[i]) && !(item_state(a, &o->items[i]) & APP_CMD_DISABLED)) return i;
    }
    return -1;
}

static void menu_event(struct app *a, const struct ntos_event *e)
{
    struct app_ov *o = &a->ov[a->nov - 1];
    struct ntos_rect rc[8];
    int bar = o->bar_menu;
    if (bar >= 0) bar_rects(a, rc, 8);
    switch (e->type) {
    case NTOS_EV_MOUSE_MOVE:
        o->hover = menu_item_at(a, o, e->x, e->y);
        if (bar >= 0 && e->y < APP_MENUBAR_H)
            for (int i = 0; i < a->def->nmenus && i < 8; i++)
                if (i != bar && ntos_rect_contains(&rc[i], e->x, e->y)) { ov_done(a, -1, NULL); open_bar_menu(a, i); return; }
        break;
    case NTOS_EV_MOUSE_DOWN: {
        int i = menu_item_at(a, o, e->x, e->y);
        if (i >= 0) {
            if (!(item_state(a, &o->items[i]) & APP_CMD_DISABLED)) ov_done(a, i, NULL);
        } else {
            struct ntos_rect r = menu_rect(a, o);
            if (!ntos_rect_contains(&r, e->x, e->y)) ov_done(a, -1, NULL);       /* click elsewhere: dismiss, swallow */
        }
        break;
    }
    case NTOS_EV_KEY_DOWN:
        if (e->key == KEY_ESC) ov_done(a, -1, NULL);
        else if (e->key == KEY_DOWN) o->hover = menu_step(a, o, o->hover, 1);
        else if (e->key == KEY_UP) o->hover = menu_step(a, o, o->hover < 0 ? 0 : o->hover, -1);
        else if (e->key == KEY_ENTER) { if (o->hover >= 0) ov_done(a, o->hover, NULL); }
        else if ((e->key == KEY_LEFT || e->key == KEY_RIGHT) && bar >= 0) {
            int n = a->def->nmenus, nb = (bar + (e->key == KEY_RIGHT ? 1 : n - 1)) % n;
            ov_done(a, -1, NULL);
            open_bar_menu(a, nb);
        }
        break;
    default: break;
    }
}

/* ------------------------------------------------------------------ message box / prompt */
void app_msgbox(struct app *a, int id, const char *title, const char *text, const char *b0, const char *b1, const char *b2)
{
    struct app_ov *o = ov_push(a, OV_MSG, id);
    if (!o) return;
    scpy(o->title, sizeof o->title, title); scpy(o->text, sizeof o->text, text);
    o->btn[0] = b0; o->btn[1] = b1; o->btn[2] = b2;
    o->nbtn = b2 ? 3 : b1 ? 2 : 1;
    o->cancel_idx = o->nbtn - 1;
}

void app_dialog_text(struct app *a, int id, const char *text)
{
    if (!a->nov || a->ov[a->nov - 1].id != id || a->ov[a->nov - 1].kind != OV_MSG) return;
    scpy(a->ov[a->nov - 1].text, sizeof a->ov[a->nov - 1].text, text);
    a->dirty = 1;
}

void app_dialog_close(struct app *a, int id, int result)
{
    if (a->nov && a->ov[a->nov - 1].id == id && a->ov[a->nov - 1].kind == OV_MSG) ov_done(a, result, NULL);
}

static struct ntos_surface cur_surf(struct app *a)
{
    struct ntos_surface s;
    memset(&s, 0, sizeof s);
    a->env->wm.surface(a->env->wm.ctx, a->win, &s);
    return s;
}

static struct ntos_rect msg_panel(struct app *a, const struct app_ov *o, int *text_h)
{
    struct ntos_surface s = cur_surf(a);
    int pw = 400;
    if (pw > s.width - 24) pw = s.width - 24;
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    int th_ = wrap_text(NULL, f, 0, 0, pw - 2 * NTOS_SPACE_L, o->text, 0);
    if (o->kind == OV_PROMPT) th_ = ntos_font_line(f);
    int ph = NTOS_SPACE_L + 26 + th_ + NTOS_SPACE_M + (o->kind == OV_PROMPT ? NTOS_CTRL_H + NTOS_SPACE_M : 0) + NTOS_CTRL_H + NTOS_SPACE_L;
    if (text_h) *text_h = th_;
    return ntos_rect_make((s.width - pw) / 2, (s.height - ph) / 2 - 20, pw, ph);
}

static void msg_buttons(struct app *a, const struct app_ov *o, const struct ntos_rect *p, struct ntos_rect *out)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    int x = p->x + p->w - NTOS_SPACE_L, y = p->y + p->h - NTOS_SPACE_L - NTOS_CTRL_H;
    (void)a;
    for (int i = o->nbtn - 1; i >= 0; i--) {
        int w = ntos_font_width(f, o->btn[i], -1) + 36;
        if (w < 88) w = 88;
        x -= w;
        out[i] = ntos_rect_make(x, y, w, NTOS_CTRL_H);
        x -= NTOS_SPACE_S;
    }
}

/* dialog buttons: the pointer is "hot" here even though a dialog is open */
static void dbtn(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                 const char *label, uint32_t state)
{
    if (ntos_rect_contains(r, a->mx, a->my)) state |= a->mdown ? NTOS_UI_PRESSED : NTOS_UI_HOVER;
    ntos_ui_button(gc, th, r, label, state);
}

static void paint_panel(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *p)
{
    ntos_shadow(gc, p, 22, 0, 8, th->shadow, p);
    ntos_round_rect(gc, p, NTOS_WIN_RADIUS, th->surface, th->border);
}

static void paint_msg(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, struct app_ov *o)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *b = ntos_font_get(NTOS_FONT_TITLE);
    int text_h;
    struct ntos_rect p = msg_panel(a, o, &text_h);
    paint_panel(gc, th, &p);
    int x = p.x + NTOS_SPACE_L, y = p.y + NTOS_SPACE_L;
    ntos_font_draw(gc, b, x, y, o->title, -1, th->text);
    y += 26;
    if (o->kind == OV_PROMPT) {
        ntos_font_draw(gc, f, x, y, o->text, -1, th->text_dim);
        y += ntos_font_line(f) + NTOS_SPACE_M;
        struct ntos_rect fr = ntos_rect_make(x, y, p.w - 2 * NTOS_SPACE_L, NTOS_CTRL_H);
        te_set_view(&o->te, &fr);
        te_paint(&o->te, gc, th, 1, a->blink_on);
    } else {
        wrap_text(gc, f, x, y, p.w - 2 * NTOS_SPACE_L, o->text, th->text);
    }
    struct ntos_rect br[3];
    msg_buttons(a, o, &p, br);
    for (int i = 0; i < o->nbtn; i++) {
        uint32_t st = i == o->sel ? NTOS_UI_DEFAULT : 0;
        if (i == o->sel) st |= NTOS_UI_FOCUS;
        dbtn(a, gc, th, &br[i], o->btn[i], st);
    }
}

void app_prompt(struct app *a, int id, const char *title, const char *label, const char *initial)
{
    struct app_ov *o = ov_push(a, OV_PROMPT, id);
    if (!o) return;
    scpy(o->title, sizeof o->title, title); scpy(o->text, sizeof o->text, label);
    o->btn[0] = "OK"; o->btn[1] = "Cancel"; o->nbtn = 2; o->cancel_idx = 1; o->sel = 0;
    te_init(&o->te, te_mem, a, a->env->clip, TE_SINGLE);
    o->te_live = 1;
    if (initial) { te_set_text(&o->te, initial, slen(initial)); te_select_all(&o->te); }
    a->wants_blink = 1;
}

static void prompt_accept(struct app *a, struct app_ov *o)
{
    size_t n;
    const char *t = te_flatten(&o->te, &n);
    char tmp[APP_RESULT_TEXT];
    scpy(tmp, sizeof tmp, t ? t : "");
    ov_done(a, 1, tmp);
}

static void msg_event(struct app *a, const struct ntos_event *e)
{
    struct app_ov *o = &a->ov[a->nov - 1];
    int prompt = o->kind == OV_PROMPT;
    struct ntos_rect p = msg_panel(a, o, NULL), br[3];
    msg_buttons(a, o, &p, br);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        for (int i = 0; i < o->nbtn; i++)
            if (ntos_rect_contains(&br[i], e->x, e->y)) {
                if (prompt) { if (i == 0) prompt_accept(a, o); else ov_done(a, 0, NULL); }
                else ov_done(a, i, NULL);
                return;
            }
    }
    if (prompt) {
        int r = te_event(&o->te, e, a->now);
        if (r & TE_ENTER) { prompt_accept(a, o); return; }
        if (e->type == NTOS_EV_KEY_DOWN && e->key == KEY_ESC) { ov_done(a, 0, NULL); return; }
        if (e->type == NTOS_EV_KEY_DOWN && e->key == KEY_TAB) o->sel = (o->sel + 1) % 2;
        return;
    }
    if (e->type == NTOS_EV_KEY_DOWN) {
        if (e->key == KEY_ESC) ov_done(a, o->cancel_idx, NULL);
        else if (e->key == KEY_ENTER || e->key == 0x58 || e->key == KEY_SPACE) ov_done(a, o->sel, NULL);
        else if (e->key == KEY_TAB || e->key == KEY_RIGHT || e->key == KEY_LEFT) {
            int back = (e->mods & NTOS_MOD_SHIFT) || e->key == KEY_LEFT;
            o->sel = (o->sel + (back ? o->nbtn - 1 : 1)) % o->nbtn;
        }
    }
}

/* ------------------------------------------------------------------ file dialog */
#define FD_ROW_H 28

static struct ntos_rect fd_panel(struct app *a)
{
    struct ntos_surface s = cur_surf(a);
    int pw = s.width - 40, ph = s.height - 40;
    if (pw > 600) pw = 600;
    if (ph > 440) ph = 440;
    if (pw < 320) pw = 320;
    if (ph < 260) ph = 260;
    return ntos_rect_make((s.width - pw) / 2, (s.height - ph) / 2, pw, ph);
}

struct fd_lay { struct ntos_rect up, path, list, name, cancel, ok, all; };

static struct fd_lay fd_layout(struct app *a)
{
    struct ntos_rect p = fd_panel(a);
    struct fd_lay l;
    int x = p.x + NTOS_SPACE_L, w = p.w - 2 * NTOS_SPACE_L;
    l.up = ntos_rect_make(x, p.y + 46, 64, 30);
    l.path = ntos_rect_make(x + 72, p.y + 46, w - 72, 30);
    int bottom = p.y + p.h - NTOS_SPACE_L - NTOS_CTRL_H;
    l.ok = ntos_rect_make(p.x + p.w - NTOS_SPACE_L - 96, bottom, 96, NTOS_CTRL_H);
    l.cancel = ntos_rect_make(l.ok.x - NTOS_SPACE_S - 96, bottom, 96, NTOS_CTRL_H);
    l.all = ntos_rect_make(x, bottom + (NTOS_CTRL_H - 20) / 2, 110, 20);       /* "All files" (only with a filter) */
    l.name = ntos_rect_make(x + 56, bottom - NTOS_SPACE_M - NTOS_CTRL_H, w - 56, NTOS_CTRL_H);
    l.list = ntos_rect_make(x, p.y + 84, w, l.name.y - NTOS_SPACE_M - (p.y + 84));
    return l;
}

static int fd_load(struct app *a, struct app_ov *o)
{
    if (o->ents.v) { app_free(a, o->ents.v); o->ents.v = 0; o->ents.n = 0; }
    struct fs_dirent *v; int n;
    int r = fs_list_dir(a->env->fs, a->env->realloc, a->env->ctx, o->dir, &v, &n);
    o->scroll = 0; o->nsel = -1;
    if (r < 0) { o->label[0] = 0; scpy(o->label, sizeof o->label, "Cannot read this folder"); return r; }
    if (o->filter[0] && !o->all_files) {
        int k = 0;
        for (int i = 0; i < n; i++) if (v[i].st.is_dir || fs_ext_is(v[i].name, o->filter)) v[k++] = v[i];
        n = k;
    }
    o->ents.v = v; o->ents.n = n;
    o->label[0] = 0;
    return 0;
}

void app_file_dialog(struct app *a, int id, int save, const char *title, const char *dir, const char *name, const char *filter)
{
    struct app_ov *o = ov_push(a, OV_FILE, id);
    if (!o) return;
    scpy(o->title, sizeof o->title, title);
    scpy(o->dir, sizeof o->dir, dir && dir[0] ? dir : "/");
    scpy(o->filter, sizeof o->filter, filter ? filter : "");
    o->all_files = 0;
    o->save = save; o->focus_name = save;
    o->btn[0] = save ? "Save" : "Open"; o->btn[1] = "Cancel"; o->nbtn = 2;
    te_init(&o->te, te_mem, a, a->env->clip, TE_SINGLE);
    o->te_live = 1;
    if (name && name[0]) { te_set_text(&o->te, name, slen(name)); te_select_all(&o->te); }
    a->wants_blink = 1;
    fd_load(a, o);
}

static void fd_enter_dir(struct app *a, struct app_ov *o, const char *path)
{
    char keep[FS_PATH_MAX];
    scpy(keep, sizeof keep, o->dir);
    scpy(o->dir, sizeof o->dir, path);
    if (fd_load(a, o) < 0) { scpy(o->dir, sizeof o->dir, keep); fd_load(a, o); scpy(o->label, sizeof o->label, "Cannot open that folder"); }
}

static void fd_up(struct app *a, struct app_ov *o)
{
    char up[FS_PATH_MAX];
    if (fs_dirname(o->dir, up, sizeof up) == 0) fd_enter_dir(a, o, up);
}

static void ov_finish_file(struct app *a, int result)
{
    struct app_ov *o = &a->ov[a->nov - 1];
    if (!result) { ov_done(a, 0, NULL); return; }
    char path[FS_PATH_MAX];
    scpy(path, sizeof path, o->text);                 /* the pending target was parked in o->text */
    ov_done(a, 1, path);
}

/* the user asked to accept what is in the name field (or the selected file) */
static void fd_accept(struct app *a, struct app_ov *o)
{
    size_t n;
    const char *t = te_flatten(&o->te, &n);
    char name[FS_PATH_MAX], path[FS_PATH_MAX];
    scpy(name, sizeof name, t ? t : "");
    if (!name[0]) { scpy(o->label, sizeof o->label, "Enter a file name"); return; }
    if (name[0] == '/') scpy(path, sizeof path, name);
    else if (fs_join(path, sizeof path, o->dir, name)) { scpy(o->label, sizeof o->label, "Name too long"); return; }
    struct fs_stat st;
    int exists = a->env->fs->stat(a->env->fs->ctx, path, &st) == 0;
    if (exists && st.is_dir) {                          /* typed a folder: go there */
        fd_enter_dir(a, o, path);
        te_set_text(&o->te, "", 0);
        return;
    }
    if (o->save) {
        if (fs_path_readonly(path)) { scpy(o->label, sizeof o->label, "/sys is read-only"); return; }
        scpy(o->text, sizeof o->text, path);
        if (exists) {
            app_msgbox(a, ID_OVERWRITE, "Replace file?", "A file with this name already exists. Replace it?", "Replace", "Cancel", 0);
            if (a->nov >= 2) a->ov[a->nov - 1].sel = 1;
            return;
        }
        ov_finish_file(a, 1);
    } else {
        if (!exists) { scpy(o->label, sizeof o->label, "File not found"); return; }
        scpy(o->text, sizeof o->text, path);
        ov_finish_file(a, 1);
    }
}

static int fd_rows(const struct fd_lay *l) { int r = l->list.h / FD_ROW_H; return r < 1 ? 1 : r; }

static void fd_select(struct app *a, struct app_ov *o, int i)
{
    (void)a;
    if (i < 0 || i >= o->ents.n) return;
    o->nsel = i;
    if (!o->ents.v[i].st.is_dir) te_set_text(&o->te, o->ents.v[i].name, slen(o->ents.v[i].name));
}

static void fd_activate(struct app *a, struct app_ov *o, int i)
{
    if (i < 0 || i >= o->ents.n) return;
    if (o->ents.v[i].st.is_dir) {
        char sub[FS_PATH_MAX];
        if (!fs_join(sub, sizeof sub, o->dir, o->ents.v[i].name)) { fd_enter_dir(a, o, sub); te_set_text(&o->te, "", 0); }
    } else {
        fd_select(a, o, i);
        fd_accept(a, o);
    }
}

static void fd_scroll_to(struct app_ov *o, const struct fd_lay *l, int i)
{
    int rows = fd_rows(l);
    if (i < o->scroll) o->scroll = i;
    if (i >= o->scroll + rows) o->scroll = i - rows + 1;
    if (o->scroll < 0) o->scroll = 0;
}

static void file_event(struct app *a, const struct ntos_event *e)
{
    struct app_ov *o = &a->ov[a->nov - 1];
    struct fd_lay l = fd_layout(a);
    int rows = fd_rows(&l);
    te_set_view(&o->te, &l.name);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (ntos_rect_contains(&l.up, e->x, e->y)) { fd_up(a, o); return; }
        if (ntos_rect_contains(&l.cancel, e->x, e->y)) { ov_done(a, 0, NULL); return; }
        if (o->filter[0] && ntos_rect_contains(&l.all, e->x, e->y)) { o->all_files = !o->all_files; fd_load(a, o); a->dirty = 1; return; }
        if (ntos_rect_contains(&l.ok, e->x, e->y)) {
            if (!o->save && o->nsel >= 0 && !o->focus_name) fd_activate(a, o, o->nsel);
            else fd_accept(a, o);
            return;
        }
        if (ntos_rect_contains(&l.list, e->x, e->y)) {
            int i = o->scroll + (e->y - l.list.y) / FD_ROW_H;
            o->focus_name = 0;
            if (i >= 0 && i < o->ents.n) {
                int dbl = i == o->last_click_row && a->now - o->last_click_ms <= (uint64_t)a->dbl_ms;
                o->last_click_row = i; o->last_click_ms = a->now;
                fd_select(a, o, i);
                if (dbl) fd_activate(a, o, i);
            }
            return;
        }
        if (ntos_rect_contains(&l.name, e->x, e->y)) o->focus_name = 1;
    }
    if (e->type == NTOS_EV_MOUSE_WHEEL && ntos_rect_contains(&l.list, e->x, e->y)) {
        o->scroll -= e->wheel * 3;
        int mx = o->ents.n - rows;
        if (o->scroll > mx) o->scroll = mx;
        if (o->scroll < 0) o->scroll = 0;
        return;
    }
    if (e->type == NTOS_EV_KEY_DOWN && e->key == KEY_TAB) { o->focus_name = !o->focus_name; return; }
    if (e->type == NTOS_EV_KEY_DOWN && e->key == KEY_ESC) { ov_done(a, 0, NULL); return; }
    if (!o->focus_name && e->type == NTOS_EV_KEY_DOWN && e->codepoint && !(e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT)))
        o->focus_name = 1;                              /* typing in the list starts typing a name */
    if (o->focus_name) {
        int r = te_event(&o->te, e, a->now);
        if (r & TE_ENTER) fd_accept(a, o);
        else if (r & TE_CHANGED) o->label[0] = 0;
        return;
    }
    if (e->type == NTOS_EV_KEY_DOWN && e->key) {
        if (e->key == KEY_DOWN) { fd_select(a, o, o->nsel < 0 ? 0 : o->nsel + 1 < o->ents.n ? o->nsel + 1 : o->nsel); fd_scroll_to(o, &l, o->nsel); }
        else if (e->key == KEY_UP) { fd_select(a, o, o->nsel <= 0 ? 0 : o->nsel - 1); fd_scroll_to(o, &l, o->nsel); }
        else if (e->key == KEY_PGDN) { fd_select(a, o, o->nsel + rows < o->ents.n ? o->nsel + rows : o->ents.n - 1); fd_scroll_to(o, &l, o->nsel); }
        else if (e->key == KEY_PGUP) { fd_select(a, o, o->nsel - rows > 0 ? o->nsel - rows : 0); fd_scroll_to(o, &l, o->nsel); }
        else if (e->key == KEY_HOME) { fd_select(a, o, 0); fd_scroll_to(o, &l, 0); }
        else if (e->key == KEY_END) { fd_select(a, o, o->ents.n - 1); fd_scroll_to(o, &l, o->ents.n - 1); }
        else if (e->key == KEY_ENTER || e->key == 0x58) { if (o->nsel >= 0) fd_activate(a, o, o->nsel); else fd_accept(a, o); }
        else if (e->key == KEY_BACKSPACE) fd_up(a, o);
    }
}

static void paint_file(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, struct app_ov *o)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *b = ntos_font_get(NTOS_FONT_TITLE),
                           *c = ntos_font_get(NTOS_FONT_CAPTION);
    struct ntos_rect p = fd_panel(a);
    struct fd_lay l = fd_layout(a);
    paint_panel(gc, th, &p);
    ntos_font_draw(gc, b, p.x + NTOS_SPACE_L, p.y + NTOS_SPACE_L, o->title, -1, th->text);
    dbtn(a, gc, th, &l.up, "Up", 0);
    ntos_round_rect(gc, &l.path, NTOS_CTRL_RADIUS, th->bg, th->border);
    ntos_font_draw_ellipsis(gc, f, l.path.x + 10, l.path.y + (l.path.h - ntos_font_height(f)) / 2, o->dir, -1, l.path.w - 20, th->text);
    ntos_round_rect(gc, &l.list, NTOS_CTRL_RADIUS, th->bg, th->border);
    struct ntos_rect old = ntos_gc_push_clip(gc, &l.list);
    int rows = fd_rows(&l);
    for (int r = 0; r < rows + 1 && o->scroll + r < o->ents.n; r++) {
        int i = o->scroll + r, y = l.list.y + r * FD_ROW_H;
        const struct fs_dirent *e = &o->ents.v[i];
        struct ntos_rect row = ntos_rect_make(l.list.x + 3, y + 1, l.list.w - 6 - NTOS_SCROLL_W, FD_ROW_H - 2);
        if (i == o->nsel) ntos_round_rect(gc, &row, 5, th->accent_soft, 0);
        ntos_icon_draw(gc, th, e->st.is_dir ? NTOS_ICON_FOLDER : ntos_icon_for_name(e->name), row.x + 8, y + 5, 18);
        char sz[24];
        int szw = 0;
        if (!e->st.is_dir) { fs_format_size(e->st.size, sz, sizeof sz); szw = ntos_font_width(c, sz, -1); ntos_font_draw(gc, c, row.x + row.w - 10 - szw, y + (FD_ROW_H - ntos_font_height(c)) / 2, sz, -1, th->text_dim); }
        ntos_font_draw_ellipsis(gc, f, row.x + 36, y + (FD_ROW_H - ntos_font_height(f)) / 2, e->name, -1, row.w - 36 - szw - 20, th->text);
    }
    ntos_gc_restore_clip(gc, old);
    struct ntos_rect sb = ntos_rect_make(l.list.x + l.list.w - NTOS_SCROLL_W - 3, l.list.y + 3, NTOS_SCROLL_W, l.list.h - 6);
    ntos_ui_scrollbar(gc, th, &sb, o->scroll, rows < o->ents.n ? rows : o->ents.n, o->ents.n);
    ntos_font_draw(gc, f, p.x + NTOS_SPACE_L, l.name.y + (l.name.h - ntos_font_height(f)) / 2, "Name", -1, th->text_dim);
    te_set_view(&o->te, &l.name);
    te_paint(&o->te, gc, th, o->focus_name, a->blink_on);
    if (o->label[0]) ntos_font_draw(gc, c, l.name.x, l.name.y - NTOS_SPACE_M + 1, o->label, -1, th->link);
    if (o->filter[0]) ntos_ui_checkbox(gc, th, l.all.x, l.all.y, "All files", o->all_files ? NTOS_UI_CHECKED : 0);
    dbtn(a, gc, th, &l.cancel, "Cancel", 0);
    dbtn(a, gc, th, &l.ok, o->btn[0], NTOS_UI_DEFAULT);
}

struct ntos_rect app_file_dialog_all_rect(struct app *a)
{
    if (!a->nov || a->ov[a->nov - 1].kind != OV_FILE || !a->ov[a->nov - 1].filter[0]) return ntos_rect_make(0, 0, 0, 0);
    return fd_layout(a).all;
}

/* ------------------------------------------------------------------ overlay dispatch */
static void paint_overlays(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct ntos_surface *s = gc->surf;
    struct ntos_rect all = ntos_rect_make(0, 0, s->width, s->height);
    for (int i = 0; i < a->nov; i++) {
        struct app_ov *o = &a->ov[i];
        if (o->kind != OV_MENU) ntos_fill_rect(gc, &all, th->shadow);
        switch (o->kind) {
        case OV_MENU: paint_menu(a, gc, th, o); break;
        case OV_MSG: case OV_PROMPT: paint_msg(a, gc, th, o); break;
        case OV_FILE: paint_file(a, gc, th, o); break;
        default: break;
        }
    }
}

static void ov_event(struct app *a, const struct ntos_event *e)
{
    struct app_ov *o = &a->ov[a->nov - 1];
    switch (o->kind) {
    case OV_MENU: menu_event(a, e); break;
    case OV_MSG: case OV_PROMPT: msg_event(a, e); break;
    case OV_FILE: file_event(a, e); break;
    default: break;
    }
}

/* ------------------------------------------------------------------ menu bar */
static void paint_menubar(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    struct ntos_surface *s = gc->surf;
    struct ntos_rect bar = ntos_rect_make(0, 0, s->width, APP_MENUBAR_H);
    ntos_fill_rect(gc, &bar, th->surface);
    ntos_hline(gc, 0, APP_MENUBAR_H - 1, s->width, th->border);
    struct ntos_rect rc[8];
    bar_rects(a, rc, 8);
    int open = a->nov && a->ov[0].kind == OV_MENU ? a->ov[0].bar_menu : -1;
    for (int i = 0; i < a->def->nmenus && i < 8; i++) {
        if (i == open || (open < 0 && i == a->bar_hover && !a->nov)) ntos_round_rect(gc, &rc[i], 5, th->accent_soft, 0);
        ntos_font_draw(gc, f, rc[i].x + 12, rc[i].y + (rc[i].h - ntos_font_height(f)) / 2, a->def->menus[i].title, -1, th->text);
    }
}

static int menubar_event(struct app *a, const struct ntos_event *e)
{
    struct ntos_rect rc[8];
    bar_rects(a, rc, 8);
    int hit = -1;
    for (int i = 0; i < a->def->nmenus && i < 8; i++) if (ntos_rect_contains(&rc[i], e->x, e->y)) hit = i;
    if (e->type == NTOS_EV_MOUSE_MOVE) { a->bar_hover = hit; return 1; }
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        if (hit >= 0) open_bar_menu(a, hit);
        return 1;
    }
    return 0;
}

static int shortcut(struct app *a, const struct ntos_event *e)
{
    uint16_t m = (uint16_t)(e->mods & (NTOS_MOD_SHIFT | NTOS_MOD_CTRL | NTOS_MOD_ALT));
    for (int i = 0; i < a->def->nmenus; i++)
        for (int k = 0; k < a->def->menus[i].n; k++) {
            const struct app_menu_item *it = &a->def->menus[i].items[k];
            if (it->key && it->key == e->key && it->mods == m) {
                if (item_state(a, it) & APP_CMD_DISABLED) return 1;
                if (a->def->command) a->def->command(a, it->cmd);
                return 1;
            }
        }
    return 0;
}

/* ------------------------------------------------------------------ lifecycle */
static void dispatch(struct app *a, const struct ntos_event *e)
{
    switch (e->type) {
    case NTOS_EV_CLOSE:
        if (!a->def->close_request || a->def->close_request(a)) a->quit = 1;
        a->dirty = 1;
        return;
    case NTOS_EV_REDRAW: a->dirty = 1; return;
    case NTOS_EV_RESIZE:
        a->dirty = 1;
        if (a->def->resized) a->def->resized(a);
        return;
    case NTOS_EV_VISIBLE:
        a->hidden = e->button ? 0 : 1;
        if (!a->hidden) a->dirty = 1;
        break;
    case NTOS_EV_FOCUS:
        a->focused = e->button ? 1 : 0;
        a->blink_on = 1; a->blink_phase = a->now / 530;
        if (!a->focused) a->mdown = 0;
        a->dirty = 1;
        break;
    case NTOS_EV_MOUSE_MOVE:
        if (e->x < 0 || e->y < 0) { a->mx = a->my = -1000; a->bar_hover = -1; }
        else { a->mx = e->x; a->my = e->y; }
        a->dirty = 1;
        break;
    case NTOS_EV_MOUSE_DOWN: if (e->button == NTOS_BTN_LEFT) a->mdown = 1; a->mx = e->x; a->my = e->y; a->dirty = 1; break;
    case NTOS_EV_MOUSE_UP: if (e->button == NTOS_BTN_LEFT) a->mdown = 0; a->dirty = 1; break;
    default: break;
    }
    if (e->type == NTOS_EV_KEY_DOWN || e->type == NTOS_EV_KEY_UP || e->type == NTOS_EV_MOUSE_WHEEL) a->dirty = 1;
    a->blink_on = 1; a->blink_phase = a->now / 530;
    if (a->nov) { ov_event(a, e); return; }
    if (e->type == NTOS_EV_KEY_DOWN && e->key && a->def->nmenus && shortcut(a, e)) return;
    if (a->def->nmenus && (e->type == NTOS_EV_MOUSE_MOVE || e->type == NTOS_EV_MOUSE_DOWN) &&
        e->y >= 0 && e->y < APP_MENUBAR_H) {
        if (menubar_event(a, e)) return;
    }
    if (e->type == NTOS_EV_MOUSE_MOVE) a->bar_hover = -1;
    if (a->def->event) a->def->event(a, e);
}

static void paint(struct app *a)
{
    struct ntos_surface s;
    if (a->env->wm.surface(a->env->wm.ctx, a->win, &s) || !s.pixels) return;
    struct ntos_gc gc;
    ntos_gc_init(&gc, &s);
    const struct ntos_theme *th = app_theme(a);
    struct ntos_rect all = ntos_rect_make(0, 0, s.width, s.height);
    ntos_fill_rect(&gc, &all, th->bg);
    int mb = a->def->nmenus ? APP_MENUBAR_H : 0;
    a->content = ntos_rect_make(0, mb, s.width, s.height - mb);
    ntos_gc_set_clip(&gc, &a->content);
    if (a->def->paint) a->def->paint(a, &gc, th);
    ntos_gc_set_clip(&gc, &all);
    if (mb) paint_menubar(a, &gc, th);
    paint_overlays(a, &gc, th);
    a->env->wm.present(a->env->wm.ctx, a->win, NULL, 0);
    a->dirty = 0;
}

struct app *app_create(const struct app_env *env, const struct app_def *def, const char *arg)
{
    size_t hdr = (sizeof(struct app) + 15) & ~(size_t)15;
    struct app *a = env->realloc(env->ctx, NULL, hdr + def->state_size);
    if (!a) return NULL;
    memset(a, 0, hdr + def->state_size);
    a->env = env; a->def = def; a->state = (char *)a + hdr;
    a->bar_hover = -1; a->mx = a->my = -1000; a->focused = 1;
    a->now = env->now_ms(env->ctx);
    a->dbl_ms = NTOS_DBLCLICK_DEFAULT;
    struct ntos_input_config ic;
    if (env->input_config && env->input_config(env->ctx, 0, &ic) == 0 && ic.dblclick_ms) a->dbl_ms = ic.dblclick_ms;
    struct ntos_win_desc d;
    memset(&d, 0, sizeof d);
    d.title = def->name; d.x = NTOS_WIN_POS_AUTO; d.y = NTOS_WIN_POS_AUTO;
    d.width = def->width; d.height = def->height;
    d.flags = NTOS_WIN_DECORATED | NTOS_WIN_RESIZABLE | def->win_flags;
    a->win = env->wm.create(env->wm.ctx, &d);
    if (a->win <= 0) { env->realloc(env->ctx, a, 0); return NULL; }
    a->theme_seen = app_theme_code(a);
    env->wm.set(env->wm.ctx, a->win, NTOS_WINP_ICON, (uint64_t)ntos_icon_for_app_id(def->id) + 1);   /* taskbar icon */
    if (def->init && def->init(a, arg) < 0) {
        env->wm.destroy(env->wm.ctx, a->win);
        env->realloc(env->ctx, a, 0);
        return NULL;
    }
    a->dirty = 1;
    paint(a);
    return a;
}

int app_pump(struct app *a)
{
    const struct app_env *env = a->env;
    a->now = env->now_ms(env->ctx);
    struct ntos_event e;
    while (!a->quit && env->wm.next_event(env->wm.ctx, a->win, &e)) dispatch(a, &e);
    if (a->quit) return 0;
    uint32_t code = app_theme_code(a);
    if (code != a->theme_seen) { a->theme_seen = code; a->dirty = 1; }
    if (a->wants_blink || a->nov) {
        uint64_t ph = a->now / 530;
        if (ph != a->blink_phase) { a->blink_phase = ph; a->blink_on = !a->blink_on; a->dirty = 1; }
    }
    if (a->def->tick) a->def->tick(a, a->now);
    if (a->quit) return 0;
    if (a->dirty) paint(a);
    return 1;
}

void app_destroy(struct app *a)
{
    if (!a) return;
    while (a->nov) ov_free(a, &a->ov[--a->nov]);
    if (a->def->done) a->def->done(a);
    a->env->wm.destroy(a->env->wm.ctx, a->win);
    a->env->realloc(a->env->ctx, a, 0);
}

int app_run(const struct app_env *env, const struct app_def *def, const char *arg)
{
    struct app *a = app_create(env, def, arg);
    if (!a) return -NTOS_ENOMEM;
    while (app_pump(a)) if (env->sleep_ms) env->sleep_ms(env->ctx, a->wants_fast ? 8 : 60);
    app_destroy(a);
    return 0;
}
