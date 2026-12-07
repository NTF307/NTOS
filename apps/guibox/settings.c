/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Settings: light / dark theme (live across all windows), date & time (clock format, time zone, hardware clock
 * mode, internet time, setting the clock), keyboard layout, mouse (speed, acceleration, left-handed, natural
 * scrolling), wired network (DHCP or a manual address), master volume, display resolution (live when a driver
 * allows it), RAM drives and where settings are saved, About. Every change applies at once and is saved in /config. */
#include <string.h>
#include "../../lib/include/netconf.h"
#include "../../lib/include/devnames.h"
#include "../../gui/app/apps.h"
#include "../../gui/icons.h"
#include "../../gui/about.h"
#include "../../gui/logo.h"
#include "../../gui/app/wallpaper.h"
#include "../../lib/include/pwhash.h"
#include "../../gui/app/addon.h"
#include <ntos/syscall.h>

enum { P_APPEARANCE, P_TIME, P_KEYBOARD, P_MOUSE, P_NETWORK, P_SOUND, P_DISPLAY, P_STORAGE, P_DEVICES, P_LOCK, P_BROWSER, P_ADDONS, P_ABOUT, P_COUNT };
static const char *const PAGES[P_COUNT] = { "Appearance", "Date & time", "Keyboard", "Mouse", "Network", "Sound", "Display", "Storage",
                                            "Devices", "Lock screen", "Browser", "Add-ons", "About" };

/* layout ids are the kernel's (kernel/keymap.c) */
static const struct { const char *id, *label; } KB[] = {
    { "us", "English (US)" }, { "uk", "English (UK)" }, { "de", "Deutsch (German)" }, { "fr", "Fran\xC3\xA7" "ais (French)" },
    { "es", "Espa\xC3\xB1" "ol (Spanish)" }, { "it", "Italiano (Italian)" }, { "se", "Svenska (Swedish)" },
    { "no", "Norsk (Norwegian)" }, { "dk", "Dansk (Danish)" },
};
#define NKB ((int)(sizeof KB / sizeof KB[0]))
#define KB_ROW 36
enum { D_NAME = 1, D_SIZE, D_DEL, D_ERR, D_NET_ERR, D_TIME_SET, D_TIME_ERR, D_WALL_PICK, D_WALL_ERR, D_DKEEP, D_BR_URL, D_BR_ERR, D_FSCK, D_NET_FIELD /* + field index */ };

#define SIDE_W 184
#define SIDE_ROW 36

#define ADD_MAX 8
#define THUMB_W 88
#define THUMB_H 50
struct st {
    int page;
    int dk_left; uint64_t dk_deadline; int dk_old_w, dk_old_h;   /* "Keep this resolution?": seconds shown, revert time */
    char lk_pw[2][NTOS_PW_MAX + 1]; int lk_len[2], lk_focus, lk_has, lk_atstart, lk_err, lk_idle; const char *lk_msg;   /* Lock screen page */
    uint32_t thumb[THUMB_W * THUMB_H], thumb_serial; int thumb_state;   /* the chosen picture, small: 0 not read, 1 ok, -1 none */
    struct fs_drive drv[FS_DRIVES_MAX]; int ndrv, sel, scroll, reserve, resizing;
    char pname[FS_NAME_MAX];
    uint64_t ram_total, ram_free;
    /* network: the choice being edited, the live state, a result line */
    struct ntos_net_config ncfg; struct ntos_net_info ni; int ni_ok, net_loaded; uint64_t ni_at;
    char nmsg[80];
    /* sound: master volume percent, or -errno; dragging the slider; the test chime (stream, frames written) */
    int vol, vol_drag, tone_h, tone_pos;
    int mic_state, mic_h, mic_n, mic_pos, mic_peak, mic_max; int16_t *mic_buf; uint64_t mic_t0; const char *mic_msg; int mic_err;
    /* display: modes the driver can switch to live (count, or -errno), a result line */
    struct ntos_display_mode dm[NTOS_DISPLAY_MODES_MAX]; int ndm;
    char dmsg[80];
    /* date & time: zone and clock mode, internet time on/off, a pending sync (runs from tick so "Syncing" shows) */
    struct ntos_time_config tc; int tc_ok, ntp, sync_pending; uint64_t shown_s;
    char tmsg[96];
    /* mouse */
    struct ntos_input_config ic; int ic_ok, spd_drag, dbl_drag;
    uint64_t dbl_last, dbl_ok_until;   /* the double-click test box */
    /* storage: where /config is saved */
    struct app_persist ps; int ps_ok, home_on; uint64_t ps_at;
    int fsck_pending;                                     /* Check disk: 1 = "Checking..." drawn next, 2 = run the check */
    /* devices: the hardware list, display rows (group headers are rows too), scroll, a result line */
    struct ntos_dev_info dev[NTOS_DEV_MAX]; int ndev;
    int16_t drow[NTOS_DEV_MAX + NTOS_DEVGRP_COUNT]; int ndrow, dscroll;
    char devmsg[96];
    /* add-ons: packages found on disks (and their paths), the installed ones, one install waiting for tick */
    struct addon_info ad[ADD_MAX], ai[ADD_MAX]; char adp[ADD_MAX][FS_PATH_MAX]; int nad, nai, a_keep, a_pending, aerr, a_js;   /* a_js: -1 = the JavaScript add-on is not installed */
    uint64_t a_scan_at; char amsg[128];
    /* browser: start= in /config/browser.conf ("" = automatic, bookmarks, duckduckgo, blank or an address) */
    char br_start[200]; const char *br_msg; int br_err, br_hist;   /* br_hist: history= in browser.conf (absent = 1) */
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

/* accent swatches (circles, radius 13) and wallpaper tiles under the light/dark cards */
#define SW_R 13
static struct ntos_rect accent_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x + i * 40, m.y + 74 + CARD_H + 76, 2 * SW_R, 2 * SW_R);
}

static struct ntos_rect wall_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x + i * 100, m.y + 74 + CARD_H + 144, 88, 50);
}

static void set_theme_part(struct app *a, int accent, int wall)    /* -1 = keep */
{
    uint32_t c = app_theme_code(a);
    if (accent < 0) accent = (int)NTOS_THEME_ACCENT(c);
    if (wall < 0) wall = (int)NTOS_THEME_WALL(c);
    uint32_t n = NTOS_THEME_CODE(NTOS_THEME_IS_DARK(c), accent, wall);
    if (n != c) app_set_theme_code(a, n);
    app_invalidate(a);
}

/* the Picture tile shows the picture itself: read the desktop's wallpaper file once and shrink its middle */
static void thumb_load(struct app *a)
{
    struct st *s = ST(a);
    char *d = NULL; size_t n = 0;
    s->thumb_state = -1;
    if (!a->env->fs || fs_read_file(a->env->fs, a->env->realloc, a->env->ctx, NTOS_WALLPAPER_FILE, &d, &n) < 0) return;
    const struct ntos_wall_hdr *h = (const struct ntos_wall_hdr *)d;
    s->thumb_serial = n >= sizeof *h ? h->serial : 0;
    if (n >= sizeof *h && h->magic == NTOS_WALLPAPER_MAGIC && h->width > 0 && h->height > 0 &&
        h->width <= 8192 && h->height <= 8192 && (n - sizeof *h) / 4 / h->width >= h->height) {
        const uint32_t *px = (const uint32_t *)(d + sizeof *h);
        uint32_t cw = h->width, ch = h->width * THUMB_H / THUMB_W;          /* crop to the tile's shape, centred */
        if (ch > h->height) { ch = h->height; cw = h->height * THUMB_W / THUMB_H; }
        uint32_t x0 = (h->width - cw) / 2, y0 = (h->height - ch) / 2;
        for (int y = 0; y < THUMB_H; y++)
            for (int x = 0; x < THUMB_W; x++)
                s->thumb[y * THUMB_W + x] = px[(y0 + (uint32_t)y * ch / THUMB_H) * h->width + x0 + (uint32_t)x * cw / THUMB_W];
        s->thumb_state = 1;
    }
    a->env->realloc(a->env->ctx, d, 0);
}

/* re-read the picture when the desktop's file changed (Settings or Image Viewer set a new one): its header has a serial */
static void thumb_check(struct app *a)
{
    struct st *s = ST(a);
    const struct app_fs *fs = a->env->fs;
    struct ntos_wall_hdr h; memset(&h, 0, sizeof h);
    int fd = fs ? fs->open(fs->ctx, NTOS_WALLPAPER_FILE, FS_READ) : -1;
    long k = fd >= 0 ? fs->read(fs->ctx, fd, &h, sizeof h) : -1;
    if (fd >= 0) fs->close(fs->ctx, fd);
    if (k != (long)sizeof h || h.magic != NTOS_WALLPAPER_MAGIC) { s->thumb_state = -1; s->thumb_serial = 0; return; }
    if (s->thumb_state == 0 || h.serial != s->thumb_serial) thumb_load(a);
}

/* a small picture of each wallpaper style in the current theme (the shell draws the real one) */
static void wall_preview(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r, int style, const uint32_t *thumb)
{
    struct ntos_rect old = ntos_gc_push_clip(gc, r);
    if (style == NTOS_WALL_SOLID) ntos_fill_rect(gc, r, th->desktop_bottom);
    else ntos_gradient_v(gc, r, th->desktop_top, th->desktop_bottom);
    if (style == NTOS_WALL_SHAPES) {
        struct ntos_rect c1 = ntos_rect_make(r->x + r->w * 62 / 100, r->y - r->h / 4, r->h * 3 / 4, r->h * 3 / 4);
        struct ntos_rect c2 = ntos_rect_make(r->x - r->h / 5, r->y + r->h / 2, r->h, r->h);
        ntos_round_rect(gc, &c1, c1.w / 2, ntos_scale_alpha(th->accent, 46), 0);
        ntos_round_rect(gc, &c2, c2.w / 2, ntos_scale_alpha(th->accent_soft, 120), 0);
    } else if (style == NTOS_WALL_FOX) {
        int lh = r->h / 2, lw = ntos_logo_width(lh);
        struct ntos_rect g = ntos_rect_make(r->x + r->w / 2 - lh, r->y + r->h / 2 - lh, lh * 2, lh * 2);
        ntos_round_rect(gc, &g, g.w / 2, ntos_scale_alpha(th->accent_soft, 110), 0);
        ntos_logo_draw(gc, th, th->is_dark ? NTOS_LOGO_DARK : NTOS_LOGO_LIGHT, r->x + r->w / 2 - lw / 2, r->y + r->h / 2 - lh / 2, lh);
    } else if (style == NTOS_WALL_PICTURE && thumb) {
        struct ntos_surface t = { (uint32_t *)thumb, THUMB_W, THUMB_H, THUMB_W, 0 };
        ntos_blit(gc, r->x, r->y, &t, NULL);                      /* the tile is THUMB_W x THUMB_H */
    } else if (style == NTOS_WALL_PICTURE) {                     /* none chosen yet: a little landscape, sun and two hills */
        struct ntos_rect sun = ntos_rect_make(r->x + r->w * 68 / 100, r->y + r->h / 6, r->h / 4, r->h / 4);
        struct ntos_rect h1 = ntos_rect_make(r->x - r->w / 4, r->y + r->h * 55 / 100, r->w * 3 / 4, r->h);
        struct ntos_rect h2 = ntos_rect_make(r->x + r->w * 35 / 100, r->y + r->h * 62 / 100, r->w * 4 / 5, r->h);
        ntos_round_rect(gc, &sun, sun.w / 2, th->accent_soft, 0);
        ntos_round_rect(gc, &h1, h1.h / 2, ntos_scale_alpha(th->accent, 140), 0);
        ntos_round_rect(gc, &h2, h2.h / 2, th->accent, 0);
    }
    struct ntos_rect bar = ntos_rect_make(r->x, r->y + r->h - 7, r->w, 7);
    ntos_fill_rect(gc, &bar, th->taskbar);
    ntos_gc_restore_clip(gc, old);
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


/* ---- Date & time ---- */
/* standard offset, summer-time rule, label */
static const struct { int16_t min; uint8_t dst; const char *label; } TZ[] = {
    { -720, 0, "UTC-12:00  Baker Island" }, { -660, 0, "UTC-11:00  Pago Pago" },
    { -600, 0, "UTC-10:00  Honolulu" }, { -540, NTOS_DST_US, "UTC-09:00  Anchorage" },
    { -480, NTOS_DST_US, "UTC-08:00  Los Angeles, Vancouver" }, { -420, NTOS_DST_US, "UTC-07:00  Denver, Edmonton" },
    { -420, 0, "UTC-07:00  Phoenix" }, { -360, NTOS_DST_US, "UTC-06:00  Chicago, Winnipeg" },
    { -360, 0, "UTC-06:00  Mexico City, Costa Rica" }, { -300, NTOS_DST_US, "UTC-05:00  New York, Toronto" },
    { -300, 0, "UTC-05:00  Bogot\xC3\xA1, Lima" }, { -240, NTOS_DST_US, "UTC-04:00  Halifax" },
    { -240, 0, "UTC-04:00  Caracas, La Paz" }, { -210, NTOS_DST_US, "UTC-03:30  St. John's" },
    { -180, 0, "UTC-03:00  S\xC3\xA3o Paulo, Buenos Aires" }, { -120, 0, "UTC-02:00  South Georgia" },
    { -60, NTOS_DST_EU, "UTC-01:00  Azores" }, { -60, 0, "UTC-01:00  Cape Verde" },
    { 0, NTOS_DST_EU, "UTC  London, Lisbon, Dublin" }, { 0, 0, "UTC  Reykjavik, Accra" },
    { 60, NTOS_DST_EU, "UTC+01:00  Paris, Berlin, Rome, Madrid" }, { 60, 0, "UTC+01:00  Lagos, Algiers" },
    { 120, NTOS_DST_EU, "UTC+02:00  Athens, Helsinki, Kyiv" }, { 120, 0, "UTC+02:00  Cairo, Johannesburg" },
    { 180, 0, "UTC+03:00  Moscow, Istanbul, Riyadh" }, { 210, 0, "UTC+03:30  Tehran" },
    { 240, 0, "UTC+04:00  Dubai, Baku" }, { 270, 0, "UTC+04:30  Kabul" },
    { 300, 0, "UTC+05:00  Karachi, Tashkent" }, { 330, 0, "UTC+05:30  Mumbai, New Delhi" },
    { 345, 0, "UTC+05:45  Kathmandu" }, { 360, 0, "UTC+06:00  Dhaka, Almaty" },
    { 390, 0, "UTC+06:30  Yangon" }, { 420, 0, "UTC+07:00  Bangkok, Jakarta, Hanoi" },
    { 480, 0, "UTC+08:00  Beijing, Singapore, Perth" }, { 540, 0, "UTC+09:00  Tokyo, Seoul" },
    { 570, NTOS_DST_AU, "UTC+09:30  Adelaide" }, { 570, 0, "UTC+09:30  Darwin" },
    { 600, NTOS_DST_AU, "UTC+10:00  Sydney, Melbourne" }, { 600, 0, "UTC+10:00  Brisbane" },
    { 660, 0, "UTC+11:00  Noum\xC3\xA9" "a, Solomon Islands" }, { 720, NTOS_DST_NZ, "UTC+12:00  Auckland" },
    { 720, 0, "UTC+12:00  Fiji" }, { 780, 0, "UTC+13:00  Tonga, Samoa" },
    { 840, 0, "UTC+14:00  Kiritimati" },
};
#define NTZ ((int)(sizeof TZ / sizeof TZ[0]))

static int tz_index(int min, int dst)
{
    int best = -1;
    for (int i = 0; i < NTZ; i++) if (TZ[i].min == min) { if (TZ[i].dst == dst) return i; if (best < 0) best = i; }
    return best >= 0 ? best : 18;                                     /* London */
}

static void time_load(struct app *a)
{
    struct st *s = ST(a);
    memset(&s->tc, 0, sizeof s->tc);
    s->tc_ok = a->env->time_config && a->env->time_config(a->env->ctx, 0, &s->tc) == 0;
    char v[8] = "";
    s->ntp = !(a->env->pref_get && a->env->pref_get(a->env->ctx, "time", "ntp", v, sizeof v) == 0 && v[0] == '0');
}

static void time_apply(struct app *a)                     /* zone / clock mode: live and saved */
{
    struct st *s = ST(a);
    if (!s->tc_ok) return;
    a->env->time_config(a->env->ctx, &s->tc, 0);
    if (a->env->pref_set) {
        char b[8];
        b[0] = 0;
        int v = s->tc.tz_min;
        if (v < 0) { app_cat(b, sizeof b, "-"); v = -v; }
        app_cat_u(b, sizeof b, (uint64_t)v);
        a->env->pref_set(a->env->ctx, "time", "tz", b);
        a->env->pref_set(a->env->ctx, "time", "rtc", s->tc.rtc_local ? "local" : "utc");
        b[0] = 0;
        app_cat_u(b, sizeof b, s->tc.dst);
        a->env->pref_set(a->env->ctx, "time", "dst", b);
    }
    app_invalidate(a);
}

static void civil(uint64_t t, int *y, int *mo, int *d, int *wd)
{
    int64_t days = (int64_t)(t / 86400), z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *mo = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*mo <= 2));
    *wd = (int)((days + 4) % 7);
}

