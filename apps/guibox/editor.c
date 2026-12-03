/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Text Editor: new / open / save / save as, dirty indicator, find + replace, go to line,
 * word wrap, line numbers, confirm on close with unsaved changes. */
#include <string.h>
#include "../../gui/app/apps.h"

enum { C_NEW = 1, C_OPEN, C_SAVE, C_SAVEAS, C_CLOSE, C_UNDO, C_REDO, C_CUT, C_COPY, C_PASTE, C_SELALL,
       C_FIND, C_FINDNEXT, C_FINDPREV, C_REPLACE, C_GOTO, C_WRAP, C_LINENUM, C_MONO };
enum { D_OPEN = 1, D_SAVEAS, D_UNSAVED, D_GOTO, D_ERROR };
enum { PA_NONE, PA_NEW, PA_OPEN, PA_CLOSE };
enum { F_MAIN, F_FIND, F_REPL };

#define STATUS_H 26
#define FINDBAR_H 78

struct ed {
    struct textedit te, find, repl;
    char path[FS_PATH_MAX];
    char status[96];
    int has_path, show_find, focus, case_sens, pending, title_dirty, title_valid;
    char title_doc[FS_NAME_MAX];
};

#define ED(a) ((struct ed *)(a)->state)

static const struct app_menu_item FILE_ITEMS[] = {
    { "New", "Ctrl+N", C_NEW, 0x11, NTOS_MOD_CTRL },
    { "Open...", "Ctrl+O", C_OPEN, 0x12, NTOS_MOD_CTRL },
    { "Save", "Ctrl+S", C_SAVE, 0x16, NTOS_MOD_CTRL },
    { "Save As...", "Ctrl+Shift+S", C_SAVEAS, 0x16, NTOS_MOD_CTRL | NTOS_MOD_SHIFT },
    APP_SEP,
    { "Close", "Ctrl+W", C_CLOSE, 0x1A, NTOS_MOD_CTRL },
};
static const struct app_menu_item EDIT_ITEMS[] = {
    { "Undo", "Ctrl+Z", C_UNDO, 0x1D, NTOS_MOD_CTRL },
    { "Redo", "Ctrl+Y", C_REDO, 0x1C, NTOS_MOD_CTRL },
    APP_SEP,
    { "Cut", "Ctrl+X", C_CUT, 0x1B, NTOS_MOD_CTRL },
    { "Copy", "Ctrl+C", C_COPY, 0x06, NTOS_MOD_CTRL },
    { "Paste", "Ctrl+V", C_PASTE, 0x19, NTOS_MOD_CTRL },
    { "Select All", "Ctrl+A", C_SELALL, 0x04, NTOS_MOD_CTRL },
    APP_SEP,
    { "Find...", "Ctrl+F", C_FIND, 0x09, NTOS_MOD_CTRL },
    { "Find Next", "F3", C_FINDNEXT, KEY_F3, 0 },
    { "Find Previous", "Shift+F3", C_FINDPREV, KEY_F3, NTOS_MOD_SHIFT },
    { "Replace...", "Ctrl+H", C_REPLACE, 0x0B, NTOS_MOD_CTRL },
    { "Go to Line...", "Ctrl+G", C_GOTO, 0x0A, NTOS_MOD_CTRL },
};
static const struct app_menu_item VIEW_ITEMS[] = {
    { "Word wrap", 0, C_WRAP, 0, 0 },
    { "Line numbers", 0, C_LINENUM, 0, 0 },
    { "Monospace font", 0, C_MONO, 0, 0 },
};
static const struct app_menu MENUS[] = {
    { "File", FILE_ITEMS, 6 }, { "Edit", EDIT_ITEMS, 13 }, { "View", VIEW_ITEMS, 3 },
};
static const struct app_menu_item CTX_ITEMS[] = {
    { "Undo", "Ctrl+Z", C_UNDO, 0, 0 }, APP_SEP,
    { "Cut", "Ctrl+X", C_CUT, 0, 0 }, { "Copy", "Ctrl+C", C_COPY, 0, 0 }, { "Paste", "Ctrl+V", C_PASTE, 0, 0 },
    APP_SEP, { "Select All", "Ctrl+A", C_SELALL, 0, 0 },
};

static struct textedit *cur_te(struct ed *e) { return e->focus == F_FIND ? &e->find : e->focus == F_REPL ? &e->repl : &e->te; }

