/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Task manager: CPU use (last minute), memory, and every process with its CPU and memory; End task.
 * Portable: the process list comes from env.proc_list (SYS_PROC_LIST on NTOS, a fake table in the host tests). */
#include <string.h>
#include "../../gui/app/apps.h"

#define MAXP   64
#define HIST   60                       /* one sample a second */
#define ROW_H  26
#define REFRESH_MS 1000
enum { D_END = 1, D_ERR };

struct tm {
    struct ntos_proc_info p[MAXP], prev[MAXP];
    int n, pn, order[MAXP], pct10[MAXP];      /* pct10: CPU in tenths of a percent */
    uint64_t at, prev_at, total, free;
    uint8_t hist[HIST]; int nhist;
    int cpu_pct, ncpu;
    int sel_pid, scroll, err;
    int end_pid; char end_name[16];
};
#define TM(a) ((struct tm *)(a)->state)

static uint64_t prev_cpu(const struct tm *t, int pid)
{
    for (int i = 0; i < t->pn; i++) if (t->prev[i].pid == pid) return t->prev[i].cpu_ms;
    return (uint64_t)-1;
}

static void refresh(struct app *a)
{
    struct tm *t = TM(a);
    if (!a->env->proc_list) { t->err = -NTOS_ENOSYS; return; }
    memcpy(t->prev, t->p, sizeof t->p); t->pn = t->n; t->prev_at = t->at;
    int n = a->env->proc_list(a->env->ctx, t->p, MAXP);
    if (n < 1) { t->err = n < 0 ? n : -NTOS_EIO; t->n = 0; return; }
    t->err = 0; t->n = n; t->at = app_now(a);
    t->ncpu = t->p[0].threads ? (int)t->p[0].threads : 1;
    if (a->env->mem_info) a->env->mem_info(a->env->ctx, &t->total, &t->free);
    uint64_t dt = t->at - t->prev_at;
    for (int i = 0; i < n; i++) {
        uint64_t was = t->pn ? prev_cpu(t, t->p[i].pid) : (uint64_t)-1;
        uint64_t used = was == (uint64_t)-1 || t->p[i].cpu_ms < was ? 0 : t->p[i].cpu_ms - was;
        uint64_t v = dt ? used * 1000 / (dt * (uint64_t)t->ncpu) : 0;
        t->pct10[i] = v > 1000 ? 1000 : (int)v;
    }
    if (t->pn && dt) {                                            /* busy = everything but the idle time */
        t->cpu_pct = 100 - (t->pct10[0] + 5) / 10;
        if (t->cpu_pct < 0) t->cpu_pct = 0;
        if (t->nhist == HIST) memmove(t->hist, t->hist + 1, HIST - 1); else t->nhist++;
        t->hist[t->nhist - 1] = (uint8_t)t->cpu_pct;
    }
    /* processes (not the idle entry) by CPU, then memory, then pid */
    int k = 0;
    for (int i = 1; i < n; i++) t->order[k++] = i;
    for (int i = 1; i < k; i++)
        for (int j = i; j > 0; j--) {
            const int x = t->order[j - 1], y = t->order[j];
            int swap = t->pct10[y] != t->pct10[x] ? t->pct10[y] > t->pct10[x]
                     : t->p[y].mem_bytes != t->p[x].mem_bytes ? t->p[y].mem_bytes > t->p[x].mem_bytes : t->p[y].pid < t->p[x].pid;
            if (!swap) break;
            t->order[j - 1] = y; t->order[j] = x;
        }
    int found = 0;
    for (int i = 0; i < k; i++) if (t->p[t->order[i]].pid == t->sel_pid) found = 1;
    if (!found) t->sel_pid = -1;
    app_invalidate(a);
}

static int nrows(const struct tm *t) { return t->n > 0 ? t->n - 1 : 0; }

static int init(struct app *a, const char *arg)
{
    (void)arg;
    struct tm *t = TM(a);
    t->sel_pid = -1;
    refresh(a);
    return 0;
}