static void two(char *b, size_t n, int v) { if (v < 10) app_cat(b, n, "0"); app_cat_u(b, n, (uint64_t)v); }

/* "Friday 4 December 2026, 21:41:07" in local time */
static void local_text(struct app *a, char *b, size_t n)
{
    static const char *const WD[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *const MO[12] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                        "September", "October", "November", "December" };
    struct st *s = ST(a);
    int64_t u = (int64_t)a->env->utc_now(a->env->ctx);
    uint64_t t = (uint64_t)(u + ntos_utc_offset(&s->tc, u));
    int y, mo, d, wd;
    civil(t, &y, &mo, &d, &wd);
    int sod = (int)(t % 86400), h = sod / 3600;
    b[0] = 0;
    app_cat(b, n, WD[wd]); app_cat(b, n, " "); app_cat_u(b, n, (uint64_t)d); app_cat(b, n, " ");
    app_cat(b, n, MO[mo - 1]); app_cat(b, n, " "); app_cat_u(b, n, (uint64_t)y); app_cat(b, n, ",  ");
    if (clock24(a)) two(b, n, h); else app_cat_u(b, n, (uint64_t)(h % 12 ? h % 12 : 12));
    app_cat(b, n, ":"); two(b, n, sod / 60 % 60); app_cat(b, n, ":"); two(b, n, sod % 60);
    if (!clock24(a)) app_cat(b, n, h >= 12 ? " PM" : " AM");
}

static struct ntos_rect tfmt_rect(struct app *a, int i)  { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x + 130 + i * 128, m.y + 70, 120, 32); }
static struct ntos_rect tzbox_rect(struct app *a)        { struct ntos_rect m = main_rect(a); int w = m.w - 130 - 2 * 36; if (w > 300) w = 300; return ntos_rect_make(m.x + 130, m.y + 118, w, 32); }
static struct ntos_rect tzbtn_rect(struct app *a, int i) { struct ntos_rect b = tzbox_rect(a); return ntos_rect_make(b.x + b.w + 4 + i * 36, b.y, 32, 32); }
static struct ntos_rect tchk_rect(struct app *a, int i)  { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 170 + i * 34, m.w > 460 ? 460 : m.w, 24); }
static struct ntos_rect tbtn_rect(struct app *a, int i)  { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x + i * 182, m.y + 250, i ? 190 : 170, 32); }

static void paint_time(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    char now[80] = "";
    if (a->env->utc_now) local_text(a, now, sizeof now);
    heading(gc, th, m, "Date & time", now[0] ? now : "Clock format shown in the taskbar.");
    int fy = (32 - ntos_font_height(f)) / 2;
    struct ntos_rect r0 = tfmt_rect(a, 0);
    ntos_font_draw(gc, f, m->x, r0.y + fy, "Clock", -1, th->text);
    static const char *const FMT[2] = { "12-hour", "24-hour" };
    for (int i = 0; i < 2; i++) {
        struct ntos_rect r = tfmt_rect(a, i);
        app_button(a, gc, th, &r, FMT[i], clock24(a) == i ? NTOS_UI_DEFAULT : 0);
    }
    if (!s->tc_ok) return;
    struct ntos_rect zb = tzbox_rect(a);
    ntos_font_draw(gc, f, m->x, zb.y + fy, "Time zone", -1, th->text);
    ntos_ui_textfield(gc, th, &zb, TZ[tz_index(s->tc.tz_min, s->tc.dst)].label, "", -1, app_hot(a, &zb) ? NTOS_UI_HOVER : 0);
    for (int i = 0; i < 2; i++) { struct ntos_rect r = tzbtn_rect(a, i); app_button(a, gc, th, &r, i ? ">" : "<", 0); }
    static const char *const CHK[2] = { "The PC's clock keeps local time (as Windows does)", "Set the time automatically from the internet" };
    for (int i = 0; i < 2; i++) {
        struct ntos_rect r = tchk_rect(a, i);
        ntos_ui_checkbox(gc, th, r.x, r.y, CHK[i], (i ? s->ntp : s->tc.rtc_local) ? NTOS_UI_CHECKED : 0);
    }
    static const char *const BTN[2] = { "Sync now", "Set date and time..." };
    for (int i = 0; i < 2; i++) {
        struct ntos_rect r = tbtn_rect(a, i);
        app_button(a, gc, th, &r, BTN[i], (i == 0 && (!a->env->time_sync || s->sync_pending)) || (i == 1 && !a->env->time_set) ? NTOS_UI_DISABLED : 0);
    }
    const char *msg = s->sync_pending ? "Asking pool.ntp.org for the time..." : s->tmsg;
    if (msg[0]) ntos_font_draw(gc, f, m->x, m->y + 296, msg, -1, th->text_dim);
    note(gc, th, m->x, m->y + 330, m->w > 460 ? 460 : m->w,
         "Daylight saving time is not switched automatically: choose the offset that is in use now. Internet time only "
         "corrects NTOS's own clock; the PC's hardware clock changes only with Set date and time.");
}

static void time_zone_step(struct app *a, int d)
{
    struct st *s = ST(a);
    if (!s->tc_ok) return;
    int i = tz_index(s->tc.tz_min, s->tc.dst) + d;
    if (i < 0) i = NTZ - 1;
    if (i >= NTZ) i = 0;
    s->tc.tz_min = TZ[i].min;
    s->tc.dst = TZ[i].dst;
    time_apply(a);
}

static void time_set_prompt(struct app *a)
{
    char now[24] = "";
    struct st *s = ST(a);
    int64_t u = (int64_t)a->env->utc_now(a->env->ctx);
    uint64_t t = (uint64_t)(u + ntos_utc_offset(&s->tc, u));
    int y, mo, d, wd;
    civil(t, &y, &mo, &d, &wd);
    app_cat_u(now, sizeof now, (uint64_t)y); app_cat(now, sizeof now, "-"); two(now, sizeof now, mo); app_cat(now, sizeof now, "-");
    two(now, sizeof now, d); app_cat(now, sizeof now, " "); two(now, sizeof now, (int)(t % 86400 / 3600)); app_cat(now, sizeof now, ":");
    two(now, sizeof now, (int)(t / 60 % 60));
    app_prompt(a, D_TIME_SET, "Set date and time", "Local date and time (YYYY-MM-DD HH:MM)", now);
}

/* "YYYY-MM-DD HH:MM[:SS]" local -> unix UTC, or -1 */
static int64_t time_parse(const char *t, const struct ntos_time_config *tc)
{
    int v[6] = { 0, 0, 0, 0, 0, 0 }, k = 0;
    for (const char *p = t; *p && k < 6; ) {
        if (*p < '0' || *p > '9') { p++; continue; }
        while (*p >= '0' && *p <= '9') { v[k] = v[k] * 10 + (*p++ - '0'); if (v[k] > 10000) return -1; }
        k++;
    }
    if (k < 5 || v[0] < 2000 || v[0] > 2099 || v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 59) return -1;
    int64_t y = v[0] - (v[1] <= 2), era = y / 400, yoe = y - era * 400;
    int64_t doy = (153 * (v[1] + (v[1] > 2 ? -3 : 9)) + 2) / 5 + v[2] - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t l = (era * 146097 + doe - 719468) * 86400 + v[3] * 3600 + v[4] * 60 + v[5];
    return l - ntos_utc_offset(tc, l - (int64_t)tc->tz_min * 60);
}

static void time_set_done(struct app *a, const char *text)
{
    struct st *s = ST(a);
    int64_t t = time_parse(text, &s->tc);
    int r = t < 0 ? -NTOS_EINVAL : a->env->time_set(a->env->ctx, (uint64_t)t);
    if (r < 0) {
        app_msgbox(a, D_TIME_ERR, "Date & time", t < 0 ? "Type the date and time like 2026-12-04 21:30 (years 2000 to 2099)."
                                                       : "The clock could not be set.", "OK", 0, 0);
        return;
    }
    app_copy(s->tmsg, sizeof s->tmsg, "The PC's clock was set.");
}

static void time_sync_now(struct app *a)
{
    struct st *s = ST(a);
    int64_t delta = 0;
    int r = a->env->time_sync(a->env->ctx, &delta);
    s->sync_pending = 0;
    if (r < 0) {
        app_copy(s->tmsg, sizeof s->tmsg, "Internet time failed: ");
        app_cat(s->tmsg, sizeof s->tmsg, app_err_text(r));
    } else {
        app_copy(s->tmsg, sizeof s->tmsg, "Synchronised with pool.ntp.org");
        if (delta) {
            app_cat(s->tmsg, sizeof s->tmsg, delta > 0 ? ": clock moved forward " : ": clock moved back ");
            app_cat_u(s->tmsg, sizeof s->tmsg, (uint64_t)(delta < 0 ? -delta : delta));
            app_cat(s->tmsg, sizeof s->tmsg, " s");
        } else app_cat(s->tmsg, sizeof s->tmsg, ": the clock was right.");
    }
    app_invalidate(a);
}

static int time_click(struct app *a, int x, int y)
{
    struct st *s = ST(a);
    for (int i = 0; i < 2; i++) { struct ntos_rect r = tfmt_rect(a, i); if (ntos_rect_contains(&r, x, y)) { set_clock24(a, i); return 1; } }
    if (!s->tc_ok) return 0;
    for (int i = 0; i < 2; i++) { struct ntos_rect r = tzbtn_rect(a, i); if (ntos_rect_contains(&r, x, y)) { time_zone_step(a, i ? 1 : -1); return 1; } }
    struct ntos_rect zb = tzbox_rect(a);
    if (ntos_rect_contains(&zb, x, y)) { time_zone_step(a, 1); return 1; }
    for (int i = 0; i < 2; i++) {
        struct ntos_rect r = tchk_rect(a, i);
        if (!ntos_rect_contains(&r, x, y)) continue;
        if (i == 0) { s->tc.rtc_local = !s->tc.rtc_local; time_apply(a); }
        else {
            s->ntp = !s->ntp;
            if (a->env->pref_set) a->env->pref_set(a->env->ctx, "time", "ntp", s->ntp ? "1" : "0");
            app_invalidate(a);
        }
        return 1;
    }
    struct ntos_rect b0 = tbtn_rect(a, 0), b1 = tbtn_rect(a, 1);
    if (ntos_rect_contains(&b0, x, y) && a->env->time_sync && !s->sync_pending) { s->sync_pending = 1; s->tmsg[0] = 0; app_invalidate(a); return 1; }
    if (ntos_rect_contains(&b1, x, y) && a->env->time_set) { time_set_prompt(a); return 1; }
    return 0;
}

/* ---- Mouse ---- */
static void mouse_load(struct app *a)
{
    struct st *s = ST(a);
    memset(&s->ic, 0, sizeof s->ic);
    s->ic_ok = a->env->input_config && a->env->input_config(a->env->ctx, 0, &s->ic) == 0;
}

static void mouse_apply(struct app *a)
{
    struct st *s = ST(a);
    if (!s->ic_ok) return;
    a->env->input_config(a->env->ctx, &s->ic, 0);
    if (a->env->pref_set) {
        char b[4] = "";
        app_cat_u(b, sizeof b, s->ic.speed);
        a->env->pref_set(a->env->ctx, "mouse", "speed", b);
        a->env->pref_set(a->env->ctx, "mouse", "accel", s->ic.accel ? "1" : "0");
        a->env->pref_set(a->env->ctx, "mouse", "left", s->ic.left_handed ? "1" : "0");
        a->env->pref_set(a->env->ctx, "mouse", "natural", s->ic.natural_scroll ? "1" : "0");
        char d[6] = "";
        app_cat_u(d, sizeof d, s->ic.dblclick_ms);
        a->env->pref_set(a->env->ctx, "mouse", "dblclick", d);
    }
    a->dbl_ms = s->ic.dblclick_ms;                                          /* this window follows at once; others at their next start */
    app_invalidate(a);
}

static struct ntos_rect spd_rect(struct app *a)         { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 112, m.w > 320 ? 320 : m.w, 24); }
static struct ntos_rect mchk_rect(struct app *a, int i) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 176 + i * 34, m.w > 460 ? 460 : m.w, 24); }

/* double-click speed: 8 steps, Slow (900 ms) on the left to Fast (200 ms) on the right */
static struct ntos_rect dbl_rect(struct app *a)  { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 330, m.w > 320 ? 320 : m.w, 24); }
static struct ntos_rect dtest_rect(struct app *a) { struct ntos_rect r = dbl_rect(a); return ntos_rect_make(r.x + r.w + 24, r.y - 30, 120, 60); }
static int dbl_step(int ms) { int i = (NTOS_DBLCLICK_MAX - ms + 50) / 100; return i < 0 ? 0 : i > 7 ? 7 : i; }

static void dbl_at(struct app *a, int x)
{
    struct st *s = ST(a);
    struct ntos_rect r = dbl_rect(a);
    int i = ((x - r.x) * 7 + r.w / 2) / (r.w > 0 ? r.w : 1);
    if (i < 0) i = 0;
    if (i > 7) i = 7;
    int ms = NTOS_DBLCLICK_MAX - i * 100;
    if (ms != s->ic.dblclick_ms) { s->ic.dblclick_ms = (uint16_t)ms; mouse_apply(a); }
}

static void spd_at(struct app *a, int x)
{
    struct st *s = ST(a);
    struct ntos_rect r = spd_rect(a);
    int v = 1 + ((x - r.x) * 9 + r.w / 2) / (r.w > 0 ? r.w : 1);
    if (v < 1) v = 1;
    if (v > 10) v = 10;
    if (v != s->ic.speed) { s->ic.speed = (uint8_t)v; mouse_apply(a); }
}

/* ---- Lock screen: a password (salted hash in /config/lock.conf), lock at start ---- */
static struct ntos_rect lk_field(struct app *a, int i) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 140 + i * 64, 260, NTOS_CTRL_H); }
static struct ntos_rect lk_btn(struct app *a, int i) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x + i * 172, m.y + 268, 160, NTOS_CTRL_H); }
#define LK_IDLE_N 6
static const int lk_idle_s[LK_IDLE_N] = { 0, 60, 300, 600, 900, 1800 };
static const char *const lk_idle_l[LK_IDLE_N] = { "Never", "1 min", "5 min", "10 min", "15 min", "30 min" };
static struct ntos_rect lk_idle_btn(struct app *a, int i) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x + 96 + i * 66, m.y + 380, 60, 28); }
static struct ntos_rect lk_chk(struct app *a) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 346, m.w > 460 ? 460 : m.w, 24); }

