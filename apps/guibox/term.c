/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Terminal: the NTOS shell in a window. The shell runs with its stdin and stdout on pipes (env.io_*), so the terminal
 * does the line editing itself: typed text is shown after the prompt and sent as a whole line on Enter (with Up/Down
 * history). Output understands \n \r \b \t, \f (the shell's `clear`), ANSI colours (SGR 30-37/90-97, 40-47/100-107,
 * bold, reverse, 0/39/49 reset; colours from gui/theme.h), ESC [ K and ESC [ 2 J; other sequences are skipped. Ctrl+C stops the
 * program the shell is running (its child processes); Ctrl+L clears; Ctrl+V pastes; wheel / PgUp / PgDn scroll back.
 * Text is kept as Latin-1 (what the UI font has), up to TLINES lines. Portable: the host tests use a fake shell. */
#include <string.h>
#include "../../gui/app/apps.h"

#define TLINES 500
#define TCOLS  240
#define INMAX  200
#define HIST   16
#define PAD    6

/* per cell: fg/bg 0 = default, 1..16 = ntos_term_palette index + 1, C_TEXT / C_SURF = theme colours (reverse video) */
enum { C_TEXT = 17, C_SURF = 18 };
struct tline { uint8_t c[TCOLS], fg[TCOLS], bg[TCOLS]; uint16_t n; };
struct term {
    struct tline line[TLINES];
    int first, count;                 /* ring: line[(first + i) % TLINES], i < count; the last one is the current line */
    int x;                            /* output cursor column on the current line */
    char in[INMAX]; int inlen;        /* typed, not sent yet */
    char hist[HIST][INMAX]; int nhist, hpos;
    int esc;                          /* inside an escape sequence: 1 after ESC, 2 after ESC [ */
    char escp[32]; int nescp;
    uint8_t sfg, sbg, bold, rev;      /* SGR state */
    uint32_t u8; int u8left;          /* UTF-8 decoding of the output */
    int h, ended, err;                /* io handle, the shell ended, start error */
    int scroll;                       /* rows scrolled back from the bottom */
    uint64_t last_out;
};
#define TE(a) ((struct term *)(a)->state)

static struct tline *cur(struct term *t) { return &t->line[(t->first + t->count - 1) % TLINES]; }

static void new_line(struct term *t)
{
    if (t->count < TLINES) t->count++;
    else t->first = (t->first + 1) % TLINES;                 /* the oldest line goes */
    cur(t)->n = 0;
    t->x = 0;
}

static void clear_screen(struct term *t, int keep_current)
{
    struct tline keep = *cur(t);
    t->first = 0; t->count = 1;
    t->line[0].n = 0; t->x = 0;
    if (keep_current) { t->line[0] = keep; t->x = keep.n; }
}

static void put_char(struct term *t, uint8_t ch)
{
    struct tline *l = cur(t);
    if (t->x >= TCOLS) { new_line(t); l = cur(t); }           /* very long lines continue on the next one */
    while (l->n < t->x) { l->fg[l->n] = l->bg[l->n] = 0; l->c[l->n++] = ' '; }
    uint8_t f = t->sfg, b = t->sbg;
    if (t->bold && f >= 1 && f <= 8) f += 8;                   /* bold = the bright colour */
    if (t->rev) { uint8_t k = f ? f : C_TEXT; f = b ? b : C_SURF; b = k; }
    l->fg[t->x] = f; l->bg[t->x] = b;
    l->c[t->x++] = ch;
    if (t->x > l->n) l->n = (uint16_t)t->x;
}

static void sgr(struct term *t)                                 /* ESC [ ... m */
{
    int v = 0;
    for (int i = 0; i <= t->nescp; i++) {
        char c = i < t->nescp ? t->escp[i] : ';';
        if (c >= '0' && c <= '9') { v = v * 10 + (c - '0'); continue; }
        if (c != ';') continue;
        if (v == 0) t->sfg = t->sbg = t->bold = t->rev = 0;          /* also an empty parameter */
        else if (v == 1) t->bold = 1;
        else if (v == 22) t->bold = 0;
        else if (v == 7) t->rev = 1;
        else if (v == 27) t->rev = 0;
        else if (v >= 30 && v <= 37) t->sfg = (uint8_t)(v - 29);
        else if (v >= 90 && v <= 97) t->sfg = (uint8_t)(v - 81);
        else if (v == 39) t->sfg = 0;
        else if (v >= 40 && v <= 47) t->sbg = (uint8_t)(v - 39);
        else if (v >= 100 && v <= 107) t->sbg = (uint8_t)(v - 91);
        else if (v == 49) t->sbg = 0;
        v = 0;
    }
}

static void out_byte(struct term *t, uint8_t b)
{
    if (t->esc == 1) { t->esc = b == '[' ? 2 : 0; t->nescp = 0; return; }   /* ESC c etc.: dropped */
    if (t->esc == 2) {
        if ((b >= '0' && b <= '9') || b == ';' || b == '?') { if (t->nescp < (int)sizeof t->escp) t->escp[t->nescp++] = (char)b; return; }
        t->esc = 0;
        if (b == 'm') sgr(t);
        else if (b == 'J' && t->nescp && t->escp[0] == '2') clear_screen(t, 0);  /* ESC [ 2 J: clear */
        else if (b == 'K' && (!t->nescp || t->escp[0] == '0')) { struct tline *l = cur(t); if (l->n > t->x) l->n = (uint16_t)t->x; }   /* to end of line */
        return;                                                                  /* cursor moves are ignored */
    }
    if (t->u8left) {                                                             /* continuation of a UTF-8 sequence */
        if ((b & 0xC0) == 0x80) { t->u8 = t->u8 << 6 | (b & 0x3F); if (--t->u8left) return; put_char(t, t->u8 <= 0xFF ? (uint8_t)t->u8 : '?'); return; }
        t->u8left = 0;
    }
    if (b >= 0xC0 && b < 0xF8) { t->u8left = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : 1; t->u8 = b & (0x3F >> t->u8left); return; }
    switch (b) {
    case '\n': new_line(t); return;
    case '\r': t->x = 0; return;
    case '\b': if (t->x > 0) t->x--; return;
    case '\t': do put_char(t, ' '); while (t->x % 8); return;
    case '\f': clear_screen(t, 0); return;
    case 0x1B: t->esc = 1; return;
    case 0x07: return;                                                           /* bell */
    default: if (b >= 0x20) put_char(t, b); return;
    }
}

static void out_text(struct term *t, const char *s, size_t n) { for (size_t i = 0; i < n; i++) out_byte(t, (uint8_t)s[i]); }

static int start_shell(struct app *a)
{
    struct term *t = TE(a);
    static const char *const argv[] = { "/sys/bin/sh", 0 };
    t->h = a->env->io_start ? a->env->io_start(a->env->ctx, "/sys/bin/sh", argv) : -NTOS_ENOSYS;
    if (t->h < 0) {
        t->err = t->h;
        out_text(t, "The shell could not be started: ", 32);
        const char *e = app_err_text(t->h);
        out_text(t, e, strlen(e));
        return -1;
    }
    return 0;
}

static void send_line(struct app *a)
{
    struct term *t = TE(a);
    out_text(t, t->in, (size_t)t->inlen);                       /* echo what was typed, as a real terminal would */
    new_line(t);
    if (t->inlen && (!t->nhist || strcmp(t->hist[(t->nhist - 1) % HIST], t->in))) {
        memcpy(t->hist[t->nhist % HIST], t->in, (size_t)t->inlen + 1);
        t->nhist++;
    }
    t->hpos = t->nhist;
    char buf[INMAX + 1];
    memcpy(buf, t->in, (size_t)t->inlen);
    buf[t->inlen] = '\n';
    if (t->h >= 0 && !t->ended && a->env->io_write) a->env->io_write(a->env->ctx, t->h, buf, (size_t)t->inlen + 1);
    t->inlen = 0; t->in[0] = 0; t->scroll = 0;
}

/* Ctrl+C: stop whatever the shell is running (its children); at the prompt, drop the typed line */
static void interrupt(struct app *a)
{
    struct term *t = TE(a);
    int killed = 0, sh = t->h >= 0 && a->env->io_pid ? a->env->io_pid(a->env->ctx, t->h) : -1;
    if (sh > 0 && a->env->proc_list && a->env->proc_kill) {
        static struct ntos_proc_info p[64];
        int n = a->env->proc_list(a->env->ctx, p, 64);
        for (int i = 0; i < n; i++) if (p[i].ppid == sh && a->env->proc_kill(a->env->ctx, p[i].pid) == 0) killed++;
    }
    out_text(t, t->in, (size_t)t->inlen);
    out_text(t, "^C", 2);
    t->inlen = 0; t->in[0] = 0; t->scroll = 0;
    if (!killed) {                                              /* nothing running: a fresh prompt */
        new_line(t);
        if (t->h >= 0 && !t->ended && a->env->io_write) a->env->io_write(a->env->ctx, t->h, "\n", 1);
    }
}

static void type_char(struct term *t, uint32_t cp)
{
    if (cp < 0x20 || cp > 0xFF || t->inlen >= INMAX - 1) return;
    t->in[t->inlen++] = (char)cp;                              /* Latin-1, like the rest of the buffer */
    t->in[t->inlen] = 0;
    t->scroll = 0;
}

static void paste(struct app *a)
{
    struct term *t = TE(a);
    if (!a->env->clip || !a->env->clip->get) return;
    char b[INMAX * 2];
    size_t n = a->env->clip->get(a->env->clip->ctx, b, sizeof b - 1);
    if (n >= sizeof b) n = sizeof b - 1;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t)b[i];
        if (c == '\n') { send_line(a); continue; }
        if (c >= 0xC0 && c < 0xE0 && i + 1 < n) { type_char(t, (uint32_t)(c & 0x1F) << 6 | ((uint8_t)b[++i] & 0x3F)); continue; }
        if (c >= 0x80) continue;
        type_char(t, c);
    }
}

