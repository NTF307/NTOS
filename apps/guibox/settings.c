/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Settings: light / dark theme (live across all windows), 12 h / 24 h clock, About, and
 * placeholders for Network, Sound and Display. */
#include <string.h>
#include "../../gui/app/apps.h"
#include "../../gui/icons.h"
#include "../../gui/about.h"

enum { P_APPEARANCE, P_TIME, P_KEYBOARD, P_NETWORK, P_SOUND, P_DISPLAY, P_STORAGE, P_ABOUT, P_COUNT };
static const char *const PAGES[P_COUNT] = { "Appearance", "Date & time", "Keyboard", "Network", "Sound", "Display", "Storage", "About" };

/* layout ids are the kernel's (kernel/keymap.c) */
static const struct { const char *id, *label; } KB[] = {
    { "us", "English (US)" }, { "uk", "English (UK)" }, { "de", "Deutsch (German)" }, { "fr", "Fran\xC3\xA7" "ais (French)" },
    { "es", "Espa\xC3\xB1" "ol (Spanish)" }, { "it", "Italiano (Italian)" }, { "se", "Svenska (Swedish)" },
    { "no", "Norsk (Norwegian)" }, { "dk", "Dansk (Danish)" },
};
#define NKB ((int)(sizeof KB / sizeof KB[0]))
#define KB_ROW 36
enum { D_NAME = 1, D_SIZE, D_DEL, D_ERR };

#define SIDE_W 184
#define SIDE_ROW 38

struct st {
    int page;
    struct fs_drive drv[FS_DRIVES_MAX]; int ndrv, sel, scroll, reserve, resizing;
    char pname[FS_NAME_MAX];
    uint64_t ram_total, ram_free;
};
#define ST(a) ((struct st *)(a)->state)

static int is_dark(struct app *a) { return app_is_dark(a); }

static void set_dark(struct app *a, int dark)
{
    if (is_dark(a) != dark) app_set_dark(a, dark);
    app_invalidate(a);
}

static void set_clock24(struct app *a, int v)
{
    if (a->env->settings) a->env->settings->clock24 = v;
    if (a->env->settings_changed) a->env->settings_changed(a->env->ctx);
    app_invalidate(a);
}

static struct ntos_rect main_rect(struct app *a);

static int kb_current(struct app *a)
{
    char cur[16] = "us";
    if (a->env->kbd_layout) a->env->kbd_layout(a->env->ctx, 0, cur, sizeof cur);
    for (int i = 0; i < NKB; i++) if (!strcmp(cur, KB[i].id)) return i;
    return 0;
}

static void kb_set(struct app *a, int i)
{
    if (i < 0 || i >= NKB || !a->env->kbd_layout) return;
    a->env->kbd_layout(a->env->ctx, KB[i].id, 0, 0);
    app_invalidate(a);
}

static struct ntos_rect kb_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x, m.y + 74 + i * KB_ROW, m.w > 420 ? 420 : m.w, KB_ROW - 4);
}

static int clock24(struct app *a) { return a->env->settings ? a->env->settings->clock24 : 1; }

static struct ntos_rect side_row(struct app *a, int i)
{
    return ntos_rect_make(a->content.x + 8, a->content.y + 12 + i * SIDE_ROW, SIDE_W - 16, SIDE_ROW - 4);
}

static struct ntos_rect main_rect(struct app *a)
{
    return ntos_rect_make(a->content.x + SIDE_W + NTOS_SPACE_L, a->content.y + NTOS_SPACE_L,
                          a->content.w - SIDE_W - 2 * NTOS_SPACE_L, a->content.h - 2 * NTOS_SPACE_L);
}

#define CARD_W 190
#define CARD_H 128
static struct ntos_rect card_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x + i * (CARD_W + NTOS_SPACE_L), m.y + 74, CARD_W, CARD_H);
}

static struct ntos_rect radio_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x, m.y + 74 + i * 52, m.w > 420 ? 420 : m.w, 44);
}

