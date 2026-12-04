/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Runs a gui/app app as an NTOS process: window client over SYS_WIN_*, files over the VFS calls,
 * clipboard over SYS_CLIPBOARD_*, other apps started with SYS_SPAWN (/sys/bin/<id>).
 *
 * Theme: NTOS_WINP_THEME / screen_info.dark (compositor-wide). Clock format: /etc/clock24 ("12" or "24"),
 * read by the desktop. */
#include <ntos.h>
#include <ntos_wm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntos_app.h"

static struct app_fs fs;
static struct app_clip clip;
static struct app_settings settings;

static void *e_realloc(void *ctx, void *p, size_t n)
{
    (void)ctx;
    if (!n) { free(p); return 0; }
    return p ? realloc(p, n) : malloc(n);
}

static uint64_t e_now(void *ctx) { (void)ctx; return sys_time_ms(); }

static void e_sleep(void *ctx, int ms)
{
    (void)ctx;
    ntos_wm_wait(ms);                                      /* wakes at once on input; 60 ms keeps the caret blinking */
}

static void e_launch(void *ctx, const char *id, const char *arg)
{
    (void)ctx;
    char path[64];
    snprintf(path, sizeof path, "/sys/bin/%s", id);
    const char *argv[3] = { path, arg, 0 };
    sys_spawn(path, argv);
}

static int read_pref(const char *path, char *buf, size_t cap)
{
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) return -1;
    long n = sys_read(fd, buf, cap - 1);
    sys_close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    return (int)n;
}