/* ---- layout ----------------------------------------------------------------------------------------------------- */
static const struct ntos_font *tfont(void) { return ntos_font_get(NTOS_FONT_CODE); }
static int cw(void) { int w = ntos_font_width(tfont(), "M", 1); return w > 0 ? w : 7; }
static int lh(void) { return ntos_font_height(tfont()) + 3; }
static int cols(struct app *a) { int c = (a->content.w - 2 * PAD) / cw(); return c < 10 ? 10 : c; }
static int rows(struct app *a) { int r = (a->content.h - 2 * PAD) / lh(); return r < 1 ? 1 : r; }

/* visual rows of a buffer line (the current line also holds the typed text) */
static int line_len(struct term *t, int i) { int n = t->line[(t->first + i) % TLINES].n; return i == t->count - 1 ? n + t->inlen + 1 : n; }
static int vrows(int len, int c) { return len <= 0 ? 1 : (len + c - 1) / c; }

static int total_rows(struct app *a)
{
    struct term *t = TE(a);
    int c = cols(a), n = 0;
    for (int i = 0; i < t->count; i++) n += vrows(line_len(t, i), c);
    return n;
}

static ntos_color cell_color(const struct ntos_theme *th, uint8_t code, ntos_color dflt)
{
    if (code >= 1 && code <= 16) return ntos_term_palette[th->is_dark ? 1 : 0][code - 1];
    return code == C_TEXT ? th->text : code == C_SURF ? th->surface : dflt;
}