static void lk_wipe(struct st *s)
{
    memset(s->lk_pw, 0, sizeof s->lk_pw);
    s->lk_len[0] = s->lk_len[1] = 0;
}

static void lock_load(struct app *a)
{
    struct st *s = ST(a);
    char h[72] = "", v[8] = "";
    s->lk_has = a->env->pref_get && !a->env->pref_get(a->env->ctx, "lock", "hash", h, sizeof h) && strlen(h) == 64;
    s->lk_atstart = s->lk_has && a->env->pref_get && !a->env->pref_get(a->env->ctx, "lock", "atstart", v, sizeof v) && v[0] == '1';
    s->lk_idle = 0;
    if (a->env->pref_get && !a->env->pref_get(a->env->ctx, "lock", "idle", v, sizeof v))
        for (const char *p = v; *p >= '0' && *p <= '9' && s->lk_idle < 100000; p++) s->lk_idle = s->lk_idle * 10 + (*p - '0');
    s->lk_focus = 0; s->lk_msg = NULL; s->lk_err = 0;
    lk_wipe(s);
}

static void lk_say(struct app *a, const char *msg, int err) { ST(a)->lk_msg = msg; ST(a)->lk_err = err; app_invalidate(a); }

static void lock_set(struct app *a)
{
    struct st *s = ST(a);
    uint8_t salt[16];
    if (!s->lk_len[0]) { lk_say(a, "Type a password first.", 1); s->lk_focus = 1; return; }
    if (strcmp(s->lk_pw[0], s->lk_pw[1])) { lk_say(a, "The two passwords are different. Type them again.", 1); lk_wipe(s); s->lk_focus = 1; return; }
    if (!a->env->pref_set || !a->env->random || a->env->random(a->env->ctx, salt, sizeof salt)) { lk_say(a, "Could not save the password.", 1); return; }
    static const char hex[] = "0123456789abcdef";
    char sh[33], h[65];
    for (int i = 0; i < 16; i++) { sh[2 * i] = hex[salt[i] >> 4]; sh[2 * i + 1] = hex[salt[i] & 15]; }
    sh[32] = 0;
    ntos_pw_hash(sh, s->lk_pw[0], h);
    lk_wipe(s);
    if (a->env->pref_set(a->env->ctx, "lock", "salt", sh) || a->env->pref_set(a->env->ctx, "lock", "hash", h)) { lk_say(a, "Could not save the password.", 1); return; }
    s->lk_has = 1; s->lk_focus = 0;
    if (a->env->log) a->env->log(a->env->ctx, "NTOS: settings: lock password set");
    lk_say(a, "Password saved. Press Win+L to lock the screen.", 0);
}

static void lock_remove(struct app *a)
{
    struct st *s = ST(a);
    if (!a->env->pref_set || a->env->pref_set(a->env->ctx, "lock", "hash", "") || a->env->pref_set(a->env->ctx, "lock", "atstart", "0")) {
        lk_say(a, "Could not remove the password.", 1);
        return;
    }
    s->lk_has = 0; s->lk_atstart = 0;
    lk_say(a, "Password removed: Enter opens the lock screen.", 0);
}

/* ---- Add-ons: packages on add-on disks (USB stick, floppy, CD, the boot disk) and the installed ones ---------------- */
static const char *const ADD_MOUNTS[] = { "/disk", "/floppy", "/cdrom", "/usb", "/usb2", "/usb3", "/usb4" };
#define ADD_ROW 44
#define ADD_SHOW 3

static void js_load(struct app *a);

static void addons_scan(struct app *a)
{
    struct st *s = ST(a);
    const struct app_fs *fs = a->env->fs;
    s->nad = s->nai = 0;
    if (!fs) return;
    for (unsigned i = 0; i < sizeof ADD_MOUNTS / sizeof ADD_MOUNTS[0] && s->nad < ADD_MAX; i++) {
        struct fs_stat st;
        if (fs->stat(fs->ctx, ADD_MOUNTS[i], &st) || !st.is_dir) continue;
        s->nad += addon_list_disk(fs, ADD_MOUNTS[i], s->ad + s->nad, s->adp + s->nad, ADD_MAX - s->nad);
    }
    s->nai = addon_list_installed(fs, ADDON_ROOT, s->ai, ADD_MAX);
    js_load(a);
    s->a_scan_at = app_now(a);
    app_invalidate(a);
}

static int addon_installed(struct st *s, const char *name)
{
    for (int i = 0; i < s->nai; i++) if (!strcmp(s->ai[i].name, name)) return i;
    return -1;
}

static struct ntos_rect ad_row(struct app *a, int i)  { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 94 + i * ADD_ROW, m.w, ADD_ROW - 4); }
static struct ntos_rect ai_row(struct app *a, int i)  { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 260 + i * ADD_ROW, m.w, ADD_ROW - 4); }
static struct ntos_rect add_btn(struct ntos_rect row) { return ntos_rect_make(row.x + row.w - 112, row.y + (row.h - NTOS_CTRL_H) / 2, 104, NTOS_CTRL_H); }
static struct ntos_rect add_keep(struct app *a)       { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 418, m.w, 22); }
static struct ntos_rect add_js(struct app *a)         { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 448, m.w, 22); }
#define JS_BIN "/addons/javascript/bin/qjs"

static void js_load(struct app *a)                     /* /config/browser.conf js=1|0 (missing = on), only with the add-on */
{
    struct st *s = ST(a);
    struct fs_stat st;
    char v[8];
    if (!a->env->fs || a->env->fs->stat(a->env->fs->ctx, JS_BIN, &st)) { s->a_js = -1; return; }
    s->a_js = !(a->env->pref_get && !a->env->pref_get(a->env->ctx, "browser", "js", v, sizeof v) && v[0] == '0');
}

static void addon_row(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, struct ntos_rect r, const struct addon_info *ai,
                      const char *where, const char *btn)
{
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cf = ntos_font_get(NTOS_FONT_CAPTION);
    ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, th->surface, th->border);
    char t[80] = "";
    app_cat(t, sizeof t, ai->title);
    if (ai->version[0]) { app_cat(t, sizeof t, "  "); app_cat(t, sizeof t, ai->version); }
    ntos_font_draw(gc, f, r.x + 12, r.y + 4, t, -1, th->text);
    char sz[24], line[200] = "";
    fs_format_size(ai->payload, sz, sizeof sz);
    if (where) { app_cat(line, sizeof line, where); app_cat(line, sizeof line, "  -  "); }
    app_cat(line, sizeof line, sz);
    if (ai->desc[0]) { app_cat(line, sizeof line, "  -  "); app_cat(line, sizeof line, ai->desc); }
    struct ntos_rect b = add_btn(r);
    int w = b.x - r.x - 20;
    ntos_font_draw(gc, cf, r.x + 12, r.y + r.h - ntos_font_height(cf) - 4, line, ntos_font_fit(cf, line, -1, w), th->text_dim);
    if (btn) ntos_ui_button(gc, th, &b, btn, app_hot(a, &b) ? NTOS_UI_HOVER : 0);
}

static void paint_addons(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    heading(gc, th, m, "Add-ons", "Extra software from add-on disks: USB sticks, floppies, CDs.");
    ntos_font_draw(gc, f, m->x, m->y + 70, "On disks", -1, th->text_dim);
    for (int i = 0; i < s->nad && i < ADD_SHOW; i++) {
        char where[FS_PATH_MAX];
        fs_dirname(s->adp[i], where, sizeof where);
        int k = addon_installed(s, s->ad[i].name);
        const char *btn = s->a_pending == i + 1 ? "Installing..." : k < 0 ? "Install" : strcmp(s->ai[k].version, s->ad[i].version) ? "Update" : "Reinstall";
        addon_row(a, gc, th, ad_row(a, i), &s->ad[i], where, btn);
    }
    if (!s->nad)
        note(gc, th, m->x, m->y + 98, m->w, "No add-on disk found. NTOS runs from RAM, so you can take the NTOS disk out and put an add-on disk in. "
                                           "Add-ons are ADDONS/NAME.NPK files on the disk.");
    ntos_font_draw(gc, f, m->x, m->y + 236, "Installed", -1, th->text_dim);
    for (int i = 0; i < s->nai && i < ADD_SHOW; i++) addon_row(a, gc, th, ai_row(a, i), &s->ai[i], NULL, "Remove");
    if (!s->nai) ntos_font_draw(gc, f, m->x, m->y + 264, "None yet.", -1, th->text_dim);
    if (s->amsg[0]) ntos_font_draw(gc, f, m->x, m->y + 394, s->amsg, ntos_font_fit(f, s->amsg, -1, m->w), s->aerr ? th->danger : th->text_dim);
    struct ntos_rect c = add_keep(a);
    ntos_ui_checkbox(gc, th, c.x, c.y, "Copy add-ons to the NTOS disk, so they come back after a restart", s->a_keep ? NTOS_UI_CHECKED : 0);
    if (s->a_js >= 0) {
        struct ntos_rect j = add_js(a);
        ntos_ui_checkbox(gc, th, j.x, j.y, "Run JavaScript on web pages (from the next page you open)", s->a_js ? NTOS_UI_CHECKED : 0);
    }
}

/* the boot-time list in /config/addons.conf: name=package path (empty value: removed) */
static void addon_record(struct app *a, const char *name, const char *path)
{
    if (a->env->pref_set) a->env->pref_set(a->env->ctx, "addons", name, path);
}

static void addon_do_install(struct app *a, int i)
{
    struct st *s = ST(a);
    const struct app_fs *fs = a->env->fs;
    struct addon_info ai;
    char bad[64], src[FS_PATH_MAX];
    memcpy(src, s->adp[i], sizeof src);
    int r = addon_install(fs, a->env->realloc, a->env->ctx, src, ADDON_ROOT, &ai, bad, sizeof bad);
    s->aerr = r < 0;
    if (r < 0) {
        app_copy(s->amsg, sizeof s->amsg, "Could not install: ");
        app_cat(s->amsg, sizeof s->amsg, r == -NTOS_EINVAL ? "the package is damaged or unsafe" : fs_error_text(r));
        if (bad[0]) { app_cat(s->amsg, sizeof s->amsg, " ("); app_cat(s->amsg, sizeof s->amsg, bad); app_cat(s->amsg, sizeof s->amsg, ")"); }
        if (a->env->log) a->env->log(a->env->ctx, "NTOS: addons: install failed");
        addons_scan(a);
        return;
    }
    const char *keep = src;
    char copy[FS_PATH_MAX];
    struct fs_stat st;
    if (s->a_keep && strncmp(src, "/disk/", 6) && !fs->stat(fs->ctx, "/disk", &st)) {   /* a copy on the boot disk */
        fs->mkdir(fs->ctx, "/disk/ADDONS");
        if (fs_join(copy, sizeof copy, "/disk/ADDONS", fs_base(src)) == 0 && fs_copy_tree(fs, a->env->realloc, a->env->ctx, src, copy) == 0) keep = copy;
        else { fs->unlink(fs->ctx, copy); s->aerr = 1; }
    }
    addon_record(a, ai.name, s->a_keep || !strncmp(src, "/disk/", 6) ? keep : "");
    app_copy(s->amsg, sizeof s->amsg, s->aerr ? "Installed, but there was no room for a copy on the NTOS disk: " : "Installed: ");
    app_cat(s->amsg, sizeof s->amsg, ai.title);
    if (!s->aerr) app_cat(s->amsg, sizeof s->amsg, ai.napps ? ". Its apps are in the Start menu." : ".");
    if (a->env->log) a->env->log(a->env->ctx, "NTOS: addons: installed");
    addons_scan(a);
}

static void addon_do_remove(struct app *a, int i)
{
    struct st *s = ST(a);
    char title[sizeof s->ai[0].title], name[sizeof s->ai[0].name];
    app_copy(title, sizeof title, s->ai[i].title);
    app_copy(name, sizeof name, s->ai[i].name);
    int r = addon_remove(a->env->fs, a->env->realloc, a->env->ctx, ADDON_ROOT, name);
    s->aerr = r < 0;
    if (r < 0) { app_copy(s->amsg, sizeof s->amsg, "Could not remove: "); app_cat(s->amsg, sizeof s->amsg, fs_error_text(r)); }
    else {
        addon_record(a, name, "");
        app_copy(s->amsg, sizeof s->amsg, "Removed: ");
        app_cat(s->amsg, sizeof s->amsg, title);
        if (a->env->log) a->env->log(a->env->ctx, "NTOS: addons: removed");
    }
    addons_scan(a);
}

static int addons_click(struct app *a, int x, int y)
{
    struct st *s = ST(a);
    if (s->a_pending) return 1;
    for (int i = 0; i < s->nad && i < ADD_SHOW; i++) {
        struct ntos_rect b = add_btn(ad_row(a, i));
        if (ntos_rect_contains(&b, x, y)) { s->a_pending = i + 1; s->amsg[0] = 0; app_invalidate(a); return 1; }   /* tick installs */
    }
    for (int i = 0; i < s->nai && i < ADD_SHOW; i++) {
        struct ntos_rect b = add_btn(ai_row(a, i));
        if (ntos_rect_contains(&b, x, y)) { addon_do_remove(a, i); return 1; }
    }
    struct ntos_rect c = add_keep(a);
    if (ntos_rect_contains(&c, x, y)) {
        s->a_keep = !s->a_keep;
        if (a->env->pref_set) a->env->pref_set(a->env->ctx, "addons", "_keep", s->a_keep ? "1" : "0");
        app_invalidate(a);
        return 1;
    }
    struct ntos_rect j = add_js(a);
    if (s->a_js >= 0 && ntos_rect_contains(&j, x, y)) {
        s->a_js = !s->a_js;
        if (a->env->pref_set && a->env->pref_set(a->env->ctx, "browser", "js", s->a_js ? "1" : "0")) {
            s->aerr = 1; app_copy(s->amsg, sizeof s->amsg, "Could not save the JavaScript setting.");
        } else if (a->env->log) a->env->log(a->env->ctx, s->a_js ? "NTOS: settings: javascript on" : "NTOS: settings: javascript off");
        app_invalidate(a);
        return 1;
    }
    return 0;
}

static void addons_enter(struct app *a)
{
    struct st *s = ST(a);
    char v[8];
    s->a_keep = !(a->env->pref_get && !a->env->pref_get(a->env->ctx, "addons", "_keep", v, sizeof v) && v[0] == '0');
    s->amsg[0] = 0; s->aerr = 0; s->a_pending = 0;
    addons_scan(a);
}

/* settings --addons-boot: the desktop runs this at start; installs again what /config/addons.conf lists */
static int addons_boot(const struct app_env *env, int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "--addons-boot")) return 2;
    char *text = NULL;
    size_t len = 0;
    if (fs_read_file(env->fs, env->realloc, env->ctx, "/config/addons.conf", &text, &len) < 0) return 0;
    int n = 0;
    for (char *p = text; p && *p; ) {
        char *e = strchr(p, '\n');
        if (e) *e = 0;
        char *eq = strchr(p, '=');
        size_t l = strlen(p);
        while (l && (p[l - 1] == '\r' || p[l - 1] == ' ')) p[--l] = 0;
        if (eq && p[0] != '#' && p[0] != '_' && eq[1]) {
            *eq = 0;
            struct addon_info ai;
            char line[FS_PATH_MAX + 96] = "NTOS: addons: ";
            int r = addon_install(env->fs, env->realloc, env->ctx, eq + 1, ADDON_ROOT, &ai, NULL, 0);
            app_cat(line, sizeof line, p);
            if (r == 0) { app_cat(line, sizeof line, " installed at start, version "); app_cat(line, sizeof line, ai.version); n++; }
            else { app_cat(line, sizeof line, ": not installed ("); app_cat(line, sizeof line, eq + 1); app_cat(line, sizeof line, ": "); app_cat(line, sizeof line, fs_error_text(r)); app_cat(line, sizeof line, ")"); }
            if (env->log) env->log(env->ctx, line);
        }
        p = e ? e + 1 : NULL;
    }
    env->realloc(env->ctx, text, 0);
    if (env->log) { char line[48] = "NTOS: addons: at start: "; app_cat_u(line, sizeof line, (unsigned)n); app_cat(line, sizeof line, " installed"); env->log(env->ctx, line); }
    return 0;
}