static void say(struct ed *e, const char *s) { app_copy(e->status, sizeof e->status, s); e->status[sizeof e->status - 1] = 0; }

static void sync_title(struct app *a, int force)
{
    struct ed *e = ED(a);
    int dirty = te_dirty(&e->te);
    if (!force && e->title_valid && dirty == e->title_dirty) return;
    e->title_valid = 1; e->title_dirty = dirty;
    app_set_title(a, e->has_path ? fs_base(e->path) : "Untitled", dirty);
}

/* ---- file operations ---- */
static void error_box(struct app *a, const char *what, int err)
{
    char msg[APP_RESULT_TEXT];
    msg[0] = 0;
    app_cat(msg, sizeof msg, what);
    app_cat(msg, sizeof msg, "\n");
    app_cat(msg, sizeof msg, app_err_text(err));
    app_msgbox(a, D_ERROR, "Text Editor", msg, "OK", 0, 0);
}

static int load_file(struct app *a, const char *path)
{
    struct ed *e = ED(a);
    char *data; size_t len;
    int r = fs_read_file(a->env->fs, a->env->realloc, a->env->ctx, path, &data, &len);
    if (r < 0) { error_box(a, "Could not open the file.", r); return r; }
    te_set_text(&e->te, data, len);
    app_free(a, data);
    app_copy(e->path, sizeof e->path, path);
    e->has_path = 1;
    te_mark_clean(&e->te);
    say(e, "");
    sync_title(a, 1);
    return 0;
}

static int save_to(struct app *a, const char *path)
{
    struct ed *e = ED(a);
    size_t len;
    const char *data = te_flatten(&e->te, &len);
    if (!data) { error_box(a, "Could not save the file.", -NTOS_ENOMEM); return -NTOS_ENOMEM; }
    int r = fs_write_file(a->env->fs, path, data, len);
    if (r < 0) { error_box(a, "Could not save the file.", r); return r; }
    app_copy(e->path, sizeof e->path, path);
    e->has_path = 1;
    te_mark_clean(&e->te);
    say(e, "Saved");
    sync_title(a, 1);
    return 0;
}

static void start_saveas(struct app *a)
{
    struct ed *e = ED(a);
    char dir[FS_PATH_MAX];
    if (e->has_path) fs_dirname(e->path, dir, sizeof dir); else app_copy(dir, sizeof dir, "/");
    app_file_dialog(a, D_SAVEAS, 1, "Save As", dir, e->has_path ? fs_base(e->path) : "untitled.txt", "");
}

static void run_pending(struct app *a)
{
    struct ed *e = ED(a);
    int p = e->pending;
    e->pending = PA_NONE;
    if (p == PA_NEW) {
        te_set_text(&e->te, "", 0); te_mark_clean(&e->te);
        e->has_path = 0; e->path[0] = 0; say(e, ""); sync_title(a, 1);
    } else if (p == PA_OPEN) {
        char dir[FS_PATH_MAX];
        if (e->has_path) fs_dirname(e->path, dir, sizeof dir); else app_copy(dir, sizeof dir, "/");
        app_file_dialog(a, D_OPEN, 0, "Open", dir, "", "");
    } else if (p == PA_CLOSE) app_quit(a);
}

static void guard(struct app *a, int action)
{
    struct ed *e = ED(a);
    e->pending = action;
    if (!te_dirty(&e->te)) { run_pending(a); return; }
    char msg[APP_RESULT_TEXT];
    app_copy(msg, sizeof msg, "Save changes to ");
    app_cat(msg, sizeof msg, e->has_path ? fs_base(e->path) : "Untitled");
    app_cat(msg, sizeof msg, "?\nYour changes will be lost if you don't save them.");
    app_msgbox(a, D_UNSAVED, "Unsaved changes", msg, "Save", "Don't save", "Cancel");
}

/* ---- find / replace ---- */
static unsigned find_flags(struct ed *e) { return e->case_sens ? TE_FIND_CASE : 0; }

static const char *find_text(struct ed *e, size_t *n) { return te_flatten(&e->find, n); }