static void paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th)
{
    struct term *t = TE(a);
    ntos_fill_rect(gc, &a->content, th->surface);
    const struct ntos_font *f = tfont();
    int c = cols(a), R = rows(a), W = cw(), H = lh();
    int row = R - 1 + t->scroll;                                /* visual row of the last line's last row, from the top */
    for (int i = t->count - 1; i >= 0 && row >= 0; i--) {
        struct tline *l = &t->line[(t->first + i) % TLINES];
        int last = i == t->count - 1, len = line_len(t, i), vr = vrows(len, c);
        uint8_t full[TCOLS + INMAX + 1], ff[TCOLS + INMAX + 1], fb[TCOLS + INMAX + 1];
        int n = l->n;
        memcpy(full, l->c, (size_t)n); memcpy(ff, l->fg, (size_t)n); memcpy(fb, l->bg, (size_t)n);
        if (last) { memcpy(full + n, t->in, (size_t)t->inlen); memset(ff + n, 0, (size_t)t->inlen); memset(fb + n, 0, (size_t)t->inlen); n += t->inlen; }
        for (int r = vr - 1; r >= 0; r--, row--) {
            if (row >= R) continue;
            if (row < 0) break;
            int s = r * c, e = s + c < n ? s + c : n;
            int y = a->content.y + PAD + row * H;
            for (int j = s; j < e; ) {                          /* runs of one colour pair */
                int q = j;
                while (q < e && ff[q] == ff[j] && fb[q] == fb[j]) q++;
                if (fb[j]) {
                    struct ntos_rect br = ntos_rect_make(a->content.x + PAD + (j - s) * W, y, (q - j) * W, H);
                    ntos_fill_rect(gc, &br, cell_color(th, fb[j], th->surface));
                }
                char u8[TCOLS * 2 + 2];
                int k = 0;
                for (int m = j; m < q; m++) {                   /* Latin-1 to UTF-8 for the font */
                    uint8_t ch = full[m];
                    if (ch < 0x80) u8[k++] = (char)ch;
                    else { u8[k++] = (char)(0xC0 | ch >> 6); u8[k++] = (char)(0x80 | (ch & 0x3F)); }
                }
                ntos_font_draw(gc, f, a->content.x + PAD + (j - s) * W, y, u8, k, cell_color(th, ff[j], th->text));
                j = q;
            }
            if (last && r == vr - 1 && !t->ended && !t->scroll) {   /* the cursor after the typed text */
                int cx = n - s;
                struct ntos_rect cr = ntos_rect_make(a->content.x + PAD + cx * W, y + H - 4, W, 2);
                if (cx < c) ntos_fill_rect(gc, &cr, a->focused ? th->accent : th->text_dim);
            }
        }
    }
    if (t->scroll) {                                            /* "scrolled back" marker */
        const struct ntos_font *cap = ntos_font_get(NTOS_FONT_CAPTION);
        const char *m = "Scrolled back - press End";
        int mw = ntos_font_width(cap, m, -1) + 16;
        struct ntos_rect r = ntos_rect_make(a->content.x + a->content.w - mw - 8, a->content.y + 6, mw, 22);
        ntos_fill_rect(gc, &r, th->accent_soft);
        ntos_font_draw(gc, cap, r.x + 8, r.y + 4, m, -1, th->text);
    }
}

