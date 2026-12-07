/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Runs a gui/app app as an NTOS process: window client over SYS_WIN_*, files over the VFS calls,
 * clipboard over SYS_CLIPBOARD_*, other apps started with SYS_SPAWN (/sys/bin/<id>).
 *
 * Theme: NTOS_WINP_THEME / screen_info.theme (compositor-wide; saved in /config/desktop.conf). Clock format: /etc/clock24 ("12" or "24"),
 * read by the desktop. Both are also kept in /config/desktop.conf, which init applies at the next start. */
#include <ntos.h>
#include <ntos_wm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntos_app.h"
#include "wallpaper.h"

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

static uint32_t e_get_theme(void *ctx)
{
    (void)ctx;
    struct ntos_screen_info si;
    memset(&si, 0, sizeof si);
    sys_call6(SYS_SCREEN_INFO, (long)&si, 0, 0, 0, 0, 0);
    return si.theme | (si.dark ? 1u : 0u);
}

static int e_pref_set(void *ctx, const char *file, const char *key, const char *value);
static int e_random(void *ctx, void *buf, size_t n) { (void)ctx; return sys_random(buf, n) < 0 ? -NTOS_EIO : 0; }

static void e_set_theme(void *ctx, uint32_t code)       /* global: the compositor redraws every window */
{
    uint32_t old = e_get_theme(ctx);
    sys_call6(SYS_WIN_SET, 0, NTOS_WINP_THEME, code, 0, 0, 0);
    if (NTOS_THEME_IS_DARK(code) != NTOS_THEME_IS_DARK(old))
        e_pref_set(ctx, "desktop", "theme", NTOS_THEME_IS_DARK(code) ? "dark" : "light");
    if (NTOS_THEME_ACCENT(code) != NTOS_THEME_ACCENT(old) && NTOS_THEME_ACCENT(code) < NTOS_ACCENT_COUNT)
        e_pref_set(ctx, "desktop", "accent", ntos_accent_names[NTOS_THEME_ACCENT(code)]);
    if (NTOS_THEME_WALL(code) != NTOS_THEME_WALL(old)) {
        char v[8];
        snprintf(v, sizeof v, "%u", (unsigned)NTOS_THEME_WALL(code));
        e_pref_set(ctx, "desktop", "wallpaper", v);
    }
}

