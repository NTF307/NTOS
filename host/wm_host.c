/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../gui/app/addon.h"
#include "wm_host.h"
#include "../gui/app/wallpaper.h"
#include "../gui/widgets.h"
#include "../lib/include/prefs.h"

#define CANARY 2779096485u
#define MAX_PATH_HOST 520
#ifdef _WIN32
#include <windows.h>
static uint64_t real_ms(void) { return GetTickCount64(); }
#else
static uint64_t real_ms(void) { return 0; }
#endif

/* ------------------------------------------------------------------ backend */
static int be_alloc_surface(void *ctx, int w, int h, struct ntos_surface *out)
{
    (void)ctx;
    int stride = w + 3;                                    /* odd pitch + padding on purpose */
    size_t rows = (size_t)h + 2 * HOSTWM_GUARD, n = (size_t)stride * rows;
    uint32_t *mem = malloc(n * 4);
    if (!mem) return -1;
    for (size_t i = 0; i < n; i++) mem[i] = CANARY;
    uint32_t *px = mem + (size_t)HOSTWM_GUARD * stride;
    for (int y = 0; y < h; y++) memset(px + (size_t)y * stride, 0, (size_t)w * 4);
    out->pixels = px; out->width = w; out->height = h; out->stride = stride; out->reserved = 0;
    return 0;
}

static int check_guard(const struct ntos_surface *s)
{
    uint32_t *mem = s->pixels - (size_t)HOSTWM_GUARD * s->stride;
    size_t rows = (size_t)s->height + 2 * HOSTWM_GUARD;
    int bad = 0;
    for (size_t y = 0; y < rows; y++)
        for (int x = 0; x < s->stride; x++) {
            bool inside = y >= HOSTWM_GUARD && y < HOSTWM_GUARD + (size_t)s->height && x < s->width;
            if (!inside && mem[y * s->stride + x] != CANARY) bad = 1;
        }
    return bad;
}

static void be_free_surface(void *ctx, struct ntos_surface *s)
{
    struct hostwm *h = ctx;
    if (check_guard(s)) h->guard_violations++;
    free(s->pixels - (size_t)HOSTWM_GUARD * s->stride);
}
static void *be_alloc(void *ctx, size_t n) { (void)ctx; return malloc(n); }
static void be_free(void *ctx, void *p) { (void)ctx; free(p); }
static void be_present(void *ctx, const struct ntos_rect *r, int n)
{
    struct hostwm *h = ctx;
    h->present_calls++; h->present_rects += n;
    for (int i = 0; i < n; i++) h->present_px += (long long)r[i].w * r[i].h;
}
static uint64_t be_now(void *ctx) { struct hostwm *h = ctx; return h->real_time ? real_ms() : h->now_ms; }

/* ------------------------------------------------------------------ app services */
static void *env_realloc(void *ctx, void *p, size_t n)
{
    struct hostwm *h = ctx;
    size_t *hdr = p ? (size_t *)((char *)p - 16) : NULL;
    if (!n) {
        if (hdr) { h->mem_live -= *hdr; free(hdr); }
        return NULL;
    }
    size_t old = hdr ? *hdr : 0;
    char *np = realloc(hdr, n + 16);
    if (!np) return NULL;
    *(size_t *)np = n;
    h->mem_live += n - old;
    return np + 16;
}

static int fa_open(void *ctx, uint32_t rate, int ch);
static int fa_status(void *ctx, int hd, struct app_audio_status *st);
static long fa_write(void *ctx, int hd, const void *pcm, size_t n);
static int fa_capture(void *ctx, int ch);
static long fa_read(void *ctx, int hd, void *pcm, size_t n);
static void fa_close(void *ctx, int hd);
static void fa_volume(void *ctx, int hd, int pct);
static void env_log(void *ctx, const char *line);
static int env_kbd(void *ctx, const char *set, char *cur, size_t n);
static int env_net_info(void *ctx, struct ntos_net_info *ni);
static int env_net_config(void *ctx, const struct ntos_net_config *set, struct ntos_net_config *get);
static int env_master_volume(void *ctx, int set);
static int env_display_modes(void *ctx, struct ntos_display_mode *out, int max);
static int env_display_set(void *ctx, int w, int h);
static int env_pref_get(void *ctx, const char *file, const char *key, char *out, size_t n);
static int env_pref_set(void *ctx, const char *file, const char *key, const char *value);
static int env_random(void *ctx, void *buf, size_t n) { static uint8_t c = 0x5A; (void)ctx; for (size_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = c = (uint8_t)(c * 37 + 11); return 0; }
static uint64_t env_utc_now(void *ctx);
static int env_time_config(void *ctx, const struct ntos_time_config *set, struct ntos_time_config *get);
static int env_time_set(void *ctx, uint64_t utc);
static int env_time_sync(void *ctx, int64_t *delta);
static int env_input_config(void *ctx, const struct ntos_input_config *set, struct ntos_input_config *get);
static int env_persist_status(void *ctx, struct app_persist *out);
static int env_sync(void *ctx);
static int env_dev_list(void *ctx, struct ntos_dev_info *out, int max);
static uint64_t env_now(void *ctx) { struct hostwm *h = ctx; return h->real_time ? real_ms() : h->now_ms; }
static void env_sleep(void *ctx, int ms) { (void)ctx; host_sleep_ms(ms); }

static int clip_set(void *ctx, const char *s, size_t n)
{
    struct hostwm *h = ctx;
    char *nb = realloc(h->clip_buf, n + 1);
    if (!nb) return -NTOS_ENOMEM;
    memcpy(nb, s, n); nb[n] = 0;
    h->clip_buf = nb; h->clip_len = n;
    return 0;
}

static size_t clip_get(void *ctx, char *buf, size_t cap)
{
    struct hostwm *h = ctx;
    size_t n = h->clip_len < cap ? h->clip_len : cap;
    if (buf && n) memcpy(buf, h->clip_buf, n);
    return h->clip_len;
}

static void env_launch2(void *ctx, const char *id, const char *arg)
{
    struct hostwm *h = ctx;
    h->launched++;
    strncpy(h->last_launch, id, sizeof h->last_launch - 1);
    hostwm_launch_app(h, id, arg);
}

static void env_launch(void *ctx, const char *id) { env_launch2(ctx, id, NULL); }

static void env_settings_changed(void *ctx)
{
    struct hostwm *h = ctx;
    if (h->sh.bar) shell_set_clock24(&h->sh, h->settings.clock24);
}

static void env_time(void *ctx, struct shell_time *t)
{
    struct hostwm *h = ctx;
    *t = h->clock;
}

static int env_power(void *ctx, int action)
{
    struct hostwm *h = ctx;
    h->power_calls++; h->last_power = action;
    return h->power_result;
}

/* the desktop's /etc/wallpaper.bin reader (apps/desktop/main.c), on the host file system */
static void *wall_re(void *ctx, void *p, size_t n) { (void)ctx; if (!n) { free(p); return NULL; } return realloc(p, n); }
static const uint32_t *env_wall_image(void *ctx, int *w, int *hh, uint32_t *serial)
{
    struct hostwm *h = ctx;
    char *d; size_t n;
    *serial = 0;
    if (fs_read_file(&h->fs, wall_re, NULL, NTOS_WALLPAPER_FILE, &d, &n) < 0) return NULL;
    struct ntos_wall_hdr hd;
    if (n < sizeof hd) { free(d); return NULL; }
    memcpy(&hd, d, sizeof hd);
    if (hd.magic != NTOS_WALLPAPER_MAGIC || !hd.width || !hd.height || hd.width > 8192 || hd.height > 8192 ||
        n != sizeof hd + (size_t)hd.width * hd.height * 4) { free(d); return NULL; }
    if (hd.serial != h->wall_serial) {
        free(h->wall_px);
        h->wall_px = malloc((size_t)hd.width * hd.height * 4);
        memcpy(h->wall_px, d + sizeof hd, (size_t)hd.width * hd.height * 4);
        h->wall_w = (int)hd.width; h->wall_h = (int)hd.height; h->wall_serial = hd.serial; h->wall_reads++;
    }
    free(d);
    *w = h->wall_w; *hh = h->wall_h; *serial = h->wall_serial;
    return h->wall_px;
}

static void env_screenshot(void *ctx, const struct ntos_rect *area)
{
    struct hostwm *h = ctx;
    h->screenshots++;
    h->shot_area = area ? *area : ntos_rect_make(0, 0, 0, 0);
}
/* the start menu's add-on apps, from the sandbox's /addons (as apps/desktop does it) */
static int env_extra_apps(void *ctx, struct shell_extra_app *out, int max)
{
    struct hostwm *h = ctx;
    static struct addon_info ai[SHELL_EXTRA_MAX];
    int n = addon_list_installed(&h->fs, ADDON_ROOT, ai, SHELL_EXTRA_MAX), k = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < ai[i].napps && k < max; j++) {
            if (addon_app_path(ADDON_ROOT, &ai[i], j, out[k].id, sizeof out[k].id)) continue;
            snprintf(out[k].name, sizeof out[k].name, "%s", ai[i].apps[j].label);
            k++;
        }
    return k;
}

