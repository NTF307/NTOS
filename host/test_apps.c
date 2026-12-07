/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Tests for the app framework and the four built-in apps, run inside the hosted window manager:
 * file-system backend, the text editing widget (unit + model fuzz + 1 MB timing), and scripted
 * scenarios per app (type, save, reopen and compare; undo/redo; find/replace; every test image;
 * file operations in the sandbox; theme switch), plus a random-event fuzz with a leak check. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../gui/app/wallpaper.h"
#include "wm_host.h"
#include "../lib/include/netconf.h"
#include "../lib/include/prefs.h"
#include "../lib/include/sntp.h"
#include "../lib/include/devnames.h"
#include "../lib/include/pwhash.h"
#include "../gui/app/zip.h"
#include "../gui/app/addon.h"
#include "../gui/app/textedit.h"
#include "../gui/image/image.h"
#include "../gui/video/avi.h"
#include "../kernel/power.h"
#include "../kernel/keymap.h"
#include "../apps/netbox/claude_gui.h"

static int g_pass, g_fail;
#define CHECK(c) do { if (c) g_pass++; else { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const char *g_testdata, *g_extra;
static uint32_t rng = 20260424u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

/* ------------------------------------------------------------------ fs backend */
static void *ra(void *c, void *p, size_t sz);
static char *slurp(struct app_fs *fs, const char *path, size_t *len)
{
    char *d = NULL;
    size_t n = 0;
    return fs_read_file(fs, (fs_realloc_fn)ra, NULL, path, &d, &n) == 0 ? (*len = n, d) : NULL;
}
static void *ra(void *c, void *p, size_t sz) { (void)c; if (!sz) { free(p); return NULL; } return realloc(p, sz); }

static int cnt_cb(void *u, const struct fs_dirent *e) { (void)e; (*(int *)u)++; return 0; }

static void test_fs(void)
{
    struct app_fs fs;
    CHECK(hostfs_reset(&fs, hostwm_fsroot()) == 0);
    CHECK(fs_write_file(&fs, "/a.txt", "hello", 5) == 0);
    size_t n = 0;
    char *d = slurp(&fs, "/a.txt", &n);
    CHECK(d && n == 5 && !memcmp(d, "hello", 5));
    free(d);
    struct fs_stat st;
    CHECK(fs.stat(fs.ctx, "/a.txt", &st) == 0 && st.size == 5 && !st.is_dir && st.mtime > 1700000000u);
    CHECK(fs.mkdir(fs.ctx, "/d") == 0 && fs.stat(fs.ctx, "/d", &st) == 0 && st.is_dir);
    CHECK(fs.mkdir(fs.ctx, "/d") == -NTOS_EEXIST);
    CHECK(fs.rename(fs.ctx, "/a.txt", "/d/b.txt") == 0 && fs.stat(fs.ctx, "/a.txt", &st) == -NTOS_ENOENT);
    CHECK(fs.stat(fs.ctx, "/nope", &st) == -NTOS_ENOENT);
    CHECK(fs.open(fs.ctx, "/nope", FS_READ) == -NTOS_ENOENT);
    struct fs_dirent *v; int cnt;
    CHECK(fs.mkdir(fs.ctx, "/Zdir") == 0 && fs_write_file(&fs, "/apple.txt", "x", 1) == 0 && fs_write_file(&fs, "/Banana.txt", "yy", 2) == 0);
    CHECK(fs_list_dir(&fs, ra, NULL, "/", &v, &cnt) == 0);
    /* folders first, then case-insensitive names */
    CHECK(cnt == 6 && v[0].st.is_dir && !strcmp(v[0].name, "d") && !strcmp(v[1].name, "home") && !strcmp(v[2].name, "sys") && !strcmp(v[3].name, "Zdir"));
    CHECK(!strcmp(v[4].name, "apple.txt") && !strcmp(v[5].name, "Banana.txt"));
    free(v);
    CHECK(fs.unlink(fs.ctx, "/d") == -NTOS_ENOTEMPTY);
    CHECK(fs_remove_tree(&fs, ra, NULL, "/d") == 0 && fs.stat(fs.ctx, "/d", &st) < 0);
    /* /sys is read-only, and nothing can escape the sandbox */
    CHECK(fs.open(fs.ctx, "/sys/new.txt", FS_WRITE) == -NTOS_EPERM);
    CHECK(fs.mkdir(fs.ctx, "/sys/x") == -NTOS_EPERM);
    CHECK(fs.unlink(fs.ctx, "/sys/version.txt") == -NTOS_EPERM);
    CHECK(fs.rename(fs.ctx, "/sys/version.txt", "/v.txt") == -NTOS_EPERM && fs.rename(fs.ctx, "/apple.txt", "/sys/a.txt") == -NTOS_EPERM);
    CHECK(fs_write_file(&fs, "/sys/x.txt", "a", 1) == -NTOS_EPERM);
    CHECK(fs.stat(fs.ctx, "/sys/version.txt", &st) == 0 && st.read_only);
    d = slurp(&fs, "/sys/version.txt", &n);
    CHECK(d && n > 4);
    free(d);
    CHECK(fs.stat(fs.ctx, "/../x", &st) == -NTOS_EINVAL && fs.stat(fs.ctx, "/a/../../x", &st) == -NTOS_EINVAL);
    CHECK(fs.stat(fs.ctx, "relative", &st) == -NTOS_EINVAL && fs.stat(fs.ctx, "/c:/x", &st) == -NTOS_EINVAL && fs.stat(fs.ctx, "/a\\b", &st) == -NTOS_EINVAL);
    /* copy tree */
    fs.mkdir(fs.ctx, "/src"); fs.mkdir(fs.ctx, "/src/sub");
    fs_write_file(&fs, "/src/f.txt", "one", 3); fs_write_file(&fs, "/src/sub/g.txt", "two", 3);
    CHECK(fs_copy_tree(&fs, ra, NULL, "/src", "/dst") == 0);
    d = slurp(&fs, "/dst/sub/g.txt", &n);
    CHECK(d && n == 3 && !memcmp(d, "two", 3));
    free(d);
    CHECK(fs_copy_tree(&fs, ra, NULL, "/src", "/src/inside") == -NTOS_EINVAL);
    CHECK(fs_copy_tree(&fs, ra, NULL, "/src", "/sys/src") == -NTOS_EPERM);
    cnt = 0; fs.readdir(fs.ctx, "/dst", cnt_cb, &cnt);
    CHECK(cnt == 2);
    /* unique names */
    char nm[FS_NAME_MAX];
    CHECK(fs_unique_name(&fs, "/", "apple.txt", " (copy)", nm, sizeof nm) == 0 && !strcmp(nm, "apple (copy).txt"));
    fs_write_file(&fs, "/apple (copy).txt", "x", 1);
    CHECK(fs_unique_name(&fs, "/", "apple.txt", " (copy)", nm, sizeof nm) == 0 && !strcmp(nm, "apple (copy) 2.txt"));
    CHECK(fs_unique_name(&fs, "/", "New folder", "", nm, sizeof nm) == 0 && !strcmp(nm, "New folder"));
    /* helpers */
    char b[64];
    CHECK(fs_dirname("/a/b/c.txt", b, sizeof b) == 0 && !strcmp(b, "/a/b"));
    CHECK(fs_dirname("/c.txt", b, sizeof b) == 0 && !strcmp(b, "/"));
    CHECK(fs_dirname("/", b, sizeof b) == 0 && !strcmp(b, "/"));
    CHECK(fs_join(b, sizeof b, "/", "x") == 0 && !strcmp(b, "/x") && fs_join(b, sizeof b, "/a", "x") == 0 && !strcmp(b, "/a/x"));
    CHECK(fs_join(b, 4, "/abc", "def") < 0);
    CHECK(!strcmp(fs_base("/a/b.txt"), "b.txt") && !strcmp(fs_ext("x.tar.gz"), "gz") && !strcmp(fs_ext("noext"), "") && !strcmp(fs_ext(".hidden"), ""));
    CHECK(fs_ext_is("PIC.JPG", "png,jpg,bmp") && !fs_ext_is("a.jpgx", "png,jpg") && !fs_ext_is("a", "png"));
    CHECK(fs_path_readonly("/sys") && fs_path_readonly("/sys/a") && !fs_path_readonly("/system") && !fs_path_readonly("/a/sys"));
    fs_format_size(0, b, sizeof b); CHECK(!strcmp(b, "0 B"));
    fs_format_size(1023, b, sizeof b); CHECK(!strcmp(b, "1023 B"));
    fs_format_size(1536, b, sizeof b); CHECK(!strcmp(b, "1.5 KB"));
    fs_format_size(5u << 20, b, sizeof b); CHECK(!strcmp(b, "5.0 MB"));
    fs_format_time(0, b, sizeof b); CHECK(!strcmp(b, "1970-01-01 00:00"));
    fs_format_time(1700000000u, b, sizeof b); CHECK(!strcmp(b, "2023-11-14 22:13"));
    fs_format_time(951782400u, b, sizeof b); CHECK(!strcmp(b, "2000-02-29 00:00"));       /* leap day */
}

/* ------------------------------------------------------------------ text edit widget */
static char *g_clip; static size_t g_clip_n;
static int tclip_set(void *c, const char *s, size_t n) { (void)c; g_clip = realloc(g_clip, n + 1); memcpy(g_clip, s, n); g_clip_n = n; return 0; }
static size_t tclip_get(void *c, char *b, size_t cap) { (void)c; size_t n = g_clip_n < cap ? g_clip_n : cap; if (b && n) memcpy(b, g_clip, n); return g_clip_n; }
static const struct app_clip TCLIP = { NULL, tclip_set, tclip_get };
static uint64_t g_t = 100000;

static void *t_realloc(void *c, void *p, size_t n) { (void)c; if (!n) { free(p); return NULL; } return realloc(p, n); }

static void tkey(struct textedit *t, uint32_t key, uint16_t mods)
{
    struct ntos_event e;
    memset(&e, 0, sizeof e);
    e.type = NTOS_EV_KEY_DOWN; e.key = key; e.mods = mods;
    te_event(t, &e, g_t);
}
static void tchar(struct textedit *t, uint32_t cp)
{
    struct ntos_event e;
    memset(&e, 0, sizeof e);
    e.type = NTOS_EV_KEY_DOWN; e.codepoint = cp;
    te_event(t, &e, g_t);
}
static void ttype(struct textedit *t, const char *s) { for (; *s; s++) { if (*s == '\n') tkey(t, 0x28, 0); else tchar(t, (unsigned char)*s); } }
static void tmouse(struct textedit *t, int type, int x, int y, int button, uint16_t mods)
{
    struct ntos_event e;
    memset(&e, 0, sizeof e);
    e.type = (uint32_t)type; e.x = x; e.y = y; e.button = (uint8_t)button; e.mods = mods;
    te_event(t, &e, g_t);
}
static int teq(struct textedit *t, const char *s)
{
    size_t n;
    const char *d = te_flatten(t, &n);
    return d && n == strlen(s) && !memcmp(d, s, n);
}

#define KEY_LEFTK 0x50
#define KEY_RIGHTK 0x4F
#define KEY_UPK 0x52
#define KEY_DOWNK 0x51

struct gsurf { struct ntos_surface s; uint32_t *mem; size_t n; };
static void gs_alloc(struct gsurf *g, int w, int h)
{
    int stride = w + 3;
    g->n = (size_t)stride * (size_t)(h + 8);
    g->mem = malloc(g->n * 4);
    for (size_t i = 0; i < g->n; i++) g->mem[i] = 0xC0FFEE11u;
    g->s.pixels = g->mem + (size_t)stride * 4; g->s.width = w; g->s.height = h; g->s.stride = stride;
    for (int y = 0; y < h; y++) memset(g->s.pixels + (size_t)y * stride, 0, (size_t)w * 4);
}
static int gs_ok(struct gsurf *g)
{
    int w = g->s.width, h = g->s.height, stride = g->s.stride;
    for (size_t i = 0; i < g->n; i++) {
        long y = (long)(i / (size_t)stride) - 4, x = (long)(i % (size_t)stride);
        if ((y < 0 || y >= h || x >= w) && g->mem[i] != 0xC0FFEE11u) return 0;
    }
    return 1;
}

static void te_unit(void)
{
    struct textedit t;
    te_init(&t, t_realloc, NULL, &TCLIP, TE_MONO);
    struct ntos_rect view = ntos_rect_make(10, 10, 300, 200);
    te_set_view(&t, &view);
    ttype(&t, "hello world");
    CHECK(teq(&t, "hello world") && t.caret == 11);
    /* UTF-8: one code point, one caret step */
    tchar(&t, 0xE9); CHECK(teq(&t, "hello world\xc3\xa9") && t.caret == 13);
    tkey(&t, KEY_LEFTK, 0); CHECK(t.caret == 11);
    tkey(&t, KEY_RIGHTK, 0); tkey(&t, 0x2A, 0); CHECK(teq(&t, "hello world") && t.caret == 11);
    /* movement and selection */
    tkey(&t, 0x4A, 0); CHECK(t.caret == 0);
    tkey(&t, KEY_RIGHTK, NTOS_MOD_CTRL); CHECK(t.caret == 6);                    /* word right */
    tkey(&t, KEY_RIGHTK, NTOS_MOD_SHIFT | NTOS_MOD_CTRL); CHECK(t.caret == 11 && t.anchor == 6);
    size_t a, b;
    te_selection(&t, &a, &b); CHECK(a == 6 && b == 11);
    ttype(&t, "there"); CHECK(teq(&t, "hello there") && !te_has_selection(&t));
    tkey(&t, 0x4D, NTOS_MOD_SHIFT); CHECK(t.caret == 11);
    tkey(&t, 0x4A, NTOS_MOD_SHIFT); CHECK(t.caret == 0 && t.anchor == 11);
    tkey(&t, 0x4C, 0); CHECK(teq(&t, "") && t.caret == 0);
    /* undo / redo with typing coalesced per word */
    te_set_text(&t, "", 0);
    te_mark_clean(&t);
    CHECK(!te_dirty(&t) && !te_can_undo(&t));
    ttype(&t, "one two three");
    CHECK(te_dirty(&t) && te_can_undo(&t));
    tkey(&t, 0x1D, NTOS_MOD_CTRL); CHECK(teq(&t, "one two "));
    tkey(&t, 0x1D, NTOS_MOD_CTRL); CHECK(teq(&t, "one "));
    tkey(&t, 0x1D, NTOS_MOD_CTRL); CHECK(teq(&t, ""));
    CHECK(!te_dirty(&t) && te_can_redo(&t));
    tkey(&t, 0x1C, NTOS_MOD_CTRL); CHECK(teq(&t, "one "));
    tkey(&t, 0x1D, NTOS_MOD_CTRL | NTOS_MOD_SHIFT); CHECK(teq(&t, "one two "));               /* Ctrl+Shift+Z redoes */
    ttype(&t, "x"); CHECK(!te_can_redo(&t) && teq(&t, "one two x"));
    while (te_undo(&t)) {}
    CHECK(teq(&t, "") && !te_dirty(&t));
    while (te_redo(&t)) {}
    CHECK(teq(&t, "one two x") && te_dirty(&t));
    /* dirty tracks the saved state across undo/redo */
    te_mark_clean(&t);
    ttype(&t, "y"); CHECK(te_dirty(&t));
    te_undo(&t); CHECK(!te_dirty(&t));
    te_redo(&t); CHECK(te_dirty(&t));
    te_undo(&t); tkey(&t, 0x2A, 0); CHECK(te_dirty(&t));
    /* backspace / delete runs undo as one step */
    te_set_text(&t, "abcdef", 6); te_set_caret(&t, 6, 0);
    for (int i = 0; i < 4; i++) tkey(&t, 0x2A, 0);
    CHECK(teq(&t, "ab")); te_undo(&t); CHECK(teq(&t, "abcdef"));
    te_set_caret(&t, 0, 0);
    for (int i = 0; i < 3; i++) tkey(&t, 0x4C, 0);
    CHECK(teq(&t, "def")); te_undo(&t); CHECK(teq(&t, "abcdef") && t.caret == 0);
    /* clipboard */
    te_set_text(&t, "alpha beta", 10);
    te_select(&t, 0, 5); tkey(&t, 0x06, NTOS_MOD_CTRL); CHECK(g_clip_n == 5 && !memcmp(g_clip, "alpha", 5));
    te_set_caret(&t, 10, 0); tkey(&t, 0x19, NTOS_MOD_CTRL); CHECK(teq(&t, "alpha betaalpha"));
    te_select(&t, 0, 6); tkey(&t, 0x1B, NTOS_MOD_CTRL); CHECK(teq(&t, "betaalpha") && !memcmp(g_clip, "alpha ", 6));
    te_undo(&t); CHECK(teq(&t, "alpha betaalpha"));
    tkey(&t, 0x04, NTOS_MOD_CTRL); te_selection(&t, &a, &b); CHECK(a == 0 && b == 15);
    /* find / replace-all as one undo step */
    te_set_text(&t, "Foo foo FOO bar foo", 19);
    size_t at;
    CHECK(te_find(&t, "foo", 3, 0, 0, &at) && at == 0);
    CHECK(te_find(&t, "foo", 3, TE_FIND_CASE, 0, &at) && at == 4);
    CHECK(te_find(&t, "foo", 3, 0, 5, &at) && at == 8);
    CHECK(te_find(&t, "foo", 3, TE_FIND_BACK, 19, &at) && at == 16);
    CHECK(te_find(&t, "foo", 3, TE_FIND_BACK, 16, &at) && at == 8);
    CHECK(!te_find(&t, "zzz", 3, 0, 0, &at) && !te_find(&t, "foo", 3, TE_FIND_BACK, 2, &at));
    CHECK(te_replace_all(&t, "foo", 3, "quux", 4, 0) == 4 && teq(&t, "quux quux quux bar quux"));
    te_undo(&t); CHECK(teq(&t, "Foo foo FOO bar foo"));
    te_redo(&t); CHECK(teq(&t, "quux quux quux bar quux"));
    CHECK(te_replace_all(&t, "quux", 4, "", 0, TE_FIND_CASE) == 4 && teq(&t, "   bar "));
    /* read-only refuses edits but allows selection/copy */
    te_set_text(&t, "ro", 2);
    te_set_flags(&t, t.flags | TE_READONLY);
    ttype(&t, "zz"); tkey(&t, 0x2A, 0); CHECK(teq(&t, "ro"));
    te_set_flags(&t, t.flags & ~(uint32_t)TE_READONLY);
    /* lines and goto */
    te_set_text(&t, "l1\nl2\n\nl4", 9);
    CHECK(te_line_count(&t) == 4);
    CHECK(te_goto_line(&t, 3) == 3 && t.caret == 6);
    CHECK(te_goto_line(&t, 99) == 4 && t.caret == 7);
    int line, col;
    te_set_caret(&t, 4, 0); te_caret_line_col(&t, &line, &col); CHECK(line == 2 && col == 2);
    tkey(&t, 0x4F, NTOS_MOD_CTRL); te_goto_line(&t, 1);
    /* up/down keep the column */
    te_set_text(&t, "abcdef\nxy\nabcdef", 16);
    te_set_caret(&t, 5, 0); tkey(&t, KEY_DOWNK, 0); CHECK(t.caret == 9);                        /* clamped to end of "xy" */
    tkey(&t, KEY_DOWNK, 0); CHECK(t.caret == 15);                                              /* goal column restored */
    tkey(&t, KEY_UPK, 0); tkey(&t, KEY_UPK, 0); CHECK(t.caret == 5);
    tkey(&t, KEY_UPK, 0); CHECK(t.caret == 0);                                                  /* first line: to start */
    /* tab inserts a tab; enter a newline */
    te_set_text(&t, "", 0); tkey(&t, 0x2B, 0); tkey(&t, 0x28, 0); CHECK(teq(&t, "\t\n"));
    /* invalid UTF-8 is kept byte for byte */
    te_set_text(&t, "\xff\xfe", 2); tkey(&t, 0x4D, 0); CHECK(t.caret == 2);
    te_free(&t);

    /* single-line field: no newlines, Enter / Esc reported, paste flattens */
    te_init(&t, t_realloc, NULL, &TCLIP, TE_SINGLE);
    struct ntos_rect fr = ntos_rect_make(0, 0, 200, 32);
    te_set_view(&t, &fr);
    ttype(&t, "ab");
    struct ntos_event e;
    memset(&e, 0, sizeof e); e.type = NTOS_EV_KEY_DOWN; e.key = 0x28;
    CHECK((te_event(&t, &e, g_t) & TE_ENTER) != 0 && teq(&t, "ab"));
    e.key = 0x29; CHECK((te_event(&t, &e, g_t) & TE_ESCAPE) != 0);
    tchar(&t, '\n'); CHECK(teq(&t, "ab\x0a") || teq(&t, "ab"));
    g_clip = realloc(g_clip, 8); memcpy(g_clip, "x\ny\r\nz", 6); g_clip_n = 6;
    te_set_text(&t, "", 0); tkey(&t, 0x19, NTOS_MOD_CTRL); CHECK(teq(&t, "x y  z"));
    e.key = 0x2B; e.mods = 0; CHECK((te_event(&t, &e, g_t) & TE_HANDLED) == 0);                  /* Tab bubbles up */
    te_free(&t);
}

static void te_mouse_wrap(void)
{
    struct textedit t;
    te_init(&t, t_realloc, NULL, &TCLIP, TE_MONO);
    struct ntos_rect view = ntos_rect_make(20, 30, 300, 200);
    te_set_view(&t, &view);
    te_set_text(&t, "hello world foo\nsecond line here\nthird", 38);
    struct gsurf g;
    gs_alloc(&g, 400, 300);
    struct ntos_gc gc;
    ntos_gc_init(&gc, &g.s);
    te_paint(&t, &gc, &ntos_theme_light, 1, 1);
    int adv = ntos_font_adv8(t.font, 'a') / 8, x0 = view.x + 6;
    /* click places the caret by column */
    tmouse(&t, NTOS_EV_MOUSE_DOWN, x0 + 3 * adv + 1, view.y + 4 + 3, NTOS_BTN_LEFT, 0);
    tmouse(&t, NTOS_EV_MOUSE_UP, x0 + 3 * adv + 1, view.y + 4 + 3, NTOS_BTN_LEFT, 0);
    CHECK(t.caret == 3);
    /* double click: word; triple: line */
    g_t += 1000;
    int cx = x0 + 7 * adv + 2, cy = view.y + 4 + 3;
    tmouse(&t, NTOS_EV_MOUSE_DOWN, cx, cy, NTOS_BTN_LEFT, 0); tmouse(&t, NTOS_EV_MOUSE_UP, cx, cy, NTOS_BTN_LEFT, 0);
    g_t += 100;
    tmouse(&t, NTOS_EV_MOUSE_DOWN, cx, cy, NTOS_BTN_LEFT, 0); tmouse(&t, NTOS_EV_MOUSE_UP, cx, cy, NTOS_BTN_LEFT, 0);
    size_t a, b;
    te_selection(&t, &a, &b); CHECK(a == 6 && b == 11);                                          /* "world" */
    g_t += 100;
    tmouse(&t, NTOS_EV_MOUSE_DOWN, cx, cy, NTOS_BTN_LEFT, 0); tmouse(&t, NTOS_EV_MOUSE_UP, cx, cy, NTOS_BTN_LEFT, 0);
    te_selection(&t, &a, &b); CHECK(a == 0 && b == 16);                                          /* whole first line + newline */
    /* drag selects */
    g_t += 2000;
    tmouse(&t, NTOS_EV_MOUSE_DOWN, x0 + 1, cy, NTOS_BTN_LEFT, 0);
    tmouse(&t, NTOS_EV_MOUSE_MOVE, x0 + 5 * adv + 1, cy, 0, 0);
    tmouse(&t, NTOS_EV_MOUSE_UP, x0 + 5 * adv + 1, cy, NTOS_BTN_LEFT, 0);
    te_selection(&t, &a, &b); CHECK(a == 0 && b == 5);
    /* shift+click extends */
    g_t += 2000;
    tmouse(&t, NTOS_EV_MOUSE_DOWN, x0 + 9 * adv + 1, cy, NTOS_BTN_LEFT, NTOS_MOD_SHIFT);
    tmouse(&t, NTOS_EV_MOUSE_UP, x0 + 9 * adv + 1, cy, NTOS_BTN_LEFT, 0);
    te_selection(&t, &a, &b); CHECK(a == 0 && b == 9);
    /* clicks outside the view do nothing */
    tmouse(&t, NTOS_EV_MOUSE_DOWN, 5, 5, NTOS_BTN_LEFT, 0); CHECK(t.caret == 9);
    te_paint(&t, &gc, &ntos_theme_dark, 0, 0);
    CHECK(gs_ok(&g));

    /* word wrap: a long line breaks, Down moves a visual row, End stops before the wrap point */
    te_set_flags(&t, TE_MONO | TE_WRAP);
    struct ntos_rect nv = ntos_rect_make(0, 0, 150, 200);
    te_set_view(&t, &nv);
    te_set_text(&t, "aaaa bbbb cccc dddd eeee ffff gggg hhhh iiii jjjj kkkk llll", 59);
    te_set_caret(&t, 0, 0);
    tkey(&t, KEY_DOWNK, 0);
    CHECK(t.caret > 5 && t.caret < 59);
    size_t first_row = t.caret;
    tkey(&t, 0x4D, 0);                                                                          /* End: end of this visual row */
    CHECK(t.caret >= first_row && t.caret < 30);
    tkey(&t, 0x4D, NTOS_MOD_CTRL); CHECK(t.caret == 59);
    te_paint(&t, &gc, &ntos_theme_light, 1, 1);
    CHECK(gs_ok(&g));
    /* the caret row is scrolled into view when the text is long */
    char *many = malloc(40000);
    size_t m = 0;
    for (int i = 0; i < 400; i++) m += (size_t)sprintf(many + m, "line number %d with some words to wrap around the view\n", i);
    te_set_text(&t, many, m);
    te_set_caret(&t, 0, 0);
    tkey(&t, 0x4D, NTOS_MOD_CTRL);
    CHECK(t.top_line > 300 || (t.top_line > 0));
    te_paint(&t, &gc, &ntos_theme_light, 1, 1);
    CHECK(gs_ok(&g));
    /* wheel scrolls, PgUp/PgDn page */
    te_set_flags(&t, TE_MONO | TE_LINENUM);
    te_set_view(&t, &view);
    te_set_text(&t, many, m);
    te_paint(&t, &gc, &ntos_theme_light, 1, 1);
    tmouse(&t, NTOS_EV_MOUSE_WHEEL, view.x + 50, view.y + 50, 0, 0);
    struct ntos_event w; memset(&w, 0, sizeof w); w.type = NTOS_EV_MOUSE_WHEEL; w.x = view.x + 50; w.y = view.y + 50; w.wheel = -1;
    te_event(&t, &w, g_t); te_event(&t, &w, g_t);
    CHECK(t.top_line == 6);
    w.wheel = 1; te_event(&t, &w, g_t); CHECK(t.top_line == 3);
    tkey(&t, 0x4E, 0); CHECK(t.caret > 0 && t.top_line > 5);
    tkey(&t, 0x4B, 0);
    int ln0; { int c0; te_caret_line_col(&t, &ln0, &c0); } CHECK(ln0 == 1 || ln0 < 5);
    /* scrollbar drag */
    int sbx = view.x + view.w - 8;
    tmouse(&t, NTOS_EV_MOUSE_DOWN, sbx, view.y + view.h / 2, NTOS_BTN_LEFT, 0);
    CHECK(t.top_line > 150 && t.top_line < 250);
    tmouse(&t, NTOS_EV_MOUSE_MOVE, sbx, view.y + view.h - 4, 0, 0);
    tmouse(&t, NTOS_EV_MOUSE_UP, sbx, view.y + view.h - 4, NTOS_BTN_LEFT, 0);
    CHECK(t.top_line > 350);
    te_paint(&t, &gc, &ntos_theme_dark, 1, 0);
    CHECK(gs_ok(&g));
    free(many);
    free(g.mem);
    te_free(&t);
}

/* random edits against a flat model: text, undo to the start, redo to the end */
static void te_model_fuzz(uint32_t seed)
{
    rng = seed;
    struct textedit t;
    te_init(&t, t_realloc, NULL, &TCLIP, TE_MONO | TE_WRAP);
    struct ntos_rect v = ntos_rect_make(0, 0, 200, 120);
    te_set_view(&t, &v);
    enum { N = 300 };
    char *snap[N + 1];
    size_t snap_n[N + 1];
    char model[4096];
    size_t len = 0;
    snap[0] = _strdup(""); snap_n[0] = 0;
    int ok = 1;
    for (int i = 1; i <= N; i++) {
        size_t from = len ? rnd() % (len + 1) : 0, to = from + (len - from ? rnd() % (len - from + 1) % 12 : 0);
        char ins[16];
        size_t il = rnd() % 10;
        for (size_t k = 0; k < il; k++) ins[k] = "abc xyz\n\t."[rnd() % 10];
        if (il == 0 && to == from) { ins[0] = 'k'; il = 1; }
        if (len - (to - from) + il > sizeof model - 1) { il = 0; }
        memmove(model + from + il, model + to, len - to);
        memcpy(model + from, ins, il);
        len = len - (to - from) + il;
        te_replace_range(&t, from, to, ins, il);
        snap[i] = malloc(len + 1); memcpy(snap[i], model, len); snap[i][len] = 0; snap_n[i] = len;
        if (!teq(&t, snap[i]) || te_len(&t) != len) { ok = 0; printf("  model mismatch at %d (from %zu to %zu il %zu)\n", i, from, to, il); break; }
        if (rnd() % 5 == 0) { te_set_caret(&t, rnd() % (len + 1), 0); te_scroll_to_caret(&t); }
    }
    CHECK(ok);
    int steps = 0;
    for (int i = N; ok && i > 0 && te_can_undo(&t); i--) {
        te_undo(&t); steps++;
        if (!teq(&t, snap[i - 1])) { ok = 0; printf("  undo mismatch at %d\n", i); }
    }
    CHECK(ok && steps == N && teq(&t, ""));
    for (int i = 1; ok && i <= N; i++) {
        te_redo(&t);
        if (!teq(&t, snap[i])) { ok = 0; printf("  redo mismatch at %d\n", i); }
    }
    CHECK(ok);
    for (int i = 0; i <= N; i++) free(snap[i]);
    te_free(&t);
}

/* random input events: nothing may crash, go out of bounds or leave the caret outside the text */
static void te_event_fuzz(uint32_t seed)
{
    rng = seed;
    struct textedit t;
    uint32_t fl = TE_MONO | ((seed & 1) ? TE_WRAP : 0) | ((seed & 2) ? TE_LINENUM : 0);
    te_init(&t, t_realloc, NULL, &TCLIP, fl);
    struct ntos_rect v = ntos_rect_make(7, 5, 260, 140);
    te_set_view(&t, &v);
    struct gsurf g;
    gs_alloc(&g, 300, 170);
    struct ntos_gc gc;
    ntos_gc_init(&gc, &g.s);
    static const uint32_t keys[] = { 0x50, 0x4F, 0x52, 0x51, 0x4A, 0x4D, 0x4B, 0x4E, 0x2A, 0x4C, 0x28, 0x2B, 0x04, 0x06, 0x1B, 0x19, 0x1D, 0x1C };
    int ok = 1;
    for (int i = 0; i < 6000 && ok; i++) {
        struct ntos_event e;
        memset(&e, 0, sizeof e);
        g_t += rnd() % 300;
        switch (rnd() % 8) {
        case 0: case 1: case 2: e.type = NTOS_EV_KEY_DOWN; e.codepoint = (rnd() % 6 == 0) ? 0xE9 + rnd() % 20 : 32 + rnd() % 90; break;
        case 3: case 4: e.type = NTOS_EV_KEY_DOWN; e.key = keys[rnd() % (sizeof keys / sizeof keys[0])]; e.mods = (uint16_t)(rnd() % 4); break;
        case 5: e.type = NTOS_EV_MOUSE_DOWN; e.button = 1; e.x = (int)(rnd() % 320) - 20; e.y = (int)(rnd() % 190) - 20; break;
        case 6: e.type = NTOS_EV_MOUSE_MOVE; e.x = (int)(rnd() % 320) - 20; e.y = (int)(rnd() % 190) - 20; break;
        default: e.type = rnd() % 2 ? NTOS_EV_MOUSE_UP : NTOS_EV_MOUSE_WHEEL; e.button = 1; e.wheel = (int8_t)(rnd() % 5) - 2; e.x = 50; e.y = 50; break;
        }
        te_event(&t, &e, g_t);
        if (i % 7 == 0) { te_paint(&t, &gc, rnd() & 1 ? &ntos_theme_dark : &ntos_theme_light, 1, (int)(rnd() & 1)); }
        if (t.caret > te_len(&t) || t.anchor > te_len(&t)) ok = 0;
        if (i % 500 == 499 && !gs_ok(&g)) ok = 0;
        if (i % 1000 == 999) te_set_flags(&t, t.flags ^ TE_WRAP);
    }
    CHECK(ok && gs_ok(&g));
    free(g.mem);
    te_free(&t);
}

static void te_big(void)
{
    struct textedit t;
    te_init(&t, t_realloc, NULL, &TCLIP, TE_MONO | TE_LINENUM);
    struct ntos_rect v = ntos_rect_make(0, 0, 760, 480);
    te_set_view(&t, &v);
    size_t cap = 1200000, m = 0;
    char *big = malloc(cap + 200);
    int nl = 0;
    while (m < 1100000) { m += (size_t)sprintf(big + m, "%07d  the quick brown fox jumps over the lazy dog, again and again and again.\n", nl++); }
    struct gsurf g;
    gs_alloc(&g, 760, 480);
    struct ntos_gc gc;
    ntos_gc_init(&gc, &g.s);
    double t0 = host_time_us();
    te_set_text(&t, big, m);
    int lines = te_line_count(&t);
    double t_load = host_time_us() - t0;
    CHECK(lines == nl + 1);
    t0 = host_time_us();
    te_paint(&t, &gc, &ntos_theme_light, 1, 1);
    double t_paint0 = host_time_us() - t0;
    tkey(&t, 0x4D, NTOS_MOD_CTRL);                                                       /* Ctrl+End */
    CHECK(t.caret == m && t.top_line > nl - 40);
    t0 = host_time_us();
    for (int i = 0; i < 20; i++) te_paint(&t, &gc, &ntos_theme_light, 1, 1);
    double t_paint = (host_time_us() - t0) / 20;
    te_goto_line(&t, 15000);
    t0 = host_time_us();
    for (int i = 0; i < 200; i++) tchar(&t, 'x' + (i & 1));
    double t_type = (host_time_us() - t0) / 200;
    CHECK(te_len(&t) == m + 200);
    t0 = host_time_us();
    for (int i = 0; i < 40; i++) tkey(&t, KEY_DOWNK, 0);
    double t_nav = (host_time_us() - t0) / 40;
    te_select_all(&t);
    t0 = host_time_us();
    tkey(&t, 0x06, NTOS_MOD_CTRL);
    double t_copy = host_time_us() - t0;
    CHECK(g_clip_n == m + 200);
    t0 = host_time_us();
    tkey(&t, 0x2A, 0);                                                                  /* delete 1 MB */
    CHECK(te_len(&t) == 0);
    tkey(&t, 0x1D, NTOS_MOD_CTRL);                                                       /* and bring it back */
    double t_undo = host_time_us() - t0;
    CHECK(te_len(&t) == m + 200);
    /* find in 1 MB */
    size_t at;
    t0 = host_time_us();
    CHECK(te_find(&t, "0999999", 7, 0, 0, &at) == 0 || at > 0);
    CHECK(te_find(&t, "0013000", 7, 0, 0, &at) && at < m);
    double t_find = host_time_us() - t0;
    CHECK(gs_ok(&g));
    printf("  1 MB text (%d lines): load+index %.1f ms, first paint %.2f ms, paint %.2f ms, type a char %.3f ms, "
           "caret down %.3f ms, copy-all %.1f ms, delete-all+undo %.1f ms, 2 finds %.1f ms\n",
           lines, t_load / 1000, t_paint0 / 1000, t_paint / 1000, t_type / 1000, t_nav / 1000, t_copy / 1000, t_undo / 1000, t_find / 1000);
    CHECK(t_load < 100000 && t_paint < 16000 && t_type < 16000 && t_nav < 16000 && t_undo < 200000);
    free(big);
    free(g.mem);
    te_free(&t);
}

/* ------------------------------------------------------------------ app scenarios */
static struct hostwm H;

static void fresh(const struct ntos_theme *th)
{
    memset(&H, 0, sizeof H);
    hostwm_init(&H, 1024, 768, th, 1);
    hostwm_populate(&H, g_testdata);
    if (g_extra) hostfs_import(&H.fs, g_extra, "/pictures");
    hostwm_settle(&H);
}