static int do_find(struct app *a, int backward, int from_sel_start)
{
    struct ed *e = ED(a);
    size_t n;
    const char *needle = find_text(e, &n);
    if (!needle || !n) { say(e, ""); return 0; }
    char nd[256];
    if (n >= sizeof nd) n = sizeof nd - 1;
    memcpy(nd, needle, n);
    size_t s0, s1, at;
    te_selection(&e->te, &s0, &s1);
    size_t from = backward ? s0 : (from_sel_start ? s0 : s1);
    int wrapped = 0, ok = te_find(&e->te, nd, n, find_flags(e) | (backward ? TE_FIND_BACK : 0), from, &at);
    if (!ok) {
        wrapped = 1;
        ok = te_find(&e->te, nd, n, find_flags(e) | (backward ? TE_FIND_BACK : 0), backward ? te_len(&e->te) : 0, &at);
    }
    if (!ok) { say(e, "No matches"); return 0; }
    te_select(&e->te, at, at + n);
    te_scroll_to_caret(&e->te);
    say(e, wrapped ? "Search wrapped around" : "");
    return 1;
}

static void do_replace(struct app *a)
{
    struct ed *e = ED(a);
    size_t n, rn, s0, s1;
    const char *needle = find_text(e, &n);
    if (!needle || !n) return;
    char nd[256], rp[256];
    if (n >= sizeof nd) n = sizeof nd - 1;
    memcpy(nd, needle, n);
    const char *r = te_flatten(&e->repl, &rn);
    if (rn >= sizeof rp) rn = sizeof rp - 1;
    if (r) memcpy(rp, r, rn); else rn = 0;
    te_selection(&e->te, &s0, &s1);
    size_t at;
    int sel_matches = 0;
    if (s1 - s0 == n) {
        char cur[256];
        te_copy(&e->te, s0, s1, cur);
        size_t k = 0;
        while (k < n && (e->case_sens ? cur[k] == nd[k] : (cur[k] | 32) == (nd[k] | 32) || cur[k] == nd[k])) k++;
        sel_matches = k == n;
    }
    if (!sel_matches) { do_find(a, 0, 1); return; }
    te_replace_range(&e->te, s0, s1, rp, rn);
    (void)at;
    do_find(a, 0, 0);
}

static void do_replace_all(struct app *a)
{
    struct ed *e = ED(a);
    size_t n, rn;
    const char *needle = find_text(e, &n);
    if (!needle || !n) return;
    char nd[256], rp[256];
    if (n >= sizeof nd) n = sizeof nd - 1;
    memcpy(nd, needle, n);
    const char *r = te_flatten(&e->repl, &rn);
    if (rn >= sizeof rp) rn = sizeof rp - 1;
    if (r) memcpy(rp, r, rn); else rn = 0;
    int c = te_replace_all(&e->te, nd, n, rp, rn, find_flags(e));
    char msg[48];
    msg[0] = 0;
    app_cat_u(msg, sizeof msg, (uint64_t)c);
    app_cat(msg, sizeof msg, c == 1 ? " replacement" : " replacements");
    say(e, msg);
    te_scroll_to_caret(&e->te);
}

static void open_find(struct app *a, int focus)
{
    struct ed *e = ED(a);
    e->show_find = 1; e->focus = focus;
    size_t s0, s1;
    te_selection(&e->te, &s0, &s1);
    if (s1 > s0 && s1 - s0 < 120) {
        char tmp[128];
        size_t n = te_copy(&e->te, s0, s1, tmp);
        int nl = 0;
        for (size_t i = 0; i < n; i++) if (tmp[i] == '\n') nl = 1;
        if (!nl) { te_set_text(&e->find, tmp, n); }
    }
    te_select_all(&e->find);
    a->wants_blink = 1;
}

/* ---- commands ---- */
static void command(struct app *a, int cmd)
{
    struct ed *e = ED(a);
    struct textedit *t = cur_te(e);
    switch (cmd) {
    case C_NEW: guard(a, PA_NEW); break;
    case C_OPEN: guard(a, PA_OPEN); break;
    case C_SAVE: if (e->has_path) save_to(a, e->path); else start_saveas(a); break;
    case C_SAVEAS: start_saveas(a); break;
    case C_CLOSE: guard(a, PA_CLOSE); break;
    case C_UNDO: te_undo(t); te_scroll_to_caret(t); break;
    case C_REDO: te_redo(t); te_scroll_to_caret(t); break;
    case C_CUT: te_cut(t); te_scroll_to_caret(t); break;
    case C_COPY: te_copy_sel(t); break;
    case C_PASTE: te_paste(t); te_scroll_to_caret(t); break;
    case C_SELALL: te_select_all(t); break;
    case C_FIND: open_find(a, F_FIND); break;
    case C_REPLACE: open_find(a, F_REPL); break;
    case C_FINDNEXT: if (!e->show_find) open_find(a, F_FIND); else do_find(a, 0, 0); break;
    case C_FINDPREV: if (!e->show_find) open_find(a, F_FIND); else do_find(a, 1, 0); break;
    case C_GOTO: {
        int line, col;
        te_caret_line_col(&e->te, &line, &col);
        char init[16];
        app_u64(init, (uint64_t)line);
        app_prompt(a, D_GOTO, "Go to line", "Line number", init);
        break;
    }
    case C_WRAP: te_set_flags(&e->te, e->te.flags ^ TE_WRAP); te_scroll_to_caret(&e->te); break;
    case C_LINENUM: te_set_flags(&e->te, e->te.flags ^ TE_LINENUM); break;
    case C_MONO: te_set_flags(&e->te, e->te.flags ^ TE_MONO); te_scroll_to_caret(&e->te); break;
    default: break;
    }
}