static int env_media_text(void *ctx, uint32_t id, int event, char *text, size_t tn, char *path, size_t pn, char *sub, size_t sn)
{
    struct hostwm *h = ctx;
    (void)sub; (void)sn;
    if (id != h->media_id || !h->media_text[0]) return -1;
    snprintf(text, tn, "%s%s", h->media_text, event == NTOS_MEDIA_REMOVED ? " was removed" : "");
    snprintf(path, pn, "%s", event == NTOS_MEDIA_INSERTED ? h->media_path : "");
    return 0;
}
static void env_open_path(void *ctx, const char *path) { struct hostwm *h = ctx; snprintf(h->opened_path, sizeof h->opened_path, "%s", path); }

static uint64_t env_idle(void *ctx) { return ((struct hostwm *)ctx)->idle_ms; }
static int env_save_failed(void *ctx) { return ((struct hostwm *)ctx)->save_failed; }
static int env_lock_has_password(void *ctx) { return ((struct hostwm *)ctx)->lock_pw[0] != 0; }
static int env_lock_check(void *ctx, const char *pw) { struct hostwm *h = ctx; h->lock_checks++; return !strcmp(pw, h->lock_pw); }

/* fake SYS_PROC_LIST / SYS_KILL / memory for the Task manager */
/* fake shell for the Terminal: echo X, clear, spam (1000 lines), exit; anything else is "not found" */
static void io_say(struct hostwm *h, const char *s)
{
    size_t n = strlen(s);
    if (h->io.n + n <= sizeof h->io.out) { memcpy(h->io.out + h->io.n, s, n); h->io.n += n; }
}
static int env_io_start(void *ctx, const char *path, const char *const *argv)
{
    struct hostwm *h = ctx;
    (void)argv;
    if (strcmp(path, "/sys/bin/sh")) return -NTOS_ENOENT;
    memset(&h->io, 0, sizeof h->io);
    h->io.started = 1;
    io_say(h, "NTOS shell - type help\nntos:/> ");
    return 3;
}
static long env_io_read(void *ctx, int hd, char *buf, size_t n)
{
    struct hostwm *h = ctx;
    if (hd != 3) return -1;
    if (h->io.rd < h->io.n) {
        size_t k = h->io.n - h->io.rd < n ? h->io.n - h->io.rd : n;
        memcpy(buf, h->io.out + h->io.rd, k);
        h->io.rd += k;
        return (long)k;
    }
    h->io.n = h->io.rd = 0;
    return h->io.ended ? -1 : 0;
}
static long env_io_write(void *ctx, int hd, const char *buf, size_t n)
{
    struct hostwm *h = ctx;
    if (hd != 3 || h->io.ended) return -NTOS_EPIPE;
    for (size_t i = 0; i < n; i++) {
        if (buf[i] != '\n') { if (h->io.inn + 1 < sizeof h->io.in) h->io.in[h->io.inn++] = buf[i]; continue; }
        h->io.in[h->io.inn] = 0;
        h->io.lines++;
        const char *l = h->io.in;
        if (!strncmp(l, "echo ", 5)) { io_say(h, l + 5); io_say(h, "\n"); }
        else if (!strcmp(l, "clear")) io_say(h, "\f");
        else if (!strcmp(l, "colors")) io_say(h, "a\x1b[31mR\x1b[1mB\x1b[0m-\x1b[44;97mW\x1b[7mV\x1b[mn\n\x1b[32mxyz\r\x1b[K\x1b[;33mY\x1b[39mz\n");
        else if (!strcmp(l, "spam")) { char t[32]; for (int k = 0; k < 1000; k++) { snprintf(t, sizeof t, "line %d\n", k); io_say(h, t); } }
        else if (!strcmp(l, "exit")) { h->io.ended = 1; h->io.inn = 0; return (long)n; }
        else if (l[0]) { io_say(h, l); io_say(h, ": not found\n"); }
        io_say(h, "ntos:/> ");
        h->io.inn = 0;
    }
    return (long)n;
}
static int env_io_pid(void *ctx, int hd) { (void)ctx; return hd == 3 ? 77 : -1; }
static void env_io_stop(void *ctx, int hd) { struct hostwm *h = ctx; if (hd == 3) h->io.stops++; }
static void env_keep_awake(void *ctx) { struct hostwm *h = ctx; h->idle_ms = 0; h->keep_awakes++; }
static int env_media_eject(void *ctx, const char *mount)
{
    struct hostwm *h = ctx;
    snprintf(h->ejected, sizeof h->ejected, "%s", mount);
    if (h->eject_rc) return h->eject_rc;
    if (!strcmp(mount, "/disk") && h->boot_removable) { h->boot_busy = 1; return 0; }   /* async: BUSY, the toast follows */
    if (strcmp(mount, "/usb") && strncmp(mount, "/cdrom", 6)) return -NTOS_ENOENT;
    hostfs_remove_disk(mount);                       /* as the kernel unmounts it */
    return 0;
}