/* ---- Browser: the start page (the browser reads start= from /config/browser.conf when it opens) ---- */
#define BR_N 5
static const char *const br_val[BR_N - 1] = { "", "bookmarks", "duckduckgo", "blank" };
static const char *const br_lbl[BR_N] = { "Automatic: your bookmarks if you have any, else DuckDuckGo", "Bookmarks", "DuckDuckGo search",
                                          "An empty page (type an address)", "This address:" };

static struct ntos_rect br_row(struct app *a, int i) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 104 + i * 34, m.w > 500 ? 500 : m.w, 30); }
static struct ntos_rect br_change(struct app *a) { struct ntos_rect r = br_row(a, BR_N - 1); return ntos_rect_make(r.x + 40, r.y + 38, 120, 30); }
static struct ntos_rect br_hist_chk(struct app *a) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 362, m.w > 500 ? 500 : m.w, 24); }

static int br_choice(const struct st *s)
{
    for (int i = 0; i < BR_N - 1; i++) if (!strcmp(s->br_start, br_val[i])) return i;
    return BR_N - 1;
}

static void br_load(struct app *a)
{
    struct st *s = ST(a);
    s->br_start[0] = 0; s->br_msg = 0; s->br_err = 0;
    if (a->env->pref_get && a->env->pref_get(a->env->ctx, "browser", "start", s->br_start, sizeof s->br_start)) s->br_start[0] = 0;
    char v[8];
    s->br_hist = !(a->env->pref_get && !a->env->pref_get(a->env->ctx, "browser", "history", v, sizeof v) && v[0] == '0');
}

static void br_set(struct app *a, const char *v)
{
    struct st *s = ST(a);
    if (!a->env->pref_set || a->env->pref_set(a->env->ctx, "browser", "start", v)) { s->br_msg = "Could not save the setting."; s->br_err = 1; }
    else {
        app_copy(s->br_start, sizeof s->br_start, v);
        s->br_msg = "Saved: the browser uses it the next time it opens."; s->br_err = 0;
        if (a->env->log) {
            char line[sizeof s->br_start + 40] = "NTOS: settings: browser start ";
            app_cat(line, sizeof line, v[0] ? v : "auto");
            a->env->log(a->env->ctx, line);
        }
    }
    app_invalidate(a);
}

/* an address typed in the prompt: one line, no spaces, something like a host name; the browser adds https:// itself */
static int br_url_ok(const char *u)
{
    size_t n = strlen(u);
    if (n < 3 || n >= sizeof ((struct st *)0)->br_start) return 0;
    int dot = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)u[i];
        if (c <= ' ' || c == 127) return 0;
        if (c == '.' || c == ':') dot = 1;
    }
    for (int i = 0; i < BR_N - 1; i++) if (!strcmp(u, br_val[i])) return 0;   /* a keyword is not an address */
    return dot;
}

static void br_url_done(struct app *a, const char *text)
{
    char u[sizeof ST(a)->br_start];
    const char *p = text;
    while (*p == ' ') p++;
    app_copy(u, sizeof u, p);
    size_t n = strlen(u);
    while (n && u[n - 1] == ' ') u[--n] = 0;
    if (!br_url_ok(u)) { app_msgbox(a, D_BR_ERR, "Browser", "That is not a web address. Type one like example.com or https://example.com/page.", "OK", 0, 0); return; }
    br_set(a, u);
}

static void br_ask_url(struct app *a)
{
    struct st *s = ST(a);
    app_prompt(a, D_BR_URL, "Start page", "Web address", br_choice(s) == BR_N - 1 ? s->br_start : "");
}

static void paint_browser(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    heading(gc, th, m, "Browser", "What the web browser shows when it opens.");
    ntos_font_draw(gc, f, m->x, m->y + 78, "Start page", -1, th->text);
    int ch = br_choice(s);
    for (int i = 0; i < BR_N; i++) {
        struct ntos_rect r = br_row(a, i);
        int sel = ch == i;
        if (app_hot(a, &r)) ntos_round_rect(gc, &r, 6, th->surface_alt, 0);
        circle(gc, r.x + 20, r.y + r.h / 2, 7, sel ? th->accent : th->bg, sel ? 0 : th->border);
        if (sel) circle(gc, r.x + 20, r.y + r.h / 2, 3, th->accent_text, 0);
        int tx = r.x + 40, ty = r.y + (r.h - ntos_font_height(f)) / 2;
        ntos_font_draw(gc, f, tx, ty, br_lbl[i], ntos_font_fit(f, br_lbl[i], -1, r.w - 48), th->text);
        if (i == BR_N - 1 && sel) {
            int lx = tx + ntos_font_width(f, br_lbl[i], -1) + 8;
            ntos_font_draw_ellipsis(gc, f, lx, ty, s->br_start, -1, r.x + r.w - lx, th->text_dim);
        }
    }
    struct ntos_rect cb = br_change(a);
    app_button(a, gc, th, &cb, ch == BR_N - 1 ? "Change..." : "Choose...", 0);
    if (s->br_msg) ntos_font_draw(gc, f, m->x, cb.y + cb.h + 16, s->br_msg, -1, s->br_err ? th->danger : th->text_dim);
    struct ntos_rect hc = br_hist_chk(a);
    ntos_ui_checkbox(gc, th, hc.x, hc.y, "Keep a history of visited pages (on this computer only)", s->br_hist ? NTOS_UI_CHECKED : 0);
    note(gc, th, m->x, m->y + 400, m->w > 500 ? 500 : m->w,
         "Alt+Home in the browser goes to the address chosen here. With Bookmarks or an empty page, Alt+Home opens DuckDuckGo.");
}

static int browser_click(struct app *a, int x, int y)
{
    for (int i = 0; i < BR_N; i++) {
        struct ntos_rect r = br_row(a, i);
        if (!ntos_rect_contains(&r, x, y)) continue;
        if (i == BR_N - 1) br_ask_url(a); else br_set(a, br_val[i]);
        return 1;
    }
    struct ntos_rect cb = br_change(a);
    if (ntos_rect_contains(&cb, x, y)) { br_ask_url(a); return 1; }
    struct ntos_rect hc = br_hist_chk(a);
    if (ntos_rect_contains(&hc, x, y)) {
        struct st *s = ST(a);
        if (!a->env->pref_set || a->env->pref_set(a->env->ctx, "browser", "history", s->br_hist ? "0" : "1")) { s->br_msg = "Could not save the setting."; s->br_err = 1; }
        else {
            s->br_hist = !s->br_hist; s->br_msg = 0;
            if (a->env->log) a->env->log(a->env->ctx, s->br_hist ? "NTOS: settings: browser history on" : "NTOS: settings: browser history off");
        }
        app_invalidate(a);
        return 1;
    }
    return 0;
}

static void paint_lock(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    heading(gc, th, m, "Lock screen", "Win+L, or Lock in the Shut down window, locks the screen.");
    ntos_font_draw(gc, f, m->x, m->y + 78, s->lk_has ? "A password is set." : "No password is set: Enter opens the lock screen.", -1, th->text);
    static const char *const L[2] = { "New password", "Type it again" };
    for (int i = 0; i < 2; i++) {
        struct ntos_rect r = lk_field(a, i);
        char dots[sizeof s->lk_pw[0]];
        for (int k = 0; k < s->lk_len[i]; k++) dots[k] = '*';
        dots[s->lk_len[i]] = 0;
        ntos_font_draw(gc, f, r.x, r.y - 22, L[i], -1, th->text_dim);
        ntos_ui_textfield(gc, th, &r, dots, NULL, s->lk_focus == i + 1 ? s->lk_len[i] : -1, s->lk_focus == i + 1 ? NTOS_UI_FOCUS : 0);
    }
    struct ntos_rect b0 = lk_btn(a, 0), b1 = lk_btn(a, 1);
    ntos_ui_button(gc, th, &b0, s->lk_has ? "Change password" : "Set password", NTOS_UI_DEFAULT | (app_hot(a, &b0) ? NTOS_UI_HOVER : 0));
    if (s->lk_has) ntos_ui_button(gc, th, &b1, "Remove password", app_hot(a, &b1) ? NTOS_UI_HOVER : 0);
    if (s->lk_msg) ntos_font_draw(gc, f, m->x, b0.y + b0.h + 12, s->lk_msg, -1, s->lk_err ? th->danger : th->text_dim);
    struct ntos_rect c = lk_chk(a);
    ntos_ui_checkbox(gc, th, c.x, c.y, "Ask for the password when NTOS starts",
                     (s->lk_atstart ? NTOS_UI_CHECKED : 0) | (s->lk_has ? 0 : NTOS_UI_DISABLED));
    struct ntos_rect i0 = lk_idle_btn(a, 0);
    ntos_font_draw(gc, f, m->x, i0.y + (i0.h - ntos_font_height(f)) / 2, "Lock after", -1, th->text);
    for (int i = 0; i < LK_IDLE_N; i++) {
        struct ntos_rect r = lk_idle_btn(a, i);
        app_button(a, gc, th, &r, lk_idle_l[i], s->lk_idle == lk_idle_s[i] ? NTOS_UI_DEFAULT : 0);
    }
    note(gc, th, m->x, m->y + 420, m->w > 460 ? 460 : m->w,
         "Lock after: minutes without typing or moving the mouse. Only a salted hash of the password is kept; the lock does not encrypt files.");
}

static int lock_click(struct app *a, int x, int y)
{
    struct st *s = ST(a);
    for (int i = 0; i < 2; i++) { struct ntos_rect r = lk_field(a, i); if (ntos_rect_contains(&r, x, y)) { s->lk_focus = i + 1; app_invalidate(a); return 1; } }
    struct ntos_rect b0 = lk_btn(a, 0), b1 = lk_btn(a, 1), c = lk_chk(a);
    if (ntos_rect_contains(&b0, x, y)) { lock_set(a); return 1; }
    if (s->lk_has && ntos_rect_contains(&b1, x, y)) { lock_remove(a); return 1; }
    if (s->lk_has && ntos_rect_contains(&c, x, y) && a->env->pref_set) {
        s->lk_atstart = !s->lk_atstart;
        a->env->pref_set(a->env->ctx, "lock", "atstart", s->lk_atstart ? "1" : "0");
        app_invalidate(a);
        return 1;
    }
    for (int i = 0; i < LK_IDLE_N; i++) {
        struct ntos_rect r = lk_idle_btn(a, i);
        if (ntos_rect_contains(&r, x, y) && a->env->pref_set) {
            char v[12] = "";
            app_cat_u(v, sizeof v, (unsigned)lk_idle_s[i]);
            if (a->env->pref_set(a->env->ctx, "lock", "idle", v)) lk_say(a, "Could not save the setting.", 1);
            else { s->lk_idle = lk_idle_s[i]; app_invalidate(a); }
            return 1;
        }
    }
    if (s->lk_focus) { s->lk_focus = 0; app_invalidate(a); }
    return 0;
}

static int lock_key(struct app *a, const struct ntos_event *e)      /* typing into a password field */
{
    struct st *s = ST(a);
    if (!s->lk_focus) return 0;
    int i = s->lk_focus - 1;
    if (e->key == KEY_TAB) s->lk_focus = s->lk_focus == 1 ? 2 : 1;
    else if (e->key == KEY_ENTER) { if (s->lk_focus == 1) s->lk_focus = 2; else lock_set(a); }
    else if (e->key == KEY_ESC) s->lk_focus = 0;
    else if (e->key == KEY_BACKSPACE) { if (s->lk_len[i]) s->lk_pw[i][--s->lk_len[i]] = 0; }
    else if (e->codepoint >= 0x20 && !(e->mods & (NTOS_MOD_CTRL | NTOS_MOD_ALT))) {
        if (e->codepoint >= 0x7F) { lk_say(a, "Use letters, digits and symbols without accents (the lock screen takes those).", 1); return 1; }
        if (s->lk_len[i] < (int)sizeof s->lk_pw[0] - 1) { s->lk_pw[i][s->lk_len[i]++] = (char)e->codepoint; s->lk_pw[i][s->lk_len[i]] = 0; }
    } else return 0;
    s->lk_msg = NULL;
    app_invalidate(a);
    return 1;
}

static void paint_mouse(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    heading(gc, th, m, "Mouse", s->ic_ok ? "Changes apply at once and are kept for the next start." : NULL);
    if (!s->ic_ok) { note(gc, th, m->x, m->y + 40, m->w > 460 ? 460 : m->w, "Mouse settings are not available."); return; }
    struct ntos_rect r = spd_rect(a);
    char v[8] = "";
    app_cat_u(v, sizeof v, s->ic.speed);
    ntos_font_draw(gc, f, m->x, r.y - 28, "Pointer speed", -1, th->text);
    ntos_font_draw(gc, f, r.x + r.w - ntos_font_width(f, v, -1), r.y - 28, v, -1, th->text_dim);
    struct ntos_rect tr = ntos_rect_make(r.x, r.y + (r.h - NTOS_PROGRESS_H) / 2, r.w, NTOS_PROGRESS_H);
    ntos_ui_progress(gc, th, &tr, s->ic.speed - 1, 9);
    circle(gc, r.x + r.w * (s->ic.speed - 1) / 9, r.y + r.h / 2, 9, th->accent, th->bg);
    ntos_font_draw(gc, cap, r.x, r.y + r.h + 4, "Slow", -1, th->text_dim);
    ntos_font_draw(gc, cap, r.x + r.w - ntos_font_width(cap, "Fast", -1), r.y + r.h + 4, "Fast", -1, th->text_dim);
    static const char *const L[3] = { "Acceleration (quick moves travel further)", "Left-handed (swap the left and right buttons)",
                                      "Natural scrolling (the page follows the wheel)" };
    int on[3] = { s->ic.accel, s->ic.left_handed, s->ic.natural_scroll };
    for (int i = 0; i < 3; i++) {
        struct ntos_rect c = mchk_rect(a, i);
        ntos_ui_checkbox(gc, th, c.x, c.y, L[i], on[i] ? NTOS_UI_CHECKED : 0);
    }
    struct ntos_rect d = dbl_rect(a);
    int step = dbl_step(s->ic.dblclick_ms ? s->ic.dblclick_ms : NTOS_DBLCLICK_DEFAULT);
    char ms[12] = "";
    app_cat_u(ms, sizeof ms, (unsigned)(NTOS_DBLCLICK_MAX - step * 100));
    app_cat(ms, sizeof ms, " ms");
    ntos_font_draw(gc, f, m->x, d.y - 28, "Double-click speed", -1, th->text);
    ntos_font_draw(gc, f, d.x + d.w - ntos_font_width(f, ms, -1), d.y - 28, ms, -1, th->text_dim);
    struct ntos_rect dt = ntos_rect_make(d.x, d.y + (d.h - NTOS_PROGRESS_H) / 2, d.w, NTOS_PROGRESS_H);
    ntos_ui_progress(gc, th, &dt, step, 7);
    circle(gc, d.x + d.w * step / 7, d.y + d.h / 2, 9, th->accent, th->bg);
    ntos_font_draw(gc, cap, d.x, d.y + d.h + 4, "Slow", -1, th->text_dim);
    ntos_font_draw(gc, cap, d.x + d.w - ntos_font_width(cap, "Fast", -1), d.y + d.h + 4, "Fast", -1, th->text_dim);
    struct ntos_rect tb = dtest_rect(a);
    if (tb.x + tb.w <= m->x + m->w) {                                       /* test box, when the window is wide enough */
        int ok = a->now < s->dbl_ok_until;
        ntos_fill_rect(gc, &tb, ok ? th->accent : th->surface);
        ntos_rect_outline(gc, &tb, th->border);
        const char *t = ok ? "It works!" : "Double-click";
        ntos_font_draw(gc, f, tb.x + (tb.w - ntos_font_width(f, t, -1)) / 2, tb.y + (tb.h - ntos_font_height(f)) / 2, t, -1, ok ? th->accent_text : th->text);
    }
    note(gc, th, m->x, m->y + 390, m->w > 460 ? 460 : m->w,
         "Speed and acceleration do not change pointers that report a position, such as VMware's mouse or a tablet.");
}

