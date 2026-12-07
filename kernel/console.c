/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Text console on the framebuffer (character grid, JetBrains Mono from the GUI
 * font atlas) and the terminal line discipline behind /dev/console: cooked input
 * with echo and backspace, everything written is mirrored to the serial port.
 * Input comes from the kernel input queue (input.c) through one kernel thread;
 * when a compositor claims the screen it stops calling console_* and reads the
 * queue itself. */
#include "proc.h"
#include "input.h"
#include "brand.h"
#include "../gui/font.h"

static const struct ntos_font *font;
static uint32_t cw, ch, cols, rows, cx, cy;
static uint8_t *cells, *shown;               /* current text / what is on the screen (bit 7 = cursor) */
static struct mutex con_mx = MUTEX_INIT;
static int con_on;

static const struct ntos_glyph *glyph(unsigned c) { return ntos_font_glyph(font, c); }

static void draw_cell(uint32_t col, uint32_t row, uint8_t c, int cursor)
{
    uint8_t cov[32 * 40];
    uint32_t fg = cursor ? CONSOLE_BG : CONSOLE_FG, bg = cursor ? CONSOLE_FG : CONSOLE_BG;
    memset(cov, 0, cw * ch);
    const struct ntos_glyph *g = glyph(c);
    int gx = g->bx, gy = font->ascent - g->by, rb = (g->w + 1) >> 1;
    const uint8_t *bm = font->bitmaps + g->off;
    for (int j = 0; j < g->h; j++)
        for (int i = 0; i < g->w; i++) {
            int x = gx + i, y = gy + j;
            if (x < 0 || y < 0 || (uint32_t)x >= cw || (uint32_t)y >= ch) continue;
            int v = bm[j * rb + (i >> 1)];
            v = (i & 1) ? v & 15 : v >> 4;
            cov[y * cw + x] = (uint8_t)(v * 17);
        }
    fb_cell(col * cw, row * ch, cw, ch, cov, fg, bg);
}

/* The text on the screen, rows joined by newlines, trailing blanks cut. Lock-free (panic dump); 0 when the text console is not on. */
size_t console_screen_text(char *out, size_t max)
{
    if (!con_on || !cells || !max) return 0;
    size_t n = 0;
    for (uint32_t r = 0; r < rows; r++) {
        uint32_t e = cols;
        while (e && (cells[r * cols + e - 1] == ' ' || !cells[r * cols + e - 1])) e--;
        if (n + e + 1 >= max) break;
        for (uint32_t c = 0; c < e; c++) { uint8_t ch0 = cells[r * cols + c]; out[n++] = ch0 >= 32 && ch0 < 127 ? (char)ch0 : '?'; }
        out[n++] = '\n';
    }
    while (n > 1 && out[n - 1] == '\n' && out[n - 2] == '\n') n--;
    return n;
}

static void flush(void)
{
    for (uint32_t r = 0; r < rows; r++)
        for (uint32_t c = 0; c < cols; c++) {
            uint8_t want = cells[r * cols + c] | ((r == cy && c == cx) ? 0x80 : 0);
            if (shown[r * cols + c] == want) continue;
            shown[r * cols + c] = want;
            draw_cell(c, r, want & 0x7F, want & 0x80);
        }
}

static void scroll(void)
{
    memmove(cells, cells + cols, (size_t)cols * (rows - 1));
    memset(cells + (size_t)cols * (rows - 1), ' ', cols);
    cy = rows - 1;
}

static void putc_locked(char c)
{
    unsigned char u = (unsigned char)c;
    if (u == '\n') { cx = 0; if (++cy == rows) scroll(); }
    else if (u == '\r') cx = 0;
    else if (u == '\b') { if (cx) cx--; }
    else if (u == '\t') { cx = (cx + 8) & ~7u; if (cx >= cols) { cx = 0; if (++cy == rows) scroll(); } }
    else if (u == '\f') { memset(cells, ' ', (size_t)cols * rows); cx = cy = 0; }
    else {
        if (u < 32 || u > 126) u = '?';
        if (cx >= cols) { cx = 0; if (++cy == rows) scroll(); }
        cells[cy * cols + cx++] = u;
    }
}

void console_init(void)
{
    uint32_t w, h;
    font = &ntos_font_mono_13;
    if (!fb_size(&w, &h)) return;
    cw = (glyph('M')->adv + 4) >> 3;
    ch = (uint32_t)font->ascent + font->descent;
    if (!cw || cw > 32 || ch > 40) return;
    cols = w / cw; rows = h / ch;
    cells = kmalloc((size_t)cols * rows);
    shown = kmalloc((size_t)cols * rows);
    if (!cells || !shown) return;
    memset(cells, ' ', (size_t)cols * rows);
    memset(shown, 0xFF, (size_t)cols * rows);
    fb_fill_rgb(0, 0, w, h, CONSOLE_BG);
    con_on = 1;
    flush();
}

static uint32_t u8_acc;
static int u8_need;