static int env_media_eject_cancel(void *ctx, const char *mount)
{
    struct hostwm *h = ctx;
    if (strcmp(mount, "/disk") || !h->boot_busy) return -NTOS_ENOENT;
    h->boot_busy = 0; h->eject_cancels++;
    return 0;
}

static int env_media_store(void *ctx, const char *mount)
{
    struct hostwm *h = ctx;
    snprintf(h->stored, sizeof h->stored, "%s", mount);
    if (h->store_rc) return h->store_rc;
    if (!h->cd_boot) return -NTOS_EINVAL;
    h->cd_boot = 0;                                  /* the stick is the NTOS disk now: settings saved there */
    h->persist.state = 1; snprintf(h->persist.dev, sizeof h->persist.dev, "usb0");
    return 0;
}

static int env_fsck(void *ctx, const char *mount, struct ntos_fsck *out)
{
    struct hostwm *h = ctx;
    (void)mount;
    h->fsck_calls++;
    memcpy(out, h->fsck_res, sizeof h->fsck_res);        /* 17 words = struct ntos_fsck (13 fields + reserved[4]) */
    return h->fsck_rc;
}

static long env_klog_read(void *ctx, void *buf, size_t len, uint64_t offset)
{
    struct hostwm *h = ctx;
    size_t total = h->klog ? strlen(h->klog) : 0;
    if (!len) return (long)total;
    if (offset >= total) return 0;
    size_t n = total - (size_t)offset < len ? total - (size_t)offset : len;
    memcpy(buf, h->klog + offset, n);
    return (long)n;
}

static int env_media_flags(void *ctx, const char *mount)
{
    struct hostwm *h = ctx;
    struct fs_stat st;
    if (!strcmp(mount, "/disk") && h->boot_removable) return NTOS_MEDIA_MOUNTED | NTOS_MEDIA_BOOT | (h->boot_busy ? NTOS_MEDIA_BUSY : 0);
    if (!strncmp(mount, "/usb", 4) && !h->fs.stat(h->fs.ctx, mount, &st)) return NTOS_MEDIA_MOUNTED | (h->cd_boot ? NTOS_MEDIA_CAN_STORE : 0);
    return -NTOS_ENOENT;
}

static int env_proc_list(void *ctx, struct ntos_proc_info *out, int max)
{
    struct hostwm *h = ctx;
    if (h->proc_fail) return h->proc_fail;
    int n = h->nprocs < max ? h->nprocs : max;
    memcpy(out, h->procs, (size_t)n * sizeof *out);
    return n;
}
static int env_proc_kill(void *ctx, int pid)
{
    struct hostwm *h = ctx;
    for (int i = 1; i < h->nprocs; i++)
        if (h->procs[i].pid == pid) {
            if (h->procs[i].flags & (NTOS_PROC_INIT | NTOS_PROC_DESKTOP)) return -NTOS_EPERM;
            memmove(&h->procs[i], &h->procs[i + 1], (size_t)(h->nprocs - i - 1) * sizeof h->procs[0]);
            h->nprocs--; h->proc_kills++;
            return 0;
        }
    return -NTOS_ENOENT;
}
static int env_mem_info(void *ctx, uint64_t *total, uint64_t *free_b) { struct hostwm *h = ctx; *total = h->mem_total; *free_b = h->mem_free; return 0; }
static void fake_procs(struct hostwm *h)
{
    static const struct { int pid, ppid, thr, flags; uint64_t mem; const char *name; } P[] = {
        { 0, 0, 2, 0, 0, "idle" }, { 1, 0, 1, NTOS_PROC_INIT, 300 << 10, "init" }, { 2, 1, 1, NTOS_PROC_DESKTOP, 5u << 20, "desktop" },
        { 3, 1, 1, 0, 200 << 10, "sh" }, { 4, 2, 3, 0, 12u << 20, "browser" }, { 5, 2, 1, 0, 3u << 20, "editor" },
    };
    h->nprocs = (int)(sizeof P / sizeof P[0]);
    for (int i = 0; i < h->nprocs; i++) {
        struct ntos_proc_info *o = &h->procs[i];
        memset(o, 0, sizeof *o);
        o->pid = P[i].pid; o->ppid = P[i].ppid; o->threads = (uint32_t)P[i].thr; o->flags = (uint32_t)P[i].flags; o->mem_bytes = P[i].mem;
        memcpy(o->name, P[i].name, strlen(P[i].name));
    }
    h->mem_total = 256ull << 20; h->mem_free = 192ull << 20;
}