/* ---- layout ---- */
static struct ntos_rect card_rect(struct app *a, int i)
{
    struct ntos_rect c = a->content;
    int w = (c.w - 3 * NTOS_SPACE_L) / 2;
    return ntos_rect_make(c.x + NTOS_SPACE_L + i * (w + NTOS_SPACE_L), c.y + NTOS_SPACE_L, w, 96);
}
static struct ntos_rect table_rect(struct app *a)
{
    struct ntos_rect c = a->content, k = card_rect(a, 0);
    int y = k.y + k.h + NTOS_SPACE_L;
    return ntos_rect_make(c.x + NTOS_SPACE_L, y, c.w - 2 * NTOS_SPACE_L, c.y + c.h - y - 56);
}
static struct ntos_rect end_rect(struct app *a)
{
    struct ntos_rect c = a->content;
    return ntos_rect_make(c.x + c.w - NTOS_SPACE_L - 110, c.y + c.h - 44, 110, 32);
}
static int visible_rows(struct app *a) { struct ntos_rect r = table_rect(a); int v = (r.h - ROW_H) / ROW_H; return v > 0 ? v : 0; }

static const struct ntos_proc_info *selected(struct app *a)
{
    struct tm *t = TM(a);
    for (int i = 1; i < t->n; i++) if (t->p[i].pid == t->sel_pid) return &t->p[i];
    return 0;
}
static int can_end(const struct ntos_proc_info *p)
{
    return p && p->pid > 0 && !(p->flags & (NTOS_PROC_INIT | NTOS_PROC_DESKTOP | NTOS_PROC_EXITING));
}

static void fmt_mem(char *o, size_t cap, uint64_t b)
{
    o[0] = 0;
    if (b >= 10ull << 20) { app_cat_u(o, cap, b >> 20); app_cat(o, cap, " MB"); }
    else if (b >= 1ull << 20) {
        app_cat_u(o, cap, b >> 20); app_cat(o, cap, "."); app_cat_u(o, cap, (b % (1ull << 20)) * 10 >> 20); app_cat(o, cap, " MB");
    } else { app_cat_u(o, cap, b >> 10); app_cat(o, cap, " KB"); }
}
static void fmt_pct10(char *o, size_t cap, int v)
{
    o[0] = 0;
    app_cat_u(o, cap, (uint64_t)(v / 10));
    if (v < 100) { app_cat(o, cap, "."); app_cat_u(o, cap, (uint64_t)(v % 10)); }
    app_cat(o, cap, "%");
}