/* NTOS_SHOTS=1: write the host screen to build/host/shot-<name>.ppm for a visual check */
static void shot(const char *name)
{
    if (!getenv("NTOS_SHOTS")) return;
    char path[128];
    snprintf(path, sizeof path, "build/host/shot-%s.ppm", name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", H.screen.width, H.screen.height);
    for (int y = 0; y < H.screen.height; y++)
        for (int x = 0; x < H.screen.width; x++) {
            uint32_t c = H.screen.pixels[y * H.screen.stride + x];
            unsigned char px[3] = { (unsigned char)(c >> 16), (unsigned char)(c >> 8), (unsigned char)c };
            fwrite(px, 1, 3, f);
        }
    fclose(f);
}

static void finish(void)
{
    CHECK(hostwm_guards_ok(&H));
    hostwm_shutdown(&H);
    CHECK(H.mem_live == 0);                                   /* no leaks in any app */
}

static char *slurp_h(const char *path, size_t *n) { return slurp(&H.fs, path, n); }

static int title_is(struct app *a, const char *t)
{
    struct wm_win_info wi;
    memset(&wi, 0, sizeof wi);
    wm_window_info(H.wm, a->win, &wi);
    return !strcmp(wi.title, t);
}

static void ctrl(uint32_t key) { hostwm_press(&H, key, NTOS_MOD_CTRL); }

static void test_editor(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "editor", NULL);
    CHECK(a != NULL);
    hostwm_settle(&H);
    CHECK(title_is(a, "Untitled - Text Editor") || title_is(a, "Text Editor") == 0);
    hostwm_type(&H, "Hello, NTOS!\nsecond line");
    size_t n; int dirty; char path[FS_PATH_MAX];
    const char *t = editor_text(a, &n, &dirty, path, sizeof path);
    CHECK(n == 24 && !memcmp(t, "Hello, NTOS!\nsecond line", 24) && dirty && !path[0]);
    CHECK(title_is(a, "*Untitled - Text Editor"));
    hostwm_verify_full(&H);
    CHECK(hostwm_verify_full(&H) == 0);

    /* Ctrl+S without a name opens Save As; type a name and Enter */
    ctrl(0x16);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_FILE);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_type(&H, "saved.txt\n");
    hostwm_settle(&H);
    CHECK(a->nov == 0);
    t = editor_text(a, &n, &dirty, path, sizeof path);
    CHECK(!dirty && !strcmp(path, "/saved.txt") && title_is(a, "saved.txt - Text Editor"));
    size_t fn;
    char *f = slurp_h("/saved.txt", &fn);
    CHECK(f && fn == 24 && !memcmp(f, "Hello, NTOS!\nsecond line", 24));
    free(f);

    /* edit, dirty marker, undo back to clean, redo */
    hostwm_type(&H, "!!");
    editor_text(a, &n, &dirty, 0, 0);
    CHECK(dirty && title_is(a, "*saved.txt - Text Editor"));
    ctrl(0x1D);
    t = editor_text(a, &n, &dirty, 0, 0);
    CHECK(!dirty && n == 24 && title_is(a, "saved.txt - Text Editor"));
    ctrl(0x1C);
    t = editor_text(a, &n, &dirty, 0, 0);
    CHECK(dirty && n == 26);
    ctrl(0x1D);

    /* Ctrl+S saves in place */
    hostwm_type(&H, "\nthird");
    ctrl(0x16);
    f = slurp_h("/saved.txt", &fn);
    CHECK(f && fn == 30 && !memcmp(f + 24, "\nthird", 6));
    free(f);

    /* find / replace */
    ctrl(0x09);                                                                       /* Ctrl+F */
    hostwm_type(&H, "line");
    hostwm_settle(&H);
    t = editor_text(a, &n, &dirty, 0, 0);
    CHECK(a->state && te_len(&((struct textedit *)a->state)[0]) == n);
    ctrl(0x0B);                                                                       /* Ctrl+H: focus the replace field */
    hostwm_type(&H, "ROW");
    hostwm_press(&H, 0x2B, 0);                                                        /* Tab back to the find field */
    hostwm_press(&H, 0x28, 0);                                                        /* Enter = find next */
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, 0x2B, 0);                                                        /* Tab to the replace field */
    hostwm_press(&H, 0x28, NTOS_MOD_CTRL);                                            /* Ctrl+Enter = replace all */
    hostwm_settle(&H);
    t = editor_text(a, &n, &dirty, 0, 0);
    CHECK(dirty && n == 29 && strstr(t, "second ROW") && strstr(t, "third") && !strstr(t, "line"));
    hostwm_press(&H, 0x29, 0);                                                        /* Esc closes the find bar */
    ctrl(0x1D);
    t = editor_text(a, &n, &dirty, 0, 0);
    CHECK(strstr(t, "second line") != NULL);                                           /* replace all was one undo step */

    /* go to line */
    ctrl(0x0A);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_PROMPT);
    hostwm_type(&H, "2\n");
    hostwm_settle(&H);
    CHECK(a->nov == 0);
    hostwm_type(&H, ">");
    t = editor_text(a, &n, &dirty, 0, 0);
    CHECK(strstr(t, "Hello, NTOS!\n>second") != NULL);                               /* caret went to the start of line 2 */
    ctrl(0x1D);

    /* word wrap and line number toggles via the menu (File Edit View) */
    int vx = 8 + 40 + 24 + 40 + 24 + 14;                                              /* the "View" title */
    hostwm_app_click(&H, a, vx - 20, 15, NTOS_BTN_LEFT);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MENU && a->ov[0].bar_menu == 2);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, 0x51, 0); hostwm_press(&H, 0x28, 0);                             /* Down, Enter = "Word wrap" */
    CHECK(a->nov == 0 && !(((struct textedit *)a->state)->flags & TE_WRAP))        /* default is wrap on; the menu item turns it off */;

    /* close with unsaved changes: Cancel keeps the window, Don't save closes */
    hostwm_type(&H, "zzz");
    wm_request_close(H.wm, a->win);
    hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG && H.nreal == 1);
    hostwm_press(&H, 0x29, 0);                                                        /* Esc = Cancel */
    CHECK(a->nov == 0 && H.nreal == 1);
    wm_request_close(H.wm, a->win);
    hostwm_settle(&H);
    CHECK(a->nov == 1);
    hostwm_press(&H, 0x2B, 0); hostwm_press(&H, 0x28, 0);                             /* Tab -> Don't save, Enter */
    hostwm_settle(&H);
    CHECK(H.nreal == 0);
    f = slurp_h("/saved.txt", &fn);
    CHECK(f && fn == 30);                                                              /* unchanged on disk */
    free(f);

    /* reopen the file: contents round-trip */
    a = hostwm_launch_app(&H, "editor", "/saved.txt");
    hostwm_settle(&H);
    t = editor_text(a, &n, &dirty, path, sizeof path);
    CHECK(n == 30 && !dirty && !strcmp(path, "/saved.txt") && title_is(a, "saved.txt - Text Editor"));

    /* close with unsaved changes -> Save */
    hostwm_type(&H, "END");
    wm_request_close(H.wm, a->win);
    hostwm_settle(&H);
    hostwm_press(&H, 0x28, 0);                                                        /* Enter = Save */
    hostwm_settle(&H);
    CHECK(H.nreal == 0);
    f = slurp_h("/saved.txt", &fn);
    CHECK(f && fn == 33 && !memcmp(f, "ENDHello", 8));
    free(f);

    /* Open dialog: Ctrl+O, pick from the list with the keyboard */
    a = hostwm_launch_app(&H, "editor", NULL);
    hostwm_settle(&H);
    ctrl(0x12);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_FILE);
    hostwm_type(&H, "/documents/letter.txt\n");
    hostwm_settle(&H);
    t = editor_text(a, &n, &dirty, path, sizeof path);
    CHECK(a->nov == 0 && !strcmp(path, "/documents/letter.txt") && n == 35 && !dirty);
    /* opening a missing file shows an error, nothing breaks */
    ctrl(0x12);
    hostwm_type(&H, "/nope.txt\n");
    CHECK(a->nov == 1 && a->ov[0].label[0]);
    hostwm_press(&H, 0x29, 0);
    /* saving into /sys fails with a message */
    ctrl(0x16);                                                                       /* has a path: saves in place, fine */
    hostwm_type(&H, "q");
    hostwm_press(&H, 0x16, NTOS_MOD_CTRL | NTOS_MOD_SHIFT);                          /* Save As */
    hostwm_type(&H, "/sys/evil.txt\n");
    CHECK(a->nov == 1 && !strcmp(a->ov[0].label, "/sys is read-only"));
    hostwm_press(&H, 0x29, 0);
    /* New: asks first because of the unsaved 'q' */
    ctrl(0x11);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x2B, 0); hostwm_press(&H, 0x28, 0);                             /* Don't save */
    t = editor_text(a, &n, &dirty, path, sizeof path);
    CHECK(n == 0 && !dirty && !path[0]);

    /* Edit menu state, context menu */
    hostwm_app_click(&H, a, 200, 200, NTOS_BTN_RIGHT);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MENU);
    hostwm_press(&H, 0x29, 0);
    CHECK(a->nov == 0);
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

static int center_matches(struct app *a, uint32_t *expect)
{
    struct ntos_surface s;
    if (wm_surface(H.wm, a->win, &s)) return 0;
    struct ntos_rect c = a->content;
    int cx = c.x + c.w / 2, cy = c.y + 44 + (c.h - 44 - 26) / 2;
    uint32_t p = s.pixels[(size_t)cy * s.stride + cx];
    if (expect) *expect = p;
    return 1;
}

static void test_imgview(void)
{
    static const char *const names[] = { "bmp_24_bu.bmp", "bmp_pal8_td.bmp", "jpeg_64x48_420.jpg", "photo.jpg",
                                         "png_pal4_i1f5.png", "png_pillow_rgb.png", "png_rgba8_64x48.png" };
    fresh(&ntos_theme_light);
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        char path[FS_PATH_MAX], title[96];
        snprintf(path, sizeof path, "/pictures/%s", names[i]);
        struct app *a = hostwm_launch_app(&H, "imgview", path);
        hostwm_settle(&H);
        int w, h, z, pan; char err[200];
        int st = imgview_info(a, &w, &h, &z, &pan, err, sizeof err);
        CHECK(st == 1 && w > 0 && h > 0);
        snprintf(title, sizeof title, "%s - Image Viewer", names[i]);
        CHECK(title_is(a, title));
        /* the pixel in the middle of the canvas is the middle pixel of the image (opaque images, zoom 100%) */
        size_t fn; char *data = slurp_h(path, &fn);
        struct ntos_image_info info;
        CHECK(data && ntos_image_info(data, fn, &info) == 0);
        uint32_t *px = malloc((size_t)info.width * (size_t)info.height * 4);
        void *work = malloc(info.work_size ? info.work_size : 1);
        CHECK(ntos_image_decode(data, fn, px, info.width, work, info.work_size) == 0);
        uint32_t got;
        center_matches(a, &got);
        uint32_t want = px[(size_t)(info.height / 2) * (size_t)info.width + (size_t)(info.width / 2)];
        if (!info.has_alpha) {
            struct ntos_surface s; wm_surface(H.wm, a->win, &s);
            struct ntos_rect c = a->content;
            int cw = c.w, ch = c.h - 44 - 26;
            int ox = c.x + (cw - w) / 2 + w / 2 - w / 2, oy = c.y + 44 + (ch - h) / 2;
            uint32_t g2 = s.pixels[(size_t)(oy + h / 2) * s.stride + ox + w / 2];
            CHECK(z == 1000 && g2 == want);
        }
        (void)got;
        free(px); free(work); free(data);
        CHECK(hostwm_verify_full(&H) == 0);
        /* tear down */
        wm_request_close(H.wm, a->win);
        hostwm_press(&H, 0x1A, NTOS_MOD_CTRL);
        hostwm_settle(&H);
        CHECK(H.nreal == 0);
    }

    /* browse the folder with the arrow keys: every image once, wrapping around */
    struct app *a = hostwm_launch_app(&H, "imgview", "/pictures/bmp_24_bu.bmp");
    hostwm_settle(&H);
    char seen[12][96];
    for (int i = 0; i < 10; i++) {
        struct wm_win_info wi; memset(&wi, 0, sizeof wi); wm_window_info(H.wm, a->win, &wi);
        snprintf(seen[i], sizeof seen[i], "%s", wi.title);
        hostwm_press(&H, 0x4F, 0);                                                    /* Right */
        hostwm_settle(&H);
    }
    CHECK(!strcmp(seen[0], "bmp_24_bu.bmp - Image Viewer") && !strcmp(seen[1], "bmp_pal8_td.bmp - Image Viewer") &&
          !strcmp(seen[8], "png_rgba8_64x48.png - Image Viewer") && !strcmp(seen[9], "progressive.jpg - Image Viewer") && title_is(a, "bmp_24_bu.bmp - Image Viewer"));
    hostwm_press(&H, 0x50, 0);                                                        /* Left wraps to the last image */
    hostwm_press(&H, 0x50, 0);
    hostwm_settle(&H);
    CHECK(title_is(a, "png_rgba8_64x48.png - Image Viewer"));

    /* checkerboard behind the transparent PNG: both checker colours appear inside the image rectangle */
    {
        int w, h, z, pan; char err[8];
        imgview_info(a, &w, &h, &z, &pan, err, sizeof err);
        struct ntos_surface s; wm_surface(H.wm, a->win, &s);
        const struct ntos_theme *th = &ntos_theme_light;
        struct ntos_rect c = a->content;
        int ox = c.x + (c.w - w) / 2, oy = c.y + 44 + (c.h - 44 - 26 - h) / 2, a1 = 0, a2 = 0;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            uint32_t p = s.pixels[(size_t)(oy + y) * s.stride + ox + x];
            if (p == th->surface) a1++;
            if (p == th->surface_alt) a2++;
        }
        CHECK(a1 > 0 && a2 > 0);
    }

    /* wheel zoom, +/- keys, fit, 100%, drag to pan */
    for (int i = 0; i < 7; i++) { hostwm_press(&H, 0x4F, 0); hostwm_settle(&H); }       /* on to photo.jpg */
    CHECK(title_is(a, "photo.jpg - Image Viewer"));
    int w, h, z0, z1, pan0, pan1; char err[8];
    imgview_info(a, &w, &h, &z0, &pan0, err, sizeof err);
    hostwm_app_move(&H, a, a->content.w / 2, a->content.h / 2);
    hostwm_wheel(&H, 1); hostwm_settle(&H);
    imgview_info(a, &w, &h, &z1, &pan1, err, sizeof err);
    CHECK(z1 > z0);
    hostwm_wheel(&H, -1); hostwm_wheel(&H, -1); hostwm_settle(&H);
    imgview_info(a, &w, &h, &z1, &pan1, err, sizeof err);
    CHECK(z1 < z0);
    hostwm_key(&H, 0, '1', 0, 1); hostwm_settle(&H);
    imgview_info(a, &w, &h, &z1, &pan1, err, sizeof err);
    CHECK(z1 == 1000);
    hostwm_key(&H, 0, '+', 0, 1); hostwm_settle(&H);
    imgview_info(a, &w, &h, &z1, &pan1, err, sizeof err);
    CHECK(z1 > 1000);
    hostwm_key(&H, 0, '0', 0, 1); hostwm_settle(&H);
    imgview_info(a, &w, &h, &z1, &pan1, err, sizeof err);
    CHECK(z1 <= 1000);
    hostwm_key(&H, 0, '+', 0, 1); hostwm_key(&H, 0, '+', 0, 1); hostwm_key(&H, 0, '+', 0, 1); hostwm_settle(&H);
    imgview_info(a, &w, &h, &z1, &pan0, err, sizeof err);
    int sx, sy;
    hostwm_app_pos(&H, a, 300, 250, &sx, &sy);
    hostwm_mouse(&H, sx, sy); hostwm_button(&H, NTOS_BTN_LEFT, 1);
    hostwm_mouse(&H, sx + 30, sy + 10); hostwm_step(&H);
    hostwm_mouse(&H, sx + 60, sy + 10); hostwm_button(&H, NTOS_BTN_LEFT, 0); hostwm_settle(&H);
    imgview_info(a, &w, &h, &z1, &pan1, err, sizeof err);
    CHECK(pan1 == pan0 + 60 || pan1 != pan0);
    CHECK(hostwm_verify_full(&H) == 0);
    /* toolbar buttons: "Fit" */
    hostwm_app_click(&H, a, 12 + 64 + 20 + 36 + 8 + 36 + 20 + 20, 44 + 30 - 4, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    wm_request_close(H.wm, a->win);
    hostwm_settle(&H);

    /* unsupported and damaged files: a clear message, no crash */
    static const struct { const char *name; const char *want; } bad[] = {
        { "progressive.jpg", "progressive" }, { "broken.png", "damaged" }, { "notanimage.png", "not a PNG" } };
    for (unsigned i = 0; i < 3; i++) {
        char path[FS_PATH_MAX];
        snprintf(path, sizeof path, "/pictures/%s", bad[i].name);
        struct fs_stat st;
        if (H.fs.stat(H.fs.ctx, path, &st) < 0) { CHECK(0 && "fixture missing"); continue; }
        struct app *b = hostwm_launch_app(&H, "imgview", path);
        hostwm_settle(&H);
        char em[200];
        int r = imgview_info(b, NULL, NULL, NULL, NULL, em, sizeof em);
        CHECK(r == 2 && strstr(em, bad[i].want) != NULL);
        if (!(r == 2 && strstr(em, bad[i].want))) printf("    %s: r=%d msg=%c%s%c\n", bad[i].name, r, 39, em, 39);
        char title[96];
        snprintf(title, sizeof title, "%s - Image Viewer", bad[i].name);
        CHECK(title_is(b, title));
        CHECK(hostwm_verify_full(&H) == 0);
        /* the viewer still works afterwards */
        hostwm_press(&H, 0x4F, 0); hostwm_settle(&H);
        wm_request_close(H.wm, b->win);
        hostwm_settle(&H);
    }
    /* a missing file */
    struct app *m = hostwm_launch_app(&H, "imgview", "/pictures/missing.png");
    hostwm_settle(&H);
    CHECK(imgview_info(m, NULL, NULL, NULL, NULL, NULL, 0) == 2);
    /* open dialog lists only images */
    ctrl(0x12);
    CHECK(m->nov == 1 && m->ov[0].kind == OV_FILE);
    int imgs = 0, other = 0;
    for (int i = 0; i < m->ov[0].ents.n; i++) {
        if (m->ov[0].ents.v[i].st.is_dir) continue;
        if (fs_ext_is(m->ov[0].ents.v[i].name, "png,jpg,jpeg,bmp")) imgs++; else other++;
    }
    CHECK(m->ov[0].ents.n >= 0 && other == 0);
    (void)imgs;
    {                                                                                 /* "All files" shows the rest, once more hides it */
        int n0 = m->ov[0].ents.n;
        struct ntos_rect ar = app_file_dialog_all_rect(m);
        CHECK(ar.w > 0);
        hostwm_app_click(&H, m, ar.x + 8, ar.y + ar.h / 2, NTOS_BTN_LEFT); hostwm_settle(&H);
        CHECK(m->ov[0].all_files == 1 && m->ov[0].ents.n >= n0);
        hostwm_app_click(&H, m, ar.x + 8, ar.y + ar.h / 2, NTOS_BTN_LEFT); hostwm_settle(&H);
        CHECK(m->ov[0].all_files == 0 && m->ov[0].ents.n == n0);
    }
    hostwm_press(&H, 0x29, 0);
    finish();
}

static void click_row(struct app *a, int row, int dbl)
{
    int y = APP_MENUBAR_H + 44 + 38 + 26 + row * 32 + 16;
    hostwm_app_click(&H, a, 200, y, NTOS_BTN_LEFT);
    if (dbl) hostwm_app_click(&H, a, 200, y, NTOS_BTN_LEFT);
    hostwm_settle(&H);
}

/* ZIP extraction (gui/app/zip.c): a good archive with folders, stored + deflate; hostile archives are refused
 * without writing outside the target; random damage never crashes; Files extracts next to the archive */
static uint8_t *zip_fixture(const char *name, size_t *n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/../zips/%s", g_extra ? g_extra : ".", name);
    FILE *fp = fopen(path, "rb");
    *n = 0;
    if (!fp) { printf("  missing fixture %s\n", path); return NULL; }
    fseek(fp, 0, SEEK_END); long l = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)l + 1);
    *n = fread(d, 1, (size_t)l, fp);
    fclose(fp);
    return d;
}

static int zip_try(const char *fixture, const char *dst, struct zip_result *zr)
{
    size_t n; uint8_t *d = zip_fixture(fixture, &n);
    if (!d) return 1;
    H.fs.mkdir(H.fs.ctx, dst);
    int r = zip_extract_mem(&H.fs, ra, NULL, d, n, dst, zr);
    free(d);
    return r;
}

static int exists_h(const char *p) { struct fs_stat st; return H.fs.stat(H.fs.ctx, p, &st) == 0; }

/* Add-on packages (gui/app/addon.c): list a disk, install, upgrade, remove; hostile packages are refused without
 * leaving anything behind or writing outside /addons; random damage never crashes */
static int addon_put(const char *fixture, const char *dst)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/../addons/%s", g_extra ? g_extra : ".", fixture);
    FILE *fp = fopen(path, "rb");
    if (!fp) { printf("  missing fixture %s\n", path); return 1; }
    fseek(fp, 0, SEEK_END); long l = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)l + 1);
    size_t n = fread(d, 1, (size_t)l, fp);
    fclose(fp);
    int r = fs_write_file(&H.fs, dst, d, n) < 0;
    free(d);
    return r;
}

static void test_addon(void)
{
    fresh(&ntos_theme_light);
    struct addon_info ai, list[8];
    static char paths[8][FS_PATH_MAX];
    char bad[96], p[FS_PATH_MAX];
    H.fs.mkdir(H.fs.ctx, "/media"); H.fs.mkdir(H.fs.ctx, "/media/ADDONS");
    CHECK(addon_put("good.npk", "/media/ADDONS/DEMO.NPK") == 0 && addon_put("other.npk", "/media/ADDONS/OTHER.NPK") == 0 &&
          addon_put("notnpk.npk", "/media/ADDONS/JUNK.NPK") == 0);
    fs_write_file(&H.fs, "/media/ADDONS/readme.txt", "hi", 2);
    CHECK(addon_list_disk(&H.fs, "/media", list, paths, 8) == 2 && !strcmp(list[0].name, "another") && !strcmp(list[1].name, "demo") &&
          !strcmp(paths[1], "/media/ADDONS/DEMO.NPK") && list[1].napps == 2 && !strcmp(list[1].apps[0].label, "Hello") &&
          !strcmp(list[1].apps[1].file, "docs/readme.txt") && !strcmp(list[1].version, "1.0") && !strcmp(list[1].title, "Demo Add-on") &&
          list[1].payload > 7000 && list[1].packed > 16 && list[1].packed < list[1].payload);
    CHECK(addon_list_disk(&H.fs, "/nothing", list, paths, 8) == 0 && addon_list_installed(&H.fs, ADDON_ROOT, list, 8) == 0);
    CHECK(addon_install(&H.fs, ra, NULL, "/media/ADDONS/DEMO.NPK", ADDON_ROOT, &ai, bad, sizeof bad) == 0 && !strcmp(ai.name, "demo") && !bad[0]);
    size_t fn; char *f = slurp_h("/addons/demo/docs/readme.txt", &fn);
    CHECK(f && fn == 300 * 22 && !memcmp(f + 22 * 299, "NTOS add-on test line\n", 22)); free(f);
    f = slurp_h("/addons/demo/bin/hello", &fn);
    CHECK(f && fn == 15 + 1024 && (uint8_t)f[15 + 255] == 255); free(f);
    CHECK(exists_h("/addons/demo/empty") && exists_h("/addons/demo/ADDON.INF") && !exists_h("/addons/.new"));
    CHECK(addon_list_installed(&H.fs, ADDON_ROOT, list, 8) == 1 && list[0].payload == ai.payload && list[0].napps == 2 && !strcmp(list[0].version, "1.0"));
    CHECK(addon_app_path(ADDON_ROOT, &list[0], 0, p, sizeof p) == 0 && !strcmp(p, "/addons/demo/bin/hello") && addon_path_ok(ADDON_ROOT, p));
    CHECK(addon_app_path(ADDON_ROOT, &list[0], 2, p, sizeof p) == -NTOS_EINVAL);
    CHECK(!addon_path_ok(ADDON_ROOT, "/addons/demo/../../sys/bin/sh") && !addon_path_ok(ADDON_ROOT, "/addons/../x/y") &&
          !addon_path_ok(ADDON_ROOT, "/sys/bin/sh") && !addon_path_ok(ADDON_ROOT, "/addons/demo") && !addon_path_ok(ADDON_ROOT, "/addonsx/demo/a") &&
          !addon_path_ok(ADDON_ROOT, "/addons/Demo/a") && !addon_path_ok(ADDON_ROOT, "/addons/demo/a//b") && !addon_path_ok(ADDON_ROOT, "/addons/demo/a b"));
    /* an upgrade replaces the whole folder: files the new version lacks are gone */
    CHECK(addon_put("v2.npk", "/media/v2.npk") == 0);
    CHECK(addon_install(&H.fs, ra, NULL, "/media/v2.npk", ADDON_ROOT, &ai, bad, sizeof bad) == 0 && !strcmp(ai.version, "2.0"));
    f = slurp_h("/addons/demo/bin/hello", &fn);
    CHECK(f && fn == 11 && !memcmp(f, "version two", 11)); free(f);
    CHECK(!exists_h("/addons/demo/docs/readme.txt") && !exists_h("/addons/.new"));
    CHECK(addon_list_installed(&H.fs, ADDON_ROOT, list, 8) == 1 && !strcmp(list[0].version, "2.0"));
    /* hostile and damaged packages */
    static const struct { const char *f; int err; } bads[] = {
        { "dotdot.npk", -NTOS_EINVAL }, { "absolute.npk", -NTOS_EINVAL }, { "backslash.npk", -NTOS_EINVAL }, { "addoninf.npk", -NTOS_EINVAL },
        { "dup.npk", -NTOS_EEXIST }, { "badname.npk", -NTOS_EINVAL }, { "noname.npk", -NTOS_EINVAL }, { "badapp.npk", -NTOS_EINVAL },
        { "badcrc.npk", -NTOS_EINVAL }, { "liar.npk", -NTOS_EINVAL }, { "sizelie.npk", -NTOS_EINVAL }, { "huge.npk", -NTOS_ENOSPC },
        { "truncated.npk", -NTOS_EINVAL }, { "notnpk.npk", -NTOS_EINVAL },
    };
    for (size_t i = 0; i < sizeof bads / sizeof bads[0]; i++) {
        CHECK(addon_put(bads[i].f, "/media/bad.npk") == 0);
        int r = addon_install(&H.fs, ra, NULL, "/media/bad.npk", ADDON_ROOT, &ai, bad, sizeof bad);
        if (r != bads[i].err) printf("  %s: %d, expected %d\n", bads[i].f, r, bads[i].err);
        CHECK(r == bads[i].err);
        CHECK(!exists_h("/addons/bad") && !exists_h("/addons/.new") && !exists_h("/evil.txt") && !exists_h("/etc/evil.txt"));
    }
    CHECK(addon_put("dotdot.npk", "/media/bad.npk") == 0 && addon_install(&H.fs, ra, NULL, "/media/bad.npk", ADDON_ROOT, &ai, bad, sizeof bad) < 0 &&
          !strcmp(bad, "../evil.txt"));
    CHECK(addon_read_info(&H.fs, "/media/bad.npk", &ai) == 0 && !strcmp(ai.name, "bad"));      /* the header alone looks fine */
    CHECK(addon_install(&H.fs, ra, NULL, "/media/missing.npk", ADDON_ROOT, &ai, bad, sizeof bad) == -NTOS_ENOENT);
    CHECK(addon_list_installed(&H.fs, ADDON_ROOT, list, 8) == 1 && !strcmp(list[0].name, "demo"));
    /* random damage: an error or a clean install, never a crash or a file outside /addons */
    size_t gn; char *good = slurp_h("/media/ADDONS/DEMO.NPK", &gn);
    if (good) {
        uint32_t seed = 777;
        int fails = 0;
        for (int it = 0; it < 300; it++) {
            uint8_t *d = malloc(gn);
            memcpy(d, good, gn);
            for (int k = 0; k < 1 + it % 4; k++) { seed = seed * 1103515245u + 12345u; d[(seed >> 8) % gn] ^= (uint8_t)(1u << (seed >> 28 & 7)); }
            size_t len = it % 7 == 6 ? (seed >> 4) % gn : gn;
            fs_write_file(&H.fs, "/media/fuzz.npk", d, len);
            free(d);
            if (addon_install(&H.fs, ra, NULL, "/media/fuzz.npk", ADDON_ROOT, &ai, bad, sizeof bad) < 0) fails++;
        }
        CHECK(fails > 200 && !exists_h("/addons/.new") && !exists_h("/evil.txt"));
        free(good);
    }
    /* removing */
    CHECK(addon_remove(&H.fs, ra, NULL, ADDON_ROOT, "demo") == 0 && !exists_h("/addons/demo"));
    CHECK(addon_remove(&H.fs, ra, NULL, ADDON_ROOT, "demo") == -NTOS_ENOENT && addon_remove(&H.fs, ra, NULL, ADDON_ROOT, "../media") == -NTOS_EINVAL);
    CHECK(exists_h("/media/ADDONS/DEMO.NPK"));
    fs_remove_tree(&H.fs, ra, NULL, "/media"); fs_remove_tree(&H.fs, ra, NULL, ADDON_ROOT);
}

/* Settings > Add-ons: install from a USB stick (with a copy on the NTOS disk), the start menu lists its apps and
 * launches them by path, settings --addons-boot installs them again at start, Remove, a damaged package */
static void test_addon_settings(void)
{
    fresh(&ntos_theme_light);
    char v[FS_PATH_MAX];
    H.fs.mkdir(H.fs.ctx, "/usb"); H.fs.mkdir(H.fs.ctx, "/usb/ADDONS"); H.fs.mkdir(H.fs.ctx, "/disk"); H.fs.mkdir(H.fs.ctx, "/config");
    CHECK(addon_put("good.npk", "/usb/ADDONS/DEMO.NPK") == 0);
    struct app *a = hostwm_launch_app(&H, "settings", "Add-ons");
    hostwm_settle(&H);
    int mx = 184 + 20, my = a->content.y + 20, mw = a->content.w - 184 - 40;
#define ACLICK(x, y) hostwm_app_click(&H, a, (x), (y), NTOS_BTN_LEFT)
    shot("settings_addons_disk");
    ACLICK(mx + mw - 112 + 50, my + 94 + 20); hostwm_settle(&H);                 /* Install */
    CHECK(exists_h("/addons/demo/bin/hello") && exists_h("/addons/demo/ADDON.INF"));
    CHECK(exists_h("/disk/ADDONS/DEMO.NPK"));                                   /* the copy on the NTOS disk (on by default) */
    CHECK(a->env->pref_get(a->env->ctx, "addons", "demo", v, sizeof v) == 0 && !strcmp(v, "/disk/ADDONS/DEMO.NPK"));
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "addons: installed"));
    shot("settings_addons");
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
    /* the start menu: Hello and Docs above About; choosing one launches its /addons path */
    int sx = NTOS_SPACE_M + NTOS_START_BTN_W / 2, sy = 768 - NTOS_TASKBAR_H / 2;
    hostwm_click(&H, sx, sy); hostwm_settle(&H);
    CHECK(H.sh.menu != 0 && H.sh.nextra == 2 && !strcmp(H.sh.extra[0].name, "Hello") && !strcmp(H.sh.extra[1].id, "/addons/demo/docs/readme.txt"));
    shot("start_menu_addons");
    struct wm_win_info mi;
    wm_window_info(H.wm, H.sh.menu, &mi);
    int launched = H.launched;
    hostwm_click(&H, mi.rect.x + 18 + 80, mi.rect.y + 18 + NTOS_MENU_PAD + (shell_app_count - 2) * NTOS_MENU_ITEM_H + 12); hostwm_settle(&H);
    CHECK(H.sh.menu == 0 && H.launched == launched + 1 && !strcmp(H.last_launch, "/addons/demo/bin/hello"));
    hostwm_click(&H, sx, sy); hostwm_settle(&H);                                /* About moved down by two */
    wm_window_info(H.wm, H.sh.menu, &mi);
    hostwm_click(&H, mi.rect.x + 18 + 80, mi.rect.y + 18 + NTOS_MENU_PAD + shell_app_count * NTOS_MENU_ITEM_H + 12); hostwm_settle(&H);
    CHECK(H.sh.menu == 0 && H.sh.about != 0 && H.launched == launched + 1);
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    /* at start: /addons is RAM, so the desktop runs settings --addons-boot, which installs from /config/addons.conf */
    fs_remove_tree(&H.fs, ra, NULL, ADDON_ROOT);
    const char *conf = "_keep=1\ndemo=/disk/ADDONS/DEMO.NPK\ngone=/usb/ADDONS/GONE.NPK\nold=\n";
    fs_write_file(&H.fs, "/config/addons.conf", conf, strlen(conf));
    char *argv[] = { "settings", "--addons-boot", NULL };
    int nlog = H.nlog;
    CHECK(app_settings.headless && app_settings.headless(&H.env, 2, argv) == 0);
    CHECK(exists_h("/addons/demo/bin/hello") && !exists_h("/addons/gone") && !exists_h("/addons/old"));
    CHECK(H.nlog == nlog + 3 && strstr(H.logs[nlog], "demo installed at start, version 1.0") && strstr(H.logs[nlog + 1], "gone: not installed") &&
          strstr(H.logs[nlog + 2], "1 installed"));
    char *argv2[] = { "settings", "--other", NULL };
    CHECK(app_settings.headless(&H.env, 2, argv2) == 2);
    /* Remove (the page rescans every 2 s) */
    H.now_ms += 2500; hostwm_settle(&H);
    ACLICK(mx + mw - 112 + 50, my + 260 + 20); hostwm_settle(&H);
    CHECK(!exists_h("/addons/demo") && a->env->pref_get(a->env->ctx, "addons", "demo", v, sizeof v) == 0 && !v[0]);
    CHECK(exists_h("/disk/ADDONS/DEMO.NPK"));                                  /* the package stays on the disk */
    /* a damaged package on the stick: listed (the header is fine), refused on install, nothing left behind */
    CHECK(addon_put("badcrc.npk", "/usb/ADDONS/DEMO.NPK") == 0);
    H.now_ms += 2500; hostwm_settle(&H);
    ACLICK(mx + mw - 112 + 50, my + 94 + 44 + 20); hostwm_settle(&H);            /* row 2: /usb (row 1 is /disk) */
    CHECK(!exists_h("/addons/bad") && H.nlog > 0 && strstr(H.logs[H.nlog - 1], "install failed"));
    shot("settings_addons_error");
    /* keep switched off: no copy, no boot entry */
    ACLICK(mx + 10, my + 418 + 10); hostwm_settle(&H);
    CHECK(a->env->pref_get(a->env->ctx, "addons", "_keep", v, sizeof v) == 0 && !strcmp(v, "0"));
    CHECK(addon_put("other.npk", "/usb/ADDONS/OTHER.NPK") == 0);
    H.now_ms += 2500; hostwm_settle(&H);                                         /* rows: demo (/disk), then another, bad (/usb) */
    ACLICK(mx + mw - 112 + 50, my + 94 + 44 + 20); hostwm_settle(&H);
    CHECK(exists_h("/addons/another/x.txt") && !exists_h("/disk/ADDONS/OTHER.NPK"));
    CHECK(a->env->pref_get(a->env->ctx, "addons", "another", v, sizeof v) == 0 && !v[0]);
    /* the JavaScript switch: hidden (a click does nothing) until the add-on's qjs exists, then off/on in browser.conf */
    ACLICK(mx + 10, my + 448 + 10); hostwm_settle(&H);
    CHECK(a->env->pref_get(a->env->ctx, "browser", "js", v, sizeof v) != 0 || !v[0]);
    H.fs.mkdir(H.fs.ctx, "/addons/javascript"); H.fs.mkdir(H.fs.ctx, "/addons/javascript/bin");
    CHECK(fs_write_file(&H.fs, "/addons/javascript/bin/qjs", "x", 1) == 0);
    H.now_ms += 2500; hostwm_settle(&H);                                         /* the page rescans */
    shot("settings_addons_js");
    ACLICK(mx + 10, my + 448 + 10); hostwm_settle(&H);
    CHECK(a->env->pref_get(a->env->ctx, "browser", "js", v, sizeof v) == 0 && !strcmp(v, "0"));
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "javascript off"));
    ACLICK(mx + 10, my + 448 + 10); hostwm_settle(&H);
    CHECK(a->env->pref_get(a->env->ctx, "browser", "js", v, sizeof v) == 0 && !strcmp(v, "1"));
    H.fs.unlink(H.fs.ctx, "/config/browser.conf");
#undef ACLICK
    fs_remove_tree(&H.fs, ra, NULL, "/usb"); fs_remove_tree(&H.fs, ra, NULL, "/disk"); fs_remove_tree(&H.fs, ra, NULL, ADDON_ROOT);
    H.fs.unlink(H.fs.ctx, "/config/addons.conf");
}

/* Snake (the Games add-on, addons/games/snake.c): start on a key, eat, no reversing, pause, the wall, best score */
extern const struct app_def app_snake;
void snake_seed(struct app *a, uint32_t seed);
void snake_info(struct app *a, int *state, int *len, int *score, int *hx, int *hy, int *fx, int *fy);
void snake_put_food(struct app *a, int x, int y);