/* ------------------------------------------------------------------ lifecycle */
int hostwm_init(struct hostwm *h, int w, int hh, const struct ntos_theme *th, int with_shell)
{
    memset(h, 0, sizeof *h);
    h->screen_cap_w = w > 1920 ? w : 1920; h->screen_cap_h = hh > 1080 ? hh : 1080;
    int stride = h->screen_cap_w + 5;
    size_t rows = (size_t)h->screen_cap_h + 2 * HOSTWM_GUARD, n = (size_t)stride * rows;
    h->screen_mem = malloc(n * 4);
    for (size_t i = 0; i < n; i++) h->screen_mem[i] = CANARY;
    h->screen.pixels = h->screen_mem + (size_t)HOSTWM_GUARD * stride;
    h->screen.width = w; h->screen.height = hh; h->screen.stride = stride;
    for (int y = 0; y < hh; y++) memset(h->screen.pixels + (size_t)y * stride, 0, (size_t)w * 4);
    h->now_ms = 1000;
    h->clock = (struct shell_time){ 10, 42, 4, 3, 11, 2026 };
    struct wm_backend be = { h, be_alloc_surface, be_free_surface, be_alloc, be_free, be_present, be_now, NULL, NULL };
    h->wm = wm_init(&be, &h->screen);
    if (!h->wm) return -1;
    wm_set_theme(h->wm, th);
    wm_client_direct(&h->cl, h->wm);
    h->settings.clock24 = 1;
    h->clip.ctx = h; h->clip.set = clip_set; h->clip.get = clip_get;
    if (hostfs_reset(&h->fs, hostwm_fsroot()) < 0) return -3;
    h->env.ctx = h; h->env.wm = h->cl; h->env.fs = &h->fs; h->env.clip = &h->clip; h->env.settings = &h->settings;
    h->env.realloc = env_realloc; h->env.now_ms = env_now; h->env.sleep_ms = env_sleep;
    h->audio = (struct app_audio){ h, fa_open, fa_status, fa_write, fa_close, fa_volume, fa_capture, fa_read };
    h->au.mic_amp = 8000;
    h->env.audio = &h->audio; h->env.log = env_log; h->env.kbd_layout = env_kbd;
    h->env.net_info = env_net_info; h->env.net_config = env_net_config; h->env.master_volume = env_master_volume;
    h->env.display_modes = env_display_modes; h->env.display_set = env_display_set;
    h->env.pref_get = env_pref_get; h->env.pref_set = env_pref_set; h->env.random = env_random;
    h->env.utc_now = env_utc_now; h->env.time_config = env_time_config; h->env.time_set = env_time_set; h->env.time_sync = env_time_sync;
    h->env.input_config = env_input_config; h->env.persist_status = env_persist_status; h->env.sync = env_sync;
    h->env.dev_list = env_dev_list;
    h->env.proc_list = env_proc_list; h->env.proc_kill = env_proc_kill; h->env.mem_info = env_mem_info;
    h->env.io_start = env_io_start; h->env.io_read = env_io_read; h->env.io_write = env_io_write; h->env.io_pid = env_io_pid; h->env.io_stop = env_io_stop;
    h->env.media_eject = env_media_eject;
    h->env.media_flags = env_media_flags;
    h->env.media_eject_cancel = env_media_eject_cancel;
    h->env.media_store = env_media_store;
    h->env.klog_read = env_klog_read;
    h->env.fsck = env_fsck;
    h->env.keep_awake = env_keep_awake;
    fake_procs(h);
    h->utc = 1796418060ull;                                   /* 2026-12-04 21:01:00 UTC */
    h->icfg.speed = 5; h->icfg.accel = 1; h->icfg.dblclick_ms = NTOS_DBLCLICK_DEFAULT;
    h->persist.state = 1; strcpy(h->persist.dev, "fd0");
    h->env.launch = env_launch2; h->env.settings_changed = env_settings_changed;
    if (with_shell) {
        struct shell_env env = { h, env_launch, env_time, env_now, env_power, env_wall_image, env_screenshot, env_lock_has_password, env_lock_check, env_extra_apps, env_media_text, env_open_path, env_idle, env_save_failed };
        if (shell_init(&h->sh, &h->cl, &env, th)) return -2;
    }
    return 0;
}

void hostwm_shutdown(struct hostwm *h)
{
    for (int i = 0; i < h->nreal; i++) app_destroy(h->real[i]);
    h->nreal = 0;
    free(h->clip_buf); h->clip_buf = NULL;
    wm_shutdown(h->wm);
    h->wm = NULL;
    free(h->screen_mem);
    free(h->wall_px); h->wall_px = NULL;
}

int hostwm_guards_ok(struct hostwm *h)
{
    int stride = h->screen.stride;
    size_t rows = (size_t)h->screen_cap_h + 2 * HOSTWM_GUARD;
    for (size_t y = 0; y < rows; y++)
        for (int x = 0; x < stride; x++) {
            bool inside = y >= HOSTWM_GUARD && y < HOSTWM_GUARD + (size_t)h->screen.height && x < h->screen.width;
            if (!inside && h->screen_mem[y * stride + x] != CANARY) return 0;
        }
    return h->guard_violations == 0;
}

/* ------------------------------------------------------------------ fake clients */
static void fa_panel(struct fakeapp *a, struct ntos_gc *gc, const struct ntos_theme *th, int w, int ch)
{
    const struct ntos_font *h1 = ntos_font_get(NTOS_FONT_HEADING),
                           *cap = ntos_font_get(NTOS_FONT_CAPTION);
    static const char *items[] = { "Documents", "Pictures", "Music", "Downloads", "Projects" };
    struct ntos_rect all = ntos_rect_make(0, 0, w, ch);
    ntos_fill_rect(gc, &all, th->bg);
    int x = NTOS_SPACE_M, y = NTOS_SPACE_M;
    ntos_font_draw(gc, h1, x, y, "Overview", -1, th->text);
    y += ntos_font_line(h1);
    ntos_font_draw(gc, cap, x, y, a->focused ? "This window has focus." : "Click to focus this window.", -1, th->text_dim);
    y += ntos_font_line(cap) + NTOS_SPACE_M;
    struct ntos_rect lr = ntos_rect_make(x, y, w / 2 - 2 * x, ch - y - NTOS_SPACE_M);
    if (lr.w > 60 && lr.h > 40) ntos_ui_list(gc, th, &lr, items, 5, 1, -1, 0);
    int rx = w / 2, rw = w - rx - NTOS_SPACE_M;
    if (rw > 80) {
        struct ntos_rect tf = ntos_rect_make(rx, y, rw, NTOS_CTRL_H);
        ntos_ui_textfield(gc, th, &tf, "report.txt", "", 6, a->focused ? NTOS_UI_FOCUS : 0);
        struct ntos_rect pr = ntos_rect_make(rx, y + 48, rw, NTOS_PROGRESS_H);
        ntos_ui_progress(gc, th, &pr, 40 + a->ticks % 50, 100);
        struct ntos_rect b1 = ntos_rect_make(rx, y + 72, 90, NTOS_CTRL_H);
        ntos_ui_button(gc, th, &b1, "Open", NTOS_UI_DEFAULT);
    }
}