static void circle(struct ntos_gc *gc, int cx, int cy, int r, ntos_color fill, ntos_color border)
{
    struct ntos_rect rc = ntos_rect_make(cx - r, cy - r, 2 * r, 2 * r);
    ntos_round_rect(gc, &rc, r, fill, border);
}

static void preview(struct ntos_gc *gc, const struct ntos_theme *p, const struct ntos_rect *r)
{
    ntos_round_rect(gc, r, 8, p->bg, p->border);
    struct ntos_rect tb = ntos_rect_make(r->x + 1, r->y + 1, r->w - 2, 20);
    ntos_round_rect_top(gc, &tb, 7, p->title_active);
    for (int i = 0; i < 3; i++) circle(gc, r->x + r->w - 14 - i * 12, r->y + 11, 3, p->text_dim, 0);
    struct ntos_rect l1 = ntos_rect_make(r->x + 14, r->y + 36, r->w - 60, 7);
    struct ntos_rect l2 = ntos_rect_make(r->x + 14, r->y + 52, r->w - 90, 7);
    struct ntos_rect l3 = ntos_rect_make(r->x + 14, r->y + 68, r->w - 70, 7);
    ntos_round_rect(gc, &l1, 3, p->text, 0);
    ntos_round_rect(gc, &l2, 3, p->text_dim, 0);
    ntos_round_rect(gc, &l3, 3, p->text_dim, 0);
    struct ntos_rect b = ntos_rect_make(r->x + 14, r->y + r->h - 34, 64, 20);
    ntos_round_rect(gc, &b, 6, p->accent, 0);
}

static void heading(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m, const char *title, const char *sub)
{
    ntos_font_draw(gc, ntos_font_get(NTOS_FONT_HEADING), m->x, m->y, title, -1, th->text);
    if (sub) ntos_font_draw(gc, ntos_font_get(NTOS_FONT_BODY), m->x, m->y + 34, sub, -1, th->text_dim);
}

static void note(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y, int w, const char *s)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    int len = (int)strlen(s);
    while (len > 0) {
        int n = ntos_font_fit(f, s, len, w);
        if (n < 1) n = 1;
        if (n < len) { int k = n; while (k > 0 && s[k] != ' ') k--; if (k > 0) n = k; }
        ntos_font_draw(gc, f, x, y, s, n, th->text_dim);
        y += ntos_font_line(f); s += n; len -= n;
        while (len > 0 && *s == ' ') { s++; len--; }
    }
}


/* ---- Storage ---- */
#define SROW 46
static void refresh_drives(struct app *a)
{
    struct st *s = ST(a);
    s->ndrv = fs_drive_list(a->env->fs, s->drv, FS_DRIVES_MAX);
    if (!a->env->fs->ram_info || a->env->fs->ram_info(a->env->fs->ctx, &s->ram_total, &s->ram_free) < 0) s->ram_total = s->ram_free = 0;
    if (s->sel >= s->ndrv) s->sel = s->ndrv - 1;
}

static int srows(struct app *a) { struct ntos_rect m = main_rect(a); int r = (m.h - 66 - 96) / SROW; return r < 1 ? 1 : r; }
static struct ntos_rect srow_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x, m.y + 66 + (i - ST(a)->scroll) * SROW, m.w > 560 ? 560 : m.w, SROW - 4);
}
static const int SBW[3] = { 112, 92, 92 };
static struct ntos_rect sbtn_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    int x = m.x;
    for (int k = 0; k < i; k++) x += SBW[k] + NTOS_SPACE_S;
    return ntos_rect_make(x, m.y + m.h - 84, SBW[i], 32);
}
static struct ntos_rect sreserve_rect(struct app *a)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x, m.y + m.h - 40, 220, 28);
}
static unsigned sbtn_state(struct app *a, int i)
{
    struct st *s = ST(a);
    if (i == 0) return 0;
    if (s->sel < 0 || s->sel >= s->ndrv) return NTOS_UI_DISABLED;
    unsigned fl = s->drv[s->sel].flags;
    if (i == 1) return (fl & FS_DRV_RO) ? NTOS_UI_DISABLED : 0;
    return (fl & FS_DRV_USER) ? 0 : NTOS_UI_DISABLED;
}