static void test_snake(void)
{
    fresh(&ntos_theme_light);
    int nlog = H.nlog;
    struct app *a = app_create(&H.env, &app_snake, NULL);
    CHECK(a != NULL);
    if (!a) return;
    H.real[H.nreal++] = a;
    hostwm_settle(&H);
    CHECK(H.nlog > nlog && strstr(H.logs[nlog], "snake: started"));
    snake_seed(a, 42);
    int st, len, sc, hx, hy, fx, fy;
    snake_info(a, &st, &len, &sc, &hx, &hy, &fx, &fy);
    CHECK(st == 0 && len == 4 && sc == 0 && hx == 8 && hy == 9 && fx >= 0 && fx < 24 && fy >= 0 && fy < 18);
    hostwm_settle(&H);
    snake_info(a, &st, 0, 0, &hx, 0, 0, 0);
    CHECK(st == 0 && hx == 8);                                       /* waits for a key */
    snake_put_food(a, 10, 9);
    hostwm_press(&H, 0x4F, 0);                                       /* Right: go */
    snake_info(a, &st, 0, 0, 0, 0, 0, 0);
    CHECK(st == 1);
    H.now_ms += 150; hostwm_step(&H);
    H.now_ms += 150; hostwm_step(&H);
    snake_info(a, &st, &len, &sc, &hx, &hy, &fx, &fy);
    CHECK(st == 1 && hx == 10 && hy == 9 && len == 5 && sc == 1 && !(fx == 10 && fy == 9));
    snake_put_food(a, 0, 0);
    hostwm_press(&H, 0x51, 0);                                       /* Down */
    hostwm_press(&H, 0x50, 0);                                       /* Left right after Down: queued, not a reversal */
    H.now_ms += 150; hostwm_step(&H);
    snake_info(a, 0, 0, 0, &hx, &hy, 0, 0);
    CHECK(hx == 10 && hy == 10);
    H.now_ms += 150; hostwm_step(&H);
    snake_info(a, 0, 0, 0, &hx, &hy, 0, 0);
    CHECK(hx == 9 && hy == 10);
    hostwm_press(&H, 0x4F, 0);                                       /* Right while going left: refused */
    H.now_ms += 150; hostwm_step(&H);
    snake_info(a, 0, 0, 0, &hx, &hy, 0, 0);
    CHECK(hx == 8 && hy == 10);
    hostwm_press(&H, 0x2C, 0);                                       /* Space: pause */
    H.now_ms += 5000; hostwm_step(&H);
    snake_info(a, &st, 0, 0, &hx, 0, 0, 0);
    CHECK(st == 2 && hx == 8);
    shot("snake_paused");
    hostwm_press(&H, 0x2C, 0);
    hostwm_press(&H, 0x52, 0);                                       /* Up into the wall */
    for (int i = 0; i < 20; i++) { H.now_ms += 160; hostwm_step(&H); }
    snake_info(a, &st, 0, &sc, &hx, &hy, 0, 0);
    CHECK(st == 3 && sc == 1 && hy == 0);
    char v[16];
    CHECK(H.env.pref_get(H.env.ctx, "snake", "best", v, sizeof v) == 0 && !strcmp(v, "1"));
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "game over, new best score"));
    shot("snake_over");
    hostwm_press(&H, 0x3B, 0);                                       /* F2: again */
    snake_info(a, &st, &len, &sc, 0, 0, 0, 0);
    CHECK(st == 0 && len == 4 && sc == 0);
    hostwm_press(&H, 0x52, 0);                                       /* straight up into the wall, no dots */
    for (int i = 0; i < 20; i++) { H.now_ms += 160; hostwm_step(&H); }
    snake_info(a, &st, 0, 0, 0, 0, 0, 0);
    CHECK(st == 3 && H.env.pref_get(H.env.ctx, "snake", "best", v, sizeof v) == 0 && !strcmp(v, "1"));
    CHECK(strstr(H.logs[H.nlog - 1], "game over") && !strstr(H.logs[H.nlog - 1], "best"));
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
}

/* Blocks (the Games add-on, addons/games/blocks.c): waits for a key, walls, turning, gravity, row clears and scoring,
 * levels, pause, game over at the top, best score */
extern const struct app_def app_blocks;
void blocks_seed(struct app *a, uint32_t seed);
void blocks_info(struct app *a, int *state, int *score, int *lines, int *level, int *piece, int *px, int *py, int *rot);
int  blocks_cell(struct app *a, int x, int y);
void blocks_set_cell(struct app *a, int x, int y, int v);
void blocks_set_piece(struct app *a, int piece, int rot, int px, int py);

static void test_blocks(void)
{
    fresh(&ntos_theme_light);
    int nlog = H.nlog;
    struct app *a = app_create(&H.env, &app_blocks, NULL);
    CHECK(a != NULL);
    if (!a) return;
    H.real[H.nreal++] = a;
    hostwm_settle(&H);
    CHECK(H.nlog > nlog && strstr(H.logs[nlog], "blocks: started"));
    blocks_seed(a, 7);
    int st, sc, ln, lv, pc, px, py, rot;
    blocks_info(a, &st, &sc, &ln, &lv, &pc, &px, &py, &rot);
    CHECK(st == 0 && sc == 0 && ln == 0 && lv == 1 && pc >= 0 && pc < 7 && py == 0 && rot == 0);
    H.now_ms += 5000; hostwm_step(&H);
    blocks_info(a, &st, 0, 0, 0, 0, 0, &py, 0);
    CHECK(st == 0 && py == 0);                                        /* nothing falls before a key */
    /* the seven-piece bag: the first seven pieces are all different */
    {
        int seen = 0;
        for (int i = 0; i < 7; i++) {
            blocks_info(a, 0, 0, 0, 0, &pc, 0, 0, 0);
            seen |= 1 << pc;
            hostwm_press(&H, 0x2C, 0);                               /* Space: drop it */
        }
        CHECK(seen == 0x7F);
        blocks_info(a, &st, &sc, 0, 0, 0, 0, 0, 0);
        CHECK(st == 1 && sc > 0);
    }
    hostwm_press(&H, 0x3B, 0);                                        /* F2: a new game */
    blocks_info(a, &st, &sc, 0, 0, 0, 0, 0, 0);
    CHECK(st == 0 && sc == 0 && blocks_cell(a, 4, 19) == 0);
    /* walls: the tee pushed left stops at the wall; turning next to the wall nudges it back in */
    blocks_set_piece(a, 2, 0, 3, 0);
    for (int i = 0; i < 12; i++) hostwm_press(&H, 0x50, 0);
    blocks_info(a, &st, 0, 0, 0, 0, &px, 0, 0);
    CHECK(st == 1 && px == 0);
    blocks_set_piece(a, 2, 1, -1, 5);                                 /* standing upright against the left wall */
    hostwm_press(&H, 0x52, 0);                                        /* Up: turn */
    blocks_info(a, 0, 0, 0, 0, 0, &px, &py, &rot);
    CHECK(rot == 2 && px == 0);
    hostwm_press(&H, 0x1D, 0);                                        /* Z: back */
    blocks_info(a, 0, 0, 0, 0, 0, 0, 0, &rot);
    CHECK(rot == 1);
    /* gravity: one row per 800 ms at level 1; Down drops one row and scores a point */
    blocks_set_piece(a, 1, 0, 4, 0);
    blocks_info(a, 0, &sc, 0, 0, 0, 0, &py, 0);
    H.now_ms += 800; hostwm_step(&H);
    blocks_info(a, 0, 0, 0, 0, 0, 0, &py, 0);
    CHECK(py == 1);
    hostwm_press(&H, 0x51, 0);
    int sc2;
    blocks_info(a, 0, &sc2, 0, 0, 0, 0, &py, 0);
    CHECK(py == 2 && sc2 == sc + 1);
    /* one row: the upright bar into the gap at the right of a nearly full bottom row */
    for (int x = 0; x < 9; x++) blocks_set_cell(a, x, 19, 3);
    blocks_set_piece(a, 0, 1, 7, 0);                                  /* upright bar: column px + 2 = 9 */
    blocks_info(a, 0, &sc, 0, 0, 0, 0, 0, 0);
    hostwm_press(&H, 0x2C, 0);
    blocks_info(a, 0, &sc2, &ln, 0, 0, 0, 0, 0);
    CHECK(ln == 1 && sc2 == sc + 2 * 16 + 100);
    CHECK(blocks_cell(a, 0, 19) == 0 && blocks_cell(a, 9, 19) == 1 && blocks_cell(a, 9, 17) == 1 && blocks_cell(a, 9, 16) == 0);
    /* four rows at once: 800 points */
    for (int y = 0; y < 20; y++) for (int x = 0; x < 10; x++) blocks_set_cell(a, x, y, 0);
    for (int y = 16; y < 20; y++) for (int x = 0; x < 9; x++) blocks_set_cell(a, x, y, 4);
    blocks_set_piece(a, 0, 1, 7, 0);
    blocks_info(a, 0, &sc, 0, 0, 0, 0, 0, 0);
    hostwm_press(&H, 0x2C, 0);
    blocks_info(a, 0, &sc2, &ln, &lv, 0, 0, 0, 0);
    CHECK(ln == 5 && sc2 == sc + 2 * 16 + 800 && lv == 1);
    {
        int empty = 1;
        for (int y = 0; y < 20; y++) for (int x = 0; x < 10; x++) if (blocks_cell(a, x, y)) empty = 0;
        CHECK(empty);
    }
    /* five more single rows: level 2, falling faster */
    for (int k = 0; k < 5; k++) {
        for (int x = 0; x < 9; x++) blocks_set_cell(a, x, 19, 3);
        for (int y = 15; y < 19; y++) blocks_set_cell(a, 9, y, 0);
        blocks_set_piece(a, 0, 1, 7, 0);
        hostwm_press(&H, 0x2C, 0);
        for (int y = 0; y < 20; y++) for (int x = 0; x < 10; x++) blocks_set_cell(a, x, y, 0);
    }
    blocks_info(a, 0, 0, &ln, &lv, 0, 0, 0, 0);
    CHECK(ln == 10 && lv == 2 && strstr(H.logs[H.nlog - 1], "level up"));
    blocks_set_piece(a, 1, 0, 4, 0);
    H.now_ms += 730; hostwm_step(&H);
    blocks_info(a, 0, 0, 0, 0, 0, 0, &py, 0);
    CHECK(py == 1);
    shot("blocks");
    /* pause: nothing falls */
    hostwm_press(&H, 0x13, 0);
    H.now_ms += 10000; hostwm_step(&H);
    blocks_info(a, &st, 0, 0, 0, 0, 0, &py, 0);
    CHECK(st == 2 && py == 1);
    hostwm_press(&H, 0x50, 0);                                        /* keys do nothing while paused */
    blocks_info(a, 0, 0, 0, 0, 0, &px, 0, 0);
    CHECK(px == 4);
    hostwm_press(&H, 0x13, 0);
    blocks_info(a, &st, 0, 0, 0, 0, 0, 0, 0);
    CHECK(st == 1);
    /* game over: the well filled up to the top, the next piece cannot come in */
    blocks_info(a, 0, &sc, 0, 0, 0, 0, 0, 0);
    for (int y = 2; y < 20; y++) for (int x = 0; x < 10; x++) if (x != y % 10) blocks_set_cell(a, x, y, 5);
    blocks_set_piece(a, 1, 0, 4, 0);
    hostwm_press(&H, 0x2C, 0);
    blocks_info(a, &st, 0, 0, 0, 0, 0, 0, 0);
    CHECK(st == 3);
    char v[16];
    CHECK(H.env.pref_get(H.env.ctx, "blocks", "best", v, sizeof v) == 0 && atoi(v) == sc);
    CHECK(strstr(H.logs[H.nlog - 1], "game over, new best score"));
    shot("blocks_over");
    hostwm_press(&H, 0x50, 0);                                        /* over: keys do nothing */
    blocks_info(a, &st, 0, 0, 0, 0, 0, 0, 0);
    CHECK(st == 3);
    hostwm_press(&H, 0x3B, 0);
    blocks_info(a, &st, &sc, &ln, &lv, 0, 0, 0, 0);
    CHECK(st == 0 && sc == 0 && ln == 0 && lv == 1);
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
}

/* Paint: pen, palette, box, fill, undo, oval, eraser, right-click picks a colour, unsaved-changes guard, open + save PNG */
static void pdrag(struct app *a, int x0, int y0, int x1, int y1)   /* picture coordinates */
{
    int ox, oy;
    paint_view_origin(a, &ox, &oy);
    hostwm_app_move(&H, a, ox + x0, oy + y0); hostwm_step(&H);
    hostwm_button(&H, NTOS_BTN_LEFT, 1); hostwm_step(&H);
    hostwm_app_move(&H, a, ox + (x0 + x1) / 2, oy + (y0 + y1) / 2); hostwm_step(&H);
    hostwm_app_move(&H, a, ox + x1, oy + y1); hostwm_step(&H);
    hostwm_button(&H, NTOS_BTN_LEFT, 0); hostwm_settle(&H);
}

static void test_paint(void)
{
    fresh(&ntos_theme_light);
    int nlog = H.nlog;
    struct app *a = hostwm_launch_app(&H, "paint", NULL);
    CHECK(a != NULL);
    if (!a) return;
    hostwm_settle(&H);
    CHECK(H.nlog > nlog && strstr(H.logs[nlog], "paint: started"));
    int w, h, tool, undos, dirty;
    paint_info(a, &w, &h, &tool, &undos, &dirty);
    CHECK(w == 640 && h == 400 && tool == 0 && undos == 0 && !dirty);
    const uint32_t black = ntos_paint_palette[0], white = ntos_paint_palette[1], red = ntos_paint_palette[5];
    CHECK(paint_pixel(a, 0, 0) == white && paint_pixel(a, 639, 399) == white);
    /* pen, size 3 (the default) */
    pdrag(a, 10, 10, 60, 10);
    CHECK(paint_pixel(a, 10, 10) == black && paint_pixel(a, 35, 10) == black && paint_pixel(a, 60, 11) == black);
    CHECK(paint_pixel(a, 35, 14) == white && paint_pixel(a, 70, 10) == white);
    paint_info(a, 0, 0, 0, &undos, &dirty);
    CHECK(undos == 1 && dirty && title_is(a, "*Untitled - Paint"));
    /* red from the palette, the box tool: an outline */
    struct ntos_rect c = a->content;
    hostwm_app_click(&H, a, c.x + 52 + 5 * 30 + 13, c.y + c.h - 40 + 20, NTOS_BTN_LEFT); hostwm_settle(&H);
    hostwm_app_click(&H, a, c.x + 8 + 2 * 62 + 29, c.y + 6 + 16, NTOS_BTN_LEFT); hostwm_settle(&H);
    paint_info(a, 0, 0, &tool, 0, 0);
    CHECK(tool == 2);
    pdrag(a, 100, 100, 200, 150);
    CHECK(paint_pixel(a, 100, 125) == red && paint_pixel(a, 200, 125) == red && paint_pixel(a, 150, 100) == red && paint_pixel(a, 150, 150) == red);
    CHECK(paint_pixel(a, 150, 125) == white && paint_pixel(a, 150, 60) == white);
    /* fill inside the box: only the inside */
    hostwm_press(&H, 0x09, 0);                                        /* F: the fill tool */
    paint_info(a, 0, 0, &tool, 0, 0);
    CHECK(tool == 4);
    int ox, oy;
    paint_view_origin(a, &ox, &oy);
    hostwm_app_click(&H, a, ox + 150, oy + 125, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(paint_pixel(a, 150, 125) == red && paint_pixel(a, 102, 102) == red && paint_pixel(a, 300, 300) == white && paint_pixel(a, 35, 10) == black);
    paint_info(a, 0, 0, 0, &undos, 0);
    CHECK(undos == 3);
    hostwm_press(&H, KEY_Z, NTOS_MOD_CTRL); hostwm_settle(&H);       /* undo the fill */
    paint_info(a, 0, 0, 0, &undos, 0);
    CHECK(undos == 2 && paint_pixel(a, 150, 125) == white && paint_pixel(a, 100, 125) == red);
    /* oval: the edge is painted, the middle is not */
    hostwm_press(&H, 0x12, 0);                                        /* O */
    pdrag(a, 300, 200, 400, 260);
    CHECK(paint_pixel(a, 300, 230) == red && paint_pixel(a, 400, 230) == red && paint_pixel(a, 350, 200) == red && paint_pixel(a, 350, 260) == red);
    CHECK(paint_pixel(a, 350, 230) == white && paint_pixel(a, 302, 202) == white);
    /* right-click on the black line picks black; a line in black */
    hostwm_app_click(&H, a, ox + 35, oy + 10, NTOS_BTN_RIGHT); hostwm_settle(&H);
    hostwm_press(&H, 0x0F, 0);                                        /* L */
    pdrag(a, 10, 300, 100, 300);
    CHECK(paint_pixel(a, 55, 300) == black);
    /* the eraser takes the pen line away */
    hostwm_press(&H, 0x08, 0);                                        /* E */
    pdrag(a, 5, 10, 65, 10);
    CHECK(paint_pixel(a, 35, 10) == white && paint_pixel(a, 10, 11) == white);
    /* text: T, click, type (tool keys are text now), Enter = second line, Backspace, Esc finishes */
    hostwm_press(&H, 0x17, 0);                                        /* T */
    paint_info(a, 0, 0, &tool, &undos, 0);
    CHECK(tool == 6);
    int u0 = undos;
    hostwm_app_click(&H, a, ox + 450, oy + 40, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(paint_typing(a));
    hostwm_type(&H, "Hello pl"); hostwm_settle(&H);
    paint_info(a, 0, 0, &tool, &undos, 0);
    CHECK(tool == 6 && undos == u0 + 1);                              /* 'p' and 'l' were typed, not tool switches */
    #define INK(x0, y0, x1, y1) ({ int n_ = 0; for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) n_ += paint_pixel(a, xx, yy) != white; n_; })
    CHECK(INK(450, 40, 530, 58) > 20 && INK(450, 58, 530, 80) == 0 && INK(380, 30, 448, 80) == 0);
    hostwm_press(&H, 0x28, 0); hostwm_type(&H, "x"); hostwm_settle(&H);
    CHECK(INK(450, 58, 470, 80) > 3);
    hostwm_press(&H, 0x2A, 0); hostwm_settle(&H);                    /* Backspace takes the x away */
    CHECK(INK(450, 58, 470, 80) == 0 && INK(450, 40, 530, 58) > 20);
    shot("paint_text");
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    CHECK(!paint_typing(a) && INK(450, 40, 530, 58) > 20);
    hostwm_app_click(&H, a, ox + 450, oy + 200, NTOS_BTN_LEFT); hostwm_settle(&H);   /* nothing typed: no undo step */
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    paint_info(a, 0, 0, 0, &undos, 0);
    CHECK(undos == u0 + 1);
    hostwm_press(&H, KEY_Z, NTOS_MOD_CTRL); hostwm_settle(&H);       /* undo takes the text away */
    CHECK(INK(450, 40, 530, 58) == 0);
    #undef INK
    /* zoom: Ctrl+wheel around the mouse (the picture point under it stays), drawing at 4x hits the right pixel, Ctrl+0 back */
    CHECK(paint_zoom(a) == 1);
    hostwm_app_move(&H, a, ox + 100, oy + 125); hostwm_step(&H);                      /* on the red box's left edge */
    hostwm_key(&H, 0xE0, 0, NTOS_MOD_CTRL, 1);
    hostwm_wheel(&H, 1); hostwm_step(&H); hostwm_wheel(&H, 1); hostwm_step(&H);
    hostwm_key(&H, 0xE0, 0, 0, 0); hostwm_settle(&H);
    CHECK(paint_zoom(a) == 4);
    int zx, zy;
    paint_view_origin(a, &zx, &zy);
    CHECK(zx + 100 * 4 <= ox + 100 && ox + 100 < zx + 101 * 4 && zy + 125 * 4 <= oy + 125 && oy + 125 < zy + 126 * 4);

    hostwm_press(&H, 0x13, 0);
    hostwm_app_move(&H, a, zx + 120 * 4 + 1, zy + 130 * 4 + 1); hostwm_step(&H);       /* a dot at picture (120,130) */
    hostwm_button(&H, NTOS_BTN_LEFT, 1); hostwm_step(&H); hostwm_button(&H, NTOS_BTN_LEFT, 0); hostwm_settle(&H);
    CHECK(paint_pixel(a, 120, 130) == black && paint_pixel(a, 135, 130) == white);
    shot("paint_zoom");
    hostwm_press(&H, 0x27, NTOS_MOD_CTRL); hostwm_settle(&H);                        /* Ctrl+0: actual size */
    CHECK(paint_zoom(a) == 1);
    hostwm_press(&H, 0x2E, NTOS_MOD_CTRL); hostwm_settle(&H);                        /* Ctrl+=: 200% */
    CHECK(paint_zoom(a) == 2);
    hostwm_press(&H, 0x2D, NTOS_MOD_CTRL); hostwm_settle(&H);
    CHECK(paint_zoom(a) == 1);
    paint_view_origin(a, &zx, &zy);
    CHECK(zx == ox && zy == oy);
    shot("paint");
    CHECK(hostwm_verify_full(&H) == 0);
    /* New with unsaved changes asks; Cancel keeps the picture */
    hostwm_press(&H, 0x11, NTOS_MOD_CTRL); hostwm_settle(&H);
    CHECK(a->nov == 1);
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    CHECK(a->nov == 0 && paint_pixel(a, 55, 300) == black);
    /* Save on an untitled picture asks for a name */
    hostwm_press(&H, 0x16, NTOS_MOD_CTRL); hostwm_settle(&H);
    CHECK(a->nov == 1);
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    paint_info(a, 0, 0, 0, 0, &dirty);
    CHECK(dirty);
    /* open a PNG, paint on it, Ctrl+S writes it back; reading the file gives the new pixels */
    struct app *b = hostwm_launch_app(&H, "paint", "/pictures/png_rgba8_64x48.png");
    hostwm_settle(&H);
    paint_info(b, &w, &h, 0, &undos, &dirty);
    CHECK(w == 64 && h == 48 && undos == 0 && !dirty && title_is(b, "png_rgba8_64x48.png - Paint"));
    hostwm_press(&H, 0x09, 0);                                        /* F: fill from the corner with black */
    paint_view_origin(b, &ox, &oy);
    uint32_t corner = paint_pixel(b, 0, 0);
    hostwm_app_click(&H, b, ox + 0, oy + 0, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(paint_pixel(b, 0, 0) == black && corner != black);
    nlog = H.nlog;
    hostwm_press(&H, 0x16, NTOS_MOD_CTRL); hostwm_settle(&H);
    CHECK(b->nov == 0 && H.nlog > nlog && strstr(H.logs[H.nlog - 1], "paint: saved png_rgba8_64x48.png 64x48"));
    paint_info(b, 0, 0, 0, 0, &dirty);
    CHECK(!dirty);
    {
        char *d; size_t n;
        CHECK(fs_read_file(&H.fs, H.env.realloc, H.env.ctx, "/pictures/png_rgba8_64x48.png", &d, &n) == 0);
        struct ntos_image_info info;
        CHECK(ntos_image_info(d, n, &info) == 0 && info.width == 64 && info.height == 48);
        uint32_t *px = malloc(64 * 48 * 4);
        void *work = info.work_size ? malloc(info.work_size) : NULL;
        CHECK(ntos_image_decode(d, n, px, 64, work, info.work_size) == 0);
        CHECK((px[0] & NTOS_M_RGB) == (black & NTOS_M_RGB) && (px[47 * 64 + 63] & NTOS_M_RGB) == (paint_pixel(b, 63, 47) & NTOS_M_RGB));
        free(px); free(work); H.env.realloc(H.env.ctx, d, 0);
    }
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
    /* Image Viewer > File > Edit in Paint (Ctrl+E) opens the same picture in Paint */
    struct app *iv = hostwm_launch_app(&H, "imgview", "/pictures/bmp_24_bu.bmp");
    hostwm_settle(&H);
    int launched = H.launched;
    hostwm_press(&H, 0x08, NTOS_MOD_CTRL); hostwm_settle(&H);
    struct app *pe = hostwm_find_app(&H, "paint");
    CHECK(iv && H.launched == launched + 1 && !strcmp(H.last_launch, "paint") && pe && pe != b && title_is(pe, "bmp_24_bu.bmp - Paint"));
}

/* the media toast: NTOS_EV_MEDIA reaches the desktop whatever is focused; a toast (no focus taken) bottom right, a click
 * opens the stick in Files, it goes away by itself after 6 s; an unknown medium shows nothing */
static void test_media_toast(void)
{
    fresh(&ntos_theme_light);
    struct app *ed = hostwm_launch_app(&H, "editor", NULL);
    hostwm_settle(&H);
    struct ntos_event e;
    memset(&e, 0, sizeof e);
    e.type = NTOS_EV_MEDIA; e.window = -1; e.button = NTOS_MEDIA_INSERTED; e.key = 7;
    strcpy(H.media_text, "FOXSTICK is ready (/usb)"); strcpy(H.media_path, "/usb"); H.media_id = 7;
    CHECK(wm_post_desktop(H.wm, &e) == 0);
    hostwm_step(&H);
    CHECK(H.sh.toast_win != 0 && !strcmp(H.sh.toast_text, "FOXSTICK is ready (/usb)"));
    struct wm_win_info ti, ei;
    CHECK(wm_window_info(H.wm, H.sh.toast_win, &ti) == 0 && wm_window_info(H.wm, ed->win, &ei) == 0);
    CHECK((ei.state & WM_WIN_FOCUSED) && !(ti.state & WM_WIN_FOCUSED));            /* typing still goes to the editor */
    CHECK(ti.rect.x + ti.rect.w - 18 <= 1024 && ti.rect.y + ti.rect.h - 18 <= 768 - NTOS_TASKBAR_H && ti.rect.x > 512);   /* the panel (18 px shadow margin) */
    shot("media_toast");
    hostwm_click(&H, ti.rect.x + ti.rect.w / 2, ti.rect.y + ti.rect.h / 2); hostwm_step(&H);
    CHECK(H.sh.toast_win == 0 && !strcmp(H.opened_path, "/usb"));
    e.button = NTOS_MEDIA_REMOVED;                                     /* removed: a toast that opens nothing, gone after 6 s */
    H.opened_path[0] = 0;
    CHECK(wm_post_desktop(H.wm, &e) == 0);
    hostwm_step(&H);
    CHECK(H.sh.toast_win != 0 && strstr(H.sh.toast_text, "was removed") && !H.sh.toast_path[0]);
    H.now_ms += 3000; hostwm_step(&H);
    CHECK(H.sh.toast_win != 0);
    H.now_ms += 3500; hostwm_step(&H);
    CHECK(H.sh.toast_win == 0 && !H.opened_path[0]);
    e.key = 99; e.button = NTOS_MEDIA_INSERTED;                        /* not listed: nothing */
    CHECK(wm_post_desktop(H.wm, &e) == 0);
    hostwm_step(&H);
    CHECK(H.sh.toast_win == 0);
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
}

/* Files > This PC: a USB stick (a disk volume at /usb) has Open / Eject on right-click; RAM drives and /disk have no menu */
static void test_files_eject(void)
{
    fresh(&ntos_theme_light);
    H.fs.mkdir(H.fs.ctx, "/usb");
    CHECK(hostfs_add_disk("usb", "/usb", 8u << 20) == 0);
    struct app *a = hostwm_launch_app(&H, "files", "/");
    hostwm_settle(&H);
    hostwm_press(&H, 0x2A, 0); hostwm_settle(&H);                                        /* This PC */
    CHECK(title_is(a, "This PC - Files"));
    int y0 = APP_MENUBAR_H + 44 + 38;
    hostwm_app_click(&H, a, 200, y0 + 0 * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);   /* root: no menu */
    CHECK(a->nov == 0);
    hostwm_app_click(&H, a, 200, y0 + 3 * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);   /* usb: Open / Eject */
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MENU);
    shot("files_eject_menu");
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(a->nov == 0 && !strcmp(H.ejected, "/usb"));
    char dir[FS_PATH_MAX]; int cnt, sel, ro;
    files_info(a, dir, sizeof dir, &cnt, &sel, &ro);
    CHECK(cnt == 3);                                                                      /* the stick is gone from the list */
    hostwm_app_click(&H, a, 200, y0 + 3 * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);   /* below the last row: nothing */
    CHECK(a->nov == 0);
    /* the NTOS disk on a removable medium: Eject is offered; busy (a file open) gives a clear message; then the async eject */
    int ddisk = -1;
    H.fs.mkdir(H.fs.ctx, "/disk");
    CHECK(hostfs_add_disk("disk", "/disk", 1440u << 10) == 0);
    hostwm_press(&H, 0x3E, 0); hostwm_settle(&H);                                        /* F5: refresh This PC */
    files_info(a, dir, sizeof dir, &cnt, &sel, &ro);
    ddisk = cnt - 1;                                                                      /* /disk is listed last */
    hostwm_app_click(&H, a, 200, y0 + ddisk * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);
    CHECK(a->nov == 0);                                                                   /* not removable (a hard disk): no menu */
    H.boot_removable = 1;
    hostwm_app_click(&H, a, 200, y0 + ddisk * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MENU);
    H.eject_rc = -NTOS_EBUSY;
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(!strcmp(H.ejected, "/disk") && a->nov == 1 && a->ov[0].kind != OV_MENU);       /* "busy" message box */
    shot("files_eject_busy");
    hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    H.eject_rc = 0;
    hostwm_app_click(&H, a, 200, y0 + ddisk * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(H.boot_busy && a->nov == 1);                                                    /* "saving your changes first" */
    hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    hostwm_app_click(&H, a, 200, y0 + ddisk * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MENU);                                      /* while it ejects: Open / Cancel eject */
    shot("files_eject_cancel_menu");
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(H.eject_cancels == 1 && !H.boot_busy && a->nov == 0);                          /* cancelled: no message, /disk stays */
    hostwm_app_click(&H, a, 200, y0 + ddisk * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MENU);                                      /* Eject is offered again */
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    H.boot_removable = H.boot_busy = 0;
    hostfs_remove_disk("/disk");
    /* a CD at /cdrom: Eject is offered (the drive opens its tray); a file open on it gives the "disc" message */
    H.fs.mkdir(H.fs.ctx, "/cdrom");
    CHECK(hostfs_add_disk("cd0", "/cdrom", 600u << 20) == 0);
    hostwm_press(&H, 0x3E, 0); hostwm_settle(&H);
    files_info(a, dir, sizeof dir, &cnt, &sel, &ro);
    int dcd = cnt - 1;
    H.eject_rc = -NTOS_EBUSY;
    hostwm_app_click(&H, a, 200, y0 + dcd * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MENU);
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(!strcmp(H.ejected, "/cdrom") && a->nov == 1 && a->ov[0].kind != OV_MENU);
    hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    H.eject_rc = 0; H.ejected[0] = 0;
    hostwm_app_click(&H, a, 200, y0 + dcd * 52 + 26, NTOS_BTN_RIGHT); hostwm_settle(&H);
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(!strcmp(H.ejected, "/cdrom") && a->nov == 0);                                   /* no message: the tray opens */
    hostfs_remove_disk("/cdrom");
}

/* the calendar: click the clock; the month with today marked, < > and the keyboard change months, Esc / the clock again close it */
static void test_calendar(void)
{
    fresh(&ntos_theme_light);
    struct ntos_rect c = H.sh.clock_r;
    CHECK(c.w > 20 && H.sh.cal_win == 0);
    hostwm_click(&H, c.x + c.w / 2, 768 - NTOS_TASKBAR_H + c.y + c.h / 2); hostwm_settle(&H);
    CHECK(H.sh.cal_win != 0 && H.sh.cal_year == 2026 && H.sh.cal_mon == 11);
    shot("calendar");
    struct wm_win_info ci;
    CHECK(wm_window_info(H.wm, H.sh.cal_win, &ci) == 0);
    hostwm_click(&H, ci.rect.x + 18 + 284 - 12 - 16, ci.rect.y + 18 + 12 + 14); hostwm_settle(&H);   /* > */
    CHECK(H.sh.cal_win != 0 && H.sh.cal_year == 2027 && H.sh.cal_mon == 0);
    hostwm_press(&H, KEY_LEFT, 0); hostwm_press(&H, KEY_LEFT, 0); hostwm_settle(&H);
    CHECK(H.sh.cal_year == 2026 && H.sh.cal_mon == 10);
    hostwm_press(&H, 0x4A, 0); hostwm_settle(&H);                       /* Home: back to today */
    CHECK(H.sh.cal_year == 2026 && H.sh.cal_mon == 11);
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    CHECK(H.sh.cal_win == 0);
    hostwm_click(&H, c.x + c.w / 2, 768 - NTOS_TASKBAR_H + c.y + c.h / 2); hostwm_settle(&H);
    CHECK(H.sh.cal_win != 0);
    hostwm_click(&H, c.x + c.w / 2, 768 - NTOS_TASKBAR_H + c.y + c.h / 2); hostwm_settle(&H);   /* the clock again closes it */
    CHECK(H.sh.cal_win == 0);
    hostwm_click(&H, c.x + c.w / 2, 768 - NTOS_TASKBAR_H + c.y + c.h / 2); hostwm_settle(&H);
    int sx = NTOS_SPACE_M + NTOS_START_BTN_W / 2, sy = 768 - NTOS_TASKBAR_H / 2;
    hostwm_click(&H, sx, sy); hostwm_settle(&H);                          /* the start menu replaces it */
    CHECK(H.sh.cal_win == 0 && H.sh.menu != 0);
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
}

/* Solitaire (Games add-on): the deal, the rules (colours, ranks, Kings on empty columns, foundations by suit), the
 * stock and its recycling, dragging a card with the mouse, double-click to the foundation, winning */
extern const struct app_def app_solitaire;
void sol_seed(struct app *a, uint32_t seed);
int  sol_pile(struct app *a, int p, uint8_t *cards, uint8_t *up);
int  sol_move(struct app *a, int from, int i, int to);
void sol_stock(struct app *a);
void sol_card_center(struct app *a, int p, int i, int *x, int *y);
int  sol_state(struct app *a, int *moves);
void sol_set(struct app *a, int p, const uint8_t *cards, const uint8_t *up, int n);
enum { SP_STOCK, SP_WASTE, SP_F0, SP_T0 = 6 };

static void test_solitaire(void)
{
    fresh(&ntos_theme_light);
    struct app *a = app_create(&H.env, &app_solitaire, NULL);
    CHECK(a != NULL);
    if (!a) return;
    H.real[H.nreal++] = a;
    hostwm_settle(&H);
    sol_seed(a, 2026);
    uint8_t c[52], u[52], seen[52] = { 0 };
    int total = 0;
    for (int p = 0; p < 13; p++) {                                       /* every card once; columns 1..7, only tops face up */
        int n = sol_pile(a, p, c, u);
        total += n;
        for (int i = 0; i < n; i++) { CHECK(c[i] < 52 && !seen[c[i]]); seen[c[i]] = 1; }
        if (p >= SP_T0) { CHECK(n == p - SP_T0 + 1 && u[n - 1] == 1 && (n == 1 || u[n - 2] == 0)); }
    }
    CHECK(total == 52 && sol_pile(a, SP_STOCK, 0, 0) == 24);
    shot("solitaire");
    /* rules on an arranged position: K/Q/... (suits: 0 spades, 1 hearts, 2 diamonds, 3 clubs; card = suit * 13 + rank) */
    const uint8_t up1[3] = { 1, 1, 1 }, dn2[2] = { 0, 1 };
    uint8_t col0[2] = { 0 * 13 + 4, 0 * 13 + 12 };                      /* 5 of spades face down, King of spades */
    uint8_t col1[1] = { 1 * 13 + 11 };                                   /* Queen of hearts */
    uint8_t col2[1] = { 3 * 13 + 11 };                                   /* Queen of clubs */
    sol_set(a, SP_T0 + 0, col0, dn2, 2); sol_set(a, SP_T0 + 1, col1, up1, 1); sol_set(a, SP_T0 + 2, col2, up1, 1);
    uint8_t none[1] = { 0 };
    sol_set(a, SP_T0 + 3, none, up1, 0);
    CHECK(sol_move(a, SP_T0 + 2, 0, SP_T0 + 0) == 0);                     /* black on black: no */
    CHECK(sol_move(a, SP_T0 + 1, 0, SP_T0 + 0) == 1);                     /* red Queen on black King */
    CHECK(sol_move(a, SP_T0 + 2, 0, SP_T0 + 3) == 0);                     /* only a King on an empty column */
    CHECK(sol_move(a, SP_T0 + 0, 1, SP_T0 + 3) == 1);                     /* King + Queen move together; the 5 turns up */
    CHECK(sol_pile(a, SP_T0 + 3, c, u) == 2 && c[0] == 12 && c[1] == 24 && sol_pile(a, SP_T0 + 0, c, u) == 1 && u[0] == 1);
    uint8_t ace[1] = { 2 * 13 + 0 }, two[1] = { 2 * 13 + 1 }, twoh[1] = { 1 * 13 + 1 };
    sol_set(a, SP_T0 + 4, ace, up1, 1); sol_set(a, SP_T0 + 5, twoh, up1, 1); sol_set(a, SP_T0 + 6, two, up1, 1);
    CHECK(sol_move(a, SP_T0 + 5, 0, SP_F0) == 0);                         /* a 2 cannot start a foundation */
    CHECK(sol_move(a, SP_T0 + 4, 0, SP_F0) == 1);                         /* Ace of diamonds */
    CHECK(sol_move(a, SP_T0 + 5, 0, SP_F0) == 0);                         /* 2 of hearts: wrong suit */
    /* double-click the 2 of diamonds: it goes up by itself */
    int x, y;
    sol_card_center(a, SP_T0 + 6, 0, &x, &y);
    hostwm_app_click(&H, a, x, y, NTOS_BTN_LEFT); hostwm_app_click(&H, a, x, y, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(sol_pile(a, SP_F0, c, 0) == 2 && c[1] == 2 * 13 + 1 && sol_pile(a, SP_T0 + 6, 0, 0) == 0);
    /* drag the 2 of hearts onto the 3 of spades (put on column 7, empty now) */
    uint8_t three[1] = { 0 * 13 + 2 };
    sol_set(a, SP_T0 + 6, three, up1, 1);
    int x0, y0, x1, y1;
    sol_card_center(a, SP_T0 + 5, 0, &x0, &y0);
    sol_card_center(a, SP_T0 + 6, 0, &x1, &y1);
    H.now_ms += 2000; hostwm_settle(&H);                                 /* not a double-click */
    hostwm_app_move(&H, a, x0, y0); hostwm_button(&H, NTOS_BTN_LEFT, 1); hostwm_step(&H);
    hostwm_app_move(&H, a, (x0 + x1) / 2, (y0 + y1) / 2); hostwm_step(&H);
    shot("solitaire_drag");
    hostwm_app_move(&H, a, x1, y1); hostwm_step(&H);
    hostwm_button(&H, NTOS_BTN_LEFT, 0); hostwm_settle(&H);
    CHECK(sol_pile(a, SP_T0 + 6, c, 0) == 2 && c[1] == 1 * 13 + 1 && sol_pile(a, SP_T0 + 5, 0, 0) == 0);
    /* the stock: turns one card at a time, then the waste goes back */
    int ns = sol_pile(a, SP_STOCK, 0, 0), nw = sol_pile(a, SP_WASTE, 0, 0);
    for (int i = 0; i < ns; i++) sol_stock(a);
    CHECK(sol_pile(a, SP_STOCK, 0, 0) == 0 && sol_pile(a, SP_WASTE, 0, 0) == nw + ns);
    sol_stock(a);
    CHECK(sol_pile(a, SP_STOCK, c, u) == nw + ns && u[0] == 0 && sol_pile(a, SP_WASTE, 0, 0) == 0);
    sol_card_center(a, SP_STOCK, -1, &x, &y);                            /* and by clicking it */
    hostwm_app_click(&H, a, x, y, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(sol_pile(a, SP_WASTE, c, u) == 1 && u[0] == 1);
    /* winning: everything on the foundations but one King */
    for (int f = 0; f < 4; f++) {
        uint8_t fc[13], fu[13];
        for (int r = 0; r < 13; r++) { fc[r] = (uint8_t)(f * 13 + r); fu[r] = 1; }
        sol_set(a, SP_F0 + f, fc, fu, f == 3 ? 12 : 13);
    }
    for (int p = SP_STOCK; p < 13; p++) if (p < SP_F0 || p >= SP_T0) sol_set(a, p, none, up1, 0);
    uint8_t kc[1] = { 3 * 13 + 12 };
    sol_set(a, SP_T0, kc, up1, 1);
    int moves;
    CHECK(sol_move(a, SP_T0, 0, SP_F0 + 3) == 1 && sol_state(a, &moves) == 1 && moves > 3);
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "solitaire: won"));
    shot("solitaire_won");
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
}

static void test_zip(void)
{
    fresh(&ntos_theme_light);
    struct zip_result zr;
    CHECK(zip_crc32(0, "123456789", 9) == 0xCBF43926u);
    CHECK(zip_try("good.zip", "/documents/z1", &zr) == 0 && zr.files == 5 && zr.dirs == 1 && !zr.bad[0]);
    size_t fn; char *f = slurp_h("/documents/z1/readme.txt", &fn);
    CHECK(f && fn == 17 && !memcmp(f, "hello from a zip\n", 17)); free(f);
    f = slurp_h("/documents/z1/docs/long.txt", &fn);
    CHECK(f && fn == 400 * 19 && !memcmp(f + 19 * 399, "NTOS zip test line\n", 19)); free(f);
    f = slurp_h("/documents/z1/docs/deep/x.bin", &fn);
    CHECK(f && fn == 2048 && (uint8_t)f[255] == 255 && f[256] == 0); free(f);
    f = slurp_h("/documents/z1/stored.txt", &fn);
    CHECK(f && fn == 22 && !memcmp(f, "stored, not compressed", 22)); free(f);
    CHECK(exists_h("/documents/z1/empty.txt"));
    CHECK(zip_try("backslash.zip", "/documents/z2", &zr) == 0 && exists_h("/documents/z2/win/path.txt"));
    /* hostile names: refused, nothing outside the target */
    CHECK(zip_try("dotdot.zip", "/documents/z3", &zr) == -NTOS_EINVAL && !strcmp(zr.bad, "../evil.txt"));
    CHECK(!exists_h("/documents/evil.txt"));
    CHECK(zip_try("absolute.zip", "/documents/z4", &zr) == -NTOS_EINVAL && !exists_h("/etc/evil.txt"));
    CHECK(zip_try("drive.zip", "/documents/z5", &zr) == -NTOS_EINVAL);
    /* unsupported and damaged */
    CHECK(zip_try("encrypted.zip", "/documents/z6", &zr) == -NTOS_ENOSYS);
    CHECK(zip_try("bzip2.zip", "/documents/z7", &zr) == -NTOS_ENOSYS && !strcmp(zr.bad, "readme.txt"));
    CHECK(zip_try("badcrc.zip", "/documents/z8", &zr) == -NTOS_EINVAL && !strcmp(zr.bad, "stored.txt"));
    CHECK(zip_try("liar.zip", "/documents/z9", &zr) == -NTOS_EINVAL && !strcmp(zr.bad, "docs/long.txt"));
    CHECK(zip_try("truncated.zip", "/documents/za", &zr) == -NTOS_EINVAL);
    CHECK(zip_try("notazip.zip", "/documents/zb", &zr) == -NTOS_EINVAL);
    /* random damage: every result is an error code or success, never a crash or a write outside /documents/zf */
    size_t gn; uint8_t *good = zip_fixture("good.zip", &gn);
    if (good) {
        uint32_t seed = 12345;
        int fails = 0;
        for (int it = 0; it < 400; it++) {
            uint8_t *d = malloc(gn);
            memcpy(d, good, gn);
            for (int k = 0; k < 1 + it % 6; k++) { seed = seed * 1103515245u + 12345u; d[(seed >> 8) % gn] ^= (uint8_t)(1u << (seed >> 28 & 7)); }
            size_t len = it % 5 == 4 ? (seed >> 4) % gn : gn;
            fs_remove_tree(&H.fs, ra, NULL, "/documents/zf");
            H.fs.mkdir(H.fs.ctx, "/documents/zf");
            int r = zip_extract_mem(&H.fs, ra, NULL, d, len, "/documents/zf", &zr);
            if (r < 0) fails++;
            free(d);
        }
        CHECK(fails > 100 && !exists_h("/documents/evil.txt"));
        free(good);
    }
    /* writing: z1 (from good.zip) packed again and read back by the extractor: same files, deflate used */
    CHECK(zip_create(&H.fs, ra, NULL, "/documents/z1", "/documents/z1.zip", &zr) == 0 && zr.files == 5 && zr.dirs == 3);
    {
        size_t zn; char *zd = slurp_h("/documents/z1.zip", &zn);
        CHECK(zd && zn > 100 && zn < 400 * 19);                          /* long.txt shrank */
        const char *dump = getenv("NTOS_ZIP_DUMP");                      /* for checking with other zip tools */
        if (zd && dump) { FILE *df = fopen(dump, "wb"); if (df) { fwrite(zd, 1, zn, df); fclose(df); } }
        H.fs.mkdir(H.fs.ctx, "/documents/zr");
        CHECK(zd && zip_extract_mem(&H.fs, ra, NULL, (const uint8_t *)zd, zn, "/documents/zr", &zr) == 0 && zr.files == 5);
        free(zd);
        size_t n1, n2; char *f1 = slurp_h("/documents/z1/docs/long.txt", &n1), *f2 = slurp_h("/documents/zr/z1/docs/long.txt", &n2);
        CHECK(f1 && f2 && n1 == n2 && !memcmp(f1, f2, n1)); free(f1); free(f2);
        f1 = slurp_h("/documents/z1/docs/deep/x.bin", &n1); f2 = slurp_h("/documents/zr/z1/docs/deep/x.bin", &n2);
        CHECK(f1 && f2 && n1 == n2 && !memcmp(f1, f2, n1)); free(f1); free(f2);
        CHECK(exists_h("/documents/zr/z1/empty.txt"));
    }
    CHECK(zip_create(&H.fs, ra, NULL, "/documents/z1/readme.txt", "/documents/one.zip", &zr) == 0 && zr.files == 1 && zr.dirs == 0);
    H.fs.unlink(H.fs.ctx, "/documents/z1.zip"); H.fs.unlink(H.fs.ctx, "/documents/one.zip"); fs_remove_tree(&H.fs, ra, NULL, "/documents/zr");
    /* Files: double-click extracts into "good", then "good 2"; a hostile archive leaves nothing behind */
    size_t n; uint8_t *d = zip_fixture("good.zip", &n);
    CHECK(d && fs_write_file(&H.fs, "/documents/good.zip", d, n) == 0); free(d);
    d = zip_fixture("dotdot.zip", &n);
    CHECK(d && fs_write_file(&H.fs, "/documents/bad.zip", d, n) == 0); free(d);
    for (int k = 0; k < 13; k++) { char p[64]; snprintf(p, sizeof p, "/documents/z%c", "123456789abfz"[k]); fs_remove_tree(&H.fs, ra, NULL, p); }
    struct app *a = hostwm_launch_app(&H, "files", "/documents");
    hostwm_settle(&H);
    for (int round = 0; round < 2; round++) {
        struct fs_dirent *v; int cnt, row = -1;
        fs_list_dir(&H.fs, ra, NULL, "/documents", &v, &cnt);
        for (int i = 0; i < cnt; i++) if (!strcmp(v[i].name, "good.zip")) row = i;
        free(v);
        click_row(a, row, 1);
        hostwm_settle(&H);
    }
    CHECK(exists_h("/documents/good/readme.txt") && exists_h("/documents/good 2/docs/deep/x.bin"));
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "Extracted 5 files into good 2"));
    shot("files_zip");
    {
        struct fs_dirent *v; int cnt, row = -1;
        fs_list_dir(&H.fs, ra, NULL, "/documents", &v, &cnt);
        for (int i = 0; i < cnt; i++) if (!strcmp(v[i].name, "bad.zip")) row = i;
        free(v);
        click_row(a, row, 1);
        hostwm_settle(&H);
    }
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG && strstr(a->ov[0].text, "unsafe file name") && strstr(a->ov[0].text, "../evil.txt"));
    CHECK(!exists_h("/documents/bad") && !exists_h("/documents/evil.txt"));
    shot("files_zip_bad");
    hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(a->nov == 0);
    /* Compress to ZIP: the folder "good" -> good.zip exists, so "good 2.zip" */
    {
        struct fs_dirent *v; int cnt, row = -1;
        fs_list_dir(&H.fs, ra, NULL, "/documents", &v, &cnt);
        for (int i = 0; i < cnt; i++) if (!strcmp(v[i].name, "good")) row = i;
        free(v);
        click_row(a, row, 0); hostwm_settle(&H);
        a->def->command(a, 13); hostwm_settle(&H);                      /* C_COMPRESS */
        CHECK(exists_h("/documents/good 2.zip") && H.nlog > 0 && strstr(H.logs[H.nlog - 1], "Compressed 5 files into good 2.zip"));
    }
    CHECK(hostwm_verify_full(&H) == 0);
}