static void fa_text(struct fakeapp *a, struct ntos_gc *gc, const struct ntos_theme *th, int w, int ch)
{
    const struct ntos_font *m = ntos_font_get(NTOS_FONT_CODE);
    struct ntos_rect all = ntos_rect_make(0, 0, w, ch);
    ntos_fill_rect(gc, &all, th->surface);
    ntos_font_draw(gc, m, 10, 10, "$ type here (keys are routed to the focused window)", -1, th->text_dim);
    ntos_font_draw(gc, m, 10, 10 + ntos_font_line(m), a->text, a->len, th->text);
    int cx = 10 + ntos_font_width(m, a->text, a->len);
    if (a->focused) ntos_vline(gc, cx, 10 + ntos_font_line(m), ntos_font_height(m), th->accent);
}

static void fa_anim(struct fakeapp *a, struct ntos_gc *gc, const struct ntos_theme *th, int w, int ch)
{
    struct ntos_rect all = ntos_rect_make(0, 0, w, ch);
    ntos_gradient_v(gc, &all, th->surface_alt, th->surface);
    struct ntos_rect ball = ntos_rect_make(a->bx, a->by, 28, 28);
    ntos_shadow(gc, &ball, 8, 0, 4, th->shadow, &ball);
    ntos_round_rect(gc, &ball, 14, th->accent, 0);
}

void fakeapp_draw(struct fakeapp *a)
{
    struct hostwm *h = a->h;
    struct ntos_surface s;
    if (a->closed || h->cl.surface(h->cl.ctx, a->id, &s)) return;
    struct ntos_gc gc;
    ntos_gc_init(&gc, &s);
    a->w = s.width; a->ch = s.height;
    const struct ntos_theme *th = h->sh.th ? h->sh.th : &ntos_theme_light;
    if (a->kind == FA_PANEL) fa_panel(a, &gc, th, s.width, s.height);
    else if (a->kind == FA_TEXT) fa_text(a, &gc, th, s.width, s.height);
    else fa_anim(a, &gc, th, s.width, s.height);
    a->draws++;
    h->cl.present(h->cl.ctx, a->id, NULL, 0);
}

struct fakeapp *hostwm_app(struct hostwm *h, int kind, const char *title, int x, int y, int cw, int ch, uint32_t flags)
{
    if (h->napps >= HOSTWM_MAX_APPS) return NULL;
    struct fakeapp *a = &h->apps[h->napps];
    memset(a, 0, sizeof *a);
    struct ntos_win_desc d = { title, x, y, cw, ch, flags, 0 };
    a->id = h->cl.create(h->cl.ctx, &d);
    if (a->id <= 0) return NULL;
    h->napps++;
    a->h = h; a->kind = kind; a->bx = 20; a->by = 20; a->vx = 3; a->vy = 2;
    fakeapp_draw(a);
    return a;
}

struct fakeapp *hostwm_app_by_id(struct hostwm *h, int id)
{
    for (int i = 0; i < h->napps; i++) if (h->apps[i].id == id) return &h->apps[i];
    return NULL;
}

static void fakeapp_poll(struct fakeapp *a)
{
    struct hostwm *h = a->h;
    struct ntos_event e;
    int redraw = 0;
    while (!a->closed && h->cl.next_event(h->cl.ctx, a->id, &e)) {
        switch (e.type) {
        case NTOS_EV_CLOSE: a->ncloses++; h->cl.destroy(h->cl.ctx, a->id); a->closed = 1; break;
        case NTOS_EV_RESIZE: a->nresizes++; a->last_resize_w = (uint32_t)e.x; a->last_resize_h = (uint32_t)e.y; redraw = 1; break;
        case NTOS_EV_FOCUS: a->nfocus_ev++; a->focused = e.button; redraw = 1; break;
        case NTOS_EV_KEY_DOWN:
            a->nkeys++;
            if (e.codepoint && a->len < (int)sizeof a->text - 1) { a->text[a->len++] = (char)e.codepoint; redraw = 1; }
            else if (e.key == 0x2A && a->len) { a->len--; redraw = 1; }
            break;
        case NTOS_EV_MOUSE_DOWN: a->ndown++; break;
        case NTOS_EV_MOUSE_MOVE: if (e.x < 0) a->nleave++; else a->nmove++; break;
        default: break;
        }
    }
    if (a->closed) return;
    if (a->kind == FA_ANIM) {                         /* bouncing ball: two small dirty rects per frame */
        struct ntos_surface s;
        if (h->cl.surface(h->cl.ctx, a->id, &s)) return;
        struct ntos_rect old = ntos_rect_make(a->bx - 10, a->by - 10, 48, 52);
        a->bx += a->vx; a->by += a->vy;
        if (a->bx < 0 || a->bx > s.width - 28) { a->vx = -a->vx; a->bx += 2 * a->vx; }
        if (a->by < 0 || a->by > s.height - 28) { a->vy = -a->vy; a->by += 2 * a->vy; }
        struct ntos_gc gc; ntos_gc_init(&gc, &s);
        const struct ntos_theme *th = h->sh.th ? h->sh.th : &ntos_theme_light;
        struct ntos_rect nw = ntos_rect_make(a->bx - 10, a->by - 10, 48, 52);
        struct ntos_rect dirty[2] = { old, nw };
        for (int i = 0; i < 2; i++) {
            struct ntos_rect old_clip = ntos_gc_push_clip(&gc, &dirty[i]);
            fa_anim(a, &gc, th, s.width, s.height);
            ntos_gc_restore_clip(&gc, old_clip);
        }
        h->cl.present(h->cl.ctx, a->id, dirty, 2);
        a->draws++;
    }
    a->ticks++;
    if (redraw) fakeapp_draw(a);
}

/* ------------------------------------------------------------------ stepping + input */
int hostwm_step(struct hostwm *h)
{
    for (int i = 0; i < h->napps; i++) if (!h->apps[i].closed) fakeapp_poll(&h->apps[i]);
    for (int i = 0; i < h->nreal; i++) {
        if (!app_pump(h->real[i])) {
            app_destroy(h->real[i]);
            memmove(&h->real[i], &h->real[i + 1], (size_t)(h->nreal - i - 1) * sizeof h->real[0]);
            h->nreal--; i--;
        }
    }
    if (h->sh.bar) shell_poll(&h->sh);
    return wm_tick(h->wm);
}