static void paint_storage(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    heading(gc, th, m, "Storage", NULL);
    if (!a->env->fs->drives) { note(gc, th, m->x, m->y + 40, m->w > 460 ? 460 : m->w, "RAM drives are not available."); return; }
    char line[128], b[24];
    uint64_t budget, left = fs_ram_budget_left(a->env->fs, &budget);
    line[0] = 0;
    fs_format_size(left, b, sizeof b); app_cat(line, sizeof line, b);
    app_cat(line, sizeof line, " left of the ");
    fs_format_size(budget, b, sizeof b); app_cat(line, sizeof line, b);
    app_cat(line, sizeof line, " drive budget  \xC2\xB7  ");
    fs_format_size(s->ram_free, b, sizeof b); app_cat(line, sizeof line, b);
    app_cat(line, sizeof line, " RAM free");
    ntos_font_draw(gc, f, m->x, m->y + 34, line, -1, th->text_dim);
    int rows = srows(a);
    for (int i = s->scroll; i < s->ndrv && i < s->scroll + rows; i++) {
        const struct fs_drive *d = &s->drv[i];
        struct ntos_rect r = srow_rect(a, i);
        ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, i == s->sel ? th->accent_soft : app_hot(a, &r) ? th->surface_alt : th->surface, th->border);
        ntos_font_draw(gc, f, r.x + 12, r.y + 4, d->name, -1, th->text);
        ntos_font_draw(gc, cap, r.x + 12, r.y + 6 + ntos_font_height(f), d->path, -1, th->text_dim);
        int bx = r.x + 150, bw = r.w - 150 - 150;
        if (bw < 40) bw = 40;
        struct ntos_rect br = ntos_rect_make(bx, r.y + 8, bw, 10);
        ntos_ui_progress(gc, th, &br, d->total ? (int)(d->used * 100 / d->total) : 0, 100);
        line[0] = 0;
        fs_format_size(d->used, b, sizeof b); app_cat(line, sizeof line, b);
        app_cat(line, sizeof line, " of ");
        fs_format_size(d->total, b, sizeof b); app_cat(line, sizeof line, b);
        ntos_font_draw(gc, cap, bx, r.y + 22, line, -1, th->text_dim);
        const char *badge = (d->flags & FS_DRV_RO) ? "Read-only" : (d->flags & FS_DRV_RESERVED) ? "Reserved" : NULL;
        if (badge) {
            int w = ntos_font_width(cap, badge, -1) + 14;
            struct ntos_rect bg = ntos_rect_make(r.x + r.w - w - 10, r.y + (r.h - 20) / 2, w, 20);
            ntos_round_rect(gc, &bg, 10, th->surface_alt, th->border);
            ntos_font_draw(gc, cap, bg.x + 7, bg.y + (bg.h - ntos_font_height(cap)) / 2, badge, -1, th->text);
        }
    }
    static const char *const L[3] = { "New drive...", "Resize...", "Delete" };
    for (int i = 0; i < 3; i++) {
        struct ntos_rect r = sbtn_rect(a, i);
        app_button(a, gc, th, &r, L[i], sbtn_state(a, i));
    }
    struct ntos_rect rr = sreserve_rect(a);
    ntos_ui_checkbox(gc, th, rr.x, rr.y, "Reserve RAM now", s->reserve ? NTOS_UI_CHECKED : 0);
}