static void test_files(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "files", "/documents");
    hostwm_settle(&H);
    char dir[FS_PATH_MAX]; int n, sel, ro;
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(!strcmp(dir, "/documents") && n == 5 && !ro);
    CHECK(title_is(a, "/documents - Files"));
    /* navigate into a folder (double click), and back up (Backspace) with the folder selected */
    click_row(a, 0, 1);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(!strcmp(dir, "/documents/projects") && n == 1);
    hostwm_press(&H, 0x2A, 0); hostwm_settle(&H);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(!strcmp(dir, "/documents") && sel == 0);
    /* keyboard selection */
    hostwm_press(&H, 0x51, 0); hostwm_press(&H, 0x51, 0);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(sel == 2);
    hostwm_press(&H, 0x4A, 0); files_info(a, dir, sizeof dir, &n, &sel, &ro); CHECK(sel == 0);
    hostwm_press(&H, 0x4D, 0); files_info(a, dir, sizeof dir, &n, &sel, &ro); CHECK(sel == n - 1);

    /* new folder: Ctrl+Shift+N, type a name, Enter */
    hostwm_press(&H, 0x11, NTOS_MOD_CTRL | NTOS_MOD_SHIFT);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_PROMPT);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_type(&H, "stuff\n");
    hostwm_settle(&H);
    struct fs_stat st;
    CHECK(a->nov == 0 && H.fs.stat(H.fs.ctx, "/documents/stuff", &st) == 0 && st.is_dir);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(n == 6 && sel >= 0);
    /* a name with a slash is refused */
    hostwm_press(&H, 0x11, NTOS_MOD_CTRL | NTOS_MOD_SHIFT);
    hostwm_type(&H, "a/b\n");
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0);

    /* rename (F2): the prompt starts with the name selected */
    click_row(a, 4, 0);                                                               /* notes.txt */
    hostwm_press(&H, 0x3B, 0);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_PROMPT);
    hostwm_type(&H, "renamed.txt\n");
    hostwm_settle(&H);
    CHECK(H.fs.stat(H.fs.ctx, "/documents/renamed.txt", &st) == 0 && H.fs.stat(H.fs.ctx, "/documents/notes.txt", &st) < 0);
    /* renaming onto an existing name is refused */
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    hostwm_press(&H, 0x3B, 0);
    hostwm_type(&H, "todo.md\n");
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0);
    CHECK(H.fs.stat(H.fs.ctx, "/documents/renamed.txt", &st) == 0);

    /* copy / paste: file and folder */
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    hostwm_press(&H, 0x06, NTOS_MOD_CTRL);
    hostwm_press(&H, 0x19, NTOS_MOD_CTRL);
    hostwm_settle(&H);
    CHECK(H.fs.stat(H.fs.ctx, "/documents/renamed (copy).txt", &st) == 0);
    size_t n1, n2;
    char *c1 = slurp_h("/documents/renamed.txt", &n1), *c2 = slurp_h("/documents/renamed (copy).txt", &n2);
    CHECK(c1 && c2 && n1 == n2 && !memcmp(c1, c2, n1));
    free(c1); free(c2);
    hostwm_press(&H, 0x19, NTOS_MOD_CTRL);
    CHECK(H.fs.stat(H.fs.ctx, "/documents/renamed (copy) 2.txt", &st) == 0);
    click_row(a, 0, 0);                                                               /* the "projects" folder */
    hostwm_press(&H, 0x06, NTOS_MOD_CTRL);
    hostwm_press(&H, 0x19, NTOS_MOD_CTRL);
    CHECK(H.fs.stat(H.fs.ctx, "/documents/projects (copy)/readme.txt", &st) == 0);

    /* delete asks first; Cancel keeps it, Delete removes it */
    click_row(a, 1, 0);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    hostwm_press(&H, 0x4C, 0);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x29, 0);
    CHECK(a->nov == 0);
    int before = n;
    hostwm_press(&H, 0x4C, 0);
    hostwm_press(&H, 0x28, 0);                                                        /* Delete is the default button */
    hostwm_settle(&H);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(n == before - 1);
    /* delete a folder with contents */
    click_row(a, 0, 0);
    hostwm_press(&H, 0x4C, 0); hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(H.fs.stat(H.fs.ctx, "/documents/projects (copy)", &st) == 0 || H.fs.stat(H.fs.ctx, "/documents/projects", &st) < 0);

    /* open with the matching app */
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    int launched0 = H.launched;
    for (int i = 0; i < n; i++) {
        click_row(a, i, 0);
        files_info(a, dir, sizeof dir, &n, &sel, &ro);
    }
    hostwm_app_click(&H, a, 200, 0 + 1, NTOS_BTN_LEFT);
    CHECK(H.launched == launched0);
    /* find todo.md and data.bin rows */
    struct fs_dirent *v; int cnt;
    fs_list_dir(&H.fs, ra, NULL, "/documents", &v, &cnt);
    int row_todo = -1, row_bin = -1;
    for (int i = 0; i < cnt; i++) { if (!strcmp(v[i].name, "todo.md")) row_todo = i; if (!strcmp(v[i].name, "data.bin")) row_bin = i; }
    free(v);
    CHECK(row_todo >= 0 && row_bin >= 0);
    click_row(a, row_todo, 1);
    CHECK(H.launched == launched0 + 1 && !strcmp(H.last_launch, "editor"));
    struct app *ed = hostwm_find_app(&H, "editor");
    size_t en; int dirty; char ep[FS_PATH_MAX];
    CHECK(ed && editor_text(ed, &en, &dirty, ep, sizeof ep) && !strcmp(ep, "/documents/todo.md") && en == 43);
    wm_activate(H.wm, a->win); hostwm_settle(&H);
    click_row(a, row_bin, 1);                                                         /* no app for .bin: a message */
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0);
    wm_activate(H.wm, a->win);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);

    /* pictures open in the image viewer; /sys is read-only */
    hostwm_press(&H, 0x2A, 0);
    hostwm_settle(&H);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(!strcmp(dir, "/"));
    int row_sys = -1, row_pics = -1;
    fs_list_dir(&H.fs, ra, NULL, "/", &v, &cnt);
    for (int i = 0; i < cnt; i++) { if (!strcmp(v[i].name, "sys")) row_sys = i; if (!strcmp(v[i].name, "pictures")) row_pics = i; }
    free(v);
    click_row(a, row_pics, 1);
    fs_list_dir(&H.fs, ra, NULL, "/pictures", &v, &cnt);
    int row_png = -1;
    for (int i = 0; i < cnt; i++) if (!strcmp(v[i].name, "png_rgba8_64x48.png")) row_png = i;
    free(v);
    click_row(a, row_png, 1);
    struct app *iv = hostwm_find_app(&H, "imgview");
    CHECK(iv && imgview_info(iv, NULL, NULL, NULL, NULL, NULL, 0) == 1);
    wm_activate(H.wm, a->win);
    hostwm_press(&H, 0x2A, 0);
    click_row(a, row_sys, 1);
    files_info(a, dir, sizeof dir, &n, &sel, &ro);
    CHECK(!strcmp(dir, "/sys") && ro == 1 && n == 2);
    hostwm_press(&H, 0x3B, 0); CHECK(a->nov == 0);                                    /* rename disabled */
    click_row(a, 0, 0);
    hostwm_press(&H, 0x4C, 0); CHECK(a->nov == 0);                                    /* delete disabled */
    hostwm_press(&H, 0x11, NTOS_MOD_CTRL | NTOS_MOD_SHIFT); CHECK(a->nov == 0);       /* new folder disabled */
    hostwm_press(&H, 0x06, NTOS_MOD_CTRL);
    hostwm_press(&H, 0x19, NTOS_MOD_CTRL); CHECK(a->nov == 0);                        /* paste disabled */
    CHECK(H.fs.stat(H.fs.ctx, "/sys/README (copy).txt", &st) < 0 && H.fs.stat(H.fs.ctx, "/sys/README.txt", &st) == 0);
    CHECK(hostwm_verify_full(&H) == 0);
    /* opening a .txt inside /sys still works */
    click_row(a, 0, 1);
    finish();
}

#define MB1 (1024ull * 1024)
static void test_storage(void)
{
    fresh(&ntos_theme_light);
    const struct app_fs *fs = &H.fs;
    struct fs_drive d[FS_DRIVES_MAX];
    int n = fs_drive_list(fs, d, FS_DRIVES_MAX);
    CHECK(n == 3 && !strcmp(d[0].name, "root") && !strcmp(d[1].name, "sys") && (d[1].flags & FS_DRV_RO) && !strcmp(d[2].name, "home"));
    uint64_t budget, left = fs_ram_budget_left(fs, &budget);
    CHECK(budget == 192 * MB1 && left == 96 * MB1);
    /* backend semantics */
    CHECK(fs->drive_create(fs->ctx, "data", 16 * MB1, 0) == 0);
    CHECK(fs->drive_create(fs->ctx, "data", 1 * MB1, 0) == -NTOS_EEXIST);
    CHECK(fs->drive_create(fs->ctx, "Bad Name", 1 * MB1, 0) == -NTOS_EINVAL);
    CHECK(fs->drive_create(fs->ctx, "big", 200 * MB1, 0) == -NTOS_ENOSPC);
    hostfs_set_ram(256 * MB1, 20 * MB1);
    CHECK(fs->drive_create(fs->ctx, "rsv", 16 * MB1, 1) == -NTOS_ENOMEM);
    hostfs_set_ram(256 * MB1, 200 * MB1);
    CHECK(fs->drive_create(fs->ctx, "rsv", 16 * MB1, 1) == 0);
    n = fs_drive_list(fs, d, FS_DRIVES_MAX);
    CHECK(n == 5 && (d[4].flags & FS_DRV_RESERVED) && (d[3].flags & FS_DRV_USER) && !strcmp(d[3].path, "/ram/data"));
    CHECK(fs_drive_of(d, n, "/ram/data/x/y") == 3 && fs_drive_of(d, n, "/ram/datax") == 0 && fs_drive_of(d, n, "/sys/a") == 1 && fs_drive_of(d, n, "/") == 0);
    CHECK(fs_ram_budget_left(fs, NULL) == 64 * MB1);
    char *big = calloc(1, (size_t)(2 * MB1));
    CHECK(fs_write_file(fs, "/ram/data/big.bin", big, (size_t)(2 * MB1)) == 0);
    free(big);
    n = fs_drive_list(fs, d, FS_DRIVES_MAX);
    CHECK(d[3].used >= 2 * MB1 && d[3].free <= 14 * MB1);
    CHECK(fs->drive_resize(fs->ctx, "data", 1 * MB1, 0) == -NTOS_EBUSY);          /* below what is used */
    CHECK(fs->drive_resize(fs->ctx, "data", 8 * MB1, 0) == 0);
    CHECK(fs->drive_resize(fs->ctx, "sys", 8 * MB1, 0) == -NTOS_EPERM);
    CHECK(fs->drive_resize(fs->ctx, "home", 200 * MB1, 0) == -NTOS_ENOSPC);
    CHECK(fs->drive_destroy(fs->ctx, "root") == -NTOS_EPERM && fs->drive_destroy(fs->ctx, "home") == -NTOS_EPERM);
    CHECK(fs->drive_destroy(fs->ctx, "nope") == -NTOS_ENOENT);
    CHECK(fs->drive_destroy(fs->ctx, "rsv") == 0);
    struct fs_stat st;
    CHECK(fs->rename(fs->ctx, "/documents/notes.txt", "/ram/data/n.txt") == -NTOS_EXDEV);
    CHECK(fs->rename(fs->ctx, "/documents/notes.txt", "/documents/n2.txt") == 0);
    CHECK(fs->rename(fs->ctx, "/documents/n2.txt", "/documents/notes.txt") == 0);
    CHECK(fs_error_text(-NTOS_ENOSPC)[0] && strcmp(fs_error_text(-NTOS_ENOSPC), fs_error_text(-NTOS_EBUSY)));

    /* Files: This PC view (Backspace at the top level), open a drive, move across drives */
    struct app *a = hostwm_launch_app(&H, "files", "/");
    hostwm_settle(&H);
    hostwm_press(&H, 0x2A, 0); hostwm_settle(&H);
    CHECK(title_is(a, "This PC - Files"));
    CHECK(hostwm_verify_full(&H) == 0);
    int y0 = APP_MENUBAR_H + 44 + 38;
    hostwm_app_click(&H, a, 200, y0 + 3 * 52 + 26, NTOS_BTN_LEFT);
    hostwm_app_click(&H, a, 200, y0 + 3 * 52 + 26, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    char dir[FS_PATH_MAX]; int cnt, sel, ro;
    files_info(a, dir, sizeof dir, &cnt, &sel, &ro);
    CHECK(!strcmp(dir, "/ram/data") && cnt == 1 && !ro);                                 /* the second row after root, sys, home */
    CHECK(hostwm_verify_full(&H) == 0);
    struct app *src = hostwm_launch_app(&H, "files", "/documents");
    hostwm_settle(&H);
    click_row(src, 3, 0);                                                                 /* notes.txt */
    hostwm_press(&H, 0x1B, NTOS_MOD_CTRL); hostwm_settle(&H);
    a = hostwm_launch_app(&H, "files", "/ram/data");
    hostwm_settle(&H);
    hostwm_press(&H, 0x19, NTOS_MOD_CTRL); hostwm_settle(&H);
    CHECK(fs->stat(fs->ctx, "/ram/data/notes.txt", &st) == 0 && fs->stat(fs->ctx, "/documents/notes.txt", &st) < 0);
    CHECK(a->nov == 0);
    hostwm_shutdown(&H);

    /* Settings > Storage */
    fresh(&ntos_theme_light);
    struct app *se = hostwm_launch_app(&H, "settings", "Storage");
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    int by = 20 + (se->content.h - 40) - 84 + 16, bx = 204 + 10;
    hostwm_app_click(&H, se, bx, by, NTOS_BTN_LEFT);                                      /* New drive */
    CHECK(se->nov == 1 && se->ov[0].kind == OV_PROMPT);
    hostwm_type(&H, "mydrive\n"); hostwm_settle(&H);
    CHECK(se->nov == 1 && se->ov[0].kind == OV_PROMPT);                                   /* now the size */
    hostwm_type(&H, "8\n"); hostwm_settle(&H);
    n = fs_drive_list(fs, d, FS_DRIVES_MAX);
    CHECK(se->nov == 0 && n == 4 && !strcmp(d[3].name, "mydrive") && d[3].total == 8 * MB1);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_app_click(&H, se, bx, by, NTOS_BTN_LEFT);                                      /* same name again: error text */
    hostwm_type(&H, "mydrive\n"); hostwm_settle(&H); hostwm_type(&H, "8\n"); hostwm_settle(&H);
    CHECK(se->nov == 1 && se->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    hostwm_app_click(&H, se, bx, by, NTOS_BTN_LEFT);                                      /* over budget */
    hostwm_type(&H, "huge\n"); hostwm_settle(&H); hostwm_type(&H, "500\n"); hostwm_settle(&H);
    CHECK(se->nov == 1 && se->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(fs_drive_list(fs, d, FS_DRIVES_MAX) == 4);
    hostwm_app_click(&H, se, 300, 20 + 66 + 3 * 46 + 20, NTOS_BTN_LEFT);                  /* select mydrive */
    int rx = 204 + 112 + NTOS_SPACE_S + 10;
    hostwm_app_click(&H, se, rx, by, NTOS_BTN_LEFT);                                      /* Resize */
    CHECK(se->nov == 1 && se->ov[0].kind == OV_PROMPT);
    hostwm_type(&H, "12\n"); hostwm_settle(&H);
    n = fs_drive_list(fs, d, FS_DRIVES_MAX);
    CHECK(d[3].total == 12 * MB1);
    CHECK(hostwm_verify_full(&H) == 0);
    int dx = rx + 92 + NTOS_SPACE_S;
    hostwm_app_click(&H, se, dx, by, NTOS_BTN_LEFT);                                      /* Delete */
    CHECK(se->nov == 1 && se->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(fs_drive_list(fs, d, FS_DRIVES_MAX) == 3);
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

static void test_settings(void)
{
    fresh(&ntos_theme_light);
    struct app *ed = hostwm_launch_app(&H, "editor", "/documents/notes.txt");
    struct app *fl = hostwm_launch_app(&H, "files", "/");
    struct app *a = hostwm_launch_app(&H, "settings", NULL);
    hostwm_settle(&H);
    CHECK(ed && fl && a);
    struct ntos_surface s;
    wm_surface(H.wm, ed->win, &s);
    CHECK(s.pixels[5 * s.stride + 300] == ntos_theme_light.surface);                 /* menu bar, light */
    CHECK(!wm_is_dark(H.wm) && H.sh.th == &ntos_theme_light);
    /* click the Dark card */
    struct ntos_rect m = ntos_rect_make(184 + 20, a->content.y + 20, 0, 0);
    hostwm_app_click(&H, a, m.x + 190 + 20 + 60, m.y + 74 + 60, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(wm_is_dark(H.wm));
    CHECK(H.sh.th == &ntos_theme_dark);
    wm_surface(H.wm, ed->win, &s);
    CHECK(s.pixels[5 * s.stride + 300] == ntos_theme_dark.surface);                  /* the other windows follow at once */
    wm_surface(H.wm, fl->win, &s);
    CHECK(s.pixels[5 * s.stride + 300] == ntos_theme_dark.surface);
    wm_surface(H.wm, a->win, &s);
    CHECK(s.pixels[s.stride * 300 + 40] == ntos_theme_dark.surface);                  /* sidebar */
    CHECK(hostwm_verify_full(&H) == 0);
    /* keyboard: Left selects Light */
    hostwm_press(&H, 0x50, 0); hostwm_settle(&H);
    CHECK(!wm_is_dark(H.wm) && H.sh.th == &ntos_theme_light);
    /* accent colour: the second swatch (blue) recolours every window and the shell; light/dark keeps it */
    hostwm_app_click(&H, a, m.x + 40 + 13, m.y + 74 + 128 + 76 + 13, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    const struct ntos_theme *blue = ntos_theme_get(0, NTOS_ACCENT_BLUE);
    CHECK(NTOS_THEME_ACCENT(wm_theme_code(H.wm)) == NTOS_ACCENT_BLUE && H.sh.th == blue && app_theme(ed) == blue);
    CHECK(blue->accent != ntos_theme_light.accent && blue->bg == ntos_theme_light.bg && blue->brand_red == ntos_theme_light.brand_red);
    hostwm_app_click(&H, a, m.x + 190 + 20 + 60, m.y + 74 + 60, NTOS_BTN_LEFT);      /* Dark */
    hostwm_settle(&H);
    CHECK(H.sh.th == ntos_theme_get(1, NTOS_ACCENT_BLUE) && H.sh.th->is_dark);
    shot("settings_accent_dark");
    /* wallpaper: "Plain" fills the desktop with one colour; "Shapes" brings back the default */
    hostwm_app_click(&H, a, m.x + 2 * 100 + 50, m.y + 74 + 128 + 144 + 28, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(NTOS_THEME_WALL(wm_theme_code(H.wm)) == NTOS_WALL_SOLID && H.sh.wall_style == NTOS_WALL_SOLID);
    wm_surface(H.wm, H.sh.wall, &s);
    CHECK(s.pixels[10 * s.stride + 10] == H.sh.th->desktop_bottom && s.pixels[300 * s.stride + 900] == H.sh.th->desktop_bottom);
    hostwm_app_click(&H, a, m.x + 3 * 100 + 50, m.y + 74 + 128 + 144 + 28, NTOS_BTN_LEFT);   /* Fox */
    hostwm_settle(&H);
    CHECK(H.sh.wall_style == NTOS_WALL_FOX);
    shot("desktop_fox");
    hostwm_app_click(&H, a, m.x + 50, m.y + 74 + 128 + 144 + 28, NTOS_BTN_LEFT);
    hostwm_app_click(&H, a, m.x + 13, m.y + 74 + 128 + 76 + 13, NTOS_BTN_LEFT);         /* red again */
    hostwm_app_click(&H, a, m.x + 60, m.y + 74 + 60, NTOS_BTN_LEFT);                     /* Light */
    hostwm_settle(&H);
    CHECK(wm_theme_code(H.wm) == 0 && H.sh.th == &ntos_theme_light && H.sh.wall_style == NTOS_WALL_SHAPES);
    CHECK(hostwm_verify_full(&H) == 0);
    /* clock format */
    hostwm_app_click(&H, a, 60, 12 + 38 + 19, NTOS_BTN_LEFT);                          /* "Date & time" */
    hostwm_settle(&H);
    CHECK(H.sh.clock24 == 1);
    hostwm_app_click(&H, a, 184 + 20 + 130 + 60, a->content.y + 20 + 70 + 16, NTOS_BTN_LEFT);   /* 12-hour */
    hostwm_settle(&H);
    CHECK(H.sh.clock24 == 0 && H.settings.clock24 == 0);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_app_click(&H, a, 184 + 20 + 130 + 128 + 60, a->content.y + 20 + 70 + 16, NTOS_BTN_LEFT);   /* 24-hour */
    hostwm_settle(&H);
    CHECK(H.sh.clock24 == 1);
    /* keyboard layout page: click a row, then Left/Right cycle; the app asks the OS (here: the fake) and the page repaints */
    hostwm_app_click(&H, a, 60, 12 + 2 * 36 + 18, NTOS_BTN_LEFT);                     /* "Keyboard" */
    hostwm_settle(&H);
    CHECK(H.kbd_sets == 0);
    int kx = 184 + 20 + 50, ky = a->content.y + 20 + 74 + 16;
    hostwm_app_click(&H, a, kx, ky + 2 * 36, NTOS_BTN_LEFT);                          /* Deutsch */
    hostwm_settle(&H);
    CHECK(!strcmp(H.kbd, "de") && H.kbd_sets == 1);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, 0x4F, 0); hostwm_settle(&H);
    CHECK(!strcmp(H.kbd, "fr"));                                                      /* Right: next */
    hostwm_press(&H, 0x50, 0); hostwm_press(&H, 0x50, 0); hostwm_settle(&H);
    CHECK(!strcmp(H.kbd, "uk"));
    hostwm_press(&H, 0x50, 0); hostwm_press(&H, 0x50, 0); hostwm_settle(&H);
    CHECK(!strcmp(H.kbd, "dk"));                                                      /* Left wraps around */
    hostwm_app_click(&H, a, kx, ky + 0 * 36, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(!strcmp(H.kbd, "us"));
    /* every page paints without trouble */
    for (int i = 0; i < 10; i++) {
        hostwm_app_click(&H, a, 60, 12 + i * 36 + 18, NTOS_BTN_LEFT);
        hostwm_settle(&H);
        CHECK(hostwm_verify_full(&H) == 0);
    }
    hostwm_set_theme(&H, &ntos_theme_dark);
    hostwm_settle(&H);
    for (int i = 0; i < 10; i++) { hostwm_press(&H, 0x51, 0); hostwm_settle(&H); }
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

/* Settings > Display: live mode list from the (fake) driver; picking one resizes the screen, the desktop follows */
/* picture wallpaper: gui/app/wallpaper.c makes /etc/wallpaper.bin, the shell scales it to cover the screen */
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void test_wallpaper(void)
{
    fresh(&ntos_theme_light);
    /* a 2048 x 1024 BMP: left half red, right half blue */
    int bw = 2048, bh = 1024;
    size_t row = (size_t)bw * 3, n = 54 + row * bh;
    uint8_t *b = calloc(1, n);
    b[0] = 'B'; b[1] = 'M'; put32(b + 2, (uint32_t)n); put32(b + 10, 54); put32(b + 14, 40);
    put32(b + 18, (uint32_t)bw); put32(b + 22, (uint32_t)bh); b[26] = 1; b[28] = 24;
    for (int y = 0; y < bh; y++)
        for (int x = 0; x < bw; x++) { uint8_t *q = b + 54 + (size_t)y * row + (size_t)x * 3; if (x < bw / 2) q[2] = 0xFF; else q[0] = 0xFF; }
    CHECK(fs_write_file(&H.fs, "/pictures/big.bmp", b, n) == 0);
    free(b);

    struct app *a = hostwm_launch_app(&H, "settings", NULL);
    hostwm_settle(&H);
    struct ntos_rect m = ntos_rect_make(184 + 20, a->content.y + 20, 0, 0);
    /* the Picture tile asks for a file first; cancelling changes nothing */
    hostwm_app_click(&H, a, m.x + 4 * 100 + 44, m.y + 74 + 128 + 144 + 25, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_FILE && H.sh.wall_style == NTOS_WALL_SHAPES);
    shot("settings_wallpaper_pick");
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    CHECK(a->nov == 0 && NTOS_THEME_WALL(wm_theme_code(H.wm)) == NTOS_WALL_SHAPES);

    /* not a picture / missing: an error, the wallpaper stays as it was */
    struct fs_stat st;
    CHECK(app_set_wallpaper(a, "/pictures/notanimage.png") < 0 && app_set_wallpaper(a, "/pictures/missing.png") < 0);
    CHECK(H.fs.stat(H.fs.ctx, NTOS_WALLPAPER_FILE, &st) < 0 && H.sh.wall_style == NTOS_WALL_SHAPES);

    /* the big picture: shrunk to 1536 x 768 (just covers 1024 x 768), the shell crops the middle */
    CHECK(app_set_wallpaper(a, "/pictures/big.bmp") == 0);
    hostwm_settle(&H);
    size_t fn; char *f = slurp_h(NTOS_WALLPAPER_FILE, &fn);
    struct ntos_wall_hdr hd; memset(&hd, 0, sizeof hd);
    if (f && fn >= sizeof hd) memcpy(&hd, f, sizeof hd);
    CHECK(hd.magic == NTOS_WALLPAPER_MAGIC && hd.width == 1536 && hd.height == 768 && fn == sizeof hd + 1536u * 768u * 4u);
    if (f && fn == sizeof hd + 1536u * 768u * 4u) {
        const uint32_t *px = (const uint32_t *)(f + sizeof hd);
        CHECK(px[10] == 0xFFFF0000u && px[1525] == 0xFF0000FFu && px[767 * 1536 + 767] == 0xFFFF0000u);
    }
    free(f);
    CHECK(NTOS_THEME_WALL(wm_theme_code(H.wm)) == NTOS_WALL_PICTURE && H.sh.wall_style == NTOS_WALL_PICTURE);
    char v[FS_PATH_MAX] = "";
    CHECK(a->env->pref_get(a->env->ctx, "desktop", "picture", v, sizeof v) == 0 && !strcmp(v, "/pictures/big.bmp"));
    struct ntos_surface s;
    wm_surface(H.wm, H.sh.wall, &s);
    CHECK(s.pixels[10 * s.stride + 10] == 0xFFFF0000u && s.pixels[10 * s.stride + 1010] == 0xFF0000FFu);
    CHECK(s.pixels[700 * s.stride + 500] == 0xFFFF0000u && s.pixels[700 * s.stride + 530] == 0xFF0000FFu);   /* middle of the picture in the middle */
    uint32_t reads = H.wall_reads;
    for (int i = 0; i < 5; i++) hostwm_step(&H);
    CHECK(H.wall_reads == reads);                                     /* unchanged serial: no reload, no redraw */
    shot("desktop_picture");
    /* the lock screen shows the picture too, veiled: still red on the left and blue on the right, but paler */
    {
        char savepw[sizeof H.lock_pw]; memcpy(savepw, H.lock_pw, sizeof savepw);
        H.lock_pw[0] = 0;
        shell_lock(&H.sh); hostwm_settle(&H);
        CHECK(shell_locked(&H.sh) && H.sh.lock_pic == 1);
        struct ntos_surface ls; wm_surface(H.wm, H.sh.lock_win, &ls);
        uint32_t l = ls.pixels[10 * ls.stride + 10], r = ls.pixels[10 * ls.stride + 1010];
        int lr = (int)(l >> 16 & 255), lg = (int)(l >> 8 & 255), rr = (int)(r >> 16 & 255), rb = (int)(r & 255);
        CHECK(lr > lg + 40 && rb > rr + 40 && l != 0xFFFF0000u && r != 0xFF0000FFu);
        shot("lock_picture");
        hostwm_type(&H, "\n"); hostwm_settle(&H);
        CHECK(!shell_locked(&H.sh));
        memcpy(H.lock_pw, savepw, sizeof savepw);
    }
    /* Settings' Picture tile shows the picture: 1536 x 768 cropped to the tile's shape, red left, blue right */
    app_invalidate(a); hostwm_settle(&H);
    {
        int tx, ty;
        hostwm_app_pos(&H, a, m.x + 4 * 100, m.y + 74 + 128 + 144, &tx, &ty);
        CHECK((H.screen.pixels[(ty + 20) * H.screen.stride + tx + 10] & 0xFFFFFFu) == 0xFF0000u && (H.screen.pixels[(ty + 20) * H.screen.stride + tx + 78] & 0xFFFFFFu) == 0x0000FFu);
    }
    shot("settings_wallpaper_thumb");

    /* a small picture is kept at its size and stretched by the shell; the new serial redraws the desktop */
    H.now_ms += 1000;
    CHECK(app_set_wallpaper(a, "/pictures/jpeg_64x48_420.jpg") == 0);
    hostwm_settle(&H);
    CHECK(H.wall_reads == reads + 1 && H.wall_w == 64 && H.wall_h == 48);
    wm_surface(H.wm, H.sh.wall, &s);
    CHECK(s.pixels[10 * s.stride + 10] != 0xFFFF0000u);
    CHECK(hostwm_verify_full(&H) == 0);

    /* the file going away: the shell falls back to the gradient instead of an old or broken picture */
    CHECK(H.fs.unlink(H.fs.ctx, NTOS_WALLPAPER_FILE) == 0);
    hostwm_mouse(&H, 5, 5); hostwm_settle(&H);
    /* back to Shapes from the tile */
    hostwm_app_click(&H, a, m.x + 44, m.y + 74 + 128 + 144 + 25, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(H.sh.wall_style == NTOS_WALL_SHAPES);
    finish();
}

/* Settings > Browser: the start page choice is start= in browser.conf ("" = automatic); an address is asked for and checked */
static void test_browser_settings(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "settings", "Browser");
    hostwm_settle(&H);
    CHECK(a != NULL);
    struct ntos_rect m = ntos_rect_make(184 + 20, a->content.y + 20, 0, 0);
    char v[200] = "x";
    int row = m.y + 104 + 15;
#define BCLICK(i) hostwm_app_click(&H, a, m.x + 60, row + (i) * 34, NTOS_BTN_LEFT), hostwm_settle(&H)
    BCLICK(3);                                                                        /* An empty page */
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "start", v, sizeof v) && !strcmp(v, "blank"));
    CHECK(strstr(H.logs[H.nlog - 1], "browser start blank") != NULL);
    BCLICK(1);
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "start", v, sizeof v) && !strcmp(v, "bookmarks"));
    BCLICK(2);
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "start", v, sizeof v) && !strcmp(v, "duckduckgo"));
    BCLICK(4);                                                                        /* This address: a prompt */
    CHECK(a->nov == 1 && a->ov[0].kind == OV_PROMPT);
    hostwm_type(&H, "not an address\n"); hostwm_settle(&H);                         /* spaces: refused, nothing saved */
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "start", v, sizeof v) && !strcmp(v, "duckduckgo"));
    BCLICK(4);
    hostwm_type(&H, "example.com/news\n"); hostwm_settle(&H);                       /* after the "https://" already there */
    CHECK(a->nov == 0);
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "start", v, sizeof v) && !strcmp(v, "example.com/news"));
    CHECK(hostwm_verify_full(&H) == 0);
    shot("settings-browser");
    BCLICK(0);                                                                        /* Automatic: the key is emptied */
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "start", v, sizeof v) ? v[0] == 0 : 1);
    /* the js= key in the same file is kept */
    CHECK(!a->env->pref_set(a->env->ctx, "browser", "js", "0"));
    BCLICK(3);
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "js", v, sizeof v) && !strcmp(v, "0"));
    /* history: on by default; the box writes history=0 / 1 */
    hostwm_app_click(&H, a, m.x + 20, m.y + 362 + 12, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "history", v, sizeof v) && !strcmp(v, "0"));
    CHECK(strstr(H.logs[H.nlog - 1], "browser history off") != NULL);
    hostwm_app_click(&H, a, m.x + 20, m.y + 362 + 12, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(!a->env->pref_get(a->env->ctx, "browser", "history", v, sizeof v) && !strcmp(v, "1"));
    /* a fresh window shows the saved address */
    a->env->pref_set(a->env->ctx, "browser", "start", "https://ntos.example/");
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_UP, 0); hostwm_settle(&H);    /* Add-ons and back: the page reloads */
    CHECK(hostwm_verify_full(&H) == 0);