static void e_settings_changed(void *ctx)
{
    write_pref("/etc/clock24", settings.clock24 ? "24" : "12");
    e_pref_set(ctx, "desktop", "clock", settings.clock24 ? "24" : "12");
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
static int au_capture(void *ctx, int ch) { (void)ctx; return sys_audio_capture(48000, ch); }
static long au_read(void *ctx, int h, void *pcm, size_t n)
{
    (void)ctx;
    struct ntos_audio_status s;
    int r = sys_audio_status(h, &s);
    if (r < 0) return r;
    if (!s.queued) return 0;                                   /* SYS_AUDIO_READ would wait; with frames queued it returns at once */
    return sys_audio_read(h, pcm, n);
}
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
/* /config/<file>.conf key=value files (lib/prefs.c) */
static int pref_path(const char *file, char *path, size_t n)
{
    for (const char *p = file; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9'))) return -NTOS_EINVAL;
    snprintf(path, n, "/config/%s.conf", file);
    return 0;
}
static int e_pref_get(void *ctx, const char *file, const char *key, char *out, size_t n)
{
    (void)ctx;
    char path[48], b[NTOS_PREFS_MAX];
    if (pref_path(file, path, sizeof path) || read_pref(path, b, sizeof b) < 0) { if (n) out[0] = 0; return -1; }
    return ntos_pref_get(b, key, out, n);
}
static int e_pref_set(void *ctx, const char *file, const char *key, const char *value)
{
    (void)ctx;
    char path[48], b[NTOS_PREFS_MAX];
    if (pref_path(file, path, sizeof path)) return -NTOS_EINVAL;
    if (read_pref(path, b, sizeof b) < 0) b[0] = 0;
    if (ntos_pref_set(b, sizeof b, key, value)) return -NTOS_ENOSPC;
    save_conf(path, b);
    return 0;
}
static uint64_t e_utc_now(void *ctx) { (void)ctx; return sys_rtc_time(); }
static int e_time_config(void *ctx, const struct ntos_time_config *set, struct ntos_time_config *get)
{
    (void)ctx;
    return sys_time_config(set, get);
}
static int e_time_set(void *ctx, uint64_t utc) { (void)ctx; return sys_rtc_set(utc, NTOS_RTC_HW); }
static int e_time_sync(void *ctx, int64_t *delta) { (void)ctx; return ntos_time_sync(0, 6000, delta); }
static int e_input_config(void *ctx, const struct ntos_input_config *set, struct ntos_input_config *get)
{
    (void)ctx;
    return sys_input_config(set, get);
}
static int e_persist_status(void *ctx, struct app_persist *out)
{
    (void)ctx;
    struct ntos_persist_status ps;
    memset(&ps, 0, sizeof ps);
    int r = sys_persist_status(&ps);
    if (r < 0) return r;
    memset(out, 0, sizeof *out);
    out->state = (int)ps.state;
    out->pending = (int)ps.pending;
    out->bytes_free = ps.bytes_free;
    memcpy(out->dev, ps.dev_name, sizeof out->dev - 1);
    out->home_state = (int)ps.home_state; out->home_files = (int)ps.home_files;
    out->home_bytes = ps.home_bytes; out->home_cap = ps.home_cap;
    return 0;
}
static int e_sync(void *ctx) { (void)ctx; return sys_sync(); }
static int e_dev_list(void *ctx, struct ntos_dev_info *out, int max) { (void)ctx; return sys_dev_list(out, max); }

static struct app_audio audio = { 0, au_open, au_status, au_write, au_close, au_volume, au_capture, au_read };

static int e_proc_list(void *ctx, struct ntos_proc_info *out, int max) { (void)ctx; return sys_proc_list(out, max); }
static int e_proc_kill(void *ctx, int pid) { (void)ctx; return sys_kill(pid); }
/* Terminal: a child on two pipes (its stdin; its stdout + stderr) */
#define IO_MAX 4
static struct { int used, pid, in_w, out_r, ended; } io[IO_MAX];
static int e_io_start(void *ctx, const char *path, const char *const *argv)
{
    (void)ctx;
    int h = 0;
    while (h < IO_MAX && io[h].used) h++;
    if (h == IO_MAX) return -NTOS_EBUSY;
    int pin[2], pout[2];
    if (sys_pipe(pin) < 0) return -NTOS_ENOMEM;
    if (sys_pipe(pout) < 0) { sys_close(pin[0]); sys_close(pin[1]); return -NTOS_ENOMEM; }
    int fds[3] = { pin[0], pout[1], pout[1] };
    int pid = sys_spawn_ex(path, argv, fds);
    sys_close(pin[0]); sys_close(pout[1]);                    /* the child holds its own copies */
    if (pid < 0) { sys_close(pin[1]); sys_close(pout[0]); return pid; }
    io[h].used = 1; io[h].pid = pid; io[h].in_w = pin[1]; io[h].out_r = pout[0]; io[h].ended = 0;
    return h;
}
static int io_ok(int h) { return h >= 0 && h < IO_MAX && io[h].used; }
static long e_io_read(void *ctx, int h, char *buf, size_t n)
{
    (void)ctx;
    if (!io_ok(h)) return -1;
    struct ntos_pollfd p = { io[h].out_r, NTOS_POLLIN, 0 };
    if (sys_poll(&p, 1, 0) > 0) {
        long k = sys_read(io[h].out_r, buf, n);
        if (k > 0) return k;
        if (k == 0) return -1;                                 /* every writer is gone */
    }
    int st;
    if (!io[h].ended && sys_wait_ex(io[h].pid, &st, 0) > 0) io[h].ended = 1;
    if (io[h].ended && sys_poll(&p, 1, 0) <= 0) return -1;      /* ended and drained (a child it left may keep the pipe) */
    return 0;
}
static long e_io_write(void *ctx, int h, const char *buf, size_t n)
{
    (void)ctx;
    return io_ok(h) ? sys_write(io[h].in_w, buf, n) : -NTOS_EBADF;
}
static int e_io_pid(void *ctx, int h) { (void)ctx; return io_ok(h) ? io[h].pid : -1; }
static void e_keep_awake(void *ctx) { (void)ctx; sys_call6(SYS_INPUT_IDLE, 1, 0, 0, 0, 0, 0); }
static int e_media_eject(void *ctx, const char *mount) { (void)ctx; return (int)sys_call6(SYS_MEDIA_EJECT, (long)mount, 0, 0, 0, 0, 0); }
static int e_media_eject_cancel(void *ctx, const char *mount)
{
    (void)ctx;
    return (int)sys_call6(SYS_MEDIA_EJECT, (long)mount, NTOS_MEDIA_EJECT_CANCEL, 0, 0, 0, 0);
}
static int e_media_store(void *ctx, const char *mount)
{
    (void)ctx;
    return (int)sys_call6(SYS_MEDIA_STORE, (long)mount, 0, 0, 0, 0, 0);
}
static int e_fsck(void *ctx, const char *mount, struct ntos_fsck *out) { (void)ctx; return sys_fsck(mount, out); }
static long e_klog_read(void *ctx, void *buf, size_t len, uint64_t offset)
{
    (void)ctx;
    return sys_call6(SYS_KLOG_READ, (long)buf, (long)len, (long)offset, 0, 0, 0);
}
static int e_media_flags(void *ctx, const char *mount)
{
    (void)ctx;
    static struct ntos_media_info mi[NTOS_MEDIA_MAX];
    long n = sys_call6(SYS_MEDIA_LIST, (long)mi, NTOS_MEDIA_MAX, 0, 0, 0, 0);
    for (long i = 0; i < n; i++)
        if (!(mi[i].flags & NTOS_MEDIA_GONE) && !strcmp(mi[i].mount, mount)) return (int)mi[i].flags;
    return -NTOS_ENOENT;
}

static void e_io_stop(void *ctx, int h)
{
    (void)ctx;
    if (!io_ok(h)) return;
    if (!io[h].ended) { int st; sys_kill(io[h].pid); sys_wait_ex(io[h].pid, &st, 1000); }
    sys_close(io[h].in_w); sys_close(io[h].out_r);
    io[h].used = 0;
}

static int e_mem_info(void *ctx, uint64_t *total, uint64_t *free_b)
{
    (void)ctx;
    struct ntos_sysinfo si;
    int r = sys_sysinfo(&si);
    if (r < 0) return r;
    *total = si.total_ram; *free_b = si.free_ram;
    return 0;
}

int ntos_app_main(const struct app_def *def, int argc, char **argv)
{
    struct app_env env;
    memset(&env, 0, sizeof env);
    ntos_fs_backend_init(&fs);
    clip.set = c_set; clip.get = c_get;
    char b[16];
    settings.clock24 = !(read_pref("/etc/clock24", b, sizeof b) > 0 && b[0] == '1' && b[1] == '2');
    ntos_wm_client_sys(&env.wm);
    env.wm.get_theme = e_get_theme;
    env.wm.set_theme = e_set_theme;
    env.fs = &fs; env.clip = &clip; env.settings = &settings;
    env.realloc = e_realloc; env.now_ms = e_now; env.sleep_ms = e_sleep;
    env.audio = &audio; env.log = e_log; env.kbd_layout = e_kbd_layout;
    env.net_info = e_net_info; env.net_config = e_net_config; env.master_volume = e_master_volume;
    env.display_modes = e_display_modes; env.display_set = e_display_set;
    env.pref_get = e_pref_get; env.pref_set = e_pref_set;
    env.random = e_random;
    env.utc_now = e_utc_now; env.time_config = e_time_config; env.time_set = e_time_set; env.time_sync = e_time_sync;
    env.input_config = e_input_config; env.persist_status = e_persist_status; env.sync = e_sync; env.dev_list = e_dev_list;
    env.launch = e_launch; env.settings_changed = e_settings_changed;
    env.proc_list = e_proc_list; env.proc_kill = e_proc_kill; env.mem_info = e_mem_info;
    env.io_start = e_io_start; env.io_read = e_io_read; env.io_write = e_io_write; env.io_pid = e_io_pid; env.io_stop = e_io_stop;
    env.media_eject = e_media_eject;
    env.media_flags = e_media_flags;
    env.media_eject_cancel = e_media_eject_cancel;
    env.media_store = e_media_store;
    env.klog_read = e_klog_read;
    env.fsck = e_fsck;
    env.keep_awake = e_keep_awake;
    if (argc > 2 && !strcmp(argv[1], "--wallpaper")) {          /* headless: the desktop runs this at boot (wallpaper.h) */
        struct ntos_screen_info si;
        memset(&si, 0, sizeof si);
        sys_call6(SYS_SCREEN_INFO, (long)&si, 0, 0, 0, 0, 0);
        int w = wallpaper_make(&fs, e_realloc, 0, argv[2], si.width > 0 ? si.width : 1024, si.height > 0 ? si.height : 768,
                               (uint32_t)sys_time_ms() | 1u);
        char line[FS_PATH_MAX + 48];
        if (w < 0) snprintf(line, sizeof line, "NTOS: wallpaper %s: failed (%d)", argv[2], w);
        else snprintf(line, sizeof line, "NTOS: wallpaper %s: ok", argv[2]);
        sys_debug_log(line);
        return w < 0 ? 1 : 0;
    }
    if (argc > 1 && argv[1][0] == '-' && argv[1][1] == '-' && def->headless) return def->headless(&env, argc, argv);
    int r = app_run(&env, def, argc > 1 ? argv[1] : 0);
    return r < 0 ? 1 : 0;
}