static uint8_t g_buttons;
static void send_mouse(struct hostwm *h, int x, int y, int wheel)
{
    struct wm_raw r;
    memset(&r, 0, sizeof r);
    r.kind = WM_RAW_MOUSE_ABS; r.x = x; r.y = y; r.buttons = g_buttons; r.wheel = (int8_t)wheel;
    wm_input(h->wm, &r);
}

void hostwm_mouse(struct hostwm *h, int x, int y) { send_mouse(h, x, y, 0); }

void hostwm_button(struct hostwm *h, int button, int down)
{
    int x, y;
    wm_cursor_pos(h->wm, &x, &y);
    if (down) g_buttons |= (uint8_t)(1u << (button - 1)); else g_buttons &= (uint8_t)~(1u << (button - 1));
    send_mouse(h, x, y, 0);
}

void hostwm_click(struct hostwm *h, int x, int y)
{
    hostwm_mouse(h, x, y);
    hostwm_button(h, NTOS_BTN_LEFT, 1);
    hostwm_button(h, NTOS_BTN_LEFT, 0);
}

void hostwm_wheel(struct hostwm *h, int w)
{
    int x, y;
    wm_cursor_pos(h->wm, &x, &y);
    send_mouse(h, x, y, w);
}

void hostwm_key(struct hostwm *h, uint32_t key, uint32_t cp, uint16_t mods, int down)
{
    struct wm_raw r;
    memset(&r, 0, sizeof r);
    r.kind = WM_RAW_KEY; r.key = key; r.codepoint = cp; r.mods = mods; r.down = (uint8_t)down;
    wm_input(h->wm, &r);
}

void hostwm_set_theme(struct hostwm *h, const struct ntos_theme *th)
{
    wm_set_dark(h->wm, th->is_dark);
    if (h->sh.bar) shell_set_theme(&h->sh, th);
    for (int i = 0; i < h->napps; i++) fakeapp_draw(&h->apps[i]);
}

/* ------------------------------------------------------------------ verification */
long long hostwm_verify_full(struct hostwm *h)
{
    int w = h->screen.width, hh = h->screen.height;
    while (wm_needs_tick(h->wm)) hostwm_step(h);          /* flush anything pending first */
    uint32_t *snap = malloc((size_t)w * hh * 4);
    for (int y = 0; y < hh; y++) memcpy(snap + (size_t)y * w, h->screen.pixels + (size_t)y * h->screen.stride, (size_t)w * 4);
    long long diff = 0;
    /* full recomposite (cursor is restored, windows redrawn, cursor redrawn) */
    wm_damage_all(h->wm);
    wm_tick(h->wm);
    long long d2 = 0;
    for (int y = 0; y < hh; y++)
        for (int x = 0; x < w; x++)
            if (snap[(size_t)y * w + x] != h->screen.pixels[(size_t)y * h->screen.stride + x]) d2++;
    free(snap);
    (void)diff;
    return d2;
}

/* ------------------------------------------------------------------ real apps */
const char *hostwm_fsroot(void)
{
    static char root[MAX_PATH_HOST];
    if (!root[0]) {
        char exe[MAX_PATH_HOST];
        DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
        while (n > 0 && exe[n - 1] != '\\' && exe[n - 1] != '/') n--;
        exe[n] = 0;
        snprintf(root, sizeof root, "%sfsroot", exe);
    }
    return root;
}

struct app *hostwm_launch_app(struct hostwm *h, const char *id, const char *arg)
{
    const struct app_def *d = app_find(id);
    if (!d || h->nreal >= HOSTWM_MAX_REAL) return NULL;
    struct app *a = app_create(&h->env, d, arg);
    if (a) h->real[h->nreal++] = a;
    return a;
}

struct app *hostwm_find_app(struct hostwm *h, const char *id)
{
    for (int i = h->nreal - 1; i >= 0; i--) if (!strcmp(h->real[i]->def->id, id)) return h->real[i];
    return NULL;
}

/* ---- fake audio ---- */
static uint64_t au_now(struct hostwm *h) { return h->real_time ? real_ms() : h->now_ms; }

static void au_advance(struct hostwm *h)
{
    struct hostaudio *a = &h->au;
    uint64_t now = au_now(h);
    if (a->open && !a->stalled && now > a->last_ms) {
        uint64_t can = (now - a->last_ms) * a->rate / 1000;
        uint64_t have = a->written - a->played;
        a->played += can < have ? can : have;
        if (can >= have) a->last_ms = now;                       /* underrun: the clock restarts with new data */
        else a->last_ms += can * 1000 / a->rate;
    } else if (a->open) a->last_ms = now;
}

static int fa_open(void *ctx, uint32_t rate, int ch)
{
    struct hostwm *h = ctx;
    struct hostaudio *a = &h->au;
    if (a->no_device) return -NTOS_ENODEV;
    if (rate < 8000 || rate > 48000 || (ch != 1 && ch != 2) || a->open) return -NTOS_EINVAL;
    a->open = 1; a->opens++; a->ch = ch; a->rate = rate; a->cap = rate / 10; a->played = a->written = 0; a->last_ms = au_now(h);
    a->vol = 100; a->crc = 2166136261u; memset(a->first, 0, sizeof a->first);
    return 7;
}

static int fa_status(void *ctx, int hd, struct app_audio_status *st)
{
    struct hostwm *h = ctx;
    struct hostaudio *a = &h->au;
    if (hd != 7 || !a->open) return -NTOS_EBADF;
    au_advance(h);
    st->played = a->played; st->written = a->written; st->queued = (uint32_t)(a->written - a->played);
    st->capacity = a->cap; st->rate = a->rate; st->room = a->cap - st->queued;
    return 0;
}

static long fa_write(void *ctx, int hd, const void *pcm, size_t n)
{
    struct hostwm *h = ctx;
    struct hostaudio *a = &h->au;
    if (hd != 7 || !a->open) return -NTOS_EBADF;
    au_advance(h);
    size_t fsz = (size_t)a->ch * 2, frames = n / fsz;
    uint32_t room = a->cap - (uint32_t)(a->written - a->played);
    if (frames > room) { a->over_room += (frames - room) * fsz; frames = room; }
    const uint8_t *p = pcm;
    for (size_t i = 0; i < frames * fsz; i++) a->crc = (a->crc ^ p[i]) * 16777619u;
    for (size_t i = 0; i < frames * (size_t)a->ch; i++) { uint64_t k = a->written * (uint64_t)a->ch + i; if (k < 8) a->first[k] = (int16_t)(p[2 * i] | p[2 * i + 1] << 8); }
    a->written += frames; a->total_bytes += frames * fsz;
    return (long)(frames * fsz);
}