static unsigned cmd_state(struct app *a, int cmd)
{
    struct ed *e = ED(a);
    struct textedit *t = cur_te(e);
    switch (cmd) {
    case C_UNDO: return te_can_undo(t) ? 0 : APP_CMD_DISABLED;
    case C_REDO: return te_can_redo(t) ? 0 : APP_CMD_DISABLED;
    case C_CUT: return te_has_selection(t) ? 0 : APP_CMD_DISABLED;
    case C_COPY: return te_has_selection(t) ? 0 : APP_CMD_DISABLED;
    case C_WRAP: return (e->te.flags & TE_WRAP) ? APP_CMD_CHECKED : 0;
    case C_LINENUM: return (e->te.flags & TE_LINENUM) ? APP_CMD_CHECKED : 0;
    case C_MONO: return (e->te.flags & TE_MONO) ? APP_CMD_CHECKED : 0;
    default: return 0;
    }
}

static void dialog_done(struct app *a, int id, int result, const char *text)
{
    struct ed *e = ED(a);
    switch (id) {
    case D_OPEN:
        if (result == 1) { e->pending = PA_NONE; load_file(a, text); } else e->pending = PA_NONE;
        break;
    case D_SAVEAS:
        if (result == 1) { if (save_to(a, text) == 0) run_pending(a); else e->pending = PA_NONE; }
        else e->pending = PA_NONE;
        break;
    case D_UNSAVED:
        if (result == 0) {                               /* Save */
            if (e->has_path) { if (save_to(a, e->path) == 0) run_pending(a); else e->pending = PA_NONE; }
            else start_saveas(a);
        } else if (result == 1) run_pending(a);           /* Don't save */
        else e->pending = PA_NONE;                        /* Cancel */
        break;
    case D_GOTO:
        if (result == 1) {
            int v = 0;
            for (const char *p = text; *p; p++) if (*p >= '0' && *p <= '9' && v < 100000000) v = v * 10 + (*p - '0');
            if (v > 0) te_goto_line(&e->te, v);
        }
        break;
    default: break;
    }
}

static int close_request(struct app *a)
{
    struct ed *e = ED(a);
    if (!te_dirty(&e->te)) return 1;
    if (app_modal(a)) return 0;
    guard(a, PA_CLOSE);
    return 0;
}

/* ---- layout ---- */
struct elay { struct ntos_rect text, status, find, repl, prev, next, cs, rep, all, close, fbar; };