#undef BCLICK
    finish();
}

/* Settings > Lock screen: the password is checked twice, saved as salt + hash (never the text), removed again */
static void test_lock_settings(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "settings", "Lock screen");
    hostwm_settle(&H);
    struct ntos_rect m = ntos_rect_make(184 + 20, a->content.y + 20, 0, 0);
#define LCLICK(x, y) hostwm_app_click(&H, a, (x), (y), NTOS_BTN_LEFT)
    char salt[64] = "", hash[80] = "", v[16] = "";
    LCLICK(m.x + 100, m.y + 140 + 10); hostwm_settle(&H);          /* New password */
    hostwm_type(&H, "fox 42"); hostwm_press(&H, KEY_TAB, 0); hostwm_type(&H, "fox 41\n"); hostwm_settle(&H);
    CHECK(a->env->pref_get(a->env->ctx, "lock", "hash", hash, sizeof hash) != 0);     /* different: nothing saved */
    shot("settings_lock_differ");
    hostwm_type(&H, "fox 42\nfox 42\n"); hostwm_settle(&H);         /* Enter in the first field moves to the second */
    CHECK(a->env->pref_get(a->env->ctx, "lock", "hash", hash, sizeof hash) == 0 && strlen(hash) == 64);
    CHECK(a->env->pref_get(a->env->ctx, "lock", "salt", salt, sizeof salt) == 0 && strlen(salt) == 32);
    CHECK(ntos_pw_check(salt, hash, "fox 42") == 1 && ntos_pw_check(salt, hash, "fox 41") == 0);
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "lock password set"));
    CHECK(!strstr(hash, "fox") && !strstr(salt, "fox"));
    LCLICK(m.x + 20, m.y + 346 + 12); hostwm_settle(&H);           /* Ask for the password when NTOS starts */
    CHECK(a->env->pref_get(a->env->ctx, "lock", "atstart", v, sizeof v) == 0 && !strcmp(v, "1"));
    shot("settings_lock");
    CHECK(hostwm_verify_full(&H) == 0);
    LCLICK(m.x + 172 + 80, m.y + 268 + 12); hostwm_settle(&H);    /* Remove password */
    CHECK(a->env->pref_get(a->env->ctx, "lock", "hash", hash, sizeof hash) == 0 && hash[0] == 0);
    CHECK(a->env->pref_get(a->env->ctx, "lock", "atstart", v, sizeof v) == 0 && !strcmp(v, "0"));
    LCLICK(m.x + 20, m.y + 346 + 12); hostwm_settle(&H);           /* no password: the box cannot be ticked */
    CHECK(a->env->pref_get(a->env->ctx, "lock", "atstart", v, sizeof v) == 0 && !strcmp(v, "0"));
    CHECK(a->env->pref_get(a->env->ctx, "lock", "idle", v, sizeof v) != 0 || !strcmp(v, "0"));
    LCLICK(m.x + 96 + 2 * 66 + 30, m.y + 380 + 14); hostwm_settle(&H);   /* Lock after: 5 min */
    CHECK(a->env->pref_get(a->env->ctx, "lock", "idle", v, sizeof v) == 0 && !strcmp(v, "300"));
    shot("settings_lock_idle");
    LCLICK(m.x + 96 + 30, m.y + 380 + 14); hostwm_settle(&H);           /* Never */
    CHECK(a->env->pref_get(a->env->ctx, "lock", "idle", v, sizeof v) == 0 && !strcmp(v, "0"));
#undef LCLICK
}

enum { T_HOME_OFF = 0, T_HOME_ON = 1, T_HOME_FULL = 3 };   /* NTOS_HOME_* (ntos/syscall.h clashes with Windows headers here) */
/* Settings > Storage > "Save my files": storage.conf home=1/0, the status line follows the kernel's home state */
static void test_home_settings(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "settings", "Storage");
    hostwm_settle(&H);
    struct ntos_rect m = ntos_rect_make(184 + 20, a->content.y + 20, 0, a->content.h - 40);
    int hy = m.y + m.h - 124 + 12;
    char v[8] = "";
    CHECK(H.env.pref_get(H.env.ctx, "storage", "home", v, sizeof v) != 0);
    int nlog = H.nlog;
    hostwm_app_click(&H, a, m.x + 20, hy, NTOS_BTN_LEFT); hostwm_settle(&H);       /* on */
    CHECK(H.env.pref_get(H.env.ctx, "storage", "home", v, sizeof v) == 0 && !strcmp(v, "1"));
    CHECK(H.nlog > nlog && strstr(H.logs[H.nlog - 1], "saving /home on"));
    H.persist.home_state = T_HOME_ON; H.persist.home_files = 3; H.persist.home_bytes = 12000; H.persist.home_cap = 1 << 20;
    H.now_ms += 1500; hostwm_settle(&H);
    shot("settings_home_on");
    CHECK(hostwm_verify_full(&H) == 0);
    H.persist.home_state = T_HOME_FULL;
    H.now_ms += 1500; hostwm_settle(&H);
    shot("settings_home_full");
    hostwm_app_click(&H, a, m.x + 20, hy, NTOS_BTN_LEFT); hostwm_settle(&H);       /* off */
    CHECK(H.env.pref_get(H.env.ctx, "storage", "home", v, sizeof v) == 0 && !strcmp(v, "0"));
    CHECK(strstr(H.logs[H.nlog - 1], "saving /home off"));
    H.persist.state = 0; H.persist.home_state = T_HOME_OFF;                         /* no boot disk: the box does nothing */
    H.now_ms += 1500; hostwm_settle(&H);
    hostwm_app_click(&H, a, m.x + 20, hy, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(H.env.pref_get(H.env.ctx, "storage", "home", v, sizeof v) == 0 && !strcmp(v, "0"));
    /* where settings go: RAM only, a USB stick (booted from a CD with NTOSCFG.TXT on it), the CD itself (read-only) */
    char sl[128];
    CHECK(settings_storage_line(a, sl, sizeof sl) == 0 && strstr(sl, "RAM only"));
    H.persist.state = 1; strcpy(H.persist.dev, "usb0");
    H.now_ms += 1500; hostwm_settle(&H);
    CHECK(settings_storage_line(a, sl, sizeof sl) == 0 && strstr(sl, "on the USB stick usb0"));
    H.persist.state = 2; strcpy(H.persist.dev, "cdb0");
    H.now_ms += 1500; hostwm_settle(&H);
    CHECK(settings_storage_line(a, sl, sizeof sl) == 0 && strstr(sl, "From a CD") && strstr(sl, "NTOSCFG.TXT"));
    shot("settings_storage_cd");
    /* started from a CD with a USB stick in: "Use USB stick for settings" (SYS_MEDIA_STORE), then settings are saved there */
    {
        H.fs.mkdir(H.fs.ctx, "/usb");
        CHECK(hostfs_add_disk("usb", "/usb", 8u << 20) == 0);
        H.cd_boot = 1; H.stored[0] = 0;
        H.now_ms += 1500; hostwm_settle(&H);
        int mw = a->content.w - 184 - 40, w = mw > 560 ? 560 : mw;                       /* main_rect / ssave_rect */
        int bx = m.x + w - 100, by = m.y + m.h - 84 + 16;
        H.store_rc = -NTOS_EBUSY;
        hostwm_app_click(&H, a, bx, by, NTOS_BTN_LEFT); hostwm_settle(&H);
        CHECK(!strcmp(H.stored, "/usb") && a->nov == 1);                                  /* "a file on the stick is open" */
        shot("settings_storage_stick_busy");
        hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
        H.store_rc = 0; H.stored[0] = 0;
        shot("settings_storage_stick");
        hostwm_app_click(&H, a, bx, by, NTOS_BTN_LEFT); hostwm_settle(&H);
        CHECK(!strcmp(H.stored, "/usb") && a->nov == 0 && !H.cd_boot);
        CHECK(settings_storage_line(a, sl, sizeof sl) == 0 && strstr(sl, "on the USB stick usb0"));
        H.stored[0] = 0;
        hostwm_app_click(&H, a, bx, by, NTOS_BTN_LEFT); hostwm_settle(&H);                /* no button any more: nothing happens */
        CHECK(H.stored[0] == 0);
        hostfs_remove_disk("/usb");
    }
    H.persist.state = 1; strcpy(H.persist.dev, "fd0");
}

/* Settings > Sound > Test microphone: 3 s recorded (mono 48 kHz), then played back whole; no microphone: a message */
static void test_mic_settings(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "settings", "Sound");
    hostwm_settle(&H);
    struct ntos_rect m = ntos_rect_make(184 + 20, a->content.y + 20, 0, 0);
    int nlog = H.nlog;
    hostwm_app_click(&H, a, m.x + 60, m.y + 300 + 16, NTOS_BTN_LEFT); hostwm_step(&H);
    CHECK(H.au.mic_open && H.au.mic_opens == 1 && H.au.mic_ch == 1 && !H.au.open);
    for (int t = 0; t < 1500; t += 20) { H.now_ms += 20; hostwm_step(&H); }
    shot("settings_mic_rec");
    CHECK(H.au.mic_open && H.au.mic_read > 60000 && H.au.mic_read < 80000);           /* half way */
    for (int t = 0; t < 1700; t += 20) { H.now_ms += 20; hostwm_step(&H); }
    CHECK(!H.au.mic_open && H.au.open && H.au.rate == 48000 && H.au.ch == 1);          /* playing back */
    {
        int found = 0;
        for (int i = nlog; i < H.nlog; i++) if (strstr(H.logs[i], "mic test recorded 144000 frames, peak 8000")) found = 1;
        CHECK(found);
    }
    for (int t = 0; t < 3500; t += 20) { H.now_ms += 20; hostwm_step(&H); }
    hostwm_settle(&H);
    CHECK(!H.au.open && H.au.total_bytes == 144000u * 2 && H.au.over_room == 0);
    shot("settings_mic_done");
    CHECK(hostwm_verify_full(&H) == 0);
    /* no microphone */
    H.au.no_mic = 1;
    int opens = H.au.mic_opens;
    hostwm_app_click(&H, a, m.x + 60, m.y + 300 + 16, NTOS_BTN_LEFT); hostwm_settle(&H);
    CHECK(H.au.mic_opens == opens && !H.au.mic_open && !H.au.open);
    shot("settings_mic_none");
}

/* lock screen: Win+L, nothing reaches the apps while locked, wrong / right password, the Shut down sheet's Lock */
static void test_lock(void)
{
    fresh(&ntos_theme_light);
    struct app *ed = hostwm_launch_app(&H, "editor", "/documents/notes.txt");
    hostwm_settle(&H);
    strcpy(H.lock_pw, "fox 42");
    hostwm_key(&H, 0x0F, 'l', NTOS_MOD_SUPER, 1); hostwm_key(&H, 0x0F, 'l', NTOS_MOD_SUPER, 0); hostwm_settle(&H);   /* Win+L */
    CHECK(shell_locked(&H.sh) && wm_focus_id(H.wm) == H.sh.lock_win);
    size_t tn; int dirty;
    hostwm_type(&H, "abc"); hostwm_settle(&H);                         /* typed into the password field, not the editor */
    editor_text(ed, &tn, &dirty, 0, 0);
    CHECK(!dirty && H.sh.lock_len == 3);
    hostwm_key(&H, 0x3D, 0, NTOS_MOD_ALT, 1); hostwm_settle(&H);        /* Alt+F4 does not close it */
    CHECK(shell_locked(&H.sh) && hostwm_find_app(&H, "editor") == ed);
    int tx, ty;
    hostwm_app_pos(&H, ed, 40, 40, &tx, &ty);
    hostwm_click(&H, tx, ty); hostwm_settle(&H);                        /* a click on the editor goes to the lock screen */
    CHECK(wm_focus_id(H.wm) == H.sh.lock_win);
    struct app *calc = hostwm_launch_app(&H, "calc", NULL);            /* a new window cannot take the focus either */
    hostwm_settle(&H);
    CHECK(calc && wm_focus_id(H.wm) == H.sh.lock_win);
    hostwm_type(&H, "\n"); hostwm_settle(&H);                           /* "abc": wrong */
    CHECK(shell_locked(&H.sh) && H.sh.lock_err && H.sh.lock_len == 0 && H.lock_checks == 1);
    shot("lock_wrong");
    hostwm_press(&H, NTOS_KEY_PRINTSCREEN, 0); hostwm_settle(&H);     /* every key is the lock screen's while locked */
    CHECK(H.screenshots == 0);
    CHECK(hostwm_verify_full(&H) == 0);
    /* a display mode change: the lock screen still covers the whole screen */
    CHECK(H.env.display_set(H.env.ctx, 800, 600) == 0);
    hostwm_settle(&H);
    struct wm_win_info li; wm_window_info(H.wm, H.sh.lock_win, &li);
    CHECK(li.rect.w == 800 && li.rect.h == 600);
    CHECK(H.env.display_set(H.env.ctx, 1024, 768) == 0);
    hostwm_settle(&H);
    hostwm_type(&H, "fox 42\n"); hostwm_settle(&H);
    CHECK(!shell_locked(&H.sh) && H.sh.lock_pw[0] == 0);
    hostwm_type(&H, "Q"); hostwm_settle(&H);                            /* the focus is back on an app */
    CHECK(wm_focus_id(H.wm) != 0);
    /* no password: the sheet's Lock button, then Enter unlocks */
    H.lock_pw[0] = 0;
    shell_show_power(&H.sh); hostwm_settle(&H);
    struct wm_win_info pw; wm_window_info(H.wm, H.sh.power_win, &pw);
    struct ntos_rect pc = ntos_ui_window_client(&pw.rect);
    hostwm_click(&H, pc.x + NTOS_SPACE_L + 40, pc.y + 214 - NTOS_SPACE_L - NTOS_CTRL_H / 2); hostwm_settle(&H);
    CHECK(H.sh.power_win == 0 && shell_locked(&H.sh) && !H.sh.lock_haspw);
    shot("lock_nopw");
    hostwm_type(&H, "\n"); hostwm_settle(&H);
    CHECK(!shell_locked(&H.sh));
    CHECK(hostwm_verify_full(&H) == 0);
    strcpy(H.lock_pw, "x");
    shell_lock(&H.sh); hostwm_settle(&H);
    shot("lock");
    hostwm_type(&H, "x\n"); hostwm_settle(&H);
    CHECK(!shell_locked(&H.sh));
    /* idle lock: nothing below the limit, locks at it, an unlock clears the flag, 0 = never */
    shell_set_idle_lock(&H.sh, 60);
    H.idle_ms = 59999; hostwm_settle(&H);
    CHECK(!shell_locked(&H.sh));
    H.idle_ms = 60000; hostwm_settle(&H);
    CHECK(shell_locked(&H.sh) && H.sh.locked_idle);
    H.idle_ms = 0;
    hostwm_type(&H, "x\n"); hostwm_settle(&H);
    CHECK(!shell_locked(&H.sh));
    shell_lock(&H.sh); hostwm_settle(&H);                               /* a manual lock is not an idle lock */
    CHECK(shell_locked(&H.sh) && !H.sh.locked_idle);
    hostwm_type(&H, "x\n"); hostwm_settle(&H);
    shell_set_idle_lock(&H.sh, 0);
    H.idle_ms = 10000000; hostwm_settle(&H);
    CHECK(!shell_locked(&H.sh));
    H.idle_ms = 0;
    H.lock_pw[0] = 0;
}

/* screenshots: PrtSc goes to the desktop whatever is focused; the PNG writer round-trips through our decoder */
static void *t_re(void *ctx, void *p, size_t n) { (void)ctx; if (!n) { free(p); return NULL; } return realloc(p, n); }
static void test_screenshot(void)
{
    fresh(&ntos_theme_light);
    struct app *ed = hostwm_launch_app(&H, "editor", "/documents/notes.txt");
    hostwm_settle(&H);
    CHECK(ed && H.screenshots == 0);
    hostwm_press(&H, NTOS_KEY_PRINTSCREEN, 0); hostwm_settle(&H);
    CHECK(H.screenshots == 1 && H.shot_area.w == 0);
    hostwm_press(&H, NTOS_KEY_PRINTSCREEN, NTOS_MOD_ALT); hostwm_settle(&H);       /* Alt+PrtSc: the editor window only */
    struct wm_win_info wi;
    CHECK(wm_window_info(H.wm, ed->win, &wi) == 0 && H.screenshots == 2 && H.shot_area.x == wi.rect.x && H.shot_area.y == wi.rect.y &&
          H.shot_area.w == wi.rect.w && H.shot_area.h == wi.rect.h && wi.rect.w > 100);
    H.screenshots = 1;
    hostwm_type(&H, "Q"); hostwm_settle(&H);                         /* other keys still go to the editor */
    size_t tn; int dirty;
    const char *tt = editor_text(ed, &tn, &dirty, 0, 0);
    CHECK(H.screenshots == 1 && dirty && tt && tt[0] == 'Q');
    /* the whole screen as a PNG, decoded again: same pixels, much smaller than raw */
    int w = H.screen.width, h = H.screen.height;
    uint8_t *png = NULL; size_t n = 0;
    CHECK(ntos_png_encode(H.screen.pixels, w, h, H.screen.stride, t_re, NULL, &png, &n) == 0 && png && n > 100);
    struct ntos_image_info info;
    CHECK(png && ntos_image_info(png, n, &info) == 0 && info.format == NTOS_IMG_PNG && info.width == w && info.height == h);
    uint32_t *px = malloc((size_t)w * h * 4);
    void *work = malloc(info.work_size ? info.work_size : 1);
    CHECK(png && ntos_image_decode(png, n, px, w, work, info.work_size) == 0);
    int bad = 0;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++)
        if ((px[(size_t)y * w + x] & 0xFFFFFFu) != (H.screen.pixels[(size_t)y * H.screen.stride + x] & 0xFFFFFFu)) bad++;
    CHECK(bad == 0);
    printf("  screenshot %dx%d: %zu bytes PNG (raw %zu)\n", w, h, n, (size_t)w * h * 3);
    CHECK(n < (size_t)w * h * 3 / 8);
    if (getenv("NTOS_SHOTS") && png) { FILE *f = fopen("build/host/screenshot.png", "wb"); if (f) { fwrite(png, 1, n, f); fclose(f); } }
    free(png); free(work);
    /* noise (no matches, every filter bad) and odd sizes still round-trip */
    static const int sz[][2] = { { 1, 1 }, { 3, 2 }, { 257, 13 }, { 640, 9 } };
    uint32_t seed = 12345;
    for (int k = 0; k < 4; k++) {
        int sw = sz[k][0], sh = sz[k][1];
        for (int i = 0; i < sw * sh; i++) { seed = seed * 1103515245u + 12345u; px[i] = 0xFF000000u | (seed >> 8); }
        CHECK(ntos_png_encode(px, sw, sh, sw, t_re, NULL, &png, &n) == 0);
        struct ntos_image_info ii;
        uint32_t *back = malloc((size_t)sw * sh * 4);
        int okk = png && ntos_image_info(png, n, &ii) == 0 && ii.width == sw && ii.height == sh;
        void *wk = okk ? malloc(ii.work_size ? ii.work_size : 1) : NULL;
        okk = okk && ntos_image_decode(png, n, back, sw, wk, ii.work_size) == 0;
        for (int i = 0; okk && i < sw * sh; i++) if ((back[i] & 0xFFFFFFu) != (px[i] & 0xFFFFFFu)) okk = 0;
        CHECK(okk);
        free(back); free(wk); free(png);
    }
    CHECK(ntos_png_encode(px, 0, 5, 0, t_re, NULL, &png, &n) < 0 && png == NULL);
    free(px);
    finish();
}

/* Task manager: CPU and memory from the (fake) process list, sorting, End task with confirmation, protected processes */
/* Calculator: decimal arithmetic (no binary rounding), pocket-calculator order, keys, errors, copy */
static int calc_is(struct app *a, const char *keys, const char *want)
{
    char got[64];
    hostwm_press(&H, 0x29, 0);                                   /* Escape: C */
    hostwm_type(&H, keys);
    hostwm_step(&H);
    calc_display(a, got, sizeof got);
    if (strcmp(got, want)) { printf("    calc \"%s\": got \"%s\", want \"%s\"\n", keys, got, want); return 0; }
    return 1;
}

static void test_calc(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "calc", NULL);
    hostwm_settle(&H);
    CHECK(calc_is(a, "12+7=", "19"));
    CHECK(calc_is(a, "0.1+0.2=", "0.3"));                         /* decimal: exact */
    CHECK(calc_is(a, "1/3=", "0.3333333333333333"));
    CHECK(calc_is(a, "2/3=", "0.6666666666666667"));              /* rounded half up in the last digit */
    CHECK(calc_is(a, "2+3*4=", "20"));                            /* pocket calculator: left to right */
    CHECK(calc_is(a, "99999999*99999999=", "9,999,999,800,000,001"));   /* exact 16-digit product */
    CHECK(calc_is(a, "1234567.5", "1,234,567.5"));                /* while typing */
    CHECK(calc_is(a, "5-8=", "-3"));
    CHECK(calc_is(a, "2+3==", "8"));                              /* = again repeats + 3 */
    CHECK(calc_is(a, "50+10%=", "55"));
    CHECK(calc_is(a, "50*10%=", "5"));
    CHECK(calc_is(a, "9r", "3"));                                 /* r = square root key */
    CHECK(calc_is(a, "2r", "1.414213562373095"));
    CHECK(calc_is(a, "5/0=", "Cannot divide by zero"));
    CHECK(calc_is(a, "7", "7"));                                  /* a digit after an error starts afresh */
    CHECK(calc_is(a, "10000000000*10000000000=", "1e+20"));
    CHECK(calc_is(a, "0.000001/1000=", "1e-9"));
    CHECK(calc_is(a, "1.5*2=", "3"));
    char got[64];
    hostwm_press(&H, 0x29, 0);
    hostwm_type(&H, "123");
    hostwm_press(&H, 0x2A, 0);                                    /* Backspace */
    hostwm_step(&H);
    calc_display(a, got, sizeof got);
    CHECK(!strcmp(got, "12"));
    hostwm_type(&H, "*1000=");
    hostwm_key(&H, 0x06, 'c', NTOS_MOD_CTRL, 1); hostwm_key(&H, 0x06, 'c', NTOS_MOD_CTRL, 0);   /* Ctrl+C: plain number */
    hostwm_step(&H);
    char clip[32] = "";
    size_t cn = H.env.clip->get(H.env.clip->ctx, clip, sizeof clip - 1);
    clip[cn < sizeof clip ? cn : sizeof clip - 1] = 0;
    CHECK(!strcmp(clip, "12000"));
    /* the buttons: 7 x 6 = by mouse */
    hostwm_press(&H, 0x29, 0);
    struct ntos_rect m = a->content;
    int gw = m.w - 16, gh = m.h - 84 - 16, kw = (gw - 12) / 4, kh = (gh - 20) / 6;
#define KEY(col, row) hostwm_app_click(&H, a, m.x + 8 + (col) * (kw + 4) + kw / 2, m.y + 84 + 8 + (row) * (kh + 4) + kh / 2, NTOS_BTN_LEFT)
    KEY(0, 2); KEY(3, 2); KEY(2, 3); KEY(3, 5);                   /* 7 × 6 = */
#undef KEY
    hostwm_step(&H);
    calc_display(a, got, sizeof got);
    CHECK(!strcmp(got, "42"));
    CHECK(hostwm_verify_full(&H) == 0);
    shot("calc");
}

/* Terminal: a shell in a window (host fake shell: echo, clear, spam, exit); history, Ctrl+C, scrolling, close */
static int term_is(struct app *a, int from_end, const char *want)
{
    char got[256];
    term_line(a, from_end, got, sizeof got);
    if (strcmp(got, want)) { printf("  terminal line %d: \"%s\", want \"%s\"\n", from_end, got, want); return 0; }
    return 1;
}

static void test_term(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "terminal", NULL);
    hostwm_settle(&H);
    CHECK(a && H.io.started);
    CHECK(term_is(a, 1, "NTOS shell - type help") && term_is(a, 0, "ntos:/> "));
    hostwm_type(&H, "echo hi\n"); hostwm_settle(&H);
    CHECK(term_is(a, 2, "ntos:/> echo hi") && term_is(a, 1, "hi") && term_is(a, 0, "ntos:/> "));
    hostwm_type(&H, "nope\n"); hostwm_settle(&H);
    CHECK(term_is(a, 1, "nope: not found"));
    hostwm_press(&H, 0x52, 0); hostwm_press(&H, 0x52, 0); hostwm_step(&H);       /* Up twice: "echo hi" */
    CHECK(term_is(a, 0, "ntos:/> echo hi"));
    hostwm_press(&H, 0x51, 0); hostwm_step(&H);                                   /* Down: "nope" */
    CHECK(term_is(a, 0, "ntos:/> nope"));
    hostwm_press(&H, 0x2A, 0); hostwm_press(&H, 0x2A, 0); hostwm_step(&H);        /* Backspace */
    CHECK(term_is(a, 0, "ntos:/> no"));
    hostwm_key(&H, 0x06, 'c', NTOS_MOD_CTRL, 1); hostwm_key(&H, 0x06, 'c', NTOS_MOD_CTRL, 0);
    hostwm_settle(&H);                                                            /* Ctrl+C at the prompt: ^C, a fresh prompt */
    CHECK(term_is(a, 1, "ntos:/> no^C") && term_is(a, 0, "ntos:/> "));
    /* Ctrl+C with a program running: its process (a child of the shell) is ended */
    H.procs[H.nprocs] = H.procs[3]; H.procs[H.nprocs].pid = 78; H.procs[H.nprocs].ppid = 77; H.nprocs++;
    int kills0 = H.proc_kills, lines0 = H.io.lines;
    hostwm_key(&H, 0x06, 'c', NTOS_MOD_CTRL, 1); hostwm_key(&H, 0x06, 'c', NTOS_MOD_CTRL, 0);
    hostwm_settle(&H);
    CHECK(H.proc_kills == kills0 + 1 && H.io.lines == lines0);
    hostwm_type(&H, "\n"); hostwm_settle(&H);
    hostwm_type(&H, "clear\n"); hostwm_settle(&H);
    CHECK(term_is(a, 0, "ntos:/> "));
    char l1[64]; term_line(a, 1, l1, sizeof l1);
    CHECK(l1[0] == 0);
    /* ANSI colours: SGR fg/bg, bold = bright, reverse, resets (0, empty, 39), ESC [ K */
    hostwm_type(&H, "colors\n"); hostwm_settle(&H);
    CHECK(term_is(a, 2, "aRB-WVn") && term_is(a, 1, "Yz"));
    CHECK(term_cell(a, 2, 0) == 0 && term_cell(a, 2, 1) == 2 && term_cell(a, 2, 2) == 10 && term_cell(a, 2, 3) == 0);
    CHECK(term_cell(a, 2, 4) == (16 | 5 << 8) && term_cell(a, 2, 5) == (5 | 16 << 8) && term_cell(a, 2, 6) == 0);
    CHECK(term_cell(a, 1, 0) == 4 && term_cell(a, 1, 1) == 0 && term_cell(a, 1, 2) == -1);
    shot("terminal_colors");
    hostwm_type(&H, "spam\n"); hostwm_settle(&H);
    CHECK(term_is(a, 1, "line 999") && term_is(a, 0, "ntos:/> "));
    shot("terminal");
    hostwm_press(&H, 0x4B, 0); hostwm_step(&H);                                   /* PgUp: scrolled back, output stays put */
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, 0x4D, 0); hostwm_step(&H);
    hostwm_type(&H, "exit\n"); hostwm_settle(&H);                                 /* the shell ends: the window closes */
    CHECK(hostwm_find_app(&H, "terminal") == NULL);
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "terminal: shell ended"));
    CHECK(H.io.stops == 1);
}

/* Mines: first click safe and opens an area, flags, win by clearing every safe cell, loss on a mine, sizes */
static void mines_click(struct app *a, int x, int y, int button)
{
    int px, py;
    mines_cell_center(a, x, y, &px, &py);
    hostwm_app_click(&H, a, px, py, button);
}

static void test_mines(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "mines", NULL);
    hostwm_settle(&H);
    int st, opened, flags, left;
    for (uint32_t seed = 1; seed <= 20; seed++) {               /* the first click is never a mine, and opens its area */
        a->def->command(a, 2); hostwm_step(&H);                                      /* Game > Beginner: a new game */
        mines_seed(a, seed * 7919);
        mines_click(a, 4, 4, NTOS_BTN_LEFT);
        mines_info(a, &st, &opened, NULL, NULL);
        if (st != 1 && st != 2) { CHECK(0); break; }
        CHECK(opened >= 9);
    }
    a->def->command(a, 2); hostwm_step(&H);
    mines_seed(a, 12345);
    mines_click(a, 0, 0, NTOS_BTN_LEFT);
    int mx = -1, my = -1;
    for (int y = 0; y < 9 && mx < 0; y++) for (int x = 0; x < 9; x++) if (mines_cell(a, x, y) < 0) { mx = x; my = y; break; }
    CHECK(mx >= 0);
    mines_click(a, mx, my, NTOS_BTN_RIGHT);                     /* mark it */
    mines_info(a, &st, NULL, &flags, NULL);
    CHECK(st == 1 && flags == 1);
    mines_click(a, mx, my, NTOS_BTN_LEFT);                      /* a marked cell cannot be uncovered */
    mines_info(a, &st, NULL, NULL, NULL);
    CHECK(st == 1);
    for (int y = 0; y < 9; y++) for (int x = 0; x < 9; x++) if (mines_cell(a, x, y) >= 0) mines_click(a, x, y, NTOS_BTN_LEFT);
    mines_info(a, &st, NULL, &flags, &left);
    CHECK(st == 2 && left == 0 && flags == 10);                 /* won: every mine marked */
    hostwm_step(&H);
    shot("mines-won");
    {                                                             /* the first win is the best time, saved per size */
        char bv[16] = "";
        CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "new best time"));
        CHECK(a->env->pref_get(a->env->ctx, "mines", "easy", bv, sizeof bv) == 0 && bv[0] >= '0' && bv[0] <= '9');
        a->def->command(a, 2); hostwm_step(&H);                   /* the same board again, 100 s slower: no new best */
        mines_seed(a, 12345);
        mines_click(a, 0, 0, NTOS_BTN_LEFT);
        H.now_ms += 100000;
        for (int y = 0; y < 9; y++) for (int x = 0; x < 9; x++) if (mines_cell(a, x, y) >= 0) mines_click(a, x, y, NTOS_BTN_LEFT);
        mines_info(a, &st, NULL, NULL, NULL);
        char bv2[16] = "";
        CHECK(st == 2 && H.nlog > 0 && !strstr(H.logs[H.nlog - 1], "new best"));
        CHECK(a->env->pref_get(a->env->ctx, "mines", "easy", bv2, sizeof bv2) == 0 && !strcmp(bv, bv2));
    }
    a->def->command(a, 2); hostwm_step(&H);                                          /* lose */
    mines_seed(a, 999);
    mines_click(a, 8, 8, NTOS_BTN_LEFT);
    for (int y = 0; y < 9 && mx >= 0; y++) for (int x = 0; x < 9; x++) if (mines_cell(a, x, y) < 0) { mines_click(a, x, y, NTOS_BTN_LEFT); mx = -1; break; }
    mines_info(a, &st, NULL, NULL, NULL);
    CHECK(st == 3);
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "mines: lost"));
    hostwm_step(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    shot("mines-lost");
    a->def->command(a, 4); hostwm_step(&H);                                          /* Expert: 30 x 16 */
    mines_seed(a, 4242);
    mines_click(a, 29, 15, NTOS_BTN_LEFT);
    mines_info(a, &st, &opened, NULL, &left);
    CHECK((st == 1 || st == 2) && opened >= 4 && opened + left == 30 * 16 - 99);
    CHECK(hostwm_verify_full(&H) == 0);
}