static void storage_error(struct app *a, const char *what, int err)
{
    char msg[APP_RESULT_TEXT];
    app_copy(msg, sizeof msg, what);
    app_cat(msg, sizeof msg, "\n");
    app_cat(msg, sizeof msg, fs_error_text(err));
    app_msgbox(a, D_ERR, "Storage", msg, "OK", 0, 0);
}

static void storage_action(struct app *a, int i)
{
    struct st *s = ST(a);
    if (sbtn_state(a, i) & NTOS_UI_DISABLED) return;
    char t[24];
    if (i == 0) { s->resizing = 0; app_prompt(a, D_NAME, "New drive", "Name (a-z, 0-9, - and _)", "data"); }
    else if (i == 1) {
        s->resizing = 1;
        app_copy(s->pname, sizeof s->pname, s->drv[s->sel].name);
        t[0] = 0; app_cat_u(t, sizeof t, s->drv[s->sel].total >> 20);
        app_prompt(a, D_SIZE, "Resize drive", "Size in MB", t);
    } else {
        char msg[APP_RESULT_TEXT];
        app_copy(s->pname, sizeof s->pname, s->drv[s->sel].name);
        app_copy(msg, sizeof msg, "Delete drive \"");
        app_cat(msg, sizeof msg, s->pname);
        app_cat(msg, sizeof msg, "\" and every file on it?\nThis cannot be undone.");
        app_msgbox(a, D_DEL, "Delete drive", msg, "Delete", "Cancel", 0);
    }
}