static int mouse_click(struct app *a, int x, int y)
{
    struct st *s = ST(a);
    if (!s->ic_ok) return 0;
    struct ntos_rect r = ntos_rect_inset(spd_rect(a), -6);
    if (ntos_rect_contains(&r, x, y)) { s->spd_drag = 1; spd_at(a, x); return 1; }
    struct ntos_rect dr = ntos_rect_inset(dbl_rect(a), -6);
    if (ntos_rect_contains(&dr, x, y)) { s->dbl_drag = 1; dbl_at(a, x); return 1; }
    struct ntos_rect tb = dtest_rect(a);
    if (ntos_rect_contains(&tb, x, y)) {
        if (s->dbl_last && a->now - s->dbl_last <= (uint64_t)(s->ic.dblclick_ms ? s->ic.dblclick_ms : NTOS_DBLCLICK_DEFAULT)) {
            s->dbl_ok_until = a->now + 1200; s->dbl_last = 0;
            if (a->env->log) a->env->log(a->env->ctx, "NTOS: settings: double-click test ok");
        } else s->dbl_last = a->now;
        app_invalidate(a);
        return 1;
    }
    for (int i = 0; i < 3; i++) {
        struct ntos_rect c = mchk_rect(a, i);
        if (!ntos_rect_contains(&c, x, y)) continue;
        if (i == 0) s->ic.accel = !s->ic.accel;
        else if (i == 1) s->ic.left_handed = !s->ic.left_handed;
        else s->ic.natural_scroll = !s->ic.natural_scroll;
        mouse_apply(a);
        return 1;
    }
    return 0;
}

/* ---- Network ---- */
enum { NF_IP, NF_MASK, NF_GW, NF_DNS, NF_COUNT };
static const char *const NF_LABEL[NF_COUNT] = { "IP address", "Subnet mask", "Gateway", "DNS server" };
#define NROW 40

static uint32_t *nf_val(struct st *s, int i)
{
    uint32_t *v[NF_COUNT] = { &s->ncfg.ip_be, &s->ncfg.mask_be, &s->ncfg.gateway_be, &s->ncfg.dns_be[0] };
    return v[i];
}

static void net_refresh(struct app *a)
{
    struct st *s = ST(a);
    struct ntos_net_info ni;
    memset(&ni, 0, sizeof ni);
    int ok = a->env->net_info && a->env->net_info(a->env->ctx, &ni) == 0;
    if (ok != s->ni_ok || memcmp(&ni, &s->ni, sizeof ni)) { s->ni = ni; s->ni_ok = ok; app_invalidate(a); }
    s->ni_at = app_now(a);
}

static void net_load(struct app *a)                       /* on entering the page: the saved choice; manual fields start from the live address */
{
    struct st *s = ST(a);
    net_refresh(a);
    if (s->net_loaded) return;
    s->net_loaded = 1;
    memset(&s->ncfg, 0, sizeof s->ncfg);
    if (a->env->net_config) a->env->net_config(a->env->ctx, 0, &s->ncfg);
    if (s->ncfg.mode != NTOS_NET_STATIC && s->ni.configured) {
        s->ncfg.ip_be = s->ni.ip_be; s->ncfg.mask_be = s->ni.mask_be; s->ncfg.gateway_be = s->ni.gateway_be;
        s->ncfg.dns_be[0] = s->ni.dns_be[0]; s->ncfg.dns_be[1] = s->ni.dns_be[1];
    }
}

static struct ntos_rect nmode_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x + i * 212, m.y + 102, 200, 40);
}
static struct ntos_rect nfield_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x + 130, m.y + 156 + i * NROW, 220, NROW - 8);
}
static struct ntos_rect napply_rect(struct app *a)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x, m.y + 156 + NF_COUNT * NROW + 8, 120, 32);
}

static void paint_network(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION);
    heading(gc, th, m, "Network", NULL);
    if (!a->env->net_config || !s->ni_ok) {
        note(gc, th, m->x, m->y + 40, m->w > 460 ? 460 : m->w, "No network card was found. NTOS supports Intel e1000-family, Realtek RTL8139/8169 and virtio-net cards.");
        return;
    }
    const struct ntos_net_info *ni = &s->ni;
    char line[128], ip[16];
    line[0] = 0;
    if (!ni->configured) app_cat(line, sizeof line, s->ncfg.mode == NTOS_NET_STATIC ? "Not connected" : "Waiting for an address (DHCP)...");
    else {
        app_cat(line, sizeof line, "Connected  \xC2\xB7  ");
        ntos_netconf_ip_text(ni->ip_be, ip); app_cat(line, sizeof line, ip);
        app_cat(line, sizeof line, "  \xC2\xB7  ");
        if (ni->dhcp) {
            app_cat(line, sizeof line, "DHCP lease ");
            app_cat_u(line, sizeof line, ni->lease_left_s >= 7200 ? ni->lease_left_s / 3600 : ni->lease_left_s / 60);
            app_cat(line, sizeof line, ni->lease_left_s >= 7200 ? " h" : " min");
        } else app_cat(line, sizeof line, "manual address");
    }
    ntos_font_draw(gc, f, m->x, m->y + 38, line, -1, ni->configured ? th->text : th->text_dim);
    static const char HEX[] = "0123456789abcdef";
    char mac[18];
    for (int i = 0; i < 6; i++) { mac[i * 3] = HEX[ni->mac[i] >> 4]; mac[i * 3 + 1] = HEX[ni->mac[i] & 15]; mac[i * 3 + 2] = i < 5 ? ':' : 0; }
    app_copy(line, sizeof line, "MAC ");
    app_cat(line, sizeof line, mac);
    if (ni->configured) {
        app_cat(line, sizeof line, "  \xC2\xB7  gateway ");
        ntos_netconf_ip_text(ni->gateway_be, ip); app_cat(line, sizeof line, ip);
        app_cat(line, sizeof line, "  \xC2\xB7  DNS ");
        ntos_netconf_ip_text(ni->dns_be[0], ip); app_cat(line, sizeof line, ip);
    }
    ntos_font_draw(gc, cap, m->x, m->y + 64, line, -1, th->text_dim);
    static const char *const L[2] = { "Automatic (DHCP)", "Manual" };
    int manual = s->ncfg.mode == NTOS_NET_STATIC;
    for (int i = 0; i < 2; i++) {
        struct ntos_rect r = nmode_rect(a, i);
        int sel = manual == i;
        ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, sel ? th->accent_soft : app_hot(a, &r) ? th->surface_alt : th->surface, th->border);
        circle(gc, r.x + 20, r.y + r.h / 2, 7, sel ? th->accent : th->bg, sel ? 0 : th->border);
        if (sel) circle(gc, r.x + 20, r.y + r.h / 2, 3, th->accent_text, 0);
        ntos_font_draw(gc, f, r.x + 40, r.y + (r.h - ntos_font_height(f)) / 2, L[i], -1, th->text);
    }
    for (int i = 0; i < NF_COUNT; i++) {
        struct ntos_rect r = nfield_rect(a, i);
        uint32_t v = *nf_val(s, i);
        ntos_font_draw(gc, f, m->x, r.y + (r.h - ntos_font_height(f)) / 2, NF_LABEL[i], -1, manual ? th->text : th->text_disabled);
        ip[0] = 0;
        if (v) ntos_netconf_ip_text(v, ip);
        ntos_ui_textfield(gc, th, &r, ip, i >= NF_GW ? "optional" : "", -1, manual ? (app_hot(a, &r) ? NTOS_UI_HOVER : 0) : NTOS_UI_DISABLED);
    }
    struct ntos_rect ar = napply_rect(a);
    app_button(a, gc, th, &ar, "Apply", 0);
    if (s->nmsg[0]) ntos_font_draw(gc, f, ar.x + ar.w + 14, ar.y + (ar.h - ntos_font_height(f)) / 2, s->nmsg, -1, th->text_dim);
}

static void net_error(struct app *a, const char *msg)
{
    app_msgbox(a, D_NET_ERR, "Network", msg, "OK", 0, 0);
}

static void net_field_edit(struct app *a, int i)
{
    struct st *s = ST(a);
    char ip[16] = "";
    if (*nf_val(s, i)) ntos_netconf_ip_text(*nf_val(s, i), ip);
    app_prompt(a, D_NET_FIELD + i, "Network", NF_LABEL[i], ip);
}

static void net_field_done(struct app *a, int i, const char *text)
{
    struct st *s = ST(a);
    uint32_t v = 0;
    const char *p = text;
    while (*p == ' ') p++;
    if (!*p && i >= NF_GW) { *nf_val(s, i) = 0; return; }
    if (ntos_netconf_ip(text, &v) || !v) { net_error(a, "That is not an address. Type four numbers 0-255 separated by dots, like 192.168.1.20."); return; }
    if (i == NF_MASK) {
        uint32_t m = __builtin_bswap32(v);
        if ((~m + 1) & ~m) { net_error(a, "That is not a subnet mask. A mask looks like 255.255.255.0."); return; }
    }
    *nf_val(s, i) = v;
    if (i == NF_IP && !s->ncfg.mask_be) s->ncfg.mask_be = __builtin_bswap32(0xFFFFFF00u);
    s->nmsg[0] = 0;
}

static void net_apply(struct app *a)
{
    struct st *s = ST(a);
    if (!a->env->net_config) return;
    struct ntos_net_config c = s->ncfg;
    if (c.mode == NTOS_NET_STATIC && (!c.ip_be || !c.mask_be)) { net_error(a, "Enter an IP address and a subnet mask, or choose Automatic (DHCP)."); return; }
    if (c.mode != NTOS_NET_STATIC) memset(&c, 0, sizeof c);
    int r = a->env->net_config(a->env->ctx, &c, 0);
    if (r < 0) {
        char msg[APP_RESULT_TEXT];
        app_copy(msg, sizeof msg, "The settings were not applied.\n");
        app_cat(msg, sizeof msg, app_err_text(r));
        net_error(a, msg);
        return;
    }
    app_copy(s->nmsg, sizeof s->nmsg, "Applied and saved.");
    net_refresh(a);
    app_invalidate(a);
}

/* ---- Sound ---- */
static struct ntos_rect vol_rect(struct app *a)
{
    struct ntos_rect m = main_rect(a);
    return ntos_rect_make(m.x, m.y + 112, m.w > 320 ? 320 : m.w, 24);
}

static void vol_set(struct app *a, int v)
{
    struct st *s = ST(a);
    if (!a->env->master_volume || s->vol < 0) return;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (v == s->vol) return;
    int r = a->env->master_volume(a->env->ctx, v);
    s->vol = r;
    app_invalidate(a);
}

static void vol_at(struct app *a, int x)
{
    struct ntos_rect r = vol_rect(a);
    vol_set(a, ((x - r.x) * 100 + r.w / 2) / (r.w > 0 ? r.w : 1));
}

/* "Play test sound": two soft notes (C5, G5), 0.6 s, fed from tick() so the window never waits on the mixer */
#define TONE_RATE 22050
#define TONE_LEN  (TONE_RATE * 6 / 10)
static struct ntos_rect tone_rect(struct app *a) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 170, 170, 32); }

static float cosf_small(float x)                          /* |x| < 0.5: a few Taylor terms are plenty */
{
    float x2 = x * x;
    return 1.0f - x2 / 2.0f + x2 * x2 / 24.0f - x2 * x2 * x2 / 720.0f;
}

static void tone_feed(struct app *a)
{
    struct st *s = ST(a);
    const struct app_audio *au = a->env->audio;
    if (s->tone_h < 0 || !au) return;
    struct app_audio_status st;
    if (au->status(au->ctx, s->tone_h, &st)) return;
    if (s->tone_pos >= TONE_LEN) {
        if (st.played >= st.written) { au->close(au->ctx, s->tone_h); s->tone_h = -1; app_invalidate(a); }
        return;
    }
    int16_t buf[1024];
    int n = (int)st.room;
    if (n > 1024) n = 1024;
    if (n > TONE_LEN - s->tone_pos) n = TONE_LEN - s->tone_pos;
    if (n <= 0) return;
    for (int i = 0; i < n; i++) {
        int p = s->tone_pos + i, half = TONE_LEN / 2, q = p < half ? p : p - half;
        float w = 2.0f * 3.14159265f * (p < half ? 523.25f : 783.99f) / TONE_RATE;
        /* sin(w q) from the angle reduced to a small one: sin(t) = cos(t - pi/2), stepped in quarter turns */
        float t = w * (float)q, turn = 2.0f * 3.14159265f;
        t -= turn * (float)(int)(t / turn);
        int quad = (int)(t / (turn / 4));
        float r = t - (float)quad * (turn / 4) - turn / 8;          /* -pi/4 .. pi/4 */
        float c = cosf_small(r), sn = r - r * r * r / 6.0f + r * r * r * r * r / 120.0f;
        const float k = 0.70710678f;                                  /* sin/cos of pi/4 */
        float v = (quad == 0) ? k * (sn + c) : (quad == 1) ? k * (c - sn) : (quad == 2) ? -k * (sn + c) : -k * (c - sn);
        float env = q < 400 ? (float)q / 400.0f : 1.0f - (float)(q - 400) / (float)(half - 400);
        buf[i] = (int16_t)(v * env * 9000.0f);
    }
    au->write(au->ctx, s->tone_h, buf, (size_t)n * 2);
    s->tone_pos += n;
}

static void tone_play(struct app *a)
{
    struct st *s = ST(a);
    const struct app_audio *au = a->env->audio;
    if (!au || s->tone_h >= 0) return;
    s->tone_h = au->open(au->ctx, TONE_RATE, 1);
    s->tone_pos = 0;
    if (s->tone_h < 0) { s->tone_h = -1; return; }
    tone_feed(a);
    app_invalidate(a);
}

/* "Test microphone": records 3 s from the default input (mono, 48 kHz), shows the level, then plays it back */
#define MIC_RATE 48000
#define MIC_LEN  (MIC_RATE * 3)
enum { MIC_IDLE, MIC_REC, MIC_PLAY };
static struct ntos_rect mic_rect(struct app *a) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + 300, 170, 32); }
static struct ntos_rect mic_bar(struct app *a) { struct ntos_rect r = mic_rect(a); return ntos_rect_make(r.x + r.w + 20, r.y + (r.h - NTOS_PROGRESS_H) / 2, 200, NTOS_PROGRESS_H); }

static void mic_stop(struct app *a)
{
    struct st *s = ST(a);
    const struct app_audio *au = a->env->audio;
    if (s->mic_h >= 0 && au) au->close(au->ctx, s->mic_h);
    s->mic_h = -1;
    if (s->mic_buf) { app_free(a, s->mic_buf); s->mic_buf = NULL; }
    s->mic_state = MIC_IDLE;
    a->wants_fast = 0;
}

static void mic_say(struct app *a, const char *msg, int err) { ST(a)->mic_msg = msg; ST(a)->mic_err = err; app_invalidate(a); }

static void mic_start(struct app *a)
{
    struct st *s = ST(a);
    const struct app_audio *au = a->env->audio;
    if (!au || !au->capture || s->mic_state != MIC_IDLE) return;
    s->mic_buf = app_alloc(a, (size_t)MIC_LEN * 2);
    if (!s->mic_buf) { mic_say(a, "Not enough memory for the test.", 1); return; }
    int h = au->capture(au->ctx, 1);
    if (h < 0) {
        app_free(a, s->mic_buf); s->mic_buf = NULL;
        mic_say(a, h == -NTOS_ENODEV ? "No microphone was found." : h == -NTOS_EBUSY ? "Another app is recording." : "The microphone could not be opened.", 1);
        return;
    }
    s->mic_h = h; s->mic_n = s->mic_pos = s->mic_peak = s->mic_max = 0; s->mic_t0 = a->now;
    s->mic_state = MIC_REC; a->wants_fast = 1;
    mic_say(a, "Recording 3 seconds: say something.", 0);
}