void console_write(const char *s, size_t n)
{
    if (!con_on) return;
    mutex_lock(&con_mx);
    for (size_t i = 0; i < n; i++) {                       /* UTF-8 in; one cell per character (cells are Latin-1: others show '?') */
        uint8_t b = (uint8_t)s[i];
        if (u8_need) {
            if ((b & 0xC0) == 0x80) {
                u8_acc = u8_acc << 6 | (b & 0x3Fu);
                if (!--u8_need) putc_locked(u8_acc <= 0xFF ? (char)u8_acc : '?');
                continue;
            }
            u8_need = 0;                                   /* cut-off sequence */
            putc_locked('?');
        }
        if (b >= 0xC2 && b < 0xF8) { u8_need = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : 1; u8_acc = b & (0x3Fu >> u8_need); continue; }
        putc_locked((char)b);
    }
    flush();
    mutex_unlock(&con_mx);
}

/* ---- tty ---------------------------------------------------------------------------------------------- */
#define LINE_MAX 256
#define RING 2048
static struct waitq tty_wq = WAITQ_INIT;
#define tty_lock (tty_wq.lock)
static char line[LINE_MAX], ring[RING];
static uint32_t line_len, rhead, rtail;
static int eof_pending;
static volatile int tty_mask;           /* "\x1b[?8h" written to the tty: typed characters echo as * until the next Enter ("\x1b[?8l" ends it) */

static void tty_out(const char *s, size_t n, int log)
{
    if (log) serial_write(s, n); else serial_write_nolog(s, n);
    console_write(s, n);
}

ssize_t tty_write(const void *buf, size_t n, int user)
{
    char tmp[128];
    size_t done = 0;
    while (done < n) {
        size_t c = n - done < sizeof tmp ? n - done : sizeof tmp;
        if (user) { if (copy_from_user(tmp, (const char *)buf + done, c)) return done ? (ssize_t)done : -NTOS_EFAULT; }
        else memcpy(tmp, (const char *)buf + done, c);
        if (c >= 5 && !memcmp(tmp, "\x1b[?8", 4) && (tmp[4] == 'h' || tmp[4] == 'l')) {      /* password mode switch: never echoed */
            tty_mask = tmp[4] == 'h';
            done += 5;
            continue;
        }
        tty_out(tmp, c, !user);                              /* a user program's output is not recorded in the klog (dmesg would log itself) */
        done += c;
    }
    return (ssize_t)n;
}

ssize_t tty_read(void *buf, size_t n, int user)
{
    struct proc *p = current()->proc;
    if (!n) return 0;
    for (;;) {
        char tmp[128];
        size_t c = 0;
        int eof = 0;
        spin_lock(&tty_lock);
        while (c < n && c < sizeof tmp && rtail != rhead) {
            tmp[c++] = ring[rtail];
            rtail = (rtail + 1) % RING;
            if (tmp[c - 1] == '\n') break;                 /* one line per read, like a cooked terminal */
        }
        if (!c && eof_pending) { eof_pending = 0; eof = 1; }
        spin_unlock(&tty_lock);
        if (c) {
            if (user) { if (copy_to_user(buf, tmp, c)) return -NTOS_EFAULT; }
            else memcpy(buf, tmp, c);
            return (ssize_t)c;
        }
        if (eof) return 0;
        if (p && p->killed) return -NTOS_EAGAIN;
        spin_lock(&tty_lock);
        if (rtail == rhead && !eof_pending) proc_wait_on(&tty_wq, 0);       /* woken by tty_char() */
        spin_unlock(&tty_lock);
    }
}

static void tty_char(uint32_t cp)
{
    char echo[4];
    size_t en = 0;
    spin_lock(&tty_lock);
    if (cp == '\b' || cp == 0x7F) {
        if (line_len) {
            while (line_len > 1 && (line[line_len - 1] & 0xC0) == 0x80) line_len--;      /* a whole UTF-8 character */
            line_len--;
            echo[0] = '\b'; echo[1] = ' '; echo[2] = '\b'; en = 3;
        }
    } else if (cp == '\n' || cp == '\r') {
        line[line_len++] = '\n';
        for (uint32_t i = 0; i < line_len; i++) { ring[rhead] = line[i]; rhead = (rhead + 1) % RING; }
        line_len = 0;
        echo[0] = '\n'; en = 1;
        tty_mask = 0;
    } else if (cp == 4) {                                   /* ^D: end of input */
        if (line_len) {
            for (uint32_t i = 0; i < line_len; i++) { ring[rhead] = line[i]; rhead = (rhead + 1) % RING; }
            line_len = 0;
        } else {
            eof_pending = 1;
        }
    } else if (cp >= 32 && cp < 127 && line_len < LINE_MAX - 2) {
        line[line_len++] = (char)cp;
        echo[0] = tty_mask ? '*' : (char)cp; en = 1;
    } else if (cp >= 0xA0 && cp <= 0xFF && line_len < LINE_MAX - 3) {      /* Latin-1: stored and echoed as UTF-8 */
        line[line_len++] = (char)(0xC0 | cp >> 6);
        line[line_len++] = (char)(0x80 | (cp & 0x3F));
        if (tty_mask) { echo[0] = '*'; en = 1; }
        else { echo[0] = line[line_len - 2]; echo[1] = line[line_len - 1]; en = 2; }
    }
    waitq_wake_all(&tty_wq);
    spin_unlock(&tty_lock);
    if (en) tty_out(echo, en, 1);
}

static void tty_thread(void *arg)
{
    (void)arg;
    struct ntos_event ev;
    for (;;) {
        input_get(&ev, 1);
        if (ev.type == NTOS_EV_KEY_DOWN && ev.codepoint) tty_char(ev.codepoint);
    }
}

void tty_start(void) { thread_create("tty", tty_thread, 0); }