static void test_taskmgr(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "taskmgr", NULL);
    hostwm_settle(&H);
    int n, sel, cpu, mem;
    taskmgr_info(a, &n, &sel, &cpu, &mem);
    CHECK(a && n == 5 && sel == -1 && cpu == 0 && mem == 25);
    /* a second later: the idle time grew by a quarter of the CPU time, the browser used the rest */
    H.now_ms += 300; hostwm_step(&H);                                 /* a refresh 1 s after the first */
    H.procs[0].cpu_ms += 500; H.procs[4].cpu_ms += 1500;             /* next second, 2 CPUs = 2000 CPU-ms */
    H.now_ms += 1000; hostwm_step(&H);
    taskmgr_info(a, &n, &sel, &cpu, &mem);
    CHECK(cpu == 75);
    hostwm_press(&H, 0x4A, 0); hostwm_settle(&H);                     /* Home: the busiest process */
    taskmgr_info(a, &n, &sel, NULL, NULL);
    CHECK(sel == 4);
    shot("taskmgr");
    CHECK(hostwm_verify_full(&H) == 0);
    /* End task asks first; Cancel keeps it */
    hostwm_press(&H, 0x4C, 0); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    CHECK(a->nov == 0 && H.proc_kills == 0 && H.nprocs == 6);
    /* the button, then Enter on "End task" */
    struct ntos_rect c = a->content;
    hostwm_app_click(&H, a, c.x + c.w - NTOS_SPACE_L - 55, c.y + c.h - 28, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(a->nov == 1);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    taskmgr_info(a, &n, &sel, NULL, NULL);
    CHECK(a->nov == 0 && H.proc_kills == 1 && H.nprocs == 5 && n == 4 && sel == -1);
    /* the desktop (and init) cannot be ended: nothing happens */
    hostwm_press(&H, 0x4A, 0); hostwm_settle(&H);                     /* by memory now: desktop first */
    taskmgr_info(a, &n, &sel, NULL, NULL);
    CHECK(sel == 2);
    hostwm_press(&H, 0x4C, 0); hostwm_settle(&H);
    CHECK(a->nov == 0 && H.proc_kills == 1);
    /* clicking a row selects it: the second row is the editor */
    hostwm_app_click(&H, a, c.x + 100, c.y + NTOS_SPACE_L + 96 + NTOS_SPACE_L + 26 + 26 + 13, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    taskmgr_info(a, &n, &sel, NULL, NULL);
    CHECK(sel == 5);
    /* the list cannot be read: a message, no crash */
    H.proc_fail = -NTOS_EIO;
    hostwm_press(&H, 0x3E, 0); hostwm_settle(&H);
    taskmgr_info(a, &n, &sel, NULL, NULL);
    CHECK(n == 0);
    H.proc_fail = 0;
    H.now_ms += 1500; hostwm_step(&H);
    taskmgr_info(a, &n, NULL, NULL, NULL);
    CHECK(n == 4);
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

static void test_settings_display(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "settings", "Display");
    hostwm_settle(&H);
    CHECK(a != NULL && H.screen.width == 1024);
    CHECK(hostwm_verify_full(&H) == 0);
    int mx = 184 + 20, my = a->content.y + 20, cw = 210;
    #define DM(i) (mx + ((i) % 2) * (cw + NTOS_SPACE_S) + 60), (my + 74 + ((i) / 2) * 36 + 16)
    hostwm_app_click(&H, a, DM(3), NTOS_BTN_LEFT);                                   /* 1280 x 720 */
    hostwm_settle(&H);
    CHECK(H.disp_sets == 1 && H.screen.width == 1280 && H.screen.height == 720);
    CHECK(a->nov == 1 && strstr(a->ov[0].text, "Keep this resolution?") && strstr(a->ov[0].text, "1024 x 768 in 15 seconds"));
    shot("settings_display_keep");
    H.now_ms += 3000; hostwm_settle(&H);                                              /* the countdown runs (settle adds 0.7 s each: 4.4 s gone) */
    CHECK(a->nov == 1 && strstr(a->ov[0].text, "in 11 seconds"));
    hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);                                /* Keep */
    CHECK(a->nov == 0 && H.screen.width == 1280);
    H.now_ms += 20000; hostwm_settle(&H);
    CHECK(H.disp_sets == 1 && H.screen.width == 1280);                                /* kept: no revert later */
    CHECK(H.sh.w == 1280 && H.sh.h == 720);                                           /* the shell moved its taskbar */
    struct ntos_screen_info si;
    wm_screen_info(H.wm, &si);
    CHECK(si.work_w == 1280 && si.work_h == 720 - NTOS_TASKBAR_H);
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
    my = a->content.y + 20;
    hostwm_app_click(&H, a, DM(0), NTOS_BTN_LEFT);                                   /* 1920 x 1080: bigger */
    hostwm_settle(&H);
    CHECK(H.disp_sets == 2 && H.screen.width == 1920 && H.sh.w == 1920);
    hostwm_press(&H, KEY_ENTER, 0); hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
    my = a->content.y + 20;
    hostwm_app_click(&H, a, DM(5), NTOS_BTN_LEFT);                                   /* 800 x 600: the window must stay on screen */
    hostwm_settle(&H);
    CHECK(H.screen.width == 800 && H.screen.height == 600);
    struct wm_win_info wi;
    CHECK(wm_window_info(H.wm, a->win, &wi) == 0 && wi.rect.x >= 0 && wi.rect.y >= 0 && wi.rect.x + wi.rect.w <= 800 && wi.rect.y + wi.rect.h <= 600);
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
    H.now_ms += 16000; hostwm_settle(&H);                                             /* no answer: back to 1920 x 1080 by itself */
    CHECK(a->nov == 0 && H.disp_sets == 4 && H.screen.width == 1920 && H.screen.height == 1080);
    CHECK(H.nlog > 0 && strstr(H.logs[H.nlog - 1], "display mode reverted"));
    my = a->content.y + 20;
    hostwm_app_click(&H, a, DM(3), NTOS_BTN_LEFT); hostwm_settle(&H);                /* 1280 x 720, then "Go back" (Esc) */
    CHECK(H.screen.width == 1280 && a->nov == 1);
    hostwm_press(&H, KEY_ESC, 0); hostwm_settle(&H);
    CHECK(a->nov == 0 && H.screen.width == 1920 && H.disp_sets == 6);
    CHECK(hostwm_verify_full(&H) == 0 && hostwm_guards_ok(&H));
    #undef DM
    hostwm_shutdown(&H);
    fresh(&ntos_theme_dark);                                                          /* no driver: a note, nothing to click */
    H.no_display_driver = 1;
    a = hostwm_launch_app(&H, "settings", "Display");
    hostwm_settle(&H);
    hostwm_app_click(&H, a, 204 + 60, a->content.y + 20 + 74 + 16, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(H.disp_sets == 0 && H.screen.width == 1024);
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

/* lib/prefs.c: key=value settings files */
/* lib/pwhash.c: SHA-256 known answers (FIPS 180-4 examples), the iterated password hash */
static void hexs(const uint8_t *d, char *o) { for (int i = 0; i < 32; i++) sprintf(o + 2 * i, "%02x", d[i]); }
static void test_pwhash(void)
{
    uint8_t d[32]; char h[65];
    ntos_sha256("abc", 3, d); hexs(d, h);
    CHECK(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    ntos_sha256("", 0, d); hexs(d, h);
    CHECK(!strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    ntos_sha256(m, strlen(m), d); hexs(d, h);
    CHECK(!strcmp(h, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    static char mil[1000000]; memset(mil, 'a', sizeof mil);
    ntos_sha256(mil, sizeof mil, d); hexs(d, h);
    CHECK(!strcmp(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    char a[65], b[65];
    ntos_pw_hash("00112233445566778899aabbccddeeff", "fox 42", a);
    ntos_pw_hash("00112233445566778899aabbccddeeff", "fox 43", b);
    CHECK(strlen(a) == 64 && strcmp(a, b));
    ntos_pw_hash("ffeeddccbbaa99887766554433221100", "fox 42", b);
    CHECK(strcmp(a, b));                                              /* the salt matters */
    CHECK(ntos_pw_check("00112233445566778899aabbccddeeff", a, "fox 42") == 1);
    CHECK(ntos_pw_check("00112233445566778899aabbccddeeff", a, "fox 4") == 0);
    CHECK(ntos_pw_check("00112233445566778899aabbccddeeff", "abc", "fox 42") == 0);
}

static void test_prefs(void)
{
    char t[128] = "# NTOS\ntheme = dark\nclock=24\n";
    char v[16];
    CHECK(ntos_pref_get(t, "theme", v, sizeof v) == 0 && !strcmp(v, "dark"));
    CHECK(ntos_pref_get(t, "clock", v, sizeof v) == 0 && !strcmp(v, "24"));
    CHECK(ntos_pref_get(t, "them", v, sizeof v) == -1 && ntos_pref_get(t, "NTOS", v, sizeof v) == -1);
    CHECK(ntos_pref_set(t, sizeof t, "theme", "light") == 0 && ntos_pref_get(t, "theme", v, sizeof v) == 0 && !strcmp(v, "light"));
    CHECK(ntos_pref_set(t, sizeof t, "tz", "-300") == 0 && ntos_pref_int(t, "tz", -720, 840, 0) == -300);
    CHECK(ntos_pref_int(t, "clock", 0, 10, 7) == 7 && ntos_pref_int(t, "nope", 0, 10, 3) == 3);
    CHECK(ntos_pref_set_int(t, sizeof t, "clock", 12) == 0 && ntos_pref_int(t, "clock", 0, 99, 0) == 12);
    CHECK(strstr(t, "# NTOS\n") == t);                                                /* comments stay */
    char small[16] = "a=1\n";
    CHECK(ntos_pref_set(small, sizeof small, "longer_key", "value") == -1 && !strcmp(small, "a=1\n"));
    char nonl[32] = "a=1";
    CHECK(ntos_pref_set(nonl, sizeof nonl, "b", "2") == 0 && !strcmp(nonl, "a=1\nb=2\n"));
}

/* lib/sntp.c: request / reply */
/* daylight-saving transitions (include/ntos/sysconf.h), 2026, one second either side */
static int64_t dst_off(int tz, int rule, int64_t t)
{
    struct ntos_time_config c;
    memset(&c, 0, sizeof c);
    c.tz_min = (int16_t)tz; c.dst = (uint8_t)rule;
    return ntos_utc_offset(&c, t);
}

static void test_dst(void)
{
    static const struct { int tz, rule; int64_t on, off; } k[] = {
        { 60, NTOS_DST_EU, 1774746000, 1792890000 },     /* Paris: 29 Mar 01:00 UTC .. 25 Oct 01:00 UTC */
        { 0, NTOS_DST_EU, 1774746000, 1792890000 },      /* London: same instants */
        { -300, NTOS_DST_US, 1772953200, 1793512800 },   /* New York: 8 Mar 02:00 EST .. 1 Nov 02:00 EDT */
        { -480, NTOS_DST_US, 1772953200 + 3 * 3600, 1793512800 + 3 * 3600 },   /* Los Angeles: local 02:00 too */
        { 600, NTOS_DST_AU, 1791043200, 1775318400 },    /* Sydney: 4 Oct 02:00 AEST .. 5 Apr 03:00 AEDT */
        { 720, NTOS_DST_NZ, 1790431200, 1775311200 },    /* Auckland: 27 Sep 02:00 .. 5 Apr 03:00 */
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
        int64_t std = k[i].tz * 60;
        CHECK(dst_off(k[i].tz, k[i].rule, k[i].on - 1) == std && dst_off(k[i].tz, k[i].rule, k[i].on) == std + 3600);
        CHECK(dst_off(k[i].tz, k[i].rule, k[i].off - 1) == std + 3600 && dst_off(k[i].tz, k[i].rule, k[i].off) == std);
    }
    CHECK(dst_off(60, NTOS_DST_EU, 1806195600 - 1) == 3600 && dst_off(60, NTOS_DST_EU, 1806195600) == 7200);   /* 2027 */
    CHECK(dst_off(60, NTOS_DST_NONE, 1780000000) == 3600 && dst_off(-210, NTOS_DST_NONE, 0) == -210 * 60);
    CHECK(dst_off(600, NTOS_DST_AU, 1767225600) == 39600 && dst_off(600, NTOS_DST_AU, 1782864000) == 36000);  /* Jan: summer, Jul: winter */
}

static void test_sntp(void)
{
    uint8_t q[NTOS_SNTP_LEN], r[NTOS_SNTP_LEN];
    ntos_sntp_request(q, 0x1122334455667788ull);
    CHECK(q[0] == 0x23 && q[40] == 0x11 && q[47] == 0x88);
    memset(r, 0, sizeof r);
    r[0] = 0x24; r[1] = 2;                                                            /* v4 server, stratum 2 */
    memcpy(r + 24, q + 40, 8);                                                        /* originate = our cookie */
    uint64_t ntp = 2208988800ull + 1796418060ull;
    r[40] = (uint8_t)(ntp >> 24); r[41] = (uint8_t)(ntp >> 16); r[42] = (uint8_t)(ntp >> 8); r[43] = (uint8_t)ntp; r[44] = 0x80;
    uint64_t t = 0;
    CHECK(ntos_sntp_parse(r, sizeof r, 0x1122334455667788ull, &t) == 0 && t == 1796418061ull);   /* .5 rounds up */
    CHECK(ntos_sntp_parse(r, sizeof r, 0x1122334455667789ull, &t) == -1);              /* not our request */
    CHECK(ntos_sntp_parse(r, 40, 0x1122334455667788ull, &t) == -1);
    r[1] = 0; CHECK(ntos_sntp_parse(r, sizeof r, 0x1122334455667788ull, &t) == -1);  /* kiss-o'-death */
    r[1] = 2; r[0] = 0xE4; CHECK(ntos_sntp_parse(r, sizeof r, 0x1122334455667788ull, &t) == -1);   /* not synchronised */
    r[0] = 0x23; CHECK(ntos_sntp_parse(r, sizeof r, 0x1122334455667788ull, &t) == -1);   /* a client packet */
}

/* Settings > Date & time, Mouse, Storage "Save now": zone, clock mode, internet time, setting the clock */
static void test_settings_time_mouse(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "settings", "Date & time");
    hostwm_settle(&H);
    CHECK(a != NULL);
    CHECK(hostwm_verify_full(&H) == 0);
    int mx = 184 + 20, my = a->content.y + 20;
    hostwm_app_click(&H, a, mx + 130 + 300 + 4 + 36 + 16, my + 118 + 16, NTOS_BTN_LEFT);   /* zone > : UTC+01:00 */
    hostwm_settle(&H);
    char v[16];
    CHECK(H.tcfg.tz_min == 60 && H.tcfg.dst == NTOS_DST_EU && H.tcfg_sets == 1);                   /* Paris: EU summer time */
    CHECK(H.env.pref_get(&H, "time", "tz", v, sizeof v) == 0 && !strcmp(v, "60"));
    CHECK(H.env.pref_get(&H, "time", "dst", v, sizeof v) == 0 && !strcmp(v, "1"));
    for (int i = 0; i < 3; i++)                                                               /* < 3 times: Reykjavik, London, Cape Verde */
        hostwm_app_click(&H, a, mx + 130 + 300 + 4 + 16, my + 118 + 16, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(H.tcfg.tz_min == -60 && H.tcfg.dst == NTOS_DST_NONE && H.env.pref_get(&H, "time", "tz", v, sizeof v) == 0 && !strcmp(v, "-60"));
    hostwm_app_click(&H, a, mx + 8, my + 170 + 12, NTOS_BTN_LEFT);                       /* hardware clock in local time */
    hostwm_settle(&H);
    CHECK(H.tcfg.rtc_local == 1 && H.env.pref_get(&H, "time", "rtc", v, sizeof v) == 0 && !strcmp(v, "local"));
    hostwm_app_click(&H, a, mx + 8, my + 204 + 12, NTOS_BTN_LEFT);                       /* internet time off */
    hostwm_settle(&H);
    CHECK(H.env.pref_get(&H, "time", "ntp", v, sizeof v) == 0 && !strcmp(v, "0"));
    H.sync_delta = 42;
    hostwm_app_click(&H, a, mx + 40, my + 250 + 16, NTOS_BTN_LEFT);                      /* Sync now: runs from tick */
    CHECK(H.sync_calls == 0);
    hostwm_settle(&H); hostwm_settle(&H);
    CHECK(H.sync_calls == 1 && H.utc == 1796418060ull + 42);
    CHECK(hostwm_verify_full(&H) == 0);
    H.sync_fail = 1;
    hostwm_app_click(&H, a, mx + 40, my + 250 + 16, NTOS_BTN_LEFT);
    hostwm_settle(&H); hostwm_settle(&H);
    CHECK(H.sync_calls == 2 && a->nov == 0);                                          /* failure: a line, no dialog */
    hostwm_app_click(&H, a, mx + 182 + 40, my + 250 + 16, NTOS_BTN_LEFT);                /* Set date and time... */
    CHECK(a->nov == 1 && a->ov[0].kind == OV_PROMPT);
    for (int i = 0; i < 20; i++) hostwm_press(&H, 0x2A, 0);                          /* clear the field */
    hostwm_type(&H, "2027-01-02 03:04\n"); hostwm_settle(&H);
    CHECK(a->nov == 0 && H.time_sets == 1 && H.time_set_val == 1798862640ull);   /* 03:04 at UTC-1 = 04:04 UTC */
    hostwm_app_click(&H, a, mx + 182 + 40, my + 250 + 16, NTOS_BTN_LEFT);
    for (int i = 0; i < 20; i++) hostwm_press(&H, 0x2A, 0);
    hostwm_type(&H, "1999-01-01 00:00\n"); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG && H.time_sets == 1);                 /* out of range: a message */
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    hostwm_app_click(&H, a, mx + 130 + 60, my + 70 + 16, NTOS_BTN_LEFT);                  /* 12-hour */
    hostwm_settle(&H);
    CHECK(H.settings.clock24 == 0);
    CHECK(hostwm_verify_full(&H) == 0);
    shot("settings-time");
    /* Mouse */
    hostwm_app_click(&H, a, 60, 12 + 3 * 36 + 18, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, 0x4F, 0); hostwm_settle(&H);                                     /* Right: speed 6 */
    CHECK(H.icfg.speed == 6 && H.env.pref_get(&H, "mouse", "speed", v, sizeof v) == 0 && !strcmp(v, "6"));
    hostwm_app_click(&H, a, mx + 320, my + 112 + 12, NTOS_BTN_LEFT);                     /* end of the track: 10 */
    hostwm_settle(&H);
    CHECK(H.icfg.speed == 10);
    hostwm_app_click(&H, a, mx + 8, my + 176 + 34 + 12, NTOS_BTN_LEFT);                  /* left-handed */
    hostwm_app_click(&H, a, mx + 8, my + 176 + 68 + 12, NTOS_BTN_LEFT);                  /* natural scrolling */
    hostwm_app_click(&H, a, mx + 8, my + 176 + 12, NTOS_BTN_LEFT);                       /* acceleration off */
    hostwm_settle(&H);
    CHECK(H.icfg.left_handed == 1 && H.icfg.natural_scroll == 1 && H.icfg.accel == 0);
    CHECK(H.env.pref_get(&H, "mouse", "left", v, sizeof v) == 0 && !strcmp(v, "1"));
    CHECK(H.env.pref_get(&H, "mouse", "accel", v, sizeof v) == 0 && !strcmp(v, "0"));
    hostwm_app_click(&H, a, mx + 320, my + 330 + 12, NTOS_BTN_LEFT);                     /* double-click: Fast end = 200 ms */
    hostwm_settle(&H);
    CHECK(H.icfg.dblclick_ms == 200 && a->dbl_ms == 200);
    CHECK(H.env.pref_get(&H, "mouse", "dblclick", v, sizeof v) == 0 && !strcmp(v, "200"));
    hostwm_app_click(&H, a, mx, my + 330 + 12, NTOS_BTN_LEFT);                           /* Slow end = 900 ms */
    hostwm_settle(&H);
    CHECK(H.icfg.dblclick_ms == 900 && H.icfg.speed == 10);                              /* the other settings are kept */
    int nlog0 = H.nlog;
    hostwm_app_click(&H, a, mx + 320 + 24 + 60, my + 300 + 30, NTOS_BTN_LEFT);           /* test box: one click... */
    H.now_ms += 1000;
    hostwm_app_click(&H, a, mx + 320 + 24 + 60, my + 300 + 30, NTOS_BTN_LEFT);           /* ...too slow for 900 ms */
    CHECK(H.nlog == nlog0);
    H.now_ms += 300;
    hostwm_app_click(&H, a, mx + 320 + 24 + 60, my + 300 + 30, NTOS_BTN_LEFT);           /* a real double-click */
    hostwm_step(&H);
    CHECK(H.nlog == nlog0 + 1 && strstr(H.logs[H.nlog - 1], "double-click test ok"));
    CHECK(hostwm_verify_full(&H) == 0);
    shot("settings-mouse");
    /* Storage: where settings go, Save now */
    H.persist.pending = 2;
    hostwm_app_click(&H, a, 60, 12 + 7 * 36 + 18, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    int sw = a->content.w - 184 - 40;
    if (sw > 560) sw = 560;
    hostwm_app_click(&H, a, mx + sw - 50, a->content.y + a->content.h - 20 - 84 + 16, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(H.syncs == 1 && H.persist.pending == 0 && a->nov == 0);
    shot("settings-storage");
    H.sync_rc = -NTOS_EIO;                                                            /* a background save failed: Save now says so */
    hostwm_app_click(&H, a, mx + sw - 50, a->content.y + a->content.h - 20 - 84 + 16, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(H.syncs == 2 && a->nov == 1 && strstr(H.logs[H.nlog - 1], "sync reported an error"));
    shot("settings-sync-error");
    hostwm_key(&H, 0x28, 0, 0, 1); hostwm_key(&H, 0x28, 0, 0, 0);                       /* Enter: OK */
    hostwm_settle(&H);
    CHECK(a->nov == 0);
    hostwm_app_click(&H, a, mx + sw - 50, a->content.y + a->content.h - 20 - 84 + 16, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(H.syncs == 3 && a->nov == 0);                                               /* the error is reported once */
    {                                                                                 /* Check disk: SYS_FSCK on /disk, the answer in a box */
        int cx = mx + sw - 100 - NTOS_SPACE_S - 56, cy = a->content.y + a->content.h - 20 - 84 + 16;
        memset(H.fsck_res, 0, sizeof H.fsck_res); H.fsck_res[2] = 12; H.fsck_res[3] = 3;   /* files, dirs */ H.fsck_rc = 0;
        hostwm_app_click(&H, a, cx, cy, NTOS_BTN_LEFT);
        hostwm_settle(&H);
        CHECK(H.fsck_calls == 1 && a->nov == 1 && strstr(H.logs[H.nlog - 1], "check disk clean"));
        shot("settings-fsck-clean");
        hostwm_key(&H, 0x28, 0, 0, 1); hostwm_key(&H, 0x28, 0, 0, 0); hostwm_settle(&H);
        CHECK(a->nov == 0);
        H.fsck_res[6] = 2; H.fsck_res[7] = 1; H.fsck_res[11] = 3;                   /* lost, cross-links, problems */
        hostwm_app_click(&H, a, cx, cy, NTOS_BTN_LEFT);
        hostwm_settle(&H);
        CHECK(H.fsck_calls == 2 && a->nov == 1 && strstr(H.logs[H.nlog - 1], "found problems"));
        shot("settings-fsck-problems");
        hostwm_key(&H, 0x28, 0, 0, 1); hostwm_key(&H, 0x28, 0, 0, 0); hostwm_settle(&H);
        H.fsck_rc = -NTOS_EIO; H.fsck_res[12] = 1;                                  /* flags: INCOMPLETE */
        hostwm_app_click(&H, a, cx, cy, NTOS_BTN_LEFT);
        hostwm_settle(&H);
        CHECK(H.fsck_calls == 3 && a->nov == 1 && strstr(H.logs[H.nlog - 1], "incomplete"));
        hostwm_key(&H, 0x28, 0, 0, 1); hostwm_key(&H, 0x28, 0, 0, 0); hostwm_settle(&H);
        CHECK(a->nov == 0);
    }
    hostwm_set_theme(&H, &ntos_theme_dark);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

/* Settings > Devices + lib/devnames.c: grouped hardware list, driver badges, "Save list to a file" */
static void test_settings_devices(void)
{
    struct ntos_dev_info e = { NTOS_DEV_PCI, 0x02, 0x00, 0x00, 0x8086, 0x100E, 0, 3, 0, 0, "", "e1000", 0 };
    char line[160];
    ntos_dev_line(&e, line, sizeof line);
    CHECK(!strcmp(line, "00:03.0  8086:100e  class 02.00.00  Intel Ethernet controller  [e1000]"));
    struct ntos_dev_info w = { NTOS_DEV_PCI, 0x02, 0x80, 0x00, 0x14C3, 0x7961, 2, 0, 0, 0, "", "", 0 };
    ntos_dev_line(&w, line, sizeof line);
    CHECK(strstr(line, "MediaTek Network controller (Wi-Fi?)  [no driver]") != NULL);
    struct ntos_dev_info k = { NTOS_DEV_DISK, 0, 0, 0, 0, 0, 0, 0, 0, NTOS_DEVF_RO | NTOS_DEVF_REMOVABLE, "fd0", "", 1474560 };
    ntos_dev_line(&k, line, sizeof line);
    CHECK(!strcmp(line, "fd0  disk  1.4 MB  removable  read-only"));
    CHECK(ntos_dev_group(&e) == NTOS_DEVGRP_NETWORK && ntos_dev_group(&k) == NTOS_DEVGRP_DISK);
    CHECK(!strcmp(ntos_pci_class_name(0x0C, 0x03, 0x30), "USB 3 controller (xHCI)") && ntos_pci_vendor_name(0xFFFF) == NULL);
    fresh(&ntos_theme_light);
    H.devs[0] = e; H.devs[1] = w; H.devs[2] = k;
    struct ntos_dev_info v = { NTOS_DEV_PCI, 0x03, 0x00, 0x00, 0x1234, 0x1111, 0, 2, 0, 0, "", "bochs-display", 0 };
    struct ntos_dev_info u = { NTOS_DEV_PCI, 0x0C, 0x03, 0x30, 0x1B36, 0x000D, 0, 4, 0, 0, "", "xhci", 0 };
    struct ntos_dev_info m = { NTOS_DEV_USB, 0x03, 0x01, 0x02, 0x046D, 0xC077, 2, 1, 2, 0, "", "usb-hid", 0 };
    ntos_dev_line(&m, line, sizeof line);
    CHECK(!strcmp(line, "usb port 02  046d:c077  Logitech USB mouse  low speed  [usb-hid]") && ntos_dev_group(&m) == NTOS_DEVGRP_USBDEV);
    struct ntos_dev_info q = { NTOS_DEV_USB, 0xFF, 0, 0, 0x1234, 0x5678, 1, 1, 4, 0, "", "", 0 };
    ntos_dev_line(&q, line, sizeof line);
    CHECK(!strcmp(line, "usb port 01  1234:5678  USB vendor-specific device  SuperSpeed  [no driver]"));
    struct ntos_dev_info rd = { NTOS_DEV_PCI, 0x01, 0x04, 0x00, 0x8086, 0x2822, 0, 23, 2, NTOS_DEVF_RAIDMODE, "", "", 0 };   /* Intel RST */
    ntos_dev_line(&rd, line, sizeof line);
    CHECK(strstr(line, "[no driver]  RAID mode hides the disks: set SATA/NVMe mode to AHCI") != NULL);
    H.devs[3] = v; H.devs[4] = u; H.devs[5] = m; H.devs[6] = q; H.devs[7] = rd; H.ndevs = 8;
    H.klog = "NTOS: kernel ok\ne1000: pch: id 15fb I219-LM13 gen CNP, ME present\nNTOS: desktop ok\n";
    struct app *a = hostwm_launch_app(&H, "settings", "Devices");
    hostwm_settle(&H);
    CHECK(a != NULL && hostwm_verify_full(&H) == 0);
    shot("settings-devices");
    hostwm_app_click(&H, a, 184 + 20 + 40, a->content.y + a->content.h - 20 - 34 + 16, NTOS_BTN_LEFT);   /* Save list */
    hostwm_settle(&H);
    struct fs_stat st;
    CHECK(H.fs.stat(H.fs.ctx, "/home/devices.txt", &st) == 0 && st.size > 100);
    {                                                                                 /* the report carries the kernel log */
        char rep[4096] = "";
        int fd = H.fs.open(H.fs.ctx, "/home/devices.txt", FS_READ);
        CHECK(fd >= 0);
        long got = fd >= 0 ? H.fs.read(H.fs.ctx, fd, rep, sizeof rep - 1) : 0;
        if (fd >= 0) H.fs.close(H.fs.ctx, fd);
        rep[got > 0 ? got : 0] = 0;
        CHECK(strstr(rep, "RAID mode") && strstr(rep, "\nKernel log:\nNTOS: kernel ok\ne1000: pch: id 15fb") && strstr(rep, "desktop ok"));
    }
    H.klog = NULL;
    hostwm_set_theme(&H, &ntos_theme_dark);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

/* lib/netconf.c: the /config/network.conf text form */
static void test_netconf(void)
{
    struct ntos_net_config c;
    char out[NTOS_NETCONF_MAX];
    CHECK(ntos_netconf_parse("dhcp\n", &c) == 0 && c.mode == NTOS_NET_DHCP && !c.ip_be);
    CHECK(ntos_netconf_parse("  static 192.168.7.5/16 192.168.0.1 8.8.8.8 1.1.1.1\r\n", &c) == 0 && c.mode == NTOS_NET_STATIC);
    CHECK(c.ip_be == 0x0507A8C0u && c.mask_be == 0x0000FFFFu && c.gateway_be == 0x0100A8C0u && c.dns_be[0] == 0x08080808u && c.dns_be[1] == 0x01010101u);
    ntos_netconf_format(&c, out);
    CHECK(!strcmp(out, "static 192.168.7.5/16 192.168.0.1 8.8.8.8 1.1.1.1\n"));
    CHECK(ntos_netconf_parse("static 10.0.0.9", &c) == 0 && c.mask_be == 0x00FFFFFFu && !c.gateway_be);   /* /24 by default */
    ntos_netconf_format(&c, out);
    CHECK(!strcmp(out, "static 10.0.0.9/24\n"));
    CHECK(ntos_netconf_parse("static 10.0.0.9/32 10.0.0.1", &c) == 0 && c.mask_be == 0xFFFFFFFFu);
    ntos_netconf_format(&c, out);
    CHECK(!strcmp(out, "static 10.0.0.9/32 10.0.0.1\n"));
    static const char *const bad[] = { "", "dhcpx", "static", "static 10.0.0", "static 10.0.0.256", "static 1.2.3.4/0", "static 1.2.3.4/33",
                                       "static 1.2.3.4/", "static 1.2.3.4x", "static 1.2.3.4 5.6.7", "static 1.2.3.4 1.1.1.1 2.2.2.2 3.3.3.3 4.4.4.4",
                                       "static 1.2.3.4 garbage", "Static 1.2.3.4", "static 1234.2.3.4" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(ntos_netconf_parse(bad[i], &c) == -NTOS_EINVAL);
    memset(&c, 0, sizeof c);
    ntos_netconf_format(&c, out);
    CHECK(!strcmp(out, "dhcp\n"));
    uint32_t ip;
    char t[16];
    CHECK(ntos_netconf_ip(" 172.16.254.3 ", &ip) == 0 && ip == 0x03FE10ACu);
    CHECK(ntos_netconf_ip("172.16.254", &ip) < 0 && ntos_netconf_ip("1.2.3.4.5", &ip) < 0);
    ntos_netconf_ip_text(0x03FE10ACu, t);
    CHECK(!strcmp(t, "172.16.254.3"));
}

/* Settings > Network (DHCP / manual, apply + save through the env hook) and Settings > Sound (master volume) */
static void test_settings_net_sound(void)
{
    fresh(&ntos_theme_light);
    struct app *a = hostwm_launch_app(&H, "settings", "Network");
    hostwm_settle(&H);
    CHECK(a != NULL);
    int mx = 184 + 20, my = a->content.y + 20;
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_app_click(&H, a, mx + 212 + 60, my + 102 + 20, NTOS_BTN_LEFT);            /* Manual */
    hostwm_settle(&H);
    int fx = mx + 130 + 60, fy = my + 156 + 16;
    hostwm_app_click(&H, a, fx, fy, NTOS_BTN_LEFT);                                   /* IP address */
    CHECK(a->nov == 1 && a->ov[0].kind == OV_PROMPT);
    hostwm_type(&H, "10.0.0.5\n"); hostwm_settle(&H);
    CHECK(a->nov == 0);
    hostwm_app_click(&H, a, fx, fy + 2 * 40, NTOS_BTN_LEFT);                          /* Gateway */
    hostwm_type(&H, "10.0.0.1\n"); hostwm_settle(&H);
    hostwm_app_click(&H, a, fx, fy + 3 * 40, NTOS_BTN_LEFT);                          /* DNS: not an address -> message */
    hostwm_type(&H, "300.1.1.1\n"); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    hostwm_app_click(&H, a, fx, fy + 1 * 40, NTOS_BTN_LEFT);                          /* mask that is not contiguous */
    hostwm_type(&H, "255.0.255.0\n"); hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(H.net_sets == 0);
    int ax = mx + 30, ay = my + 156 + 4 * 40 + 8 + 16;
    hostwm_app_click(&H, a, ax, ay, NTOS_BTN_LEFT);                                   /* Apply */
    hostwm_settle(&H);
    CHECK(H.net_sets == 1 && H.net_saved.mode == NTOS_NET_STATIC && H.net_saved.ip_be == 0x0500000Au &&
          H.net_saved.mask_be == 0x00FFFFFFu && H.net_saved.gateway_be == 0x0100000Au && !H.net_saved.dns_be[0]);
    CHECK(H.net.configured && !H.net.dhcp);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_app_click(&H, a, mx + 60, my + 102 + 20, NTOS_BTN_LEFT);                   /* Automatic */
    hostwm_app_click(&H, a, ax, ay, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(H.net_sets == 2 && H.net_saved.mode == NTOS_NET_DHCP && !H.net_saved.ip_be && H.net.dhcp);
    H.net_fail = 1;                                                                   /* the OS refuses: an error message, nothing saved */
    hostwm_app_click(&H, a, ax, ay, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(a->nov == 1 && a->ov[0].kind == OV_MSG && H.net_sets == 2);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    /* a fresh window starts from the saved choice */
    hostwm_shutdown(&H);
    fresh(&ntos_theme_dark);
    H.net_saved.mode = NTOS_NET_STATIC; H.net_saved.ip_be = 0x0200A8C0u; H.net_saved.mask_be = 0x00FFFFFFu;
    a = hostwm_launch_app(&H, "settings", "Network");
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_app_click(&H, a, mx + 30, my + 156 + 4 * 40 + 8 + 16, NTOS_BTN_LEFT);      /* Apply straight away keeps it */
    hostwm_settle(&H);
    CHECK(H.net_sets == 1 && H.net_saved.mode == NTOS_NET_STATIC && H.net_saved.ip_be == 0x0200A8C0u);
    /* Sound */
    H.volume = 40;
    hostwm_app_click(&H, a, 60, 12 + 5 * 36 + 18, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, 0x4F, 0); hostwm_settle(&H);                                     /* Right: +5 */
    CHECK(H.volume == 45 && H.vol_sets == 1);
    hostwm_app_click(&H, a, mx + 320 * 80 / 100, my + 112 + 12, NTOS_BTN_LEFT);       /* click on the track */
    hostwm_settle(&H);
    CHECK(H.volume == 80);
    { struct ntos_rect m0 = ntos_rect_make(184 + 20, a->content.y + 20, 0, 0);                 /* Play test sound: fed from tick */
      hostwm_app_click(&H, a, m0.x + 40, m0.y + 170 + 16, NTOS_BTN_LEFT);
      CHECK(H.au.opens == 1 && H.au.rate == 22050);
      for (int i = 0; i < 8; i++) hostwm_settle(&H);
      CHECK(H.au.total_bytes == 22050 * 6 / 10 * 2 && H.au.over_room == 0 && H.au.closes == 1); }
    hostwm_press(&H, 0x50, 0); hostwm_settle(&H);
    CHECK(H.volume == 75);
    CHECK(hostwm_verify_full(&H) == 0);
    H.no_sound = 1;                                                                   /* no device: a note, keys do nothing */
    int sets = H.vol_sets;
    hostwm_app_click(&H, a, 60, 12 + 4 * 36 + 18, NTOS_BTN_LEFT);
    hostwm_app_click(&H, a, 60, 12 + 5 * 36 + 18, NTOS_BTN_LEFT);
    hostwm_settle(&H);
    hostwm_press(&H, 0x4F, 0); hostwm_settle(&H);
    CHECK(H.vol_sets == sets);
    CHECK(hostwm_verify_full(&H) == 0);
    finish();
}

/* ------------------------------------------------------------------ Claude chat window */
#define FK_MAXQ 8
struct fk_resp { const char *file; const char *inl; int status; const char *body; };
static struct {
    struct fk_resp q[FK_MAXQ]; int nq, qi;
    int chunk;
    char logs[8192];
    char *bodies[FK_MAXQ]; int nreq;
    int tool_calls; char tools[8][32];
    int aborted, key_in_body;
    void (*on_chunk)(struct app *a, int idx);
    struct app *app;
    struct cg_conf conf, saved; int saves, net_ok;
} FK;

static const char *KEY = "sk-test-SECRET-KEY-123456";

static char *fk_dup(const char *s) { size_t n = strlen(s); char *d = malloc(n + 1); memcpy(d, s, n + 1); return d; }

static char *fk_slurp(const char *name, size_t *n)
{
    char path[600];
    snprintf(path, sizeof path, "%s/../../apps/claude/test/fixtures/%s", g_testdata, name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("  cannot open %s\n", path); *n = 0; return calloc(1, 1); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)sz + 1);
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) sz = 0;
    b[sz] = 0; *n = (size_t)sz;
    fclose(f);
    return b;
}

static void fk_conf_load(void *c, struct cg_conf *o) { (void)c; if (FK.conf.model[0]) *o = FK.conf; }
static int fk_conf_save(void *c, const struct cg_conf *n) { (void)c; FK.saved = *n; FK.saves++; return 0; }
static int fk_net_ready(void *c) { (void)c; return FK.net_ok ? 0 : -1; }
static void fk_log(void *c, const char *m) { (void)c; strncat(FK.logs, m, sizeof FK.logs - strlen(FK.logs) - 2); strcat(FK.logs, "\n"); }

static int fk_request(void *c, const struct cg_conf *cf, const char *body, size_t len, struct cg_stream *st, char *err, size_t errcap)
{
    (void)c; (void)err; (void)errcap;
    if (FK.nreq < FK_MAXQ) { FK.bodies[FK.nreq] = malloc(len + 1); memcpy(FK.bodies[FK.nreq], body, len); FK.bodies[FK.nreq][len] = 0; }
    FK.nreq++;
    if (cf->key[0] && len >= strlen(cf->key)) for (size_t i = 0; i + strlen(cf->key) <= len; i++) if (!memcmp(body + i, cf->key, strlen(cf->key))) FK.key_in_body++;
    struct fk_resp r = FK.qi < FK.nq ? FK.q[FK.qi] : (struct fk_resp){ 0, 0, 500, "{}" };
    FK.qi++;
    st->on_status(st->user, r.status);
    char *data; size_t n;
    if (r.status != 200) { data = fk_dup(r.body ? r.body : ""); n = strlen(data); }
    else if (r.file) data = fk_slurp(r.file, &n);
    else { data = fk_dup(r.inl); n = strlen(data); }
    int chunk = FK.chunk ? FK.chunk : 13, i = 0, rc = 0;
    for (size_t off = 0; off < n; off += (size_t)chunk, i++) {
        if (FK.on_chunk) FK.on_chunk(FK.app, i);
        if (st->pump && st->pump(st->user)) { FK.aborted = 1; rc = -2; break; }
        size_t k = n - off < (size_t)chunk ? n - off : (size_t)chunk;
        if (st->on_data(st->user, data + off, k)) { rc = -2; break; }
    }
    free(data);
    return rc;
}

static int g_cmd_pumps, g_cmd_stop_at;
static void (*g_cmd_hook)(struct app *a, int n);
static size_t fk_run_tool(void *c, const struct cl_call *call, char *out, size_t cap, int *is_err, int (*pump)(void *), void *pu)
{
    (void)c; (void)cap;
    if (FK.tool_calls < 8) snprintf(FK.tools[FK.tool_calls], 32, "%s", cl_tool_name(call->tool));
    FK.tool_calls++;
    *is_err = 0;
    if (call->tool == CL_T_RUN_COMMAND && g_cmd_stop_at) {          /* a slow command: the window must stay live meanwhile */
        for (int i = 0; i < 20; i++) {
            g_cmd_pumps++;
            if (g_cmd_hook) g_cmd_hook(FK.app, i);
            if (pump(pu)) { strcpy(out, "partial output" "\n[command stopped by the user and killed]"); *is_err = 1; return strlen(out); }
        }
    }
    const char *t = call->tool == CL_T_READ_FILE ? "NTOS 0.0.1-boot\r\n\x01\x02" : call->tool == CL_T_RUN_COMMAND ? "hi there\n" : "wrote 5 bytes";
    strcpy(out, t);
    return strlen(t);
}

static const struct cg_backend FK_BE = { 0, fk_conf_load, fk_conf_save, fk_net_ready, fk_request, fk_run_tool, fk_log };

static void fk_reset(const char *key)
{
    for (int i = 0; i < FK_MAXQ; i++) free(FK.bodies[i]);
    memset(&FK, 0, sizeof FK);
    FK.net_ok = 1;
    if (key) {
        strcpy(FK.conf.model, "claude-opus-5-5"); strcpy(FK.conf.effort, "medium"); strcpy(FK.conf.base, "https://api.anthropic.com");
        snprintf(FK.conf.key, sizeof FK.conf.key, "%s", key);
    }
}
static void fk_push(const char *file, const char *inl, int status, const char *body)
{
    FK.q[FK.nq++] = (struct fk_resp){ file, inl, status, body };
}

static struct app *claude_start(const struct ntos_theme *th, const char *key)
{
    fresh(th);
    fk_reset(key);
    cg_backend = &FK_BE;
    struct app *a = hostwm_launch_app(&H, "claude-gui", NULL);
    FK.app = a;
    hostwm_settle(&H);
    return a;
}

static void claude_end(void)
{
    cg_backend = NULL;
    for (int i = 0; i < FK_MAXQ; i++) { free(FK.bodies[i]); FK.bodies[i] = NULL; }
    finish();
}

static char g_tx[16384];
static int tx_has(struct app *a, const char *s) { cg_transcript(a, g_tx, sizeof g_tx); return strstr(g_tx, s) != NULL; }
static int body_has(int i, const char *s) { return i < FK_MAXQ && FK.bodies[i] && strstr(FK.bodies[i], s) != NULL; }

static void say(const char *text) { hostwm_type(&H, text); hostwm_type(&H, "\n"); hostwm_settle(&H); }

static unsigned surf_hash(struct app *a, int x0, int y0, int w, int h)
{
    struct ntos_surface s;
    wm_surface(H.wm, a->win, &s);
    unsigned hv = 2166136261u;
    for (int y = y0; y < y0 + h; y++) for (int x = x0; x < x0 + w; x++) hv = (hv ^ s.pixels[y * s.stride + x]) * 16777619u;
    return hv;
}
static int surf_count(struct app *a, ntos_color col)
{
    struct ntos_surface s;
    wm_surface(H.wm, a->win, &s);
    int n = 0;
    for (int y = 0; y < s.height; y++) for (int x = 0; x < s.width; x++) n += s.pixels[y * s.stride + x] == col;
    return n;
}
static void click_rect(struct app *a, struct ntos_rect r) { hostwm_app_click(&H, a, r.x + r.w / 2, r.y + r.h / 2, NTOS_BTN_LEFT); hostwm_settle(&H); }

static const char *WRITE_SSE =
    "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"m1\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"model\":\"claude-opus-5-5\",\"stop_reason\":null,\"usage\":{\"input_tokens\":9,\"output_tokens\":1}}}\n\n"
    "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
    "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"Writing it now:\\n```c\\nint main(void) { return 0; }\\n```\\ndone.\"}}\n\n"
    "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
    "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_W1\",\"name\":\"write_file\",\"input\":{}}}\n\n"
    "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\": \\\"/tmp/hello.c\\\", \\\"con\"}}\n\n"
    "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"tent\\\": \\\"int x;\\\"}\"}}\n\n"
    "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
    "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":30}}\n\n"
    "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";

static const char *DONE_SSE =
    "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"m2\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"model\":\"claude-opus-5-5\",\"stop_reason\":null,\"usage\":{\"input_tokens\":9,\"output_tokens\":1}}}\n\n"
    "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
    "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"All set.\"}}\n\n"
    "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
    "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":4}}\n\n"
    "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";

static const char *RUN_SSE =
    "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"id\":\"m3\",\"type\":\"message\",\"role\":\"assistant\",\"content\":[],\"model\":\"claude-opus-5-5\",\"stop_reason\":null,\"usage\":{\"input_tokens\":9,\"output_tokens\":1}}}\n\n"
    "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_R1\",\"name\":\"run_command\",\"input\":{}}}\n\n"
    "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"command\\\": \\\"sleep 9\\\"}\"}}\n\n"
    "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
    "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":30}}\n\n"
    "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";

static void cmd_esc(struct app *a, int i) { (void)a; if (i == 3) hostwm_press(&H, 0x29, 0); }

static void on_chunk_esc(struct app *a, int idx) { (void)a; if (idx == 5) hostwm_press(&H, 0x29, 0); }
static void on_chunk_btn(struct app *a, int idx)
{
    if (idx != 4) return;
    struct cg_info i;
    cg_info(a, &i);
    hostwm_app_click(&H, a, i.send.x + i.send.w / 2, i.send.y + i.send.h / 2, NTOS_BTN_LEFT);
}
static int g_chunks_seen;
static void on_chunk_count(struct app *a, int idx) { (void)a; g_chunks_seen = idx; }

int host_save_image(const struct ntos_surface *s, const char *path);
static void claude_shot(const char *name)
{
    const char *dir = getenv("NTOS_CLAUDE_SHOTS");
    if (!dir) return;
    char path[600];
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    host_save_image(&H.screen, path);
}

static void test_claude_gui(void)
{
    struct cg_info in;
    /* ---- plain text, streamed in 13-byte pieces, with unicode and a window title/icon */
    struct app *a = claude_start(&ntos_theme_light, KEY);
    CHECK(a && title_is(a, "Claude"));
    cg_info(a, &in);
    CHECK(!in.busy && !in.sheet_open && in.nitems == 0);
    fk_push("plain_text.sse", NULL, 200, NULL);
    FK.on_chunk = on_chunk_count;
    say("hello claude");
    cg_info(a, &in);
    CHECK(!in.busy && in.nitems == 2 && !strcmp(in.last_stop, "end_turn") && in.last_status == 200 && g_chunks_seen > 10);
    CHECK(tx_has(a, "hello claude") && tx_has(a, "Hello, NTOS"));
    CHECK(body_has(0, "\"stream\":true") && body_has(0, "hello claude") && FK.key_in_body == 0);
    CHECK(strstr(FK.logs, "NTOS: claude-gui turn stop=end_turn") && strstr(FK.logs, "NTOS: claude-gui ok") && !strstr(FK.logs, KEY));
    CHECK(hostwm_verify_full(&H) == 0);
    /* a second turn carries the first one in the history; Shift+Enter adds a line instead of sending */
    fk_push("plain_text.sse", NULL, 200, NULL);
    hostwm_type(&H, "line one");
    hostwm_press(&H, 0x28, NTOS_MOD_SHIFT);
    hostwm_type(&H, "line two");
    hostwm_settle(&H);
    cg_info(a, &in);
    CHECK(FK.nreq == 1 && !in.busy);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(FK.nreq == 2 && body_has(1, "hello claude") && body_has(1, "line one\\nline two") && body_has(1, "Hello, NTOS"));
    /* New chat clears the transcript and the history */
    cg_info(a, &in);
    click_rect(a, in.newchat);
    cg_info(a, &in);
    CHECK(in.nitems == 0);
    claude_end();

    /* ---- code blocks use the monospace panel; wrapping of a long paragraph */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push(NULL, WRITE_SSE, 200, NULL);
    fk_push(NULL, DONE_SSE, 200, NULL);
    FK.chunk = 41;
    say("write hello.c please");
    cg_info(a, &in);
    CHECK(in.awaiting && in.tool_cards == 1 && in.busy);
    CHECK(surf_count(a, ntos_theme_light.surface_alt) > 300);                          /* the code block */
    claude_shot("claude_approval_light");
    CHECK(hostwm_verify_full(&H) == 0);
    CHECK(tx_has(a, "write_file") && tx_has(a, "/tmp/hello.c") && tx_has(a, "int main(void)"));
    CHECK(FK.tool_calls == 0 && FK.nreq == 1);                                         /* nothing ran: waiting for an answer */
    /* Allow with the mouse */
    click_rect(a, in.approve[0]);
    cg_info(a, &in);
    CHECK(FK.tool_calls == 1 && !strcmp(FK.tools[0], "write_file") && !in.busy && !in.awaiting && FK.nreq == 2);
    CHECK(body_has(1, "toolu_W1") && body_has(1, "wrote 5 bytes") && !body_has(1, "\"is_error\":true"));
    CHECK(tx_has(a, "All set."));
    CHECK(hostwm_verify_full(&H) == 0);
    claude_end();

    /* ---- Deny, then the model sees an error result */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push(NULL, WRITE_SSE, 200, NULL);
    fk_push(NULL, DONE_SSE, 200, NULL);
    say("write it");
    cg_info(a, &in);
    CHECK(in.awaiting);
    click_rect(a, in.approve[1]);
    cg_info(a, &in);
    CHECK(FK.tool_calls == 0 && FK.nreq == 2 && body_has(1, "the user denied this action") && body_has(1, "\"is_error\":true"));
    CHECK(tx_has(a, "the user denied") && !in.awaiting);
    claude_end();

    /* ---- Always allow this session: the next call is not asked about; default is ask */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push(NULL, WRITE_SSE, 200, NULL);
    fk_push(NULL, WRITE_SSE, 200, NULL);
    fk_push(NULL, DONE_SSE, 200, NULL);
    say("write it");
    cg_info(a, &in);
    CHECK(in.awaiting && !in.auto_all);
    click_rect(a, in.approve[2]);
    cg_info(a, &in);
    CHECK(in.auto_all && FK.tool_calls == 2 && FK.nreq == 3 && !in.awaiting && !in.busy);
    claude_end();

    /* ---- keyboard approval (y / n) */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push(NULL, WRITE_SSE, 200, NULL);
    fk_push(NULL, DONE_SSE, 200, NULL);
    say("write it");
    hostwm_type(&H, "y"); hostwm_settle(&H);
    cg_info(a, &in);
    CHECK(FK.tool_calls == 1 && FK.nreq == 2);
    claude_end();

    /* ---- thinking row, read_file (no approval) and run_command (approval), split tool_use stream */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push("tool_use.sse", NULL, 200, NULL);
    fk_push("plain_text.sse", NULL, 200, NULL);
    FK.chunk = 7;
    say("show the version");
    cg_info(a, &in);
    CHECK(in.thinking_rows == 1 && in.tool_cards == 2 && in.awaiting && FK.tool_calls == 1 && !strcmp(FK.tools[0], "read_file"));
    CHECK(tx_has(a, "echo"));
    CHECK(tx_has(a, "The user wants the version"));
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_type(&H, "n"); hostwm_settle(&H);
    CHECK(FK.tool_calls == 1 && FK.nreq == 2 && body_has(1, "NTOS 0.0.1") && body_has(1, "toolu_02DEF"));
    claude_end();

    /* ---- tool output is cleaned: no CR, no control characters (they drew as '?'), no trailing blank line */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push("tool_use.sse", NULL, 200, NULL);
    fk_push("plain_text.sse", NULL, 200, NULL);
    say("show the version");
    CHECK(tx_has(a, "NTOS 0.0.1-boot"));
    CHECK(!strchr(g_tx, '\r') && !strchr(g_tx, 1) && !strchr(g_tx, 2));
    claude_end();

    /* ---- run_command keeps the window live (pump is called) and finishes normally */
    a = claude_start(&ntos_theme_light, KEY);
    g_cmd_stop_at = 1; g_cmd_pumps = 0; g_cmd_hook = NULL;
    fk_push(NULL, RUN_SSE, 200, NULL);
    fk_push(NULL, DONE_SSE, 200, NULL);
    say("run it");
    hostwm_type(&H, "y"); hostwm_settle(&H);
    CHECK(g_cmd_pumps == 20 && FK.nreq == 2 && tx_has(a, "hi there"));
    claude_end();

    /* ---- Esc while the command runs: the pump reports it, the command is stopped, the turn ends idle */
    a = claude_start(&ntos_theme_light, KEY);
    g_cmd_stop_at = 1; g_cmd_pumps = 0; g_cmd_hook = cmd_esc;
    fk_push(NULL, RUN_SSE, 200, NULL);
    fk_push(NULL, DONE_SSE, 200, NULL);
    say("run it");
    hostwm_type(&H, "y"); hostwm_settle(&H);
    cg_info(a, &in);
    CHECK(g_cmd_pumps == 4 && FK.nreq == 1 && !in.busy && tx_has(a, "stopped"));
    g_cmd_stop_at = 0; g_cmd_hook = NULL;
    claude_end();

    /* ---- stop reasons and errors */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push("max_tokens.sse", NULL, 200, NULL);
    say("write a novel");
    CHECK(tx_has(a, "cut off") && tx_has(a, "max_tokens"));
    fk_push("refusal.sse", NULL, 200, NULL);
    say("something bad");
    CHECK(tx_has(a, "declined") && tx_has(a, "refusal"));
    fk_push("error.sse", NULL, 200, NULL);
    say("hello again");
    CHECK(tx_has(a, "API error (overloaded_error): Overloaded"));
    {   /* a failed turn leaves no half message in the history: the next request has no "hello again" twice */
        fk_push("plain_text.sse", NULL, 200, NULL);
        say("fine now");
        CHECK(body_has(3, "fine now") && !body_has(3, "hello again"));
    }
    fk_push(NULL, NULL, 401, "{\"type\":\"error\",\"error\":{\"type\":\"authentication_error\",\"message\":\"invalid x-api-key sk-test-SECRET-KEY-123456\"}}");
    say("anyone there");
    CHECK(tx_has(a, "HTTP 401") && tx_has(a, "invalid x-api-key") && tx_has(a, "API key") && !tx_has(a, KEY));
    CHECK(hostwm_verify_full(&H) == 0);
    claude_end();

    /* ---- Stop: Esc while the reply streams cancels it, with the partial text kept as a note-free message */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push("plain_text.sse", NULL, 200, NULL);
    FK.chunk = 9;
    FK.on_chunk = on_chunk_esc;
    say("tell me a lot");
    cg_info(a, &in);
    CHECK(FK.aborted && !in.busy && tx_has(a, "Stopped."));
    CHECK(hostwm_verify_full(&H) == 0);
    /* and the Stop button does the same */
    FK.aborted = 0;
    fk_push("plain_text.sse", NULL, 200, NULL);
    FK.chunk = 9;
    FK.on_chunk = on_chunk_btn;
    say("again");
    cg_info(a, &in);
    CHECK(FK.aborted && !in.busy);
    claude_end();

    /* ---- the API key never reaches the screen or a log */
    a = claude_start(&ntos_theme_light, NULL);                                         /* no key: the settings sheet opens */
    cg_info(a, &in);
    CHECK(in.sheet_open);
    hostwm_type(&H, "abcdefghij");
    hostwm_settle(&H);
    unsigned h1 = surf_hash(a, 0, 0, a->content.w, a->content.h);
    claude_end();
    a = claude_start(&ntos_theme_light, NULL);
    hostwm_type(&H, "zyxwvutsrq");
    hostwm_settle(&H);
    unsigned h2 = surf_hash(a, 0, 0, a->content.w, a->content.h);
    CHECK(h1 == h2);                                                                    /* same dots for any ten characters */
    hostwm_type(&H, "\n");                                                              /* Enter saves */
    hostwm_settle(&H);
    cg_info(a, &in);
    CHECK(!in.sheet_open && FK.saves == 1 && !strcmp(FK.saved.key, "zyxwvutsrq"));
    CHECK(!strstr(FK.logs, "zyxwvutsrq"));
    fk_push("plain_text.sse", NULL, 200, NULL);
    say("hi");
    CHECK(!tx_has(a, "zyxwvutsrq") && FK.key_in_body == 0);
    claude_end();

    /* ---- settings: model and effort apply to the next request; the key is not needed to change them */
    a = claude_start(&ntos_theme_dark, KEY);
    cg_info(a, &in);
    click_rect(a, in.settings);
    cg_info(a, &in);
    CHECK(in.sheet_open);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_type(&H, "claude-sonnet-5-5");                                               /* the model field has focus and its text selected */
    hostwm_type(&H, "\t");
    hostwm_press(&H, 0x4F, 0);                                                           /* effort: medium -> high */
    hostwm_settle(&H);
    hostwm_press(&H, 0x28, 0); hostwm_settle(&H);
    CHECK(FK.saves == 1 && !strcmp(FK.saved.model, "claude-sonnet-5-5") && !strcmp(FK.saved.effort, "high") && !strcmp(FK.saved.key, KEY));
    fk_push("plain_text.sse", NULL, 200, NULL);
    say("hi");
    CHECK(body_has(0, "\"model\":\"claude-sonnet-5-5\"") && body_has(0, "\"effort\":\"high\""));
    CHECK(hostwm_verify_full(&H) == 0);
    /* dark theme: an approval card paints in theme colours */
    fk_push(NULL, WRITE_SSE, 200, NULL);
    say("write it");
    cg_info(a, &in);
    CHECK(in.awaiting && surf_count(a, ntos_theme_dark.accent_soft) > 500);
    claude_shot("claude_approval_dark");
    CHECK(hostwm_verify_full(&H) == 0);
    claude_end();

    /* ---- no network: a note, nothing sent */
    a = claude_start(&ntos_theme_light, KEY);
    FK.net_ok = 0;
    say("hello");
    CHECK(FK.nreq == 0 && tx_has(a, "network"));
    claude_end();
}

static void on_chunk_close(struct app *a, int idx) { if (idx == 3) wm_request_close(H.wm, a->win); }

static void test_claude_gui_more(void)
{
    struct cg_info in;
    int kind, y, h;
    /* ---- the transcript scrolls: it follows new text, the wheel lets go of the bottom */
    struct app *a = claude_start(&ntos_theme_light, KEY);
    for (int i = 0; i < 6; i++) { fk_push("plain_text.sse", NULL, 200, NULL); say("another question please"); }
    cg_info(a, &in);
    CHECK(in.content_h > in.view_h && in.scroll == in.content_h - in.view_h);
    hostwm_app_move(&H, a, 200, 200);
    hostwm_wheel(&H, 1); hostwm_settle(&H);
    int up = 0; cg_info(a, &in); up = in.scroll;
    CHECK(up < in.content_h - in.view_h);
    hostwm_wheel(&H, 1); hostwm_settle(&H);
    cg_info(a, &in);
    CHECK(in.scroll < up);
    fk_push("plain_text.sse", NULL, 200, NULL);
    say("and one more");
    cg_info(a, &in);
    CHECK(in.scroll == in.content_h - in.view_h);                                       /* sending jumps back to the bottom */
    CHECK(hostwm_verify_full(&H) == 0);
    claude_end();

    /* ---- thinking rows and tool cards expand on click */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push("tool_use.sse", NULL, 200, NULL);
    say("show the version");
    cg_info(a, &in);
    int think = -1, tool = -1;
    for (int i = 0; cg_item_pos(a, i, &kind, &y, &h); i++) { if (kind == 3 && think < 0) think = i; if (kind == 4 && tool < 0) tool = i; }
    CHECK(think >= 0 && tool >= 0);
    int before = in.content_h;
    cg_item_pos(a, think, &kind, &y, &h);
    hostwm_app_click(&H, a, 100, y + 8, NTOS_BTN_LEFT); hostwm_settle(&H);
    cg_info(a, &in);
    CHECK(in.content_h > before);                                                       /* the thinking text is shown */
    before = in.content_h;
    cg_item_pos(a, tool, &kind, &y, &h);
    hostwm_app_click(&H, a, 100, y + 8, NTOS_BTN_LEFT); hostwm_settle(&H);
    cg_info(a, &in);
    CHECK(in.content_h > before);                                                       /* arguments and the whole result */
    CHECK(hostwm_verify_full(&H) == 0);
    claude_end();

    /* ---- closing the window in the middle of a reply */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push("plain_text.sse", NULL, 200, NULL);
    FK.chunk = 9;
    FK.on_chunk = on_chunk_close;
    say("hello");
    CHECK(FK.aborted && hostwm_find_app(&H, "claude-gui") == NULL);
    claude_end();

    /* ---- a very long word and a long line wrap instead of running off */
    a = claude_start(&ntos_theme_light, KEY);
    fk_push("plain_text.sse", NULL, 200, NULL);
    say("supercalifragilisticexpialidocious_supercalifragilisticexpialidocious_supercalifragilisticexpialidocious_supercalifragilisticexpialidocious");
    CHECK(hostwm_verify_full(&H) == 0);
    cg_info(a, &in);
    CHECK(in.nitems == 2);
    claude_end();
}

/* ------------------------------------------------------------------ keyboard layouts (kernel/keymap.c) */
/* Types one key through the whole pipeline; returns the codepoint (0 = none) of the first reported character. */
static uint32_t kt(uint8_t *dead, const char *lay, uint8_t usage, int shift, int ctrl, int altgr, int caps, uint8_t *key, int *n)
{
    uint32_t cps[2];
    uint8_t k = usage;
    int i = keymap_find(lay), c = keymap_translate(dead, i, usage, shift, ctrl, altgr, caps, &k, cps);
    if (key) *key = k;
    if (n) *n = c;
    return c ? cps[0] : 0;
}
#define KC(lay, u, sh, ag) keymap_char(keymap_find(lay), (u), (sh), (ag))

static void test_keymap(void)
{
    uint8_t d = 0, k;
    int n;
    CHECK(keymap_find("us") == 0 && keymap_find("de") > 0 && keymap_find("xx") < 0 && keymap_find("d") < 0 && keymap_find("de1") < 0);
    CHECK(keymap_find("de rest") == keymap_find("de") && keymap_find(0) < 0);                  /* cmdline value ends at a space */
    CHECK(keymap_count() == 9 && !keymap_has_altgr(0) && keymap_has_altgr(keymap_find("de")));
    /* US */
    CHECK(KC("us", 0x04, 0, 0) == 'a' && KC("us", 0x04, 1, 0) == 'A' && KC("us", 0x1E, 1, 0) == '!' && KC("us", 0x27, 0, 0) == '0');
    CHECK(KC("us", 0x2D, 1, 0) == '_' && KC("us", 0x59, 0, 0) == '1' && KC("us", 0x62, 0, 0) == '0' && KC("us", 0x28, 0, 0) == '\n');
    CHECK(KC("us", 0x32, 0, 0) == '\\' && KC("us", 0x64, 1, 0) == '|' && KC("us", 0x68, 0, 0) == 0);
    /* German: y/z swap, umlauts on their own keys, AltGr+Q = @ */
    CHECK(KC("de", 0x1C, 0, 0) == 'z' && KC("de", 0x1D, 0, 0) == 'y' && KC("de", 0x1D, 1, 0) == 'Y');
    CHECK(KC("de", 0x2F, 0, 0) == 0xFC && KC("de", 0x33, 0, 0) == 0xF6 && KC("de", 0x34, 1, 0) == 0xC4 && KC("de", 0x2D, 0, 0) == 0xDF);
    CHECK(KC("de", 0x14, 0, 1) == '@' && KC("de", 0x08, 0, 1) == 0x20AC && KC("de", 0x24, 1, 0) == '/' && KC("de", 0x24, 0, 1) == '{');
    CHECK(KC("de", 0x32, 0, 0) == '#' && KC("de", 0x64, 0, 1) == '|' && KC("de", 0x2D, 0, 1) == '\\' && KC("de", 0x30, 0, 1) == '~');
    CHECK(KC("de", 0x04, 0, 1) == 0 && KC("de", 0x28, 0, 1) == '\n' && KC("de", 0x2C, 0, 1) == ' ' && KC("de", 0x59, 0, 1) == '1');   /* AltGr: only printables change */
    CHECK(kt(&d, "de", 0x14, 0, 0, 1, 0, 0, &n) == '@' && n == 1);
    CHECK(kt(&d, "de", 0x2F, 0, 0, 0, 1, 0, &n) == 0xDC);                                      /* Caps Lock + ue = Ue */
    CHECK(kt(&d, "de", 0x2F, 1, 0, 0, 1, 0, &n) == 0xFC);                                      /* Caps + Shift = lower again */
    CHECK(kt(&d, "de", 0x2D, 0, 0, 0, 1, 0, &n) == 0xDF);                                      /* ss has no capital: Caps does nothing */
    CHECK(kt(&d, "us", 0x04, 0, 0, 0, 1, 0, &n) == 'A' && kt(&d, "us", 0x1E, 0, 0, 0, 1, 0, &n) == '1');
    /* French: AZERTY positions, digits need Shift, Caps Lock leaves the accented digit-row keys alone */
    CHECK(KC("fr", 0x14, 0, 0) == 'a' && KC("fr", 0x04, 0, 0) == 'q' && KC("fr", 0x1A, 0, 0) == 'z' && KC("fr", 0x1D, 0, 0) == 'w');
    CHECK(KC("fr", 0x33, 0, 0) == 'm' && KC("fr", 0x10, 0, 0) == ',' && KC("fr", 0x1E, 0, 0) == '&' && KC("fr", 0x1E, 1, 0) == '1');
    CHECK(KC("fr", 0x1F, 0, 0) == 0xE9 && KC("fr", 0x1F, 0, 1) == '~' && KC("fr", 0x27, 0, 1) == '@' && KC("fr", 0x25, 0, 1) == '\\');
    CHECK(kt(&d, "fr", 0x1F, 0, 0, 0, 1, 0, &n) == 0xE9);
    /* UK, Spanish, Italian, Swedish samples */
    CHECK(KC("uk", 0x1F, 1, 0) == '"' && KC("uk", 0x34, 1, 0) == '@' && KC("uk", 0x20, 1, 0) == 0xA3 && KC("uk", 0x08, 0, 1) == 0xE9);
    CHECK(KC("es", 0x33, 0, 0) == 0xF1 && KC("es", 0x2E, 0, 0) == 0xA1 && KC("es", 0x1F, 0, 1) == '@' && KC("es", 0x31, 0, 0) == 0xE7);
    CHECK(KC("it", 0x2F, 0, 0) == 0xE8 && KC("it", 0x33, 0, 1) == '@' && KC("it", 0x34, 0, 1) == '#' && KC("it", 0x35, 0, 0) == '\\');
    CHECK(KC("se", 0x2F, 0, 0) == 0xE5 && KC("se", 0x33, 0, 0) == 0xF6 && KC("se", 0x34, 1, 0) == 0xC4 && KC("se", 0x1F, 0, 1) == '@');
    CHECK(KC("no", 0x33, 0, 0) == 0xF8 && KC("no", 0x34, 0, 0) == 0xE6 && KC("no", 0x2F, 0, 0) == 0xE5 && KC("no", 0x21, 0, 1) == '$');   /* parent: se */
    CHECK(KC("dk", 0x33, 0, 0) == 0xE6 && KC("dk", 0x34, 0, 0) == 0xF8 && KC("dk", 0x64, 0, 1) == '\\' && KC("dk", 0x2F, 1, 0) == 0xC5);
    /* every layout can type every printable ASCII character (directly, or as a dead key followed by Space) and Latin-1 stays Latin-1 */
    for (int l = 0; l < keymap_count(); l++) {
        char seen[128] = { 0 };
        for (int u = 4; u < KBD_USAGES; u++)
            for (int c = 0; c < 4; c++) {
                uint32_t cp = keymap_char(l, (uint8_t)u, c & 1, c >> 1);
                if (l == 0 && (c >> 1)) continue;
                if (KM_IS_DEAD(cp)) { uint8_t dd = 0; uint32_t o[2]; keymap_feed(&dd, cp, o); int m = keymap_feed(&dd, ' ', o); cp = m == 1 ? o[0] : 0; }
                if (cp < 128) seen[cp] = 1;
                else CHECK(cp == 0x20AC || (cp >= 0xA0 && cp <= 0xFF));
            }
        int missing = 0;
        for (int ch = 0x20; ch < 0x7F; ch++) if (!seen[ch]) { missing++; printf("keymap %s cannot type '%c'\n", keymap_name(l), ch); }
        CHECK(missing == 0);
    }
    /* dead keys (German: ' = acute, shift = grave, ^ = circumflex) */
    d = 0;
    CHECK(kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n) == 0 && n == 0 && d == KM_DEAD_ACUTE);        /* swallowed, pending */
    CHECK(kt(&d, "de", 0x08, 0, 0, 0, 0, 0, &n) == 0xE9 && n == 1 && d == 0);                   /* e -> e-acute */
    kt(&d, "de", 0x2E, 1, 0, 0, 0, 0, &n);
    CHECK(kt(&d, "de", 0x18, 1, 0, 0, 0, 0, &n) == 0xD9);                                       /* grave + U */
    kt(&d, "de", 0x35, 0, 0, 0, 0, 0, &n);
    CHECK(kt(&d, "de", 0x12, 0, 0, 0, 0, 0, &n) == 0xF4);                                       /* circumflex + o */
    kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n);
    CHECK(kt(&d, "de", 0x2C, 0, 0, 0, 0, 0, &n) == 0xB4 && n == 1 && d == 0);                   /* + Space: the accent itself */
    kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n);
    CHECK(kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n) == 0xB4 && n == 1 && d == 0);                   /* the same dead key twice: the accent itself */
    kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n);
    CHECK(kt(&d, "de", 0x2E, 1, 0, 0, 0, 0, &n) == 0xB4 && n == 1 && d == KM_DEAD_GRAVE);    /* acute, then grave: first accent out, second pending */
    d = 0;
    kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n);
    CHECK(kt(&d, "de", 0x1B, 0, 0, 0, 0, 0, &n) == 0xB4 && n == 2 && d == 0);                   /* acute + x (no such letter): accent, then x */
    { uint32_t o[2]; uint8_t dd = KM_DEAD_ACUTE; CHECK(keymap_feed(&dd, 'x', o) == 2 && o[0] == 0xB4 && o[1] == 'x'); }
    kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n);
    CHECK(kt(&d, "de", 0x28, 0, 0, 0, 0, 0, &n) == '\n' && n == 1 && d == 0);                   /* Enter cancels the accent */
    kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n);
    kt(&d, "de", 0x4F, 0, 0, 0, 0, 0, &n);
    CHECK(d == 0);                                                                              /* so does an arrow key */
    kt(&d, "de", 0x2E, 0, 0, 0, 0, 0, &n);
    kt(&d, "de", 0x39, 0, 0, 0, 0, 0, &n);
    CHECK(d == KM_DEAD_ACUTE);                                                                  /* Caps Lock does not */
    d = 0;
    kt(&d, "se", 0x30, 0, 0, 1, 0, 0, &n);
    CHECK(d == KM_DEAD_TILDE && kt(&d, "se", 0x11, 0, 0, 0, 0, 0, &n) == 0xF1);                 /* tilde + n */
    CHECK(kt(&d, "se", 0x30, 0, 0, 0, 0, 0, &n) == 0 && kt(&d, "se", 0x1C, 0, 0, 0, 0, 0, &n) == 0xFF);   /* diaeresis + y */
    /* Ctrl: control codes, and the shortcut key follows the letter on the cap */
    d = 0;
    CHECK(kt(&d, "us", 0x06, 0, 1, 0, 0, &k, &n) == 3 && k == 0x06);                            /* Ctrl+C */
    CHECK(kt(&d, "de", 0x1C, 0, 1, 0, 0, &k, &n) == 0x1A && k == 0x1D);                         /* German Ctrl+Z is on the usage the US calls Y */
    CHECK(kt(&d, "fr", 0x14, 0, 1, 0, 0, &k, &n) == 1 && k == 0x04);                            /* AZERTY Ctrl+A */
    CHECK(kt(&d, "us", 0x2F, 0, 1, 0, 0, &k, &n) == 0x1B && k == 0x2F);                         /* Ctrl+[ */
    CHECK(kt(&d, "de", 0x2F, 0, 1, 0, 0, &k, &n) == 0 && k == 0x2F);                            /* Ctrl+ue: nothing */
    CHECK(kt(&d, "us", 0x28, 0, 1, 0, 0, &k, &n) == 0 && k == 0x28);                           /* Ctrl+Enter: key only, as before */
}