static int fa_capture(void *ctx, int ch)
{
    struct hostwm *h = ctx;
    struct hostaudio *a = &h->au;
    if (a->no_device || a->no_mic) return -NTOS_ENODEV;
    if (a->mic_open) return -NTOS_EBUSY;
    if (ch != 1 && ch != 2) return -NTOS_EINVAL;
    a->mic_open = 1; a->mic_opens++; a->mic_ch = ch; a->mic_last_ms = au_now(h); a->mic_read = 0;
    return 8;
}

static long fa_read(void *ctx, int hd, void *pcm, size_t n)
{
    struct hostwm *h = ctx;
    struct hostaudio *a = &h->au;
    if (hd != 8 || !a->mic_open) return -NTOS_EBADF;
    uint64_t now = au_now(h), have = (now - a->mic_last_ms) * 48;
    if (have > 4800) have = 4800;                                 /* the kernel keeps 100 ms */
    size_t fsz = (size_t)a->mic_ch * 2, frames = n / fsz;
    if (frames > have) frames = (size_t)have;
    int16_t *o = pcm;
    for (size_t i = 0; i < frames; i++, a->mic_pos++) {
        int16_t v = (int16_t)((a->mic_pos % 109) < 55 ? a->mic_amp : -a->mic_amp);
        for (int c = 0; c < a->mic_ch; c++) o[i * a->mic_ch + c] = v;
    }
    if (frames < have) a->mic_last_ms += frames / 48; else a->mic_last_ms = now;
    a->mic_read += frames;
    return (long)(frames * fsz);
}

static int env_kbd(void *ctx, const char *set, char *cur, size_t n)
{
    struct hostwm *h = ctx;
    if (!h->kbd[0]) strcpy(h->kbd, "us");
    if (cur && n < 16) return -22;
    if (set) {
        static const char *const ok[] = { "us", "uk", "de", "fr", "es", "it", "se", "no", "dk" };
        int found = 0;
        for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++) if (!strcmp(set, ok[i])) found = 1;
        if (!found) return -2;
        snprintf(h->kbd, sizeof h->kbd, "%s", set); h->kbd_sets++;
    }
    if (cur) strcpy(cur, h->kbd);
    return 0;
}

/* fake NIC: a static choice shows up at once; DHCP "leases" 192.168.1.20/24 via .1 */
static int env_net_info(void *ctx, struct ntos_net_info *ni) { struct hostwm *h = ctx; *ni = h->net; return 0; }
static int env_net_config(void *ctx, const struct ntos_net_config *set, struct ntos_net_config *get)
{
    struct hostwm *h = ctx;
    if (get) *get = h->net_saved;
    if (!set) return 0;
    if (h->net_fail) return -NTOS_EINVAL;
    h->net_saved = *set; h->net_sets++;
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    memcpy(h->net.mac, mac, 6);
    h->net.configured = 1;
    h->net.dhcp = set->mode == NTOS_NET_DHCP;
    if (h->net.dhcp) {
        h->net.ip_be = 0x1401A8C0u; h->net.mask_be = 0x00FFFFFFu; h->net.gateway_be = 0x0101A8C0u;
        h->net.dns_be[0] = 0x0101A8C0u; h->net.dns_be[1] = 0; h->net.lease_left_s = 86400;
    } else {
        h->net.ip_be = set->ip_be; h->net.mask_be = set->mask_be; h->net.gateway_be = set->gateway_be;
        h->net.dns_be[0] = set->dns_be[0]; h->net.dns_be[1] = set->dns_be[1]; h->net.lease_left_s = 0;
    }
    return 0;
}
static int env_master_volume(void *ctx, int set)
{
    struct hostwm *h = ctx;
    if (h->no_sound) return -NTOS_ENODEV;
    if (set >= 0) { h->volume = set > 100 ? 100 : set; h->vol_sets++; }
    return h->volume;
}

static const uint16_t fake_modes[][2] = { { 1920, 1080 }, { 1600, 900 }, { 1280, 1024 }, { 1280, 720 }, { 1024, 768 }, { 800, 600 } };
static int env_display_modes(void *ctx, struct ntos_display_mode *out, int max)
{
    struct hostwm *h = ctx;
    if (h->no_display_driver) return -NTOS_ENODEV;
    int n = 0;
    for (unsigned i = 0; i < sizeof fake_modes / sizeof fake_modes[0] && n < max; i++) {
        out[n].width = fake_modes[i][0]; out[n].height = fake_modes[i][1]; n++;
    }
    return n;
}
/* the screen buffer has HOSTWM_GUARD rows of canary around it and a fixed stride: a smaller mode reuses it in place */
static char *pref_text(struct hostwm *h, const char *file)
{
    for (int i = 0; i < 4; i++) if (!strcmp(h->prefs[i][0], file)) return h->prefs[i][1];
    for (int i = 0; i < 4; i++) if (!h->prefs[i][0][0]) { snprintf(h->prefs[i][0], sizeof h->prefs[i][0], "%s", file); h->prefs[i][1][0] = 0; return h->prefs[i][1]; }
    return NULL;
}
static int env_pref_get(void *ctx, const char *file, const char *key, char *out, size_t n)
{
    char *t = pref_text(ctx, file);
    if (!t) { if (n) out[0] = 0; return -1; }
    return ntos_pref_get(t, key, out, n);
}
static int env_pref_set(void *ctx, const char *file, const char *key, const char *value)
{
    char *t = pref_text(ctx, file);
    return t && !ntos_pref_set(t, 512, key, value) ? 0 : -NTOS_ENOSPC;
}
static uint64_t env_utc_now(void *ctx) { return ((struct hostwm *)ctx)->utc; }
static int env_time_config(void *ctx, const struct ntos_time_config *set, struct ntos_time_config *get)
{
    struct hostwm *h = ctx;
    if (set) { if (set->tz_min < -720 || set->tz_min > 840 || set->dst >= NTOS_DST_COUNT) return -NTOS_EINVAL; h->tcfg = *set; h->tcfg_sets++; }
    if (get) *get = h->tcfg;
    return 0;
}
static int env_time_set(void *ctx, uint64_t utc) { struct hostwm *h = ctx; h->time_sets++; h->time_set_val = utc; h->utc = utc; return 0; }
static int env_time_sync(void *ctx, int64_t *delta)
{
    struct hostwm *h = ctx;
    h->sync_calls++;
    if (h->sync_fail) return -NTOS_ETIMEDOUT;
    h->utc += (uint64_t)h->sync_delta;
    *delta = h->sync_delta;
    return 0;
}
static int env_input_config(void *ctx, const struct ntos_input_config *set, struct ntos_input_config *get)
{
    struct hostwm *h = ctx;
    if (set) { if (set->speed < 1 || set->speed > 10) return -NTOS_EINVAL; h->icfg = *set; h->icfg_sets++; }
    if (get) *get = h->icfg;
    return 0;
}
static int env_persist_status(void *ctx, struct app_persist *out) { *out = ((struct hostwm *)ctx)->persist; return 0; }
static int env_sync(void *ctx) { struct hostwm *h = ctx; int r = h->sync_rc; h->sync_rc = 0; h->syncs++; h->persist.pending = 0; return r; }
static int env_dev_list(void *ctx, struct ntos_dev_info *out, int max)
{
    struct hostwm *h = ctx;
    int n = h->ndevs < max ? h->ndevs : max;
    memcpy(out, h->devs, (size_t)n * sizeof *out);
    return n;
}