static void mic_feed(struct app *a)
{
    struct st *s = ST(a);
    const struct app_audio *au = a->env->audio;
    if (s->mic_state == MIC_IDLE || !au) return;
    if (s->mic_state == MIC_REC) {
        int peak = 0;
        for (int k = 0; k < 16 && s->mic_n < MIC_LEN; k++) {
            int want = MIC_LEN - s->mic_n;
            if (want > 4096) want = 4096;
            long r = au->read(au->ctx, s->mic_h, s->mic_buf + s->mic_n, (size_t)want * 2);
            if (r <= 0) { if (r < 0) { mic_stop(a); mic_say(a, "Recording stopped: the microphone went away.", 1); return; } break; }
            int got = (int)(r / 2);
            for (int i = 0; i < got; i++) { int v = s->mic_buf[s->mic_n + i]; if (v < 0) v = -v; if (v > peak) peak = v; }
            s->mic_n += got;
        }
        s->mic_peak = peak;
        if (peak > s->mic_max) s->mic_max = peak;
        app_invalidate(a);
        if (s->mic_n >= MIC_LEN || a->now - s->mic_t0 >= 4000) {             /* done (or the input stalled) */
            au->close(au->ctx, s->mic_h); s->mic_h = -1;
            if (a->env->log) {
                char line[96] = "NTOS: settings: mic test recorded ";
                app_cat_u(line, sizeof line, (unsigned)s->mic_n); app_cat(line, sizeof line, " frames, peak ");
                app_cat_u(line, sizeof line, (unsigned)s->mic_max);
                a->env->log(a->env->ctx, line);
            }
            int h = s->mic_n ? au->open(au->ctx, MIC_RATE, 1) : -1;
            if (h < 0) { int n = s->mic_n; mic_stop(a); mic_say(a, n ? "Recorded, but it could not be played back." : "Nothing was recorded.", 1); return; }
            s->mic_h = h; s->mic_pos = 0; s->mic_peak = 0; s->mic_state = MIC_PLAY;
            mic_say(a, "Playing it back...", 0);
        }
        return;
    }
    struct app_audio_status st;                                                 /* MIC_PLAY */
    if (au->status(au->ctx, s->mic_h, &st)) { mic_stop(a); return; }
    if (s->mic_pos >= s->mic_n) {
        if (st.played >= st.written) {
            int lv = s->mic_max * 100 / 32767;
            mic_stop(a);
            mic_say(a, lv < 2 ? "Done, but it was silent: check the microphone or its volume." : "Done. You should have heard your recording.", lv < 2);
        }
        return;
    }
    int n = (int)st.room;
    if (n > s->mic_n - s->mic_pos) n = s->mic_n - s->mic_pos;
    if (n > 0) { au->write(au->ctx, s->mic_h, s->mic_buf + s->mic_pos, (size_t)n * 2); s->mic_pos += n; }
}

static void paint_sound(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    heading(gc, th, m, "Sound", NULL);
    if (s->vol < 0) {
        note(gc, th, m->x, m->y + 40, m->w > 460 ? 460 : m->w, s->vol == -NTOS_ENODEV
             ? "No sound device was found. NTOS supports Intel HD Audio and AC'97 output."
             : "Sound settings are not available.");
        return;
    }
    note(gc, th, m->x, m->y + 40, m->w > 460 ? 460 : m->w, "Master volume for every app. Saved for the next start.");
    struct ntos_rect r = vol_rect(a);
    char pct[8] = "";
    app_cat_u(pct, sizeof pct, (uint64_t)s->vol); app_cat(pct, sizeof pct, " %");
    ntos_font_draw(gc, f, m->x, r.y - 28, "Output volume", -1, th->text);
    ntos_font_draw(gc, f, r.x + r.w - ntos_font_width(f, pct, -1), r.y - 28, pct, -1, th->text_dim);
    struct ntos_rect tr = ntos_rect_make(r.x, r.y + (r.h - NTOS_PROGRESS_H) / 2, r.w, NTOS_PROGRESS_H);
    ntos_ui_progress(gc, th, &tr, s->vol, 100);
    int kx = r.x + r.w * s->vol / 100;
    circle(gc, kx, r.y + r.h / 2, 9, th->accent, th->bg);
    struct ntos_rect tb = tone_rect(a);
    app_button(a, gc, th, &tb, s->tone_h >= 0 ? "Playing..." : "Play test sound", a->env->audio ? 0 : NTOS_UI_DISABLED);
    note(gc, th, m->x, tb.y + tb.h + 16, m->w > 460 ? 460 : m->w, "The volume keys on the keyboard change the master volume too.");
    struct ntos_rect mr = mic_rect(a), mb = mic_bar(a);
    ntos_font_draw(gc, f, m->x, mr.y - 28, "Microphone", -1, th->text);
    int can = a->env->audio && a->env->audio->capture;
    app_button(a, gc, th, &mr, s->mic_state == MIC_REC ? "Recording..." : s->mic_state == MIC_PLAY ? "Playing..." : "Test microphone",
               can && s->mic_state == MIC_IDLE ? 0 : NTOS_UI_DISABLED);
    ntos_ui_progress(gc, th, &mb, s->mic_state == MIC_REC ? s->mic_peak * 100 / 32767 : 0, 100);
    if (s->mic_state == MIC_REC) {
        char t[16] = ""; int left = (int)((MIC_LEN - s->mic_n) / MIC_RATE) + 1;
        app_cat_u(t, sizeof t, (unsigned)(left > 3 ? 3 : left)); app_cat(t, sizeof t, " s");
        ntos_font_draw(gc, f, mb.x + mb.w + 12, mr.y + (mr.h - ntos_font_height(f)) / 2, t, -1, th->text_dim);
    }
    if (s->mic_msg) ntos_font_draw(gc, f, m->x, mr.y + mr.h + 12, s->mic_msg, -1, s->mic_err ? th->danger : th->text_dim);
}

/* ---- Display ---- */
#define DROW 36
static void disp_load(struct app *a)
{
    struct st *s = ST(a);
    s->ndm = a->env->display_modes ? a->env->display_modes(a->env->ctx, s->dm, NTOS_DISPLAY_MODES_MAX) : -NTOS_ENODEV;
}

static struct ntos_rect dm_rect(struct app *a, int i)
{
    struct ntos_rect m = main_rect(a);
    int cw = (m.w - NTOS_SPACE_S) / 2;
    if (cw > 210) cw = 210;
    return ntos_rect_make(m.x + (i % 2) * (cw + NTOS_SPACE_S), m.y + 74 + (i / 2) * DROW, cw, DROW - 4);
}

static void paint_display(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY);
    struct ntos_screen_info si;
    a->env->wm.screen_info(a->env->wm.ctx, &si);
    char buf[48];
    buf[0] = 0;
    app_cat(buf, sizeof buf, "Resolution:  ");
    app_cat_u(buf, sizeof buf, (uint64_t)si.width); app_cat(buf, sizeof buf, " x "); app_cat_u(buf, sizeof buf, (uint64_t)si.height);
    heading(gc, th, m, "Display", buf);
    if (s->ndm <= 0) {
        note(gc, th, m->x, m->y + 74, m->w > 460 ? 460 : m->w,
             "This display can only change resolution at start-up. NTOS picks the monitor's own resolution; to choose "
             "another one, add res=1280x720 (for example) to CMDLINE.TXT on the boot disk.");
        return;
    }
    for (int i = 0; i < s->ndm; i++) {
        struct ntos_rect r = dm_rect(a, i);
        int sel = s->dm[i].width == si.width && s->dm[i].height == si.height;
        ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, sel ? th->accent_soft : app_hot(a, &r) ? th->surface_alt : th->surface, th->border);
        circle(gc, r.x + 18, r.y + r.h / 2, 7, sel ? th->accent : th->bg, sel ? 0 : th->border);
        if (sel) circle(gc, r.x + 18, r.y + r.h / 2, 3, th->accent_text, 0);
        char t[24] = "";
        app_cat_u(t, sizeof t, s->dm[i].width); app_cat(t, sizeof t, " x "); app_cat_u(t, sizeof t, s->dm[i].height);
        ntos_font_draw(gc, f, r.x + 36, r.y + (r.h - ntos_font_height(f)) / 2, t, -1, th->text);
    }
    if (s->dmsg[0]) {
        struct ntos_rect last = dm_rect(a, s->ndm - 1);
        ntos_font_draw(gc, f, m->x, last.y + DROW + 8, s->dmsg, -1, th->text_dim);
    }
}

#define DKEEP_S 15
static void dk_text(struct app *a, char *msg, size_t cap)
{
    app_copy(msg, cap, "Keep this resolution?\nIt goes back to ");
    app_cat_u(msg, cap, (unsigned)ST(a)->dk_old_w); app_cat(msg, cap, " x "); app_cat_u(msg, cap, (unsigned)ST(a)->dk_old_h);
    app_cat(msg, cap, " in "); app_cat_u(msg, cap, (unsigned)ST(a)->dk_left); app_cat(msg, cap, " seconds.");
}

static void dk_revert(struct app *a)
{
    struct st *s = ST(a);
    s->dk_deadline = 0;
    int r = a->env->display_set(a->env->ctx, s->dk_old_w, s->dk_old_h);
    app_copy(s->dmsg, sizeof s->dmsg, r < 0 ? "Could not go back to the old resolution." : "Went back to the old resolution.");
    if (a->env->log) a->env->log(a->env->ctx, "NTOS: settings: display mode reverted");
    app_invalidate(a);
}

static void disp_pick(struct app *a, int i)
{
    struct st *s = ST(a);
    if (i < 0 || i >= s->ndm || !a->env->display_set || s->dk_deadline) return;
    struct ntos_screen_info si;
    a->env->wm.screen_info(a->env->wm.ctx, &si);
    if ((int)s->dm[i].width == si.width && (int)s->dm[i].height == si.height) return;
    int r = a->env->display_set(a->env->ctx, s->dm[i].width, s->dm[i].height);
    if (r < 0) {
        char msg[APP_RESULT_TEXT];
        app_copy(msg, sizeof msg, "The resolution was not changed.\n");
        app_cat(msg, sizeof msg, app_err_text(r));
        app_msgbox(a, D_ERR, "Display", msg, "OK", 0, 0);
        return;
    }
    s->dmsg[0] = 0;
    s->dk_old_w = si.width; s->dk_old_h = si.height;            /* a mode the monitor cannot show must not stick: */
    s->dk_left = DKEEP_S; s->dk_deadline = app_now(a) + DKEEP_S * 1000;   /* without "Keep" it goes back by itself */
    char msg[APP_RESULT_TEXT];
    dk_text(a, msg, sizeof msg);
    app_msgbox(a, D_DKEEP, "Display", msg, "Keep", "Go back", 0);
    app_invalidate(a);
}

/* ---- Devices ---- */
#define DVROW 44
static void dev_load(struct app *a)
{
    struct st *s = ST(a);
    s->ndev = a->env->dev_list ? a->env->dev_list(a->env->ctx, s->dev, NTOS_DEV_MAX) : -NTOS_ENOSYS;
    s->ndrow = 0;
    for (int g = 0; g < NTOS_DEVGRP_COUNT && s->ndev > 0; g++) {          /* rows: -1-g = group header, else device index */
        int first = 1;
        for (int i = 0; i < s->ndev; i++) {
            if (ntos_dev_group(&s->dev[i]) != g) continue;
            if (first) { s->drow[s->ndrow++] = (int16_t)(-1 - g); first = 0; }
            s->drow[s->ndrow++] = (int16_t)i;
        }
    }
    if (s->dscroll > s->ndrow - 1) s->dscroll = 0;
}

static int dvis(struct app *a) { struct ntos_rect m = main_rect(a); int r = (m.h - 66 - 50) / DVROW; return r < 1 ? 1 : r; }
static struct ntos_rect dsave_rect(struct app *a) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + m.h - 34, 170, 32); }

static void paint_devices(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *m)
{
    struct st *s = ST(a);
    const struct ntos_font *f = ntos_font_get(NTOS_FONT_BODY), *cap = ntos_font_get(NTOS_FONT_CAPTION), *bold = ntos_font_get(NTOS_FONT_TITLE);
    heading(gc, th, m, "Devices", s->ndev > 0 ? "What NTOS found in this computer, and the driver that runs each part." : NULL);
    if (s->ndev <= 0) { note(gc, th, m->x, m->y + 40, m->w > 460 ? 460 : m->w, "The hardware list is not available."); return; }
    int w = m->w > 600 ? 600 : m->w, vis = dvis(a);
    char line[96], b[24];
    for (int k = 0; k < vis && s->dscroll + k < s->ndrow; k++) {
        int idx = s->drow[s->dscroll + k], y = m->y + 66 + k * DVROW;
        if (idx < 0) {
            ntos_font_draw(gc, bold, m->x, y + DVROW - ntos_font_height(bold) - 6, ntos_dev_group_name(-1 - idx), -1, th->text);
            continue;
        }
        const struct ntos_dev_info *d = &s->dev[idx];
        struct ntos_rect r = ntos_rect_make(m->x, y, w, DVROW - 4);
        ntos_round_rect(gc, &r, NTOS_CTRL_RADIUS, th->surface, th->border);
        line[0] = 0;
        if (d->kind == NTOS_DEV_DISK) {
            app_cat(line, sizeof line, "Disk ");
            app_cat(line, sizeof line, d->name);
            app_cat(line, sizeof line, "  \xC2\xB7  ");
            fs_format_size(d->size, b, sizeof b); app_cat(line, sizeof line, b);
        } else ntos_dev_title(d, line, sizeof line);
        ntos_font_draw(gc, f, r.x + 12, r.y + 5, line, -1, th->text);
        line[0] = 0;
        if (d->kind == NTOS_DEV_DISK) {
            app_cat(line, sizeof line, d->flags & NTOS_DEVF_RO ? "read-only" : "read and write");
            if (d->flags & NTOS_DEVF_REMOVABLE) app_cat(line, sizeof line, ", removable");
        } else {
            static const char HEX[] = "0123456789abcdef";
            char id[10] = { HEX[d->vendor >> 12], HEX[(d->vendor >> 8) & 15], HEX[(d->vendor >> 4) & 15], HEX[d->vendor & 15], ':',
                            HEX[d->device >> 12], HEX[(d->device >> 8) & 15], HEX[(d->device >> 4) & 15], HEX[d->device & 15], 0 };
            app_cat(line, sizeof line, id);
            if (d->kind == NTOS_DEV_USB && d->func) { app_cat(line, sizeof line, "  \xC2\xB7  "); app_cat(line, sizeof line, ntos_usb_speed_name(d->func)); }
            if (d->flags & NTOS_DEVF_RAIDMODE) app_cat(line, sizeof line, "  \xC2\xB7  RAID mode hides the disks: set AHCI in the firmware");
        }
        ntos_font_draw_ellipsis(gc, cap, r.x + 12, r.y + 7 + ntos_font_height(f), line, -1, r.w - 130,
                                (d->kind != NTOS_DEV_DISK && (d->flags & NTOS_DEVF_RAIDMODE)) ? th->danger : th->text_dim);
        const char *badge = d->kind == NTOS_DEV_DISK ? "storage" : d->driver[0] ? d->driver : "No driver";
        int bw = ntos_font_width(cap, badge, -1) + 16, ok = d->kind == NTOS_DEV_DISK || d->driver[0];
        struct ntos_rect bg = ntos_rect_make(r.x + r.w - bw - 10, r.y + (r.h - 22) / 2, bw, 22);
        ntos_round_rect(gc, &bg, 11, ok ? th->accent_soft : th->surface_alt, ok ? 0 : th->border);
        ntos_font_draw(gc, cap, bg.x + 8, bg.y + (bg.h - ntos_font_height(cap)) / 2, badge, -1, ok ? th->text : th->text_dim);
    }
    if (s->ndrow > vis) {
        struct ntos_rect sb = ntos_rect_make(m->x + w + 6, m->y + 66, 6, vis * DVROW - 4);
        ntos_ui_scrollbar(gc, th, &sb, s->dscroll, vis, s->ndrow);
    }
    struct ntos_rect sv = dsave_rect(a);
    app_button(a, gc, th, &sv, "Save system report", 0);
    if (s->devmsg[0]) ntos_font_draw(gc, f, sv.x + sv.w + 14, sv.y + (sv.h - ntos_font_height(f)) / 2, s->devmsg, -1, th->text_dim);
}

