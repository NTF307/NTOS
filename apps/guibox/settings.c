/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Settings: light / dark theme (live across all windows), 12 h / 24 h clock, keyboard layout, wired network
 * (DHCP or a manual address, applied at once and saved), master volume, display resolution (live when a driver
 * allows it, saved), RAM drives, About. */
#include <string.h>
#include "../../lib/include/netconf.h"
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
enum { D_NAME = 1, D_SIZE, D_DEL, D_ERR, D_NET_ERR, D_NET_FIELD /* + field index */ };

#define SIDE_W 184
#define SIDE_ROW 38

struct st {
    int page;
    struct fs_drive drv[FS_DRIVES_MAX]; int ndrv, sel, scroll, reserve, resizing;
    char pname[FS_NAME_MAX];
    uint64_t ram_total, ram_free;
    /* network: the choice being edited, the live state, a result line */
    struct ntos_net_config ncfg; struct ntos_net_info ni; int ni_ok, net_loaded; uint64_t ni_at;
    char nmsg[80];
    /* sound: master volume percent, or -errno; dragging the slider */
    int vol, vol_drag;
    /* display: modes the driver can switch to live (count, or -errno), a result line */
    struct ntos_display_mode dm[NTOS_DISPLAY_MODES_MAX]; int ndm;
    char dmsg[80];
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

static void disp_pick(struct app *a, int i)
{
    struct st *s = ST(a);
    if (i < 0 || i >= s->ndm || !a->env->display_set) return;
    int r = a->env->display_set(a->env->ctx, s->dm[i].width, s->dm[i].height);
    if (r < 0) {
        char msg[APP_RESULT_TEXT];
        app_copy(msg, sizeof msg, "The resolution was not changed.\n");
        app_cat(msg, sizeof msg, app_err_text(r));
        app_msgbox(a, D_ERR, "Display", msg, "OK", 0, 0);
        return;
    }
    app_copy(s->dmsg, sizeof s->dmsg, "Saved: NTOS starts with this resolution next time.");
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
    if (page == P_STORAGE) refresh_drives(a);
    if (page == P_NETWORK) net_load(a);
    if (page == P_DISPLAY) disp_load(a);
    if (page == P_SOUND) s->vol = a->env->master_volume ? a->env->master_volume(a->env->ctx, -1) : -NTOS_ENOSYS;
    app_invalidate(a);
}

static void tick(struct app *a, uint64_t now)
{
    struct st *s = ST(a);
    if (s->page == P_NETWORK && now - s->ni_at >= 1000) net_refresh(a);    /* DHCP lands, lease counts down */
}

static int event(struct app *a, const struct ntos_event *e)
{
    struct st *s = ST(a);
    if (e->type == NTOS_EV_MOUSE_UP) s->vol_drag = 0;
    if (e->type == NTOS_EV_MOUSE_MOVE && s->vol_drag) { vol_at(a, e->x); return 1; }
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
            struct ntos_rect r = ntos_rect_inset(vol_rect(a), -6);
            if (ntos_rect_contains(&r, e->x, e->y)) { s->vol_drag = 1; vol_at(a, e->x); return 1; }
        }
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
        if (e->key == KEY_DOWN) { page_enter(a, (s->page + 1) % P_COUNT); return 1; }
        if (e->key == KEY_UP) { page_enter(a, (s->page + P_COUNT - 1) % P_COUNT); return 1; }
        if (s->page == P_SOUND && (e->key == KEY_LEFT || e->key == KEY_RIGHT)) { vol_set(a, s->vol + (e->key == KEY_RIGHT ? 5 : -5)); return 1; }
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
    page_enter(a, s->page);
    return 0;
}

const struct app_def app_settings = {
    .id = "settings", .name = "Settings", .width = 760, .height = 520,
    .state_size = sizeof(struct st), .nmenus = 0,
    .init = init, .paint = paint, .event = event, .dialog_done = dialog_done, .tick = tick,
};