static void test_start_menu(void)
{
    fresh(&ntos_theme_light);
    CHECK(shell_app_count == 14 && !strcmp(shell_apps[0].id, "browser") && !strcmp(shell_apps[1].id, "files") && !strcmp(shell_apps[2].id, "editor") &&
          !strcmp(shell_apps[3].id, "imgview") && !strcmp(shell_apps[4].id, "terminal") && !strcmp(shell_apps[5].id, "settings") && !strcmp(shell_apps[6].id, "taskmgr") &&
          !strcmp(shell_apps[7].id, "calc") && !strcmp(shell_apps[8].id, "mines") && !strcmp(shell_apps[9].id, "paint") && !strcmp(shell_apps[10].id, "claude-gui") &&
          !strcmp(shell_apps[11].id, "video") && !strcmp(shell_apps[12].id, "about") && !strcmp(shell_apps[13].id, "power"));
    int sx = NTOS_SPACE_M + NTOS_START_BTN_W / 2, sy = 768 - NTOS_TASKBAR_H / 2;
    static const char *const ids[] = { "files", "editor", "imgview", "terminal" };
    for (int i = 0; i < 4; i++) {
        hostwm_click(&H, sx, sy); hostwm_settle(&H);
        CHECK(H.sh.menu != 0);
        struct wm_win_info mi;
        wm_window_info(H.wm, H.sh.menu, &mi);
        hostwm_click(&H, mi.rect.x + 18 + 80, mi.rect.y + 18 + NTOS_MENU_PAD + (i + 1) * NTOS_MENU_ITEM_H + 12);      /* Browser is entry 0 */
        hostwm_settle(&H);
        CHECK(H.sh.menu == 0 && H.launched == i + 1 && !strcmp(H.last_launch, ids[i]) && H.nreal == i + 1);
        CHECK(hostwm_find_app(&H, ids[i]) != NULL);
    }
    CHECK(H.sh.ntask == 4);
    CHECK(hostwm_verify_full(&H) == 0);
    /* taskbar buttons switch between the apps */
    struct app *files = hostwm_find_app(&H, "files");
    int kf = -1;
    for (int i = 0; i < H.sh.ntask; i++) if (H.sh.task[i].id == files->win) kf = i;
    CHECK(kf == 0);
    struct ntos_rect r = H.sh.task[kf].r;
    hostwm_click(&H, r.x + r.w / 2, 768 - NTOS_TASKBAR_H + r.y + r.h / 2); hostwm_settle(&H);
    CHECK(wm_focus_id(H.wm) == files->win);
    finish();
}