static void dialog_done(struct app *a, int id, int result, const char *text)
{
    struct st *s = ST(a);
    const struct app_fs *fs = a->env->fs;
    if (id == D_NAME && result == 1) {
        if (!text[0]) { storage_error(a, "Could not create the drive.", -NTOS_EINVAL); return; }
        app_copy(s->pname, sizeof s->pname, text);
        app_prompt(a, D_SIZE, "New drive", "Size in MB", "16");
    } else if (id == D_SIZE && result == 1) {
        uint64_t mb = 0;
        int ok = text[0] != 0;
        for (const char *p = text; *p; p++) { if (*p < '0' || *p > '9' || mb > 1000000) { ok = 0; break; } mb = mb * 10 + (uint64_t)(*p - '0'); }
        int r = !ok || mb == 0 ? -NTOS_EINVAL
              : s->resizing ? fs->drive_resize(fs->ctx, s->pname, mb << 20, s->reserve)
                            : fs->drive_create(fs->ctx, s->pname, mb << 20, s->reserve);
        refresh_drives(a);
        if (r < 0) storage_error(a, s->resizing ? "Could not resize the drive." : "Could not create the drive.", r);
    } else if (id == D_DEL && result == 0) {
        int r = fs->drive_destroy(fs->ctx, s->pname);
        refresh_drives(a);
        if (r < 0) storage_error(a, "Could not delete the drive.", r);
    }
    app_invalidate(a);
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *bold = ntos_font_get(NTOS_FONT_TITLE);
    struct ntos_rect side = ntos_rect_make(a->content.x, a->content.y, SIDE_W, a->content.h);
    ntos_fill_rect(gc, &side, th->surface);
    ntos_vline(gc, side.x + side.w - 1, side.y, side.h, th->border);
    for (int i = 0; i < P_COUNT; i++) {
        struct ntos_rect r = side_row(a, i);
        if (i == s->page) ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, th->accent_soft, 0);
        else if (app_hot(a, &r)) ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, th->surface_alt, 0);
        ntos_font_draw(gc, i == s->page ? bold : f, r.x + 14, r.y + (r.h - ntos_font_height(f)) / 2, PAGES[i], -1, th->text);
    }
    struct ntos_rect m = main_rect(a);
    struct ntos_rect old = ntos_gc_push_clip(gc, &(struct ntos_rect){ a->content.x + SIDE_W, a->content.y, a->content.w - SIDE_W, a->content.h });
    switch (s->page) {
    case P_APPEARANCE: {
        heading(gc, th, &m, "Appearance", "Choose how NTOS looks. The change applies to every window at once.");
        for (int i = 0; i < 2; i++) {
            struct ntos_rect c = card_rect(a, i);
            int sel = is_dark(a) == i;
            struct ntos_rect outer = ntos_rect_inset(c, -4);
            if (sel) ntos_round_rect(gc, &outer, 11, 0, th->accent);
            else if (app_hot(a, &c)) ntos_round_rect(gc, &outer, 11, 0, th->border);
            preview(gc, i ? &ntos_theme_dark : &ntos_theme_light, &c);
            circle(gc, c.x + 12, c.y + c.h + 24, 7, sel ? th->accent : th->bg, sel ? 0 : th->border);
            if (sel) circle(gc, c.x + 12, c.y + c.h + 24, 3, th->accent_text, 0);
            ntos_font_draw(gc, f, c.x + 28, c.y + c.h + 24 - ntos_font_height(f) / 2, i ? "Dark" : "Light", -1, th->text);
        }
        break;
    }
    case P_TIME: {
        heading(gc, th, &m, "Date & time", "Clock format shown in the taskbar.");
        static const char *const L[2] = { "12-hour clock  (9:41 PM)", "24-hour clock  (21:41)" };
        for (int i = 0; i < 2; i++) {
            struct ntos_rect r = radio_rect(a, i);
            int sel = clock24(a) == i;
            ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, sel ? th->accent_soft : th->surface, th->border);
            circle(gc, r.x + 22, r.y + r.h / 2, 8, sel ? th->accent : th->bg, sel ? 0 : th->border);
            if (sel) circle(gc, r.x + 22, r.y + r.h / 2, 3, th->accent_text, 0);
            ntos_font_draw(gc, f, r.x + 44, r.y + (r.h - ntos_font_height(f)) / 2, L[i], -1, th->text);
        }
        break;
    }
    case P_KEYBOARD: {
        heading(gc, th, &m, "Keyboard", "Layout for the built-in and USB keyboards. The change applies at once.");
        int cur = kb_current(a);
        for (int i = 0; i < NKB; i++) {
            struct ntos_rect r = kb_rect(a, i);
            int sel = cur == i;
            ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, sel ? th->accent_soft : app_hot(a, &r) ? th->surface_alt : th->surface, th->border);
            circle(gc, r.x + 20, r.y + r.h / 2, 7, sel ? th->accent : th->bg, sel ? 0 : th->border);
            if (sel) circle(gc, r.x + 20, r.y + r.h / 2, 3, th->accent_text, 0);
            ntos_font_draw(gc, f, r.x + 40, r.y + (r.h - ntos_font_height(f)) / 2, KB[i].label, -1, th->text);
        }
        break;
    }
    case P_NETWORK:
        heading(gc, th, &m, "Network", NULL);
        note(gc, th, m.x, m.y + 40, m.w > 460 ? 460 : m.w, "Networking is not available yet. Wired and wireless connections will be configured here.");
        ntos_ui_checkbox(gc, th, m.x, m.y + 110, "Connect automatically", NTOS_UI_DISABLED);
        break;
    case P_SOUND: {
        heading(gc, th, &m, "Sound", NULL);
        note(gc, th, m.x, m.y + 40, m.w > 460 ? 460 : m.w, "Audio output is not available yet. Volume and device settings will appear here.");
        ntos_font_draw(gc, f, m.x, m.y + 110, "Output volume", -1, th->text_disabled);
        struct ntos_rect tr = ntos_rect_make(m.x, m.y + 138, m.w > 320 ? 320 : m.w, NTOS_PROGRESS_H);
        ntos_round_rect(gc, &tr, NTOS_PROGRESS_H / 2, th->track, 0);
        break;
    }
    case P_DISPLAY: {
        heading(gc, th, &m, "Display", NULL);
        struct ntos_screen_info si;
        a->env->wm.screen_info(a->env->wm.ctx, &si);
        char buf[48];
        buf[0] = 0;
        app_cat(buf, sizeof buf, "Resolution:  ");
        app_cat_u(buf, sizeof buf, si.width); app_cat(buf, sizeof buf, " x "); app_cat_u(buf, sizeof buf, si.height);
        ntos_font_draw(gc, f, m.x, m.y + 44, buf, -1, th->text);
        note(gc, th, m.x, m.y + 84, m.w > 460 ? 460 : m.w, "Changing the resolution and scaling is not supported yet.");
        break;
    }
    case P_STORAGE:
        paint_storage(a, gc, th, &m);
        break;
    default:
        ntos_about_paint(gc, th, is_dark(a), m.x, m.y, m.w > 480 ? 480 : m.w);
        break;
    }
    ntos_gc_restore_clip(gc, old);
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct st *s = ST(a);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        for (int i = 0; i < P_COUNT; i++) { struct ntos_rect r = side_row(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { s->page = i; if (i == P_STORAGE) refresh_drives(a); return 1; } }
        if (s->page == P_STORAGE) {
            refresh_drives(a);
            for (int i = s->scroll; i < s->ndrv && i < s->scroll + srows(a); i++) { struct ntos_rect r = srow_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { s->sel = i; return 1; } }
            for (int i = 0; i < 3; i++) { struct ntos_rect r = sbtn_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { storage_action(a, i); return 1; } }
            struct ntos_rect rr = sreserve_rect(a);
            if (ntos_rect_contains(&rr, e->x, e->y)) { s->reserve = !s->reserve; return 1; }
        }
        if (s->page == P_APPEARANCE)
            for (int i = 0; i < 2; i++) { struct ntos_rect c = card_rect(a, i); if (ntos_rect_contains(&c, e->x, e->y)) { set_dark(a, i); return 1; } }
        if (s->page == P_KEYBOARD)
            for (int i = 0; i < NKB; i++) { struct ntos_rect r = kb_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { kb_set(a, i); return 1; } }
        if (s->page == P_TIME)
            for (int i = 0; i < 2; i++) { struct ntos_rect r = radio_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { set_clock24(a, i); return 1; } }
    } else if (e->type == NTOS_EV_MOUSE_WHEEL && s->page == P_STORAGE) {
        s->scroll -= e->wheel;
        if (s->scroll > s->ndrv - srows(a)) s->scroll = s->ndrv - srows(a);
        if (s->scroll < 0) s->scroll = 0;
        return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key) {
        if (e->key == KEY_DOWN) { s->page = (s->page + 1) % P_COUNT; if (s->page == P_STORAGE) refresh_drives(a); return 1; }
        if (e->key == KEY_UP) { s->page = (s->page + P_COUNT - 1) % P_COUNT; if (s->page == P_STORAGE) refresh_drives(a); return 1; }
        if (s->page == P_APPEARANCE && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) { set_dark(a, e->key == KEY_RIGHT); return 1; }
        if (s->page == P_TIME && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) { set_clock24(a, e->key == KEY_RIGHT); return 1; }
        if (s->page == P_KEYBOARD && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) { kb_set(a, (kb_current(a) + NKB + (e->key == KEY_RIGHT ? 1 : -1)) % NKB); return 1; }
    }
    return 0;
}

static int init(struct app *a, const char *arg)
{
    struct st *s = ST(a);
    if (arg) for (int i = 0; i < P_COUNT; i++) if (!strcmp(arg, PAGES[i])) s->page = i;
    if (arg && !strcmp(arg, "about")) s->page = P_ABOUT;
    s->sel = -1;
    if (s->page == P_STORAGE) refresh_drives(a);
    return 0;
}

const struct app_def app_settings = {
    .id = "settings", .name = "Settings", .width = 760, .height = 520,
    .state_size = sizeof(struct st), .nmenus = 0,
    .init = init, .paint = paint, .event = event, .dialog_done = dialog_done,
};