static void write_pref(const char *path, const char *text)
{
    sys_mkdir("/etc");
    int fd = sys_open(path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    if (fd < 0) return;
    sys_write(fd, text, strlen(text));
    sys_close(fd);
}

static int e_get_dark(void *ctx)
{
    (void)ctx;
    struct ntos_screen_info si;
    memset(&si, 0, sizeof si);
    sys_call6(SYS_SCREEN_INFO, (long)&si, 0, 0, 0, 0, 0);
    return (int)si.dark;
}

static void e_set_dark(void *ctx, int dark)             /* global: the compositor redraws every window */
{
    (void)ctx;
    sys_call6(SYS_WIN_SET, 0, NTOS_WINP_THEME, dark ? 1 : 0, 0, 0, 0);
}

static void e_settings_changed(void *ctx)
{
    (void)ctx;
    write_pref("/etc/clock24", settings.clock24 ? "24" : "12");
}

static int c_set(void *ctx, const char *utf8, size_t n)
{
    (void)ctx;
    return (int)sys_call6(SYS_CLIPBOARD_SET, (long)utf8, (long)n, 0, 0, 0, 0);
}

static size_t c_get(void *ctx, char *buf, size_t cap)
{
    (void)ctx;
    long r = sys_call6(SYS_CLIPBOARD_GET, (long)buf, (long)cap, 0, 0, 0, 0);
    return r < 0 ? 0 : (size_t)r;
}

static int au_open(void *ctx, uint32_t rate, int ch) { (void)ctx; return sys_audio_open(rate, ch); }
static int au_status(void *ctx, int h, struct app_audio_status *st)
{
    (void)ctx;
    struct ntos_audio_status s;
    int r = sys_audio_status(h, &s);
    if (r < 0) return r;
    st->played = s.played; st->written = s.written; st->queued = s.queued; st->room = s.room; st->capacity = s.capacity; st->rate = s.rate;
    return 0;
}
static long au_write(void *ctx, int h, const void *pcm, size_t n) { (void)ctx; return sys_audio_write(h, pcm, n); }
static void au_close(void *ctx, int h) { (void)ctx; sys_close(h); }
static void au_volume(void *ctx, int h, int pct) { (void)ctx; sys_audio_volume(h, pct); }
static void e_log(void *ctx, const char *line) { (void)ctx; sys_debug_log(line); }
static int e_kbd_layout(void *ctx, const char *set, char *cur, size_t n)
{
    (void)ctx;
    int r = sys_kbd_layout(set, cur, n);
    if (r == 0 && set) {                                       /* persists as a file on the RAM disk; init applies it at boot */
        sys_mkdir("/config");
        int fd = sys_open("/config/keyboard.conf", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
        if (fd >= 0) {
            char line[64];
            sys_write(fd, set, strlen(set)); sys_write(fd, "\n", 1); sys_close(fd);
            snprintf(line, sizeof line, "NTOS: keyboard layout %s saved to /config/keyboard.conf", set);
            sys_debug_log(line);
        }
    }
    return r;
}
static void save_conf(const char *path, const char *text)        /* /config is written through to the boot disk */
{
    sys_mkdir("/config");
    int fd = sys_open(path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
    if (fd < 0) return;
    sys_write(fd, text, strlen(text));
    sys_close(fd);
}
static int e_net_info(void *ctx, struct ntos_net_info *ni) { (void)ctx; return (int)sys_call6(SYS_NET_INFO, (long)ni, 0, 0, 0, 0, 0); }
static int e_net_config(void *ctx, const struct ntos_net_config *set, struct ntos_net_config *get)
{
    (void)ctx;
    char b[NTOS_NETCONF_MAX];
    if (get && (read_pref("/config/network.conf", b, sizeof b) <= 0 || ntos_netconf_parse(b, get))) {
        memset(get, 0, sizeof *get);
        get->mode = NTOS_NET_DHCP;
    }
    if (!set) return 0;
    int r = sys_net_config(set);
    if (r < 0) return r;
    ntos_netconf_format(set, b);
    save_conf("/config/network.conf", b);
    b[strlen(b) - 1] = 0;
    char line[NTOS_NETCONF_MAX + 48];
    snprintf(line, sizeof line, "NTOS: network '%s' saved to /config/network.conf", b);
    sys_debug_log(line);
    return 0;
}
static int e_master_volume(void *ctx, int set)
{
    (void)ctx;
    if (set >= 0) {
        if (set > 100) set = 100;
        int r = sys_audio_volume(-1, set);
        if (r < 0) return r;
        char b[8];
        snprintf(b, sizeof b, "%d\n", set);
        save_conf("/config/sound.conf", b);
    }
    return sys_audio_volume_get(-1);
}
static int e_display_modes(void *ctx, struct ntos_display_mode *out, int max)
{
    (void)ctx;
    return (int)sys_call6(SYS_DISPLAY_MODES, (long)out, max, 0, 0, 0, 0);
}
static int e_display_set(void *ctx, int w, int h)
{
    (void)ctx;
    int r = (int)sys_call6(SYS_DISPLAY_SET, w, h, 0, 0, 0, 0);
    if (r < 0) return r;
    char b[24];
    snprintf(b, sizeof b, "%dx%d\n", w, h);
    save_conf("/config/display.conf", b);
    return 0;
}
static struct app_audio audio = { 0, au_open, au_status, au_write, au_close, au_volume };

int ntos_app_main(const struct app_def *def, int argc, char **argv)
{
    struct app_env env;
    memset(&env, 0, sizeof env);
    ntos_fs_backend_init(&fs);
    clip.set = c_set; clip.get = c_get;
    char b[16];
    settings.clock24 = !(read_pref("/etc/clock24", b, sizeof b) > 0 && b[0] == '1' && b[1] == '2');
    ntos_wm_client_sys(&env.wm);
    env.wm.get_dark = e_get_dark;
    env.wm.set_dark = e_set_dark;
    env.fs = &fs; env.clip = &clip; env.settings = &settings;
    env.realloc = e_realloc; env.now_ms = e_now; env.sleep_ms = e_sleep;
    env.audio = &audio; env.log = e_log; env.kbd_layout = e_kbd_layout;
    env.net_info = e_net_info; env.net_config = e_net_config; env.master_volume = e_master_volume;
    env.display_modes = e_display_modes; env.display_set = e_display_set;
    env.launch = e_launch; env.settings_changed = e_settings_changed;
    int r = app_run(&env, def, argc > 1 ? argv[1] : 0);
    return r < 0 ? 1 : 0;
}