/* ---- drawing ---- */
static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct tm *t = TM(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    const struct ntos_font *big = ntos_font_get(NTOS_FONT_HEADING);
    ntos_fill_rect(gc, &a->content, th->bg);
    char b[48];

    /* CPU card: percent and the last minute */
    struct ntos_rect k = card_rect(a, 0);
    ntos_round_rect(gc, &k, 8, th->surface, th->border);
    ntos_font_draw(gc, cap, k.x + 14, k.y + 10, "CPU", -1, th->text_dim);
    b[0] = 0; app_cat_u(b, sizeof b, (uint64_t)t->cpu_pct); app_cat(b, sizeof b, "%");
    ntos_font_draw(gc, big, k.x + 14, k.y + 30, b, -1, th->text);
    b[0] = 0; app_cat_u(b, sizeof b, (uint64_t)t->ncpu); app_cat(b, sizeof b, t->ncpu == 1 ? " processor" : " processors");
    ntos_font_draw(gc, cap, k.x + 14, k.y + k.h - 24, b, -1, th->text_dim);
    struct ntos_rect g = ntos_rect_make(k.x + 120, k.y + 12, k.w - 134, k.h - 24);
    ntos_fill_rect(gc, &g, th->surface_alt);
    for (int i = 0; i < t->nhist; i++) {                          /* newest on the right */
        int x0 = g.x + g.w - (t->nhist - i) * g.w / HIST, x1 = g.x + g.w - (t->nhist - i - 1) * g.w / HIST;
        int hh = t->hist[i] * g.h / 100;
        if (hh < 1 && t->hist[i]) hh = 1;
        struct ntos_rect bar = ntos_rect_make(x0, g.y + g.h - hh, x1 - x0, hh);
        ntos_fill_rect(gc, &bar, th->accent);
    }
    ntos_rect_outline(gc, &g, th->border);

    /* memory card */
    k = card_rect(a, 1);
    ntos_round_rect(gc, &k, 8, th->surface, th->border);
    ntos_font_draw(gc, cap, k.x + 14, k.y + 10, "Memory", -1, th->text_dim);
    uint64_t used = t->total > t->free ? t->total - t->free : 0;
    int mem_pct = t->total ? (int)(used * 100 / t->total) : 0;
    fmt_mem(b, sizeof b, used);
    ntos_font_draw(gc, big, k.x + 14, k.y + 30, b, -1, th->text);
    fmt_mem(b, sizeof b, t->total);
    char line[64] = "in use of ";
    app_cat(line, sizeof line, b);
    ntos_font_draw(gc, cap, k.x + 14, k.y + k.h - 24, line, -1, th->text_dim);
    struct ntos_rect mb = ntos_rect_make(k.x + k.w / 2, k.y + k.h / 2 - 5, k.w / 2 - 14, 10);
    ntos_ui_progress(gc, th, &mb, mem_pct, 100);

    /* process table */
    struct ntos_rect tr = table_rect(a);
    ntos_round_rect(gc, &tr, 6, th->surface, th->border);
    int cn = tr.x + 12, cpid = tr.x + tr.w - 300, ccpu = tr.x + tr.w - 200, cmem = tr.x + tr.w - 100;
    int ty = tr.y + (ROW_H - ntos_font_height(cap)) / 2;
    ntos_font_draw(gc, cap, cn, ty, "Name", -1, th->text_dim);
    ntos_font_draw(gc, cap, cpid, ty, "PID", -1, th->text_dim);
    ntos_font_draw(gc, cap, ccpu, ty, "CPU", -1, th->text_dim);
    ntos_font_draw(gc, cap, cmem, ty, "Memory", -1, th->text_dim);
    ntos_hline(gc, tr.x + 1, tr.y + ROW_H - 1, tr.w - 2, th->border);
    int vis = visible_rows(a), rows = nrows(t);
    if (t->scroll > rows - vis) t->scroll = rows - vis > 0 ? rows - vis : 0;
    struct ntos_rect clip = ntos_rect_make(tr.x + 1, tr.y + ROW_H, tr.w - 2, tr.h - ROW_H - 1);
    struct ntos_rect old = ntos_gc_push_clip(gc, &clip);
    for (int r = 0; r < vis + 1 && t->scroll + r < rows; r++) {
        const struct ntos_proc_info *p = &t->p[t->order[t->scroll + r]];
        int pc = t->pct10[t->order[t->scroll + r]];
        struct ntos_rect rr = ntos_rect_make(tr.x + 1, tr.y + ROW_H + r * ROW_H, tr.w - 2, ROW_H);
        int sel = p->pid == t->sel_pid;
        if (sel) ntos_fill_rect(gc, &rr, th->accent_soft);
        else if (app_hot(a, &rr)) ntos_fill_rect(gc, &rr, th->surface_alt);
        int y = rr.y + (ROW_H - ntos_font_height(f)) / 2;
        char name[40];
        app_copy(name, sizeof name, p->name);
        if ((p->flags & NTOS_PROC_DESKTOP) && strcmp(p->name, "desktop")) app_cat(name, sizeof name, " (desktop)");
        else if (p->flags & NTOS_PROC_INIT) app_cat(name, sizeof name, " (system)");
        else if (p->flags & NTOS_PROC_EXITING) app_cat(name, sizeof name, " (ending)");
        ntos_font_draw_ellipsis(gc, f, cn, y, name, -1, cpid - cn - 12, th->text);
        b[0] = 0; app_cat_u(b, sizeof b, (uint64_t)p->pid);
        ntos_font_draw(gc, f, cpid, y, b, -1, th->text_dim);
        fmt_pct10(b, sizeof b, pc);
        ntos_font_draw(gc, f, ccpu, y, b, -1, pc >= 500 ? th->link : th->text);
        fmt_mem(b, sizeof b, p->mem_bytes);
        ntos_font_draw(gc, f, cmem, y, b, -1, th->text);
    }
    ntos_gc_restore_clip(gc, old);
    if (rows > vis) {
        struct ntos_rect sb = ntos_rect_make(tr.x + tr.w - 8, tr.y + ROW_H + 2, 6, tr.h - ROW_H - 4);
        ntos_ui_scrollbar(gc, th, &sb, t->scroll, vis, rows);
    }

    /* footer */
    struct ntos_rect er = end_rect(a);
    b[0] = 0; app_cat_u(b, sizeof b, (uint64_t)rows); app_cat(b, sizeof b, rows == 1 ? " process" : " processes");
    if (t->err) { app_copy(b, sizeof b, "Cannot read the process list: "); app_cat(b, sizeof b, app_err_text(t->err)); }
    ntos_font_draw(gc, f, a->content.x + NTOS_SPACE_L, er.y + (er.h - ntos_font_height(f)) / 2, b, -1, th->text_dim);
    app_button(a, gc, th, &er, "End task", can_end(selected(a)) ? 0 : NTOS_UI_DISABLED);
}