/* The system report: the device list, then the kernel log (driver steps, errors), to send to whoever helps with this
 * computer. /disk/DEVICES.TXT on the boot disk when there is one (to bring it to another computer), else /home */
static void dev_save(struct app *a)
{
    struct st *s = ST(a);
    const struct app_fs *fs = a->env->fs;
    long klen = a->env->klog_read ? a->env->klog_read(a->env->ctx, 0, 0, 0) : -1;
    uint64_t kstart = klen > NTOS_KLOG_SIZE ? (uint64_t)klen - NTOS_KLOG_SIZE : 0;
    size_t kbytes = klen > 0 ? (size_t)((uint64_t)klen - kstart) : 0;
    size_t cap = (size_t)(s->ndev + 8) * 168 + kbytes + 64, len = 0;
    char *t = app_realloc(a, 0, cap);
    if (!t) return;
    t[0] = 0;
    for (int g = 0; g < NTOS_DEVGRP_COUNT; g++) {
        int first = 1;
        for (int i = 0; i < s->ndev; i++) {
            if (ntos_dev_group(&s->dev[i]) != g) continue;
            if (first) { app_cat(t, cap, ntos_dev_group_name(g)); app_cat(t, cap, ":\n"); first = 0; }
            char line[160];
            ntos_dev_line(&s->dev[i], line, sizeof line);
            app_cat(t, cap, "  "); app_cat(t, cap, line); app_cat(t, cap, "\n");
        }
    }
    len = strlen(t);
    if (kbytes) {                                      /* the kernel log, read straight into the report (no console echo) */
        static const char H[] = "\nKernel log:\n";
        memcpy(t + len, H, sizeof H - 1); len += sizeof H - 1;
        uint64_t pos = kstart;
        while (pos < (uint64_t)klen && len < cap - 1) {
            size_t want = cap - 1 - len;
            if (want > 16384) want = 16384;
            long got = a->env->klog_read(a->env->ctx, t + len, want, pos);
            if (got <= 0) break;
            len += (size_t)got; pos += (uint64_t)got;
        }
        t[len] = 0;
    }
    struct fs_stat st;
    const char *path = fs->stat && fs->stat(fs->ctx, "/disk", &st) == 0 ? "/disk/DEVICES.TXT" : "/home/devices.txt";
    int r = fs_write_file(fs, path, t, len);
    app_free(a, t);
    if (r < 0) { app_copy(s->devmsg, sizeof s->devmsg, "Could not save: "); app_cat(s->devmsg, sizeof s->devmsg, fs_error_text(r)); }
    else { app_copy(s->devmsg, sizeof s->devmsg, "Saved as "); app_cat(s->devmsg, sizeof s->devmsg, path); }
    app_invalidate(a);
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

static int srows(struct app *a) { struct ntos_rect m = main_rect(a); int r = (m.h - 66 - 136) / SROW; return r < 1 ? 1 : r; }
static struct ntos_rect shome_rect(struct app *a) { struct ntos_rect m = main_rect(a); return ntos_rect_make(m.x, m.y + m.h - 124, 300, 28); }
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
static struct ntos_rect ssave_rect(struct app *a)
{
    struct ntos_rect m = main_rect(a);
    int w = m.w > 560 ? 560 : m.w;
    return ntos_rect_make(m.x + w - 100, m.y + m.h - 84, 100, 32);
}
static struct ntos_rect scheck_rect(struct app *a)
{
    struct ntos_rect sb = ssave_rect(a);
    return ntos_rect_make(sb.x - NTOS_SPACE_S - 112, sb.y, 112, sb.h);
}

/* Settings > Storage > Check disk: SYS_FSCK on /disk (read only), the result in a message box */
static void fsck_now(struct app *a)
{
    struct st *s = ST(a);
    s->fsck_pending = 0;
    struct ntos_fsck r;
    memset(&r, 0, sizeof r);
    int rc = a->env->fsck(a->env->ctx, "/disk", &r);
    char m[APP_RESULT_TEXT];
    m[0] = 0;
    if (rc < 0 && !(rc == -NTOS_EIO && (r.flags & NTOS_FSCK_INCOMPLETE))) {
        app_cat(m, sizeof m, rc == -NTOS_EBUSY ? "A check of this disk is already running." : rc == -NTOS_ENOENT ? "There is no NTOS disk to check." : "The disk could not be checked.");
        if (rc != -NTOS_EBUSY && rc != -NTOS_ENOENT) { app_cat(m, sizeof m, "\n"); app_cat(m, sizeof m, fs_error_text(rc)); }
    } else if (r.flags & NTOS_FSCK_INCOMPLETE) {
        app_cat(m, sizeof m, "The check could not finish: the disk could not be read everywhere, or saves are still waiting.\nPress Save now, then check again.");
    } else if (!r.problems) {
        app_cat(m, sizeof m, "No problems found. ");
        app_cat_u(m, sizeof m, r.files); app_cat(m, sizeof m, " files in ");
        app_cat_u(m, sizeof m, r.dirs); app_cat(m, sizeof m, " folders were checked.");
    } else if (r.problems == r.lost_clusters) {
        app_cat_u(m, sizeof m, r.problems);
        app_cat(m, sizeof m, r.problems == 1 ? " piece of lost space found." : " pieces of lost space found.");
        app_cat(m, sizeof m, "\nNo file is damaged; the space is freed at the next start.");
    } else {
        app_cat_u(m, sizeof m, r.problems); app_cat(m, sizeof m, r.problems == 1 ? " problem found:" : " problems found:");
        if (r.cross_links) { app_cat(m, sizeof m, "\n  files sharing space: "); app_cat_u(m, sizeof m, r.cross_links); }
        if (r.bad_chains) { app_cat(m, sizeof m, "\n  broken files: "); app_cat_u(m, sizeof m, r.bad_chains); }
        if (r.size_mismatch) { app_cat(m, sizeof m, "\n  files with a wrong size: "); app_cat_u(m, sizeof m, r.size_mismatch); }
        if (r.fat_diff) { app_cat(m, sizeof m, "\n  table copies that differ: "); app_cat_u(m, sizeof m, r.fat_diff); }
        if (r.lost_clusters) { app_cat(m, sizeof m, "\n  lost space (freed at the next start): "); app_cat_u(m, sizeof m, r.lost_clusters); }
        app_cat(m, sizeof m, "\nNothing was changed. Copy important files elsewhere.");
    }
    if (a->env->log) a->env->log(a->env->ctx, rc < 0 || (r.flags & NTOS_FSCK_INCOMPLETE) ? "NTOS: settings: check disk incomplete" : r.problems ? "NTOS: settings: check disk found problems" : "NTOS: settings: check disk clean");
    app_msgbox(a, D_FSCK, "Check disk", m, "OK", 0, 0);
    app_invalidate(a);
}

static void persist_load(struct app *a)
{
    struct st *s = ST(a);
    s->ps_ok = a->env->persist_status && a->env->persist_status(a->env->ctx, &s->ps) == 0;
    s->ps_at = a->now;
    char v[8];
    s->home_on = a->env->pref_get && !a->env->pref_get(a->env->ctx, "storage", "home", v, sizeof v) ? v[0] == '1'
               : s->ps_ok && s->ps.home_state != NTOS_HOME_OFF;
}

static void storage_line(struct app *a, char *line, size_t n)    /* where settings and /config files go */
{
    struct st *s = ST(a);
    line[0] = 0;
    if (s->ps.state == 2 && !strncmp(s->ps.dev, "cdb", 3)) {         /* started from a CD: nothing can be written there */
        app_cat(line, n, "From a CD: kept until restart. NTOSCFG.TXT on a USB stick saves them.");
    } else if (s->ps.state == 1 || s->ps.state == 2) {
        app_cat(line, n, "Settings are saved on ");
        if (!strncmp(s->ps.dev, "usb", 3)) app_cat(line, n, "the USB stick ");
        app_cat(line, n, s->ps.dev);
        app_cat(line, n, s->ps.state == 2 ? " (read-only)" : s->ps.pending ? "  \xC2\xB7  saving..." : "  \xC2\xB7  all saved");
    } else if (s->ps.state == 3 && s->ps.pending > 0) {             /* the NTOS disk was taken out (an add-on disk is in) */
        app_cat(line, n, "The NTOS disk is out: ");
        app_cat_u(line, n, (unsigned)s->ps.pending);
        app_cat(line, n, s->ps.pending == 1 ? " change waits" : " changes wait");
        app_cat(line, n, " until it is back.");
    } else app_cat(line, n, s->ps.state == 3 ? "Saving settings failed: the boot disk reported an error."
                                             : "Settings are kept in RAM only: no boot disk was found.");
}
static int store_candidate(struct app *a, char *mount, size_t n)   /* started from a CD: a USB stick that could keep the settings */
{
    struct st *s = ST(a);
    if (!s->ps_ok || s->ps.state != 2 || strncmp(s->ps.dev, "cdb", 3) || !a->env->media_store || !a->env->media_flags) return 0;
    for (int i = 0; i < s->ndrv; i++) {
        if (strncmp(s->drv[i].path, "/usb", 4)) continue;
        int fl = a->env->media_flags(a->env->ctx, s->drv[i].path);
        if (fl >= 0 && (fl & NTOS_MEDIA_CAN_STORE)) { app_copy(mount, n, s->drv[i].path); return 1; }
    }
    return 0;
}

static void use_stick(struct app *a)
{
    char m[16];
    if (!store_candidate(a, m, sizeof m)) return;
    int r = a->env->media_store(a->env->ctx, m);
    if (r == -NTOS_EBUSY) app_msgbox(a, 0, "Use USB stick", "A file on the stick is open. Close it, then try again.", "OK", 0, 0);
    else if (r == -NTOS_EPERM) app_msgbox(a, 0, "Use USB stick", "The stick is write protected.", "OK", 0, 0);
    else if (r < 0) app_msgbox(a, 0, "Use USB stick", "Could not use this stick for settings.", "OK", 0, 0);
    else if (a->env->log) a->env->log(a->env->ctx, "NTOS: settings: the USB stick keeps the settings now");
    persist_load(a);
    app_invalidate(a);
}

int settings_storage_line(struct app *a, char *line, size_t n) { if (!ST(a)->ps_ok) return -1; storage_line(a, line, n); return 0; }   /* tests */

static void home_status(struct app *a, char *line, size_t n)       /* the text next to "Save my files" */
{
    struct st *s = ST(a);
    char b[24];
    line[0] = 0;
    if (!s->ps_ok || s->ps.state != 1) { app_cat(line, n, "Needs a writable NTOS disk."); return; }
    if (!s->home_on) { app_cat(line, n, "Off: files in /home are lost at power-off."); return; }
    switch (s->ps.home_state) {
    case NTOS_HOME_RESTORING:
        app_cat(line, n, "Bringing your files back: ");
        app_cat_u(line, n, (unsigned)s->ps.home_files);
        app_cat(line, n, " so far...");
        return;
    case NTOS_HOME_FULL:
        app_cat(line, n, "Full: the limit of ");
        fs_format_size(s->ps.home_cap, b, sizeof b); app_cat(line, n, b);
        app_cat(line, n, " is reached.");
        return;
    case NTOS_HOME_ERROR: app_cat(line, n, "Saving files failed: the disk reported an error."); return;
    case NTOS_HOME_OFF: app_cat(line, n, "Switching on..."); return;
    default: break;
    }
    app_cat_u(line, n, (unsigned)s->ps.home_files);
    app_cat(line, n, s->ps.home_files == 1 ? " file, " : " files, ");
    fs_format_size(s->ps.home_bytes, b, sizeof b); app_cat(line, n, b);
    app_cat(line, n, " of ");
    fs_format_size(s->ps.home_cap, b, sizeof b); app_cat(line, n, b);
    app_cat(line, n, s->ps.pending ? "  \xC2\xB7  saving..." : "  \xC2\xB7  all saved");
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
    struct ntos_rect hr = shome_rect(a);
    int can_home = s->ps_ok && s->ps.state == 1 && a->env->pref_set;
    ntos_ui_checkbox(gc, th, hr.x, hr.y, "Save my files (/home) on the disk", (s->home_on ? NTOS_UI_CHECKED : 0) | (can_home ? 0 : NTOS_UI_DISABLED));
    home_status(a, line, sizeof line);
    ntos_font_draw(gc, f, hr.x + hr.w + 10, hr.y + (hr.h - ntos_font_height(f)) / 2, line, -1,
                   s->ps_ok && (s->ps.home_state == NTOS_HOME_FULL || s->ps.home_state == NTOS_HOME_ERROR) && s->home_on ? th->danger : th->text_dim);
    struct ntos_rect rr = sreserve_rect(a);
    ntos_ui_checkbox(gc, th, rr.x, rr.y, "Reserve RAM now", s->reserve ? NTOS_UI_CHECKED : 0);
    if (s->ps_ok) {                                       /* where settings and /config files go */
        storage_line(a, line, sizeof line);
        {   /* one line beside "Reserve RAM now", or two when the window is narrow (no text cut at the edge) */
            struct ntos_rect mm = main_rect(a);
            int tx = rr.x + 230, tw = mm.x + mm.w - tx - 8;
            if (ntos_font_width(f, line, -1) <= tw) ntos_font_draw(gc, f, tx, rr.y + (rr.h - ntos_font_height(f)) / 2, line, -1, th->text_dim);
            else note(gc, th, tx, rr.y + rr.h / 2 - ntos_font_line(f), tw, line);
        }
        if (s->ps.state == 1) {
            struct ntos_rect sb = ssave_rect(a);
            app_button(a, gc, th, &sb, "Save now", 0);
            if (a->env->fsck) { struct ntos_rect cb = scheck_rect(a); app_button(a, gc, th, &cb, s->fsck_pending ? "Checking..." : "Check disk", s->fsck_pending ? NTOS_UI_DISABLED : 0); }
        }
        char um[16];
        if (store_candidate(a, um, sizeof um)) {                     /* started from a CD, a stick is in: offer it */
            struct ntos_rect sb = ssave_rect(a), ub = ntos_rect_make(sb.x + sb.w - 200, sb.y, 200, sb.h);
            app_button(a, gc, th, &ub, "Use USB stick for settings", NTOS_UI_DEFAULT);
        }
    }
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
    } else if (id == D_WALL_PICK && result == 1) {
        int r = app_set_wallpaper(a, text);
        s->thumb_state = 0;                                       /* read the new picture at the next paint */
        if (r < 0) {
            char msg[FS_PATH_MAX + 64];
            app_copy(msg, sizeof msg, "Could not use \"");
            app_cat(msg, sizeof msg, text);
            app_cat(msg, sizeof msg, r == -NTOS_ENOMEM ? "\" as wallpaper: the picture is too big." : "\" as wallpaper: not a PNG, JPEG or BMP picture.");
            app_msgbox(a, D_WALL_ERR, "Wallpaper", msg, "OK", 0, 0);
        }
    } else if (id == D_DKEEP) {
        if (result == 0) { s->dk_deadline = 0; app_copy(s->dmsg, sizeof s->dmsg, "Saved: NTOS starts with this resolution next time."); }
        else dk_revert(a);
    } else if (id == D_BR_URL) {
        if (result == 1) br_url_done(a, text);
    } else if (id == D_TIME_SET) {
        if (result == 1) time_set_done(a, text);
    } else if (id >= D_NET_FIELD && id < D_NET_FIELD + NF_COUNT) {
        if (result == 1) net_field_done(a, id - D_NET_FIELD, text);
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
            preview(gc, ntos_theme_get(i, (int)NTOS_THEME_ACCENT(app_theme_code(a))), &c);
            circle(gc, c.x + 12, c.y + c.h + 24, 7, sel ? th->accent : th->bg, sel ? 0 : th->border);
            if (sel) circle(gc, c.x + 12, c.y + c.h + 24, 3, th->accent_text, 0);
            ntos_font_draw(gc, f, c.x + 28, c.y + c.h + 24 - ntos_font_height(f) / 2, i ? "Dark" : "Light", -1, th->text);
        }
        uint32_t code = app_theme_code(a);
        ntos_font_draw(gc, bold, m.x, m.y + 74 + CARD_H + 50, "Accent colour", -1, th->text);
        for (int i = 0; i < NTOS_ACCENT_COUNT; i++) {
            struct ntos_rect r = accent_rect(a, i);
            const struct ntos_theme *v = ntos_theme_get(th->is_dark, i);
            int sel = (int)NTOS_THEME_ACCENT(code) == i, cx = r.x + SW_R, cy = r.y + SW_R;
            if (sel || app_hot(a, &r)) circle(gc, cx, cy, SW_R + 4, 0, sel ? th->text : th->border);
            circle(gc, cx, cy, SW_R, v->accent, 0);
            if (sel) circle(gc, cx, cy, 4, v->accent_text, 0);
        }
        ntos_font_draw(gc, bold, m.x, m.y + 74 + CARD_H + 118, "Wallpaper", -1, th->text);
        thumb_check(a);
        for (int i = 0; i < NTOS_WALL_COUNT; i++) {
            struct ntos_rect r = wall_rect(a, i);
            int sel = (int)NTOS_THEME_WALL(code) == i;
            struct ntos_rect outer = ntos_rect_inset(r, -3);
            if (sel) ntos_round_rect(gc, &outer, 8, 0, th->accent);
            else if (app_hot(a, &r)) ntos_round_rect(gc, &outer, 8, 0, th->border);
            wall_preview(gc, th, &r, i, s->thumb_state > 0 ? s->thumb : NULL);
            const struct ntos_font *cf = ntos_font_get(NTOS_FONT_CAPTION);
            ntos_font_draw(gc, cf, r.x, r.y + r.h + 6, ntos_wall_names[i], -1, sel ? th->text : th->text_dim);
        }
        break;
    }
    case P_TIME:
        paint_time(a, gc, th, &m);
        break;
    case P_MOUSE:
        paint_mouse(a, gc, th, &m);
        break;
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
        paint_network(a, gc, th, &m);
        break;
    case P_SOUND:
        paint_sound(a, gc, th, &m);
        break;
    case P_DISPLAY:
        paint_display(a, gc, th, &m);
        break;
    case P_STORAGE:
        paint_storage(a, gc, th, &m);
        break;
    case P_DEVICES:
        paint_devices(a, gc, th, &m);
        break;
    case P_LOCK:
        paint_lock(a, gc, th, &m);
        break;
    case P_BROWSER:
        paint_browser(a, gc, th, &m);
        break;
    case P_ADDONS:
        paint_addons(a, gc, th, &m);
        break;
    default:
        ntos_about_paint(gc, th, is_dark(a), m.x, m.y, m.w > 480 ? 480 : m.w);
        break;
    }
    ntos_gc_restore_clip(gc, old);
}