static void scroll_by(struct app *a, int d)
{
    struct term *t = TE(a);
    int max = total_rows(a) - rows(a);
    t->scroll += d;
    if (t->scroll > max) t->scroll = max;
    if (t->scroll < 0) t->scroll = 0;
    app_invalidate(a);
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct term *t = TE(a);
    if (e->type == NTOS_EV_MOUSE_WHEEL) { scroll_by(a, e->wheel > 0 ? 3 : -3); return 1; }
    if (e->type != NTOS_EV_KEY_DOWN) return 0;
    if (e->mods & NTOS_MOD_CTRL) {
        uint32_t ch = e->codepoint | 0x20;
        if (e->key == 0x06 || ch == 'c') { interrupt(a); app_invalidate(a); return 1; }
        if (e->key == 0x0F || ch == 'l') { clear_screen(t, 1); t->scroll = 0; app_invalidate(a); return 1; }
        if (e->key == 0x19 || ch == 'v') { paste(a); app_invalidate(a); return 1; }
        return 0;
    }
    switch (e->key) {
    case 0x28: case 0x58: send_line(a); app_invalidate(a); return 1;              /* Enter */
    case 0x2A: if (t->inlen) t->in[--t->inlen] = 0; app_invalidate(a); return 1;  /* Backspace */
    case 0x29: t->inlen = 0; t->in[0] = 0; app_invalidate(a); return 1;           /* Escape: drop the typed line */
    case 0x52: case 0x51: {                                                       /* Up / Down: history */
        if (!t->nhist) return 1;
        int lo = t->nhist > HIST ? t->nhist - HIST : 0;
        t->hpos += e->key == 0x52 ? -1 : 1;
        if (t->hpos < lo) t->hpos = lo;
        if (t->hpos >= t->nhist) { t->hpos = t->nhist; t->inlen = 0; t->in[0] = 0; }
        else { strcpy(t->in, t->hist[t->hpos % HIST]); t->inlen = (int)strlen(t->in); }
        app_invalidate(a);
        return 1;
    }
    case 0x4B: scroll_by(a, rows(a) - 1); return 1;                               /* PgUp */
    case 0x4E: scroll_by(a, -(rows(a) - 1)); return 1;                            /* PgDn */
    case 0x4D: t->scroll = 0; app_invalidate(a); return 1;                        /* End */
    default: break;
    }
    if (e->codepoint) { type_char(t, e->codepoint); app_invalidate(a); return 1; }
    return 0;
}