static struct elay layout(struct app *a)
{
    struct ed *e = ED(a);
    struct ntos_rect c = a->content;
    struct elay l;
    memset(&l, 0, sizeof l);
    int top = c.y;
    if (e->show_find) {
        l.fbar = ntos_rect_make(c.x, top, c.w, FINDBAR_H);
        int x = c.x + NTOS_SPACE_M, w = c.w - 2 * NTOS_SPACE_M, bw = 64;
        l.close = ntos_rect_make(c.x + c.w - NTOS_SPACE_M - 32, top + 8, 32, 28);
        l.cs = ntos_rect_make(l.close.x - 8 - 40, top + 8, 40, 28);
        l.next = ntos_rect_make(l.cs.x - 8 - bw, top + 8, bw, 28);
        l.prev = ntos_rect_make(l.next.x - 8 - bw, top + 8, bw, 28);
        l.find = ntos_rect_make(x, top + 6, l.prev.x - 8 - x, 32);
        l.all = ntos_rect_make(l.cs.x + l.cs.w - 72, top + 42, 72, 28);
        l.rep = ntos_rect_make(l.all.x - 8 - 84, top + 42, 84, 28);
        l.repl = ntos_rect_make(x, top + 40, l.rep.x - 8 - x, 32);
        (void)w;
        top += FINDBAR_H;
    }
    l.status = ntos_rect_make(c.x, c.y + c.h - STATUS_H, c.w, STATUS_H);
    l.text = ntos_rect_make(c.x, top, c.w, l.status.y - top);
    return l;
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct ed *e = ED(a);
    struct elay l = layout(a);
    const struct ntos_font *c = ntos_font_get(NTOS_FONT_CAPTION);
    if (e->show_find) {
        ntos_fill_rect(gc, &l.fbar, th->surface);
        ntos_hline(gc, l.fbar.x, l.fbar.y + l.fbar.h - 1, l.fbar.w, th->border);
        te_set_view(&e->find, &l.find); te_paint(&e->find, gc, th, e->focus == F_FIND, a->blink_on);
        te_set_view(&e->repl, &l.repl); te_paint(&e->repl, gc, th, e->focus == F_REPL, a->blink_on);
        app_button(a, gc, th, &l.prev, "Prev", 0);
        app_button(a, gc, th, &l.next, "Next", 0);
        app_button(a, gc, th, &l.cs, "Aa", e->case_sens ? NTOS_UI_CHECKED | NTOS_UI_DEFAULT : 0);
        app_button(a, gc, th, &l.close, "x", 0);
        app_button(a, gc, th, &l.rep, "Replace", 0);
        app_button(a, gc, th, &l.all, "All", 0);
    }
    te_set_view(&e->te, &l.text);
    te_paint(&e->te, gc, th, e->focus == F_MAIN && !app_modal(a), a->blink_on);
    /* status bar */
    ntos_fill_rect(gc, &l.status, th->surface);
    ntos_hline(gc, l.status.x, l.status.y, l.status.w, th->border);
    int line, col;
    te_caret_line_col(&e->te, &line, &col);
    char s[96];
    s[0] = 0;
    app_cat(s, sizeof s, "Ln "); app_cat_u(s, sizeof s, (uint64_t)line);
    app_cat(s, sizeof s, ", Col "); app_cat_u(s, sizeof s, (uint64_t)col);
    app_cat(s, sizeof s, "     "); app_cat_u(s, sizeof s, te_len(&e->te)); app_cat(s, sizeof s, " bytes     UTF-8");
    int ty = l.status.y + (l.status.h - ntos_font_height(c)) / 2;
    ntos_font_draw(gc, c, l.status.x + NTOS_SPACE_M, ty, s, -1, th->text_dim);
    if (e->status[0]) {
        int w = ntos_font_width(c, e->status, -1);
        ntos_font_draw(gc, c, l.status.x + l.status.w - NTOS_SPACE_M - w, ty, e->status, -1, th->link);
    }
    if (e->te.flags & TE_WRAP) {
        int w = ntos_font_width(c, "Wrap", -1);
        ntos_font_draw(gc, c, l.status.x + l.status.w - 3 * NTOS_SPACE_M - w - ntos_font_width(c, e->status, -1) - 20, ty, "Wrap", -1, th->text_dim);
    }
}

