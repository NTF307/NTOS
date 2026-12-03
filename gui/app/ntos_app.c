/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Runs a gui/app app as an NTOS process: window client over SYS_WIN_*, files over the VFS calls,
 * clipboard over SYS_CLIPBOARD_*, other apps started with SYS_SPAWN (/sys/bin/<id>).
 *
 * System-wide preferences (theme, clock format) are tiny files in /etc that every app and the
 * desktop can read: /etc/theme ("dark" or "light") and /etc/clock24 ("12" or "24").
 * TODO(kernel): a window property to switch the kernel compositor's theme live (title bars). */
#include <ntos.h>
#include <ntos_wm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ntos_app.h"

static struct app_fs fs;
static struct app_clip clip;
static struct app_settings settings;
static int g_dark;
static uint64_t g_dark_checked;

static void *e_realloc(void *ctx, void *p, size_t n)
{
    (void)ctx;
    if (!n) { free(p); return 0; }
    return p ? realloc(p, n) : malloc(n);
}

static uint64_t e_now(void *ctx) { (void)ctx; return sys_time_ms(); }

static void e_sleep(void *ctx, int ms)
{
    (void)ctx; (void)ms;
    ntos_wm_wait(60);                                      /* wakes at once on input; 60 ms keeps the caret blinking */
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
    uint64_t now = sys_time_ms();
    if (now - g_dark_checked >= 300) {                    /* other processes may have changed it */
        char b[16];
        g_dark_checked = now;
        if (read_pref("/etc/theme", b, sizeof b) > 0) g_dark = b[0] == 'd';
    }
    return g_dark;
}

static void e_set_dark(void *ctx, int dark)
{
    (void)ctx;
    g_dark = dark;
    g_dark_checked = sys_time_ms();
    write_pref("/etc/theme", dark ? "dark" : "light");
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

int ntos_app_main(const struct app_def *def, int argc, char **argv)
{
    struct app_env env;
    memset(&env, 0, sizeof env);
    ntos_fs_backend_init(&fs);
    clip.set = c_set; clip.get = c_get;
    char b[16];
    settings.clock24 = !(read_pref("/etc/clock24", b, sizeof b) > 0 && b[0] == '1' && b[1] == '2');
    if (read_pref("/etc/theme", b, sizeof b) > 0) g_dark = b[0] == 'd';
    g_dark_checked = sys_time_ms();
    ntos_wm_client_sys(&env.wm);
    env.wm.get_dark = e_get_dark;
    env.wm.set_dark = e_set_dark;
    env.fs = &fs; env.clip = &clip; env.settings = &settings;
    env.realloc = e_realloc; env.now_ms = e_now; env.sleep_ms = e_sleep;
    env.launch = e_launch; env.settings_changed = e_settings_changed;
    int r = app_run(&env, def, argc > 1 ? argv[1] : 0);
    return r < 0 ? 1 : 0;
}