/* ---- input ---- */
static void ask_end(struct app *a)
{
    struct tm *t = TM(a);
    const struct ntos_proc_info *p = selected(a);
    if (!can_end(p)) return;
    t->end_pid = p->pid;
    app_copy(t->end_name, sizeof t->end_name, p->name);
    char msg[96] = "End \"";
    app_cat(msg, sizeof msg, p->name);
    app_cat(msg, sizeof msg, "\"?\nWork it has not saved will be lost.");
    app_msgbox(a, D_END, "End task", msg, "End task", "Cancel", 0);
}

static void dialog_done(struct app *a, int id, int result, const char *text)
{
    (void)text;
    struct tm *t = TM(a);
    if (id != D_END || result != 0 || !a->env->proc_kill) return;
    int r = a->env->proc_kill(a->env->ctx, t->end_pid);
    if (r < 0) {
        char msg[96] = "Could not end \"";
        app_cat(msg, sizeof msg, t->end_name);
        app_cat(msg, sizeof msg, "\": ");
        app_cat(msg, sizeof msg, app_err_text(r));
        app_msgbox(a, D_ERR, "End task", msg, "OK", 0, 0);
    }
    refresh(a);
}

static void select_row(struct app *a, int r)
{
    struct tm *t = TM(a);
    int rows = nrows(t), vis = visible_rows(a);
    if (!rows) return;
    if (r < 0) r = 0;
    if (r >= rows) r = rows - 1;
    t->sel_pid = t->p[t->order[r]].pid;
    if (r < t->scroll) t->scroll = r;
    if (r >= t->scroll + vis) t->scroll = r - vis + 1;
    app_invalidate(a);
}

static int sel_row(const struct tm *t)
{
    for (int r = 0; r < nrows(t); r++) if (t->p[t->order[r]].pid == t->sel_pid) return r;
    return -1;
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct tm *t = TM(a);
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        struct ntos_rect er = end_rect(a), tr = table_rect(a);
        if (ntos_rect_contains(&er, e->x, e->y)) { ask_end(a); return 1; }
        if (ntos_rect_contains(&tr, e->x, e->y) && e->y >= tr.y + ROW_H) {
            int r = t->scroll + (e->y - tr.y - ROW_H) / ROW_H;
            if (r < nrows(t)) select_row(a, r); else { t->sel_pid = -1; app_invalidate(a); }
            return 1;
        }
    } else if (e->type == NTOS_EV_MOUSE_WHEEL) {
        t->scroll += e->wheel > 0 ? -3 : 3;
        if (t->scroll < 0) t->scroll = 0;
        app_invalidate(a);
        return 1;
    } else if (e->type == NTOS_EV_MOUSE_MOVE) {
        app_invalidate(a);                                        /* row hover */
    } else if (e->type == NTOS_EV_KEY_DOWN) {
        int r = sel_row(t);
        switch (e->key) {
        case 0x51: select_row(a, r + 1); return 1;               /* Down */
        case 0x52: select_row(a, r < 0 ? 0 : r - 1); return 1;  /* Up */
        case 0x4A: select_row(a, 0); return 1;                   /* Home */
        case 0x4D: select_row(a, nrows(t) - 1); return 1;       /* End */
        case 0x4C: ask_end(a); return 1;                         /* Delete */
        case 0x3E: refresh(a); return 1;                         /* F5 */
        default: break;
        }
    }
    return 0;
}

static void tick(struct app *a, uint64_t now)
{
    struct tm *t = TM(a);
    if (now - t->at >= REFRESH_MS) refresh(a);
}

void taskmgr_info(struct app *a, int *nprocs, int *sel_pid, int *cpu_pct, int *mem_pct)
{
    struct tm *t = TM(a);
    if (nprocs) *nprocs = nrows(t);
    if (sel_pid) *sel_pid = t->sel_pid;
    if (cpu_pct) *cpu_pct = t->cpu_pct;
    if (mem_pct) *mem_pct = t->total ? (int)((t->total - t->free) * 100 / t->total) : 0;
}

const struct app_def app_taskmgr = {
    .id = "taskmgr", .name = "Task Manager", .width = 640, .height = 480,
    .state_size = sizeof(struct tm),
    .init = init, .paint = paint, .event = event, .tick = tick, .dialog_done = dialog_done,
};