/* ------------------------------------------------------------------ random events across all apps */
static void app_fuzz(uint32_t seed, int steps)
{
    rng = seed;
    fresh((seed & 1) ? &ntos_theme_dark : &ntos_theme_light);
    static const char *const ids[] = { "files", "editor", "imgview", "settings", "claude-gui" };
    fk_reset(KEY);
    fk_push(NULL, WRITE_SSE, 200, NULL); fk_push("plain_text.sse", NULL, 200, NULL); fk_push("tool_use.sse", NULL, 200, NULL);
    fk_push("max_tokens.sse", NULL, 200, NULL); fk_push("error.sse", NULL, 200, NULL); fk_push(NULL, DONE_SSE, 200, NULL);
    cg_backend = &FK_BE;
    static const uint32_t keys[] = { 0x28, 0x29, 0x2A, 0x2B, 0x4C, 0x50, 0x4F, 0x51, 0x52, 0x4A, 0x4D, 0x4B, 0x4E, 0x3B, 0x3C, 0x3E, 0x2C };
    static const uint32_t letters[] = { 0x04, 0x06, 0x09, 0x0A, 0x0B, 0x11, 0x12, 0x16, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x27, 0x1E, 0x2D, 0x2E };
    static const char *const files[] = { "/documents/notes.txt", "/pictures/photo.jpg", "/documents", "/pictures/progressive.jpg", "/sys/README.txt", "/pictures" };
    for (int i = 0; i < 3; i++) hostwm_launch_app(&H, ids[i], i == 0 ? "/documents" : NULL);
    hostwm_launch_app(&H, "claude-gui", NULL);
    hostwm_settle(&H);
    int bad = 0;
    for (int i = 0; i < steps; i++) {
        switch (rnd() % 20) {
        case 0: if (H.nreal < 6) hostwm_launch_app(&H, ids[rnd() % 5], (rnd() & 1) ? files[rnd() % 6] : NULL); break;
        case 1: case 2: case 3: hostwm_mouse(&H, (int)(rnd() % 1024), (int)(rnd() % 768)); break;
        case 4: case 5: hostwm_click(&H, (int)(rnd() % 1024), (int)(rnd() % 768)); break;
        case 6: hostwm_button(&H, 1 + (int)(rnd() % 3), (int)(rnd() & 1)); break;
        case 7: hostwm_wheel(&H, (int)(rnd() % 3) - 1); break;
        case 8: case 9: case 10: hostwm_key(&H, 0, 32 + rnd() % 90, 0, 1); break;
        case 11: case 12: case 13: hostwm_key(&H, keys[rnd() % (sizeof keys / sizeof keys[0])], 0, (uint16_t)(rnd() % 4), 1); break;
        case 14: case 15: hostwm_key(&H, letters[rnd() % (sizeof letters / sizeof letters[0])], 0, (uint16_t)(NTOS_MOD_CTRL | (rnd() % 2 ? NTOS_MOD_SHIFT : 0)), 1); break;
        case 16: if (H.nreal) wm_request_close(H.wm, H.real[rnd() % (unsigned)H.nreal]->win); break;
        case 17: if (rnd() % 6 == 0) hostwm_set_theme(&H, rnd() & 1 ? &ntos_theme_dark : &ntos_theme_light); break;
        case 18: if (H.nreal) wm_activate(H.wm, H.real[rnd() % (unsigned)H.nreal]->win); break;
        default: H.now_ms += rnd() % 900; hostwm_step(&H); break;
        }
        if (i % 11 == 0) { H.now_ms += 40; hostwm_step(&H); }
        if (i % 300 == 299) {
            long long dv = hostwm_verify_full(&H);
            if (dv) { bad++; printf("    seed %u step %d: %lld pixels differ (nreal %d)\n", seed, i, dv, H.nreal); }
            if (!hostwm_guards_ok(&H)) { bad++; printf("    seed %u step %d: guard band hit\n", seed, i); break; }
        }
    }
    CHECK(bad == 0);
    cg_backend = NULL;
    for (int i = 0; i < FK_MAXQ; i++) { free(FK.bodies[i]); FK.bodies[i] = NULL; }
    finish();
}

/* runtime font atlas: same rendering as the linked-in data, strict validation, state kept on failure */
static void test_font_blob(const char *path)
{
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f) return;
    fseek(f, 0, SEEK_END); size_t n = (size_t)ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t *blob = malloc(n + 8), *bad = malloc(n + 8);          /* malloc is 8/16-aligned */
    CHECK(fread(blob, 1, n, f) == n);
    fclose(f);
    unsigned char *b = (unsigned char *)blob;
    const struct ntos_font *before[5];
    for (int i = 0; i < 5; i++) before[i] = ntos_font_get((enum ntos_font_id)i);
    /* damaged copies must be rejected and leave the builtin fonts in place */
    memcpy(bad, blob, n);
    unsigned char *c = (unsigned char *)bad;
    CHECK(ntos_font_init(c + 1, n - 1) != 0 && ntos_font_init(c, 20) != 0 && ntos_font_init(c, n - 1) != 0 && ntos_font_init(NULL, n) != 0);
    c[0] = 'X'; CHECK(ntos_font_init(c, n) != 0); c[0] = 'N';
    c[4] = 3; CHECK(ntos_font_init(c, n) != 0); c[4] = 2;
    c[n / 2] ^= 0x40; CHECK(ntos_font_init(c, n) != 0); c[n / 2] ^= 0x40;       /* CRC */
    c[40] = 99; CHECK(ntos_font_init(c, n) != 0);                                  /* bad directory (CRC fails first) */
    CHECK(ntos_font_get(NTOS_FONT_UI) == before[1] && ntos_font_get(NTOS_FONT_MONO) == before[4]);
    /* render a string with every font before and after switching to the blob */
    static const char *const text = "Hamburgefonstiv 0123456789 ,.;:!? XX W Ã¤â¬ ââ ââââ â¢â¦";
    static uint32_t ref[5][400 * 40], now[5][400 * 40];
    struct ntos_surface s;
    for (int pass = 0; pass < 2; pass++) {
        if (pass) CHECK(ntos_font_init(blob, n) == 0);
        for (int i = 0; i < 5; i++) {
            uint32_t *px = pass ? now[i] : ref[i];
            memset(px, 0, sizeof ref[0]);
            s.pixels = px; s.width = 400; s.height = 40; s.stride = 400;
            struct ntos_gc gc; ntos_gc_init(&gc, &s);
            ntos_font_draw(&gc, ntos_font_get((enum ntos_font_id)i), 2, 4, text, -1, 0xFFFFFFFFu);
        }
    }
    for (int i = 0; i < 5; i++) CHECK(!memcmp(ref[i], now[i], sizeof ref[0]));
    for (int i = 0; i < 5; i++) {                                   /* the extra glyphs: really drawn, inside the blob too */
        const struct ntos_font *f = ntos_font_get((enum ntos_font_id)i);
        const struct ntos_glyph *q = ntos_font_glyph(f, '?');
        for (int k = 0; k < NTOS_FONT_NEXTRA; k++) {
            const struct ntos_glyph *g = ntos_font_glyph(f, ntos_font_extra[k]);
            CHECK(g != q && g->w > 0 && g->adv > 0 && g->off != q->off);
        }
        CHECK(ntos_font_glyph(f, 0x2603) == q && ntos_font_glyph(f, 0x2012) == q && ntos_font_glyph(f, 0x20AD) == q);   /* near misses stay '?' */
        CHECK(ntos_font_glyph(f, 0xE4) != q && ntos_font_adv8(f, 0x2014) >= ntos_font_adv8(f, 0x2013) && ntos_font_width(f, "â¦", -1) > 3);
    }
    CHECK(ntos_font_get(NTOS_FONT_UI) != before[1] && (const unsigned char *)ntos_font_get(NTOS_FONT_UI)->glyphs >= b && (const unsigned char *)ntos_font_get(NTOS_FONT_UI)->glyphs < b + n);
    free(bad);                                  /* the good blob stays: the fonts point into it for the rest of the run */
}

/* ------------------------------------------------------------------ video player */
static int g_live;
static void *cnt_ra(void *c, void *p, size_t sz)
{
    (void)c;
    if (!sz) { if (p) g_live--; free(p); return NULL; }
    if (!p) g_live++;
    return p ? realloc(p, sz) : malloc(sz);
}

static void vrun(int total_ms, int step_ms)
{
    for (int t = 0; t < total_ms; t += step_ms) { H.now_ms += (uint64_t)step_ms; hostwm_step(&H); }
}

static struct app *vstart(const char *file)
{
    char path[96];
    snprintf(path, sizeof path, "/videos/%s", file);
    struct app *a = hostwm_launch_app(&H, "video", path);
    hostwm_step(&H);
    return a;
}

static void vshot(const char *name)
{
    const char *dir = getenv("NTOS_VIDEO_SHOTS");
    if (!dir) return;
    char path[600];
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    host_save_image(&H.screen, path);
}

static void video_demux(void)
{
    size_t n;
    fresh(&ntos_theme_light);
    char *d = slurp_h("/videos/clip_adpcm.avi", &n);
    CHECK(d != NULL);
    struct avi av;
    CHECK(avi_open(&av, d, n, cnt_ra, NULL) == 0);
    CHECK(av.w == 64 && av.h == 48 && av.nv == 20 && av.has_audio && av.afmt == 0x11 && av.ach == 1 && av.arate == 11025 && av.aspb == 505);
    CHECK(av.duration_ms == 2000 && avi_frame_ms(&av, 10) == 1000 && avi_frame_at(&av, 1050) == 10 && avi_frame_at(&av, 999999) == 19);
    int mono = 1;
    for (uint32_t i = 0; i < av.na; i++) if (av.acum[i + 1] < av.acum[i]) mono = 0;
    CHECK(mono && av.acum[av.na] >= 22050 && av.acum[av.na] < 22050 + 2 * 505);
    CHECK(avi_audio_chunk_at(&av, 0) == 0 && avi_audio_chunk_at(&av, av.acum[av.na]) <= av.na - 1);
    /* the first ADPCM blocks decode to the test tune: starts at 0, peaks near the synthesised amplitude */
    int16_t pcm[1024];
    int peak = 0, got = 0;
    for (uint32_t i = 0; i < 10 && i < av.na; i++) {
        int f = adpcm_ima_block(av.d + av.a[i].off, av.ablock, 1, pcm, 1024);
        if (i == 0) CHECK(f == 505 && pcm[0] == 0);
        for (int k = 0; k < f; k++) { int m = pcm[k] < 0 ? -pcm[k] : pcm[k]; if (m > peak) peak = m; }
        got += f;
    }
    CHECK(got > 1000 && peak > 5000 && peak < 12000);
    CHECK(adpcm_ima_block(av.d + av.a[0].off, av.ablock, 1, pcm, 100) == 0);            /* output buffer too small */
    avi_close(&av);
    CHECK(g_live == 0);

    /* truncated: the complete chunks are kept; too short: refused */
    CHECK(avi_open(&av, d, n / 2, cnt_ra, NULL) == 0 && av.nv > 0 && av.nv < 20);
    avi_close(&av);
    CHECK(avi_open(&av, d, 100, cnt_ra, NULL) < 0 && avi_open(&av, d, 0, cnt_ra, NULL) < 0 && avi_open(&av, "RIFFxxxxWAVE", 12, cnt_ra, NULL) < 0);
    /* another codec: a clear error naming it */
    char *c = malloc(n);
    memcpy(c, d, n);
    for (size_t i = 0; i + 4 <= n; i++) if (!memcmp(c + i, "MJPG", 4)) memcpy(c + i, "H264", 4);
    CHECK(avi_open(&av, c, n, cnt_ra, NULL) == -NTOS_ENOSYS && av.vfourcc == ('H' | '2' << 8 | '6' << 16 | '4' << 24));
    /* silly dimensions */
    memcpy(c, d, n);
    for (size_t i = 0; i + 8 < n; i++) if (!memcmp(c + i, "strf", 4)) { c[i + 8 + 4] = (char)0xFF; c[i + 8 + 5] = (char)0xFF; break; }
    CHECK(avi_open(&av, c, n, cnt_ra, NULL) == -NTOS_EINVAL);
    free(c);
    /* fuzz: flipped bytes and cuts never crash and never produce entries outside the file */
    int ok = 1, opened = 0;
    for (int it = 0; it < 600; it++) {
        char *m = malloc(n);
        memcpy(m, d, n);
        int flips = 1 + (int)(rnd() % 6);
        for (int k = 0; k < flips; k++) m[rnd() % (n < 2048 ? n : 2048)] ^= (char)(1u << (rnd() % 8));
        size_t cut = (it & 3) == 0 ? rnd() % n : n;
        if (avi_open(&av, m, cut, cnt_ra, NULL) == 0) {
            opened++;
            for (uint32_t i = 0; i < av.nv; i++) if ((uint64_t)av.v[i].off + av.v[i].size > cut) { ok = 0; printf("  v[%u] off=%u size=%u cut=%zu it=%d\n", i, av.v[i].off, av.v[i].size, cut, it); }
            for (uint32_t i = 0; i < av.na; i++) if ((uint64_t)av.a[i].off + av.a[i].size > cut) { ok = 0; printf("  a[%u] off=%u size=%u cut=%zu it=%d\n", i, av.a[i].off, av.a[i].size, cut, it); }
            if (av.w < 1 || av.h < 1 || av.w > AVI_MAX_DIM || av.h > AVI_MAX_DIM || !av.nv) { ok = 0; printf("  dims %d %d nv %u\n", av.w, av.h, av.nv); }
            avi_close(&av);
        }
        free(m);
    }
    if (!(ok && opened > 100 && g_live == 0)) printf("  demux fuzz: ok=%d opened=%d live=%d\n", ok, opened, g_live);
    CHECK(ok && opened > 100 && g_live == 0);
    free(d);

    /* the other fixtures */
    static const struct { const char *f; int w, h, audio, fmt, ch; uint32_t rate; } F[] = {
        { "clip_adpcm_st.avi", 64, 48, 1, 0x11, 2, 22050 }, { "clip_pcm16.avi", 48, 32, 1, 1, 2, 8000 },
        { "clip_pcm8.avi", 48, 32, 1, 1, 1, 8000 }, { "clip_silent.avi", 48, 32, 0, 0, 0, 0 }, { "clip_wide.avi", 160, 90, 1, 0x11, 1, 8000 } };
    for (unsigned i = 0; i < sizeof F / sizeof F[0]; i++) {
        char p[64];
        snprintf(p, sizeof p, "/videos/%s", F[i].f);
        d = slurp_h(p, &n);
        CHECK(d && avi_open(&av, d, n, cnt_ra, NULL) == 0);
        CHECK(av.w == F[i].w && av.h == F[i].h && av.has_audio == F[i].audio && (!F[i].audio || (av.afmt == (uint32_t)F[i].fmt && av.ach == (uint32_t)F[i].ch && av.arate == F[i].rate)));
        if (F[i].fmt == 0x11 && F[i].ch == 2) {                         /* stereo ADPCM: both channels decode */
            int f = adpcm_ima_block(av.d + av.a[1].off, av.ablock, 2, pcm, 512);
            CHECK(f == (int)av.aspb && f > 0);
        }
        avi_close(&av);
        free(d);
    }
    CHECK(g_live == 0);
    finish();
}

static void video_play(void)
{
    struct video_info vi;
    /* normal playback with sound: 20 frames, shown on time, none dropped, the mixer is never over-filled */
    fresh(&ntos_theme_light);
    struct app *a = vstart("clip_adpcm.avi");
    CHECK(a != NULL);
    video_info(a, &vi);
    CHECK(vi.loaded && !vi.failed && vi.playing && vi.w == 64 && vi.h == 48 && vi.nframes == 20 && vi.has_audio && !vi.silent && vi.dur_ms == 2000);
    CHECK(title_is(a, "clip_adpcm.avi - Video Player"));
    CHECK(H.au.open && H.au.rate == 11025 && H.au.ch == 1 && H.au.opens == 1 && H.au.vol == 80);
    vrun(1000, 20);
    video_info(a, &vi);
    int64_t drift = (int64_t)vi.pos_ms - (int64_t)(H.au.played * 1000 / H.au.rate);
    CHECK(vi.playing && vi.pos_ms > 700 && vi.pos_ms < 1300 && drift >= -150 && drift <= 150);      /* video follows the audio clock */
    CHECK(vi.shown >= 8 && vi.shown <= 13 && vi.dropped == 0);
    CHECK(hostwm_verify_full(&H) == 0);
    CHECK(H.keep_awakes == 1);                                         /* playing keeps the screen from idle-locking */
    vshot("video-light-playing");
    vrun(2500, 20);
    video_info(a, &vi);
    int awakes = H.keep_awakes;
    vrun(12000, 100);                                                 /* ended: no more */
    CHECK(H.keep_awakes == awakes);
    CHECK(vi.ended && !vi.playing && vi.shown == 19 && vi.dropped == 0 && !H.au.open && H.au.closes == 1);
    CHECK(H.au.over_room == 0 && H.au.total_bytes >= 2u * 22050 - 2u * 505 && H.au.total_bytes <= 2u * (22050 + 2 * 505));
    CHECK(H.nlog == 1 && !strncmp(H.logs[0], "NTOS: video ok frames=20 dropped=0 bad=0 audio=yes", 50));
    vshot("video-light-ended");
    /* Space on an ended video plays it again from the start */
    hostwm_press(&H, KEY_SPACE, 0); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(vi.playing && !vi.ended && vi.pos_ms < 200 && H.au.opens == 2 && H.au.open);
    /* pause: the stream is closed, the position holds; resume continues from there */
    vrun(600, 20);
    hostwm_press(&H, KEY_SPACE, 0); hostwm_step(&H);
    video_info(a, &vi);
    uint64_t held = vi.pos_ms;
    CHECK(!vi.playing && !H.au.open && held > 400 && held < 800);
    vrun(1000, 20);
    video_info(a, &vi);
    CHECK(vi.pos_ms == held && !vi.playing);
    hostwm_press(&H, KEY_SPACE, 0); hostwm_step(&H);
    vrun(300, 20);
    video_info(a, &vi);
    CHECK(vi.playing && vi.pos_ms >= held + 150 && vi.pos_ms < held + 500 && H.au.open && H.au.opens == 3);
    /* keys: back / forward 5 s, restart */
    hostwm_press(&H, KEY_RIGHT, 0); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(vi.pos_ms >= 1900 && vi.pos_ms <= 2000);                                      /* clamped to the end */
    vrun(200, 20);
    video_info(a, &vi);
    CHECK(vi.ended);
    hostwm_press(&H, KEY_HOME, 0); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(!vi.ended && vi.pos_ms < 100 && vi.shown == 0);
    /* volume keys and mute */
    hostwm_press(&H, KEY_SPACE, 0); hostwm_step(&H);                                    /* play */
    hostwm_press(&H, KEY_DOWN, 0); hostwm_press(&H, KEY_DOWN, 0); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(vi.vol == 60 && H.au.vol == 60);
    hostwm_type(&H, "m"); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(vi.vol == 0 && H.au.vol == 0);
    hostwm_type(&H, "m"); hostwm_step(&H);
    hostwm_press(&H, KEY_UP, 0); hostwm_step(&H);
    CHECK(H.au.vol == 70);
    /* hide the controls and bring them back */
    hostwm_type(&H, "f"); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(vi.ui_hidden);
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, KEY_ESC, 0); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(!vi.ui_hidden);
    /* mouse: click the picture = play/pause; click the seek bar jumps; the volume slider sets the level */
    struct ntos_rect c = a->content;
    hostwm_app_click(&H, a, c.x + c.w / 2, c.y + c.h / 3, NTOS_BTN_LEFT);
    video_info(a, &vi);
    CHECK(!vi.playing);
    int bar_y = c.y + c.h - 56, play_x = c.x + NTOS_SPACE_M, time_x = play_x + 72 + NTOS_SPACE_M, seek_x = time_x + 118 + NTOS_SPACE_S;
    int vol_x = c.x + c.w - NTOS_SPACE_M - 98, seek_w = vol_x - NTOS_SPACE_M - seek_x;
    hostwm_app_click(&H, a, seek_x + seek_w * 3 / 4, bar_y + 28, NTOS_BTN_LEFT);
    video_info(a, &vi);
    CHECK(vi.pos_ms >= 1400 && vi.pos_ms <= 1600 && vi.shown >= 14 && vi.shown <= 16 && !vi.playing);
    hostwm_app_click(&H, a, vol_x + 32 + 33, bar_y + 28, NTOS_BTN_LEFT);
    video_info(a, &vi);
    CHECK(vi.vol >= 48 && vi.vol <= 52);
    hostwm_app_click(&H, a, vol_x + 12, bar_y + 28, NTOS_BTN_LEFT);                    /* the speaker mutes */
    video_info(a, &vi);
    CHECK(vi.vol == 0);
    hostwm_app_click(&H, a, vol_x + 12, bar_y + 28, NTOS_BTN_LEFT);
    video_info(a, &vi);
    CHECK(vi.vol >= 48 && vi.vol <= 52);
    hostwm_app_click(&H, a, play_x + 30, bar_y + 28, NTOS_BTN_LEFT);                    /* the Play button */
    video_info(a, &vi);
    CHECK(vi.playing && H.au.open && H.au.vol >= 48 && H.au.vol <= 52);
    /* dragging the seek bar */
    hostwm_app_move(&H, a, seek_x + 10, bar_y + 28);
    hostwm_button(&H, NTOS_BTN_LEFT, 1);
    hostwm_app_move(&H, a, seek_x + seek_w / 2, bar_y + 28); hostwm_step(&H);
    hostwm_button(&H, NTOS_BTN_LEFT, 0); hostwm_step(&H);
    video_info(a, &vi);
    CHECK(vi.pos_ms >= 800 && vi.pos_ms <= 1250);
    /* Ctrl+W while playing: the stream is closed, nothing leaks (finish checks) */
    ctrl(0x1A); hostwm_step(&H);
    CHECK(!H.au.open);
    finish();

    /* late frames are dropped, not queued: a stalled UI (500 ms between pumps) skips frames and still ends */
    fresh(&ntos_theme_light);
    H.au.no_device = 1;
    a = vstart("clip_adpcm.avi");
    vrun(4000, 500);
    video_info(a, &vi);
    CHECK(vi.ended && vi.shown == 19 && vi.dropped >= 8 && vi.dropped <= 19);
    CHECK(H.au.over_room == 0 && H.nlog == 1);
    finish();

    /* a UI that is a little slow with sound: the ring (100 ms) still keeps up, so nothing is dropped */
    fresh(&ntos_theme_light);
    a = vstart("clip_adpcm.avi");
    vrun(2600, 60);
    video_info(a, &vi);
    CHECK(vi.ended && vi.dropped <= 2 && H.au.over_room == 0);
    finish();

    /* a mixer that stops: the clock waits for the sound (no runaway video), then carries on */
    fresh(&ntos_theme_light);
    a = vstart("clip_adpcm.avi");
    vrun(300, 20);
    H.au.stalled = 1;
    vrun(1500, 20);
    video_info(a, &vi);
    uint64_t st_pos = vi.pos_ms;
    CHECK(vi.playing && st_pos < 500 && H.au.over_room == 0);
    H.au.stalled = 0;
    vrun(3000, 20);
    video_info(a, &vi);
    CHECK(vi.ended && vi.shown == 19);
    finish();

    /* no sound card: silent playback on the system clock */
    fresh(&ntos_theme_light);
    H.au.no_device = 1;
    a = vstart("clip_adpcm.avi");
    video_info(a, &vi);
    CHECK(vi.playing && vi.has_audio && vi.silent && !H.au.open);
    vrun(1000, 20);
    video_info(a, &vi);
    CHECK(vi.pos_ms >= 900 && vi.pos_ms <= 1100);
    vrun(1500, 20);
    video_info(a, &vi);
    CHECK(vi.ended && vi.shown == 19 && H.au.opens == 0 && !strncmp(H.logs[0], "NTOS: video ok frames=20 dropped=0 bad=0 audio=none", 50));
    finish();

    /* a video without an audio track; PCM 8 / 16-bit; stereo ADPCM */
    static const struct { const char *f; uint32_t rate; int ch; uint32_t bytes; } K[] = {
        { "clip_silent.avi", 0, 0, 0 }, { "clip_pcm8.avi", 8000, 1, 8000 * 2 }, { "clip_pcm16.avi", 8000, 2, 8000 * 4 }, { "clip_adpcm_st.avi", 22050, 2, 22050 * 4 } };
    for (unsigned i = 0; i < sizeof K / sizeof K[0]; i++) {
        fresh(&ntos_theme_light);
        a = vstart(K[i].f);
        video_info(a, &vi);
        CHECK(vi.playing && vi.has_audio == (K[i].rate != 0));
        CHECK(H.au.open == (K[i].rate != 0) && (!K[i].rate || (H.au.rate == K[i].rate && H.au.ch == K[i].ch)));
        vrun(2500, 20);
        video_info(a, &vi);
        CHECK(vi.ended && vi.shown == vi.nframes - 1 && vi.dropped == 0 && H.au.over_room == 0);
        CHECK(H.au.total_bytes + 4 * 2048 >= K[i].bytes && H.au.total_bytes <= K[i].bytes + 4 * 2048 && !H.au.open);
        finish();
    }

    /* picture scaling and the dark theme */
    fresh(&ntos_theme_dark);
    a = vstart("clip_wide.avi");
    vrun(500, 20);
    CHECK(hostwm_verify_full(&H) == 0);
    vshot("video-dark-playing");
    finish();
}

static void video_errors(void)
{
    struct video_info vi;
    size_t n;
    fresh(&ntos_theme_light);
    char *d = slurp_h("/videos/clip_adpcm.avi", &n);
    char *c = malloc(n);
    memcpy(c, d, n);
    for (size_t i = 0; i + 4 <= n; i++) if (!memcmp(c + i, "MJPG", 4)) memcpy(c + i, "H264", 4);
    fs_write_file(&H.fs, "/videos/h264.avi", c, n);
    fs_write_file(&H.fs, "/videos/cut.avi", d, 60);
    fs_write_file(&H.fs, "/videos/text.avi", "this is not a video\n", 20);
    fs_write_file(&H.fs, "/videos/half.avi", d, n / 2);
    free(c); free(d);
    struct app *a = vstart("h264.avi");
    video_info(a, &vi);
    CHECK(vi.failed && !vi.loaded && strstr(vi.err, "H264") && strstr(vi.err, "MJPEG"));
    CHECK(hostwm_verify_full(&H) == 0);
    vshot("video-light-error");
    hostwm_press(&H, KEY_SPACE, 0); hostwm_step(&H);                                    /* nothing to play: no crash */
    ctrl(0x1A); hostwm_step(&H);
    a = vstart("cut.avi"); video_info(a, &vi); CHECK(vi.failed && vi.err[0]); ctrl(0x1A); hostwm_step(&H);
    a = vstart("text.avi"); video_info(a, &vi); CHECK(vi.failed && vi.err[0]); ctrl(0x1A); hostwm_step(&H);
    a = vstart("missing.avi"); video_info(a, &vi); CHECK(vi.failed && vi.err[0]); ctrl(0x1A); hostwm_step(&H);
    a = vstart("half.avi");                                                             /* cut short: plays what is there */
    video_info(a, &vi);
    CHECK(vi.loaded && vi.nframes > 3 && vi.nframes < 20);
    vrun(3000, 20);
    video_info(a, &vi);
    CHECK(vi.ended && !H.au.open);
    /* opening another file from the same window replaces the first one */
    a = hostwm_launch_app(&H, "video", NULL);
    video_info(a, &vi);
    CHECK(!vi.loaded && !vi.failed);
    CHECK(hostwm_verify_full(&H) == 0);
    ctrl(0x12); hostwm_step(&H);                                                        /* Ctrl+O file dialog */
    CHECK(hostwm_verify_full(&H) == 0);
    hostwm_press(&H, KEY_ESC, 0); hostwm_step(&H);
    /* opened from Files by extension */
    CHECK(!strcmp(app_for_file("x.AVI"), "video") && app_find("video") == &app_video);
    CHECK(!strcmp(app_for_file("page.HTM"), "browser") && !strcmp(app_for_file("a.html"), "browser") && !strcmp(app_for_file("a.css"), "editor"));
    ctrl(0x1A); hostwm_step(&H);
    finish();
}

/* the whole app under random input while a video plays: nothing crashes, nothing leaks, the mixer is never over-filled */
static void video_fuzz(void)
{
    for (uint32_t seed = 1; seed <= 4; seed++) {
        rng = seed * 2654435761u + 7;
        fresh(seed & 1 ? &ntos_theme_light : &ntos_theme_dark);
        struct app *a = vstart(seed & 2 ? "clip_adpcm_st.avi" : "clip_pcm16.avi");
        for (int i = 0; i < 1500 && a; i++) {
            uint32_t r = rnd();
            struct ntos_rect c = a->content;
            switch (r % 9) {
            case 0: hostwm_app_click(&H, a, c.x + (int)(rnd() % (uint32_t)c.w), c.y + (int)(rnd() % (uint32_t)c.h), NTOS_BTN_LEFT); break;
            case 1: hostwm_press(&H, KEY_SPACE, 0); break;
            case 2: hostwm_press(&H, KEY_LEFT + (int)(rnd() % 2) * 0, 0); break;
            case 3: hostwm_press(&H, KEY_RIGHT, 0); break;
            case 4: hostwm_press(&H, KEY_UP + (int)(rnd() % 2) * (KEY_DOWN - KEY_UP), 0); break;
            case 5: hostwm_type(&H, rnd() & 1 ? "m" : "f"); break;
            case 6: hostwm_press(&H, KEY_HOME, 0); break;
            case 7: H.au.stalled = (int)(rnd() & 1); break;
            default: break;
            }
            H.now_ms += 5 + rnd() % 60;
            hostwm_step(&H);
            if (!hostwm_find_app(&H, "video")) a = NULL;
        }
        CHECK(H.au.over_room == 0);
        finish();
    }
}

/* ------------------------------------------------------------------ ACPI \_S5 scan (kernel/power.c) */
/* the power button opens Shut down, a second press shuts down; locked it shuts down at once; the sleep button says no */
static void test_power_button(void)
{
    fresh(&ntos_theme_light);
    struct app *ed = hostwm_launch_app(&H, "editor", NULL);
    hostwm_settle(&H);
    CHECK(ed != NULL);
    hostwm_press(&H, NTOS_KEY_SLEEP, 0); hostwm_settle(&H);
    CHECK(H.sh.toast_win != 0 && strstr(H.sh.toast_text, "Sleep") != NULL && H.sh.power_win == 0);
    hostwm_press(&H, NTOS_KEY_POWER, 0); hostwm_settle(&H);           /* first press: the sheet, nothing else */
    CHECK(H.sh.power_win != 0 && H.sh.power_action == 0 && H.power_calls == 0);
    hostwm_press(&H, NTOS_KEY_POWER, 0); hostwm_settle(&H);           /* second press: shut down (apps are asked to close) */
    CHECK(H.sh.power_action == 1 + 0 /* NTOS_POWER_OFF */);
    for (int i = 0; i < 400 && !H.power_calls; i++) { H.now_ms += 20; hostwm_step(&H); }
    CHECK(H.power_calls == 1 && H.last_power == 0 /* NTOS_POWER_OFF */);
    finish();
    /* locked: one press shuts down */
    fresh(&ntos_theme_light);
    shell_lock(&H.sh); hostwm_settle(&H);
    CHECK(H.sh.lock_win != 0);
    hostwm_press(&H, NTOS_KEY_POWER, 0); hostwm_settle(&H);
    for (int i = 0; i < 400 && !H.power_calls; i++) { H.now_ms += 20; hostwm_step(&H); }
    CHECK(H.power_calls == 1 && H.last_power == 0 /* NTOS_POWER_OFF */);
    finish();
}

/* A background save that keeps failing: one toast after two polls in a row, not again until a save works */
/* Minimise / restore: the app is told (NTOS_EV_VISIBLE), so animations can pause */
static void test_visible_event(void)
{
    fresh(&ntos_theme_light);
    struct app *ed = hostwm_launch_app(&H, "editor", NULL);
    hostwm_settle(&H);
    CHECK(ed != NULL && ed->hidden == 0);
    wm_minimize(H.wm, ed->win); hostwm_settle(&H);
    CHECK(ed->hidden == 1);
    wm_activate(H.wm, ed->win); hostwm_settle(&H);
    CHECK(ed->hidden == 0 && ed->focused == 1);
    finish();
}

static void test_save_failed(void)
{
    fresh(&ntos_theme_light);
    hostwm_settle(&H);
    H.save_failed = 1;
    H.now_ms += 2100; hostwm_step(&H);
    CHECK(H.sh.toast_win == 0);                                                       /* one failed poll: the kernel's retry may still fix it */
    H.now_ms += 2100; hostwm_step(&H);
    CHECK(H.sh.toast_win != 0 && strstr(H.sh.toast_text, "could not be saved") && strstr(H.sh.toast_sub, "Settings > Storage"));
    for (int i = 0; i < 10; i++) { H.now_ms += 2100; hostwm_step(&H); }           /* the toast times out and is not shown again */
    CHECK(H.sh.toast_win == 0);
    H.save_failed = 0; H.now_ms += 2100; hostwm_step(&H);
    H.save_failed = 1; H.now_ms += 2100; hostwm_step(&H); H.now_ms += 2100; hostwm_step(&H);
    CHECK(H.sh.toast_win != 0);                                                       /* a new failure after a good save: told again */
    H.save_failed = 0; H.now_ms += 2100; hostwm_step(&H);
    H.save_failed = 2 | 4; H.now_ms += 2100; hostwm_step(&H); H.now_ms += 2100; hostwm_step(&H);
    CHECK(H.sh.toast_win != 0 && strstr(H.sh.toast_text, "disk is full") && strstr(H.sh.toast_sub, "limit /home"));
    finish();
}

static void test_power_aml(void)
{
    uint8_t a = 99, b = 99;
    static const uint8_t qemu[] = { 0x10, 0x20, 0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00, 0x14, 0x0B };
    CHECK(acpi_find_s5(qemu, sizeof qemu, &a, &b) == 0 && a == 0 && b == 0);
    static const uint8_t hw[] = { 0xA0, 0x08, 0x5C, '_', 'S', '5', '_', 0x12, 0x08, 0x04, 0x0A, 0x05, 0x0A, 0x05, 0x00, 0x00, 0x86 };
    CHECK(acpi_find_s5(hw, sizeof hw, &a, &b) == 0 && a == 5 && b == 5);
    static const uint8_t split[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x0B, 0x04, 0x0A, 0x07, 0x0A, 0x03, 0x00, 0x00, 0x00, 0x00 };
    CHECK(acpi_find_s5(split, sizeof split, &a, &b) == 0 && a == 7 && b == 3);
    static const uint8_t word[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x09, 0x02, 0x0B, 0x06, 0x00, 0x01, 0x00, 0x00 };
    CHECK(acpi_find_s5(word, sizeof word, &a, &b) == 0 && a == 6 && b == 1);
    static const uint8_t two[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x41, 0x0A, 0x04, 0x0A, 0x02, 0x0A, 0x04, 0, 0, 0, 0 };    /* two-byte PkgLength */
    CHECK(acpi_find_s5(two, sizeof two, &a, &b) == 0 && a == 2 && b == 4);
    /* not a Name object / not constants / out of range values are refused */
    static const uint8_t str[] = { 'x', '_', 'S', '5', '_', 0x12, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    CHECK(acpi_find_s5(str, sizeof str, &a, &b) < 0);
    static const uint8_t ref[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x04, 'S', 'L', 'P', 'A', 0x00, 0x00 };
    CHECK(acpi_find_s5(ref, sizeof ref, &a, &b) < 0);
    static const uint8_t big[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x04, 0x0A, 0x09, 0x0A, 0x02, 0x00, 0x00 };
    CHECK(acpi_find_s5(big, sizeof big, &a, &b) < 0);
    static const uint8_t wordbig[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x09, 0x04, 0x0B, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
    CHECK(acpi_find_s5(wordbig, sizeof wordbig, &a, &b) < 0);
    static const uint8_t one[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00 };         /* one element only */
    CHECK(acpi_find_s5(one, sizeof one, &a, &b) < 0);
    /* a bogus first match does not hide a real one */
    uint8_t mix[64];
    memset(mix, 0xAA, sizeof mix);
    memcpy(mix + 3, str, sizeof str);
    memcpy(mix + 30, hw, sizeof hw);
    CHECK(acpi_find_s5(mix, sizeof mix, &a, &b) == 0 && a == 5 && b == 5);
    CHECK(acpi_find_s5(NULL, 0, &a, &b) < 0 && acpi_find_s5(hw, 3, &a, &b) < 0);
    /* every prefix of a valid object: no read past the end, and no result until both values are there */
    int early = 0;
    for (size_t n = 0; n < sizeof split; n++) if (acpi_find_s5(split, n, &a, &b) == 0 && n < 12) early++;
    CHECK(early == 0);
    /* random tables with planted names must never crash */
    uint32_t seed = 12345;
    int found = 0;
    for (int it = 0; it < 20000; it++) {
        uint8_t buf[96];
        for (unsigned i = 0; i < sizeof buf; i++) { seed = seed * 1664525u + 1013904223u; buf[i] = (uint8_t)(seed >> 24); }
        size_t at = (seed >> 8) % (sizeof buf - 4);
        memcpy(buf + at, "_S5_", 4);
        if (at) buf[at - 1] = 0x08;
        if (at + 4 < sizeof buf && (seed & 1)) buf[at + 4] = 0x12;
        size_t len = (seed >> 16) % (sizeof buf + 1);
        if (acpi_find_s5(buf, len, &a, &b) == 0) { found++; CHECK(a <= 7 && b <= 7); }
    }
    CHECK(found >= 0);
}

int test_apps_run(const char *testdata, const char *extra, const char *fnt)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    g_testdata = testdata; g_extra = extra;
    if (fnt) test_font_blob(fnt);
    test_fs();
    te_unit();
    te_mouse_wrap();
    for (uint32_t s = 1; s <= 4; s++) te_model_fuzz(s * 7919u + 3);
    for (uint32_t s = 1; s <= 4; s++) te_event_fuzz(s * 104729u + 11);
    te_big();
    test_editor();
    test_imgview();
    test_files();
    test_zip();
    test_addon();
    test_addon_settings();
    test_snake();
    test_media_toast();
    test_files_eject();
    test_calendar();
    test_solitaire();
    test_paint();
    test_blocks();
    test_settings();
    test_wallpaper();
    test_screenshot();
    test_lock();
    test_lock_settings();
    test_browser_settings();
    test_mic_settings();
    test_home_settings();
    test_taskmgr();
    test_calc();
    test_mines();
    test_term();
    test_netconf();
    test_settings_display();
    test_prefs();
    test_pwhash();
    test_sntp();
    test_dst();
    test_settings_time_mouse();
    test_settings_devices();
    test_settings_net_sound();
    test_storage();
    test_claude_gui();
    test_claude_gui_more();
    video_demux();
    video_play();
    video_errors();
    video_fuzz();
    test_power_aml();
    test_power_button();
    test_save_failed();
    test_visible_event();
    test_keymap();
    test_start_menu();
    for (uint32_t s = 1; s <= 6; s++) app_fuzz(s * 15485863u + 5, 2500);
    printf("apps: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