static void tick(struct app *a, uint64_t now)
{
    struct term *t = TE(a);
    if (t->h < 0 || t->ended || !a->env->io_read) return;
    char buf[2048];
    for (int i = 0; i < 16; i++) {                              /* up to 32 KB a pump keeps up with fast output */
        long k = a->env->io_read(a->env->ctx, t->h, buf, sizeof buf);
        if (k < 0) {                                            /* the shell has ended (`exit`): close the window */
            t->ended = 1;
            if (a->env->log) a->env->log(a->env->ctx, "NTOS: terminal: shell ended");
            app_quit(a);
            break;
        }
        if (!k) break;
        int at_bottom = !t->scroll;
        out_text(t, buf, (size_t)k);
        if (at_bottom) t->scroll = 0;
        t->last_out = now;
        app_invalidate(a);
    }
    a->wants_fast = now - t->last_out < 1000;                   /* poll quickly while output is flowing */
}

static int init(struct app *a, const char *arg)
{
    (void)arg;
    struct term *t = TE(a);
    t->count = 1; t->h = -1;
    start_shell(a);
    return 0;
}

static void done(struct app *a)
{
    struct term *t = TE(a);
    if (t->h >= 0 && a->env->io_stop) a->env->io_stop(a->env->ctx, t->h);
    t->h = -1;
}

/* for the host tests: the colour codes of cell col on buffer line from_end (fg | bg << 8), -1 past the end */
int term_cell(struct app *a, int from_end, int col)
{
    struct term *t = TE(a);
    if (from_end < 0 || from_end >= t->count) return -1;
    struct tline *l = &t->line[(t->first + t->count - 1 - from_end) % TLINES];
    return col >= 0 && col < l->n ? l->fg[col] | l->bg[col] << 8 : -1;
}

/* for the host tests: buffer line i counted from the end (0 = the current line, with the typed text) */
void term_line(struct app *a, int from_end, char *out, size_t cap)
{
    struct term *t = TE(a);
    out[0] = 0;
    if (from_end < 0 || from_end >= t->count || !cap) return;
    int i = t->count - 1 - from_end;
    struct tline *l = &t->line[(t->first + i) % TLINES];
    size_t k = 0;
    for (int j = 0; j < l->n && k + 1 < cap; j++) out[k++] = (char)l->c[j];
    for (int j = 0; from_end == 0 && j < t->inlen && k + 1 < cap; j++) out[k++] = t->in[j];
    out[k] = 0;
}

const struct app_def app_term = {
    .id = "terminal", .name = "Terminal", .width = 720, .height = 440,
    .state_size = sizeof(struct term),
    .init = init, .done = done, .paint = paint, .event = event, .tick = tick,
};