static int env_display_set(void *ctx, int w, int hh)
{
    struct hostwm *h = ctx;
    if (h->no_display_driver) return -NTOS_ENODEV;
    if (w > h->screen_cap_w || hh > h->screen_cap_h) return -NTOS_EINVAL;
    h->screen.width = w; h->screen.height = hh;
    size_t rows = (size_t)h->screen_cap_h + 2 * HOSTWM_GUARD;
    for (size_t y = 0; y < rows; y++)                      /* everything outside the new mode is guard again */
        for (int x = 0; x < h->screen.stride; x++)
            if (!(y >= HOSTWM_GUARD && y < HOSTWM_GUARD + (size_t)hh && x < w)) h->screen_mem[y * h->screen.stride + x] = CANARY;
    wm_screen_changed(h->wm);
    h->disp_sets++;
    return 0;
}

static void env_log(void *ctx, const char *line)
{
    struct hostwm *h = ctx;
    if (h->nlog < 8) snprintf(h->logs[h->nlog++], sizeof h->logs[0], "%s", line);
}

static void fa_close(void *ctx, int hd) { struct hostwm *h = ctx; if (hd == 7 && h->au.open) { h->au.open = 0; h->au.closes++; } if (hd == 8) h->au.mic_open = 0; }
static void fa_volume(void *ctx, int hd, int pct) { struct hostwm *h = ctx; if (hd == 7) h->au.vol = pct; }

void hostwm_settle(struct hostwm *h) { h->now_ms += 700; for (int i = 0; i < 3; i++) hostwm_step(h); }

void hostwm_press(struct hostwm *h, uint32_t key, uint16_t mods)
{
    hostwm_key(h, key, 0, mods, 1);
    hostwm_key(h, key, 0, mods, 0);
    hostwm_step(h);
}

void hostwm_type(struct hostwm *h, const char *text)
{
    int n = 0;
    for (const char *p = text; *p; p++) {
        if (*p == '\n') hostwm_key(h, 0x28, 0, 0, 1);
        else if (*p == '\t') hostwm_key(h, 0x2B, 0, 0, 1);
        else hostwm_key(h, 0, (unsigned char)*p, 0, 1);
        if (++n % 8 == 0) hostwm_step(h);
    }
    hostwm_step(h);
}

void hostwm_app_pos(struct hostwm *h, struct app *a, int x, int y, int *sx, int *sy)
{
    struct wm_win_info wi;
    memset(&wi, 0, sizeof wi);
    wm_window_info(h->wm, a->win, &wi);
    struct ntos_rect c = ntos_ui_window_client(&wi.rect);
    *sx = c.x + x; *sy = c.y + y;
}

void hostwm_app_move(struct hostwm *h, struct app *a, int x, int y)
{
    int sx, sy;
    hostwm_app_pos(h, a, x, y, &sx, &sy);
    hostwm_mouse(h, sx, sy);
}

void hostwm_app_click(struct hostwm *h, struct app *a, int x, int y, int button)
{
    hostwm_app_move(h, a, x, y);
    hostwm_button(h, button, 1);
    hostwm_button(h, button, 0);
    hostwm_step(h);
}

static const char SAMPLE_NOTES[] =
    "NTOS notes\n"
    "==========\n"
    "\n"
    "NTOS is a small operating system that boots from a single floppy image and runs entirely from RAM.\n"
    "The desktop, the window manager and every app you see here are written in plain C with no libc.\n"
    "\n"
    "Things to do\n"
    "  - finish the network stack\n"
    "  - port the browser engine\n"
    "  - write more apps, then write the documentation for them\n"
    "\n"
    "int main(void)\n"
    "{\n"
    "    return ntos_boot(); /* the whole system in one call */\n"
    "}\n"
    "\n"
    "Tabs\talign\tnicely, and accented letters like \xc3\xa9 \xc3\xa8 \xc3\xbc are kept as UTF-8.\n";

void hostwm_populate(struct hostwm *h, const char *testdata_dir)
{
    struct app_fs *fs = &h->fs;
    fs->mkdir(fs->ctx, "/documents");
    fs->mkdir(fs->ctx, "/documents/projects");
    fs->mkdir(fs->ctx, "/pictures");
    fs->mkdir(fs->ctx, "/music");
    fs_write_file(fs, "/documents/notes.txt", SAMPLE_NOTES, sizeof SAMPLE_NOTES - 1);
    fs_write_file(fs, "/documents/todo.md", "# Todo\n\n- [ ] boot\n- [ ] draw\n- [x] compile\n", 43);
    fs_write_file(fs, "/documents/letter.txt", "Dear NTOS,\n\nHello from the editor.\n", 35);
    fs_write_file(fs, "/documents/projects/readme.txt", "A project.\n", 11);
    fs_write_file(fs, "/readme.txt", "Welcome to NTOS.\n", 17);
    fs_write_file(fs, "/documents/data.bin", "\x01\x02\x03\x04", 4);
    if (testdata_dir) {
        hostfs_import(fs, testdata_dir, "/pictures");
        char vd[512];
        snprintf(vd, sizeof vd, "%s/video", testdata_dir);
        hostfs_import(fs, vd, "/videos");
    }
}