static int event(struct app *a, const struct ntos_event *ev)
{
    struct ed *e = ED(a);
    struct elay l = layout(a);
    struct textedit *t = cur_te(e);
    if (ev->type == NTOS_EV_MOUSE_DOWN && ev->button == NTOS_BTN_RIGHT && ntos_rect_contains(&l.text, ev->x, ev->y)) {
        e->focus = F_MAIN;
        app_popup_menu(a, ev->x, ev->y, CTX_ITEMS, 7);
        return 1;
    }
    if (e->show_find && ev->type == NTOS_EV_MOUSE_DOWN && ev->button == NTOS_BTN_LEFT) {
        if (ntos_rect_contains(&l.prev, ev->x, ev->y)) { do_find(a, 1, 0); return 1; }
        if (ntos_rect_contains(&l.next, ev->x, ev->y)) { do_find(a, 0, 0); return 1; }
        if (ntos_rect_contains(&l.cs, ev->x, ev->y)) { e->case_sens = !e->case_sens; return 1; }
        if (ntos_rect_contains(&l.rep, ev->x, ev->y)) { do_replace(a); return 1; }
        if (ntos_rect_contains(&l.all, ev->x, ev->y)) { do_replace_all(a); return 1; }
        if (ntos_rect_contains(&l.close, ev->x, ev->y)) { e->show_find = 0; e->focus = F_MAIN; return 1; }
        if (ntos_rect_contains(&l.find, ev->x, ev->y)) e->focus = F_FIND;
        else if (ntos_rect_contains(&l.repl, ev->x, ev->y)) e->focus = F_REPL;
        else if (ntos_rect_contains(&l.text, ev->x, ev->y)) e->focus = F_MAIN;
        t = cur_te(e);
    } else if (ev->type == NTOS_EV_MOUSE_DOWN && ev->button == NTOS_BTN_LEFT && ntos_rect_contains(&l.text, ev->x, ev->y)) {
        e->focus = F_MAIN; t = &e->te;
    }
    if (ev->type == NTOS_EV_MOUSE_UP || ev->type == NTOS_EV_MOUSE_MOVE) {
        te_event(&e->te, ev, a->now);                    /* drags continue even if the pointer leaves */
        if (e->show_find) { te_event(&e->find, ev, a->now); te_event(&e->repl, ev, a->now); }
        return 0;
    }
    if (ev->type == NTOS_EV_MOUSE_WHEEL) { te_event(&e->te, ev, a->now); return 1; }
    if (ev->type == NTOS_EV_MOUSE_DOWN) {
        te_event(&e->te, ev, a->now);
        if (e->show_find) { te_event(&e->find, ev, a->now); te_event(&e->repl, ev, a->now); }
        return 1;
    }
    if (ev->type != NTOS_EV_KEY_DOWN) return 0;
    if (e->focus != F_MAIN) {
        if (ev->key == KEY_TAB) { e->focus = e->focus == F_FIND ? F_REPL : F_FIND; return 1; }
        if (ev->key == KEY_ESC) { e->show_find = 0; e->focus = F_MAIN; return 1; }
        int r = te_event(t, ev, a->now);
        if (r & TE_ENTER) {
            if (e->focus == F_FIND) do_find(a, (ev->mods & NTOS_MOD_SHIFT) != 0, 0);
            else if (ev->mods & NTOS_MOD_CTRL) do_replace_all(a);      /* Ctrl+Enter: replace all */
            else do_replace(a);
        } else if ((r & TE_CHANGED) && e->focus == F_FIND) {
            do_find(a, 0, 1);                           /* incremental: search from the selection start */
        }
        return 1;
    }
    if (ev->key == KEY_ESC && e->show_find) { e->show_find = 0; return 1; }
    int r = te_event(&e->te, ev, a->now);
    if (r & TE_CHANGED) { say(e, ""); sync_title(a, 0); }
    return r & TE_HANDLED;
}

static void tick(struct app *a, uint64_t now)
{
    (void)now;
    sync_title(a, 0);
}

static int init(struct app *a, const char *arg)
{
    struct ed *e = ED(a);
    te_init(&e->te, (te_realloc_fn)a->env->realloc, a->env->ctx, a->env->clip, TE_MONO | TE_LINENUM | TE_WRAP);
    te_init(&e->find, (te_realloc_fn)a->env->realloc, a->env->ctx, a->env->clip, TE_SINGLE);
    te_init(&e->repl, (te_realloc_fn)a->env->realloc, a->env->ctx, a->env->clip, TE_SINGLE);
    a->wants_blink = 1;
    sync_title(a, 1);
    if (arg && arg[0]) load_file(a, arg);
    return 0;
}

static void done(struct app *a)
{
    struct ed *e = ED(a);
    te_free(&e->te); te_free(&e->find); te_free(&e->repl);
}

const struct app_def app_editor = {
    .id = "editor", .name = "Text Editor", .width = 760, .height = 520, .win_flags = 0,
    .state_size = sizeof(struct ed),
    .menus = MENUS, .nmenus = 3,
    .init = init, .done = done, .paint = paint, .event = event, .command = command, .cmd_state = cmd_state,
    .close_request = close_request, .tick = tick, .dialog_done = dialog_done,
};

const char *editor_text(struct app *a, size_t *len, int *dirty, char *path, size_t cap)
{
    struct ed *e = ED(a);
    if (dirty) *dirty = te_dirty(&e->te);
    if (path && cap) app_copy(path, cap, e->has_path ? e->path : "");
    return te_flatten(&e->te, len);
}