static void page_enter(struct app *a, int page)
{
    struct st *s = ST(a);
    s->page = page;
    if (page == P_APPEARANCE) s->thumb_state = 0;
    if (page == P_STORAGE) { refresh_drives(a); persist_load(a); }
    if (page == P_TIME) time_load(a);
    if (page == P_MOUSE) mouse_load(a);
    if (page == P_DEVICES) dev_load(a);
    if (page == P_LOCK) lock_load(a); else lk_wipe(s);
    if (page == P_ADDONS) addons_enter(a);
    if (page == P_BROWSER) br_load(a);
    if (page == P_NETWORK) net_load(a);
    if (page == P_DISPLAY) disp_load(a);
    if (page == P_SOUND) s->vol = a->env->master_volume ? a->env->master_volume(a->env->ctx, -1) : -NTOS_ENOSYS;
    app_invalidate(a);
}

static void tick(struct app *a, uint64_t now)
{
    struct st *s = ST(a);
    if (s->page == P_NETWORK && now - s->ni_at >= 1000) net_refresh(a);    /* DHCP lands, lease counts down */
    if (s->page == P_TIME) {
        if (s->sync_pending == 1) { s->sync_pending = 2; return; }          /* let "Asking..." reach the screen first */
        if (s->sync_pending == 2) { time_sync_now(a); return; }
        uint64_t t = a->env->utc_now ? a->env->utc_now(a->env->ctx) : 0;
        if (t != s->shown_s) { s->shown_s = t; app_invalidate(a); }         /* the seconds tick */
    }
    if (s->page == P_STORAGE && s->fsck_pending == 1) { s->fsck_pending = 2; return; }   /* let "Checking..." reach the screen first */
    if (s->page == P_STORAGE && s->fsck_pending == 2) { fsck_now(a); return; }
    if (s->page == P_STORAGE && s->ps_ok && (s->ps.pending || s->ps.home_state == NTOS_HOME_RESTORING || now - s->ps_at >= 1000)) { persist_load(a); app_invalidate(a); }
    if (s->page == P_ADDONS) {
        if (s->a_pending > 0) s->a_pending = -s->a_pending;                         /* paint "Installing..." first */
        else if (s->a_pending < 0) { int i = -s->a_pending - 1; s->a_pending = 0; if (i < s->nad) addon_do_install(a, i); }
        else if (now - s->a_scan_at >= 2000) addons_scan(a);                       /* disks come and go */
    }
    if (s->dk_deadline) {
        int left = now >= s->dk_deadline ? 0 : (int)((s->dk_deadline - now + 999) / 1000);
        if (left == 0) app_dialog_close(a, D_DKEEP, 1);          /* as if "Go back" was chosen */
        else if (left != s->dk_left) { char msg[APP_RESULT_TEXT]; s->dk_left = left; dk_text(a, msg, sizeof msg); app_dialog_text(a, D_DKEEP, msg); }
    }
    tone_feed(a);
    mic_feed(a);
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct st *s = ST(a);
    if (e->type == NTOS_EV_MOUSE_UP) s->vol_drag = s->spd_drag = s->dbl_drag = 0;
    if (e->type == NTOS_EV_MOUSE_MOVE && s->vol_drag) { vol_at(a, e->x); return 1; }
    if (e->type == NTOS_EV_MOUSE_MOVE && s->spd_drag) { spd_at(a, e->x); return 1; }
    if (e->type == NTOS_EV_MOUSE_MOVE && s->dbl_drag) { dbl_at(a, e->x); return 1; }
    if (e->type == NTOS_EV_MOUSE_DOWN && e->button == NTOS_BTN_LEFT) {
        for (int i = 0; i < P_COUNT; i++) { struct ntos_rect r = side_row(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { page_enter(a, i); return 1; } }
        if (s->page == P_NETWORK && a->env->net_config && s->ni_ok) {
            for (int i = 0; i < 2; i++) { struct ntos_rect r = nmode_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { s->ncfg.mode = i ? NTOS_NET_STATIC : NTOS_NET_DHCP; s->nmsg[0] = 0; app_invalidate(a); return 1; } }
            if (s->ncfg.mode == NTOS_NET_STATIC)
                for (int i = 0; i < NF_COUNT; i++) { struct ntos_rect r = nfield_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { net_field_edit(a, i); return 1; } }
            struct ntos_rect ar = napply_rect(a);
            if (ntos_rect_contains(&ar, e->x, e->y)) { net_apply(a); return 1; }
        }
        if (s->page == P_DISPLAY)
            for (int i = 0; i < s->ndm; i++) { struct ntos_rect r = dm_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { disp_pick(a, i); return 1; } }
        if (s->page == P_SOUND && s->vol >= 0) {
            struct ntos_rect tb = tone_rect(a);
            if (ntos_rect_contains(&tb, e->x, e->y)) { tone_play(a); return 1; }
            struct ntos_rect mr = mic_rect(a);
            if (ntos_rect_contains(&mr, e->x, e->y)) { mic_start(a); return 1; }
            struct ntos_rect r = ntos_rect_inset(vol_rect(a), -6);
            if (ntos_rect_contains(&r, e->x, e->y)) { s->vol_drag = 1; vol_at(a, e->x); return 1; }
        }
        if (s->page == P_STORAGE) {
            refresh_drives(a);
            for (int i = s->scroll; i < s->ndrv && i < s->scroll + srows(a); i++) { struct ntos_rect r = srow_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { s->sel = i; return 1; } }
            for (int i = 0; i < 3; i++) { struct ntos_rect r = sbtn_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { storage_action(a, i); return 1; } }
            struct ntos_rect rr = sreserve_rect(a);
            if (ntos_rect_contains(&rr, e->x, e->y)) { s->reserve = !s->reserve; return 1; }
            struct ntos_rect hr = shome_rect(a);
            if (ntos_rect_contains(&hr, e->x, e->y) && s->ps_ok && s->ps.state == 1 && a->env->pref_set) {
                int on = !s->home_on;
                if (a->env->pref_set(a->env->ctx, "storage", "home", on ? "1" : "0")) storage_error(a, "Could not save the setting.", -NTOS_EIO);
                else { s->home_on = on; if (a->env->log) a->env->log(a->env->ctx, on ? "NTOS: settings: saving /home on" : "NTOS: settings: saving /home off"); }
                persist_load(a); s->home_on = on; app_invalidate(a);
                return 1;
            }
            struct ntos_rect cb = scheck_rect(a);
            if (s->ps_ok && s->ps.state == 1 && a->env->fsck && !s->fsck_pending && ntos_rect_contains(&cb, e->x, e->y)) { s->fsck_pending = 1; app_invalidate(a); return 1; }
            struct ntos_rect sb = ssave_rect(a);
            if (s->ps_ok && s->ps.state == 1 && ntos_rect_contains(&sb, e->x, e->y) && a->env->sync) {
                int r = a->env->sync(a->env->ctx);              /* < 0: a save to the disk failed since the last sync (the kernel tried it again once) */
                persist_load(a); app_invalidate(a);
                if (r < 0) {
                    if (a->env->log) a->env->log(a->env->ctx, "NTOS: settings: sync reported an error");
                    storage_error(a, "A save to the disk failed. It was tried again: press Save now once more to be sure.", r);
                }
                return 1;
            }
            char um[16];
            struct ntos_rect ub = ntos_rect_make(sb.x + sb.w - 200, sb.y, 200, sb.h);
            if (ntos_rect_contains(&ub, e->x, e->y) && store_candidate(a, um, sizeof um)) { use_stick(a); return 1; }
        }
        if (s->page == P_APPEARANCE)
        {
            for (int i = 0; i < 2; i++) { struct ntos_rect c = card_rect(a, i); if (ntos_rect_contains(&c, e->x, e->y)) { set_dark(a, i); return 1; } }
            for (int i = 0; i < NTOS_ACCENT_COUNT; i++) {
                struct ntos_rect r = ntos_rect_inset(accent_rect(a, i), -4);
                if (ntos_rect_contains(&r, e->x, e->y)) { set_theme_part(a, i, -1); return 1; }
            }
            for (int i = 0; i < NTOS_WALL_COUNT; i++) {
                struct ntos_rect r = wall_rect(a, i);
                if (!ntos_rect_contains(&r, e->x, e->y)) continue;
                if (i == NTOS_WALL_PICTURE) {                    /* choose a picture; the style changes once it is made */
                    char cur[FS_PATH_MAX], dir[FS_PATH_MAX] = "/";
                    if (a->env->pref_get && !a->env->pref_get(a->env->ctx, "desktop", "picture", cur, sizeof cur)) fs_dirname(cur, dir, sizeof dir);
                    app_file_dialog(a, D_WALL_PICK, 0, "Choose a picture", dir, "", "png,jpg,jpeg,bmp,webp");
                } else set_theme_part(a, -1, i);
                return 1;
            }
        }
        if (s->page == P_KEYBOARD)
            for (int i = 0; i < NKB; i++) { struct ntos_rect r = kb_rect(a, i); if (ntos_rect_contains(&r, e->x, e->y)) { kb_set(a, i); return 1; } }
        if (s->page == P_TIME && time_click(a, e->x, e->y)) return 1;
        if (s->page == P_MOUSE && mouse_click(a, e->x, e->y)) return 1;
        if (s->page == P_LOCK && lock_click(a, e->x, e->y)) return 1;
        if (s->page == P_ADDONS && addons_click(a, e->x, e->y)) return 1;
        if (s->page == P_BROWSER && browser_click(a, e->x, e->y)) return 1;
        if (s->page == P_DEVICES && s->ndev > 0) {
            struct ntos_rect sv = dsave_rect(a);
            if (ntos_rect_contains(&sv, e->x, e->y)) { dev_save(a); return 1; }
        }
    } else if (e->type == NTOS_EV_MOUSE_WHEEL && s->page == P_DEVICES) {
        s->dscroll -= e->wheel * 2;
        if (s->dscroll > s->ndrow - dvis(a)) s->dscroll = s->ndrow - dvis(a);
        if (s->dscroll < 0) s->dscroll = 0;
        app_invalidate(a);
        return 1;
    } else if (e->type == NTOS_EV_MOUSE_WHEEL && s->page == P_STORAGE) {
        s->scroll -= e->wheel;
        if (s->scroll > s->ndrv - srows(a)) s->scroll = s->ndrv - srows(a);
        if (s->scroll < 0) s->scroll = 0;
        return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && s->page == P_LOCK && lock_key(a, e)) {
        return 1;
    } else if (e->type == NTOS_EV_KEY_DOWN && e->key) {
        if (e->key == KEY_DOWN) { page_enter(a, (s->page + 1) % P_COUNT); return 1; }
        if (e->key == KEY_UP) { page_enter(a, (s->page + P_COUNT - 1) % P_COUNT); return 1; }
        if (s->page == P_SOUND && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) { vol_set(a, s->vol + (e->key == KEY_RIGHT ? 5 : -5)); return 1; }
        if (s->page == P_APPEARANCE && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) { set_dark(a, e->key == KEY_RIGHT); return 1; }
        if (s->page == P_TIME && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) { time_zone_step(a, e->key == KEY_RIGHT ? 1 : -1); return 1; }
        if (s->page == P_MOUSE && s->ic_ok && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) {
            int v = s->ic.speed + (e->key == KEY_RIGHT ? 1 : -1);
            if (v >= 1 && v <= 10) { s->ic.speed = (uint8_t)v; mouse_apply(a); }
            return 1;
        }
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
    s->tone_h = -1; s->mic_h = -1;
    page_enter(a, s->page);
    return 0;
}

static void done(struct app *a)
{
    struct st *s = ST(a);
    if (s->tone_h >= 0 && a->env->audio) a->env->audio->close(a->env->audio->ctx, s->tone_h);
    mic_stop(a);
    lk_wipe(s);
}

const struct app_def app_settings = {
    .id = "settings", .name = "Settings", .width = 760, .height = 520,
    .state_size = sizeof(struct st), .nmenus = 0,
    .init = init, .done = done, .paint = paint, .event = event, .dialog_done = dialog_done, .tick = tick,
    .headless = addons_boot,
};
