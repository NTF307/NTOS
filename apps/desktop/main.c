/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The desktop session: gui/shell (wallpaper, taskbar, start menu, About window) running as an ordinary
 * client of the kernel compositor through SYS_WIN_*. Started by init when there is a framebuffer. */
#include <ntos.h>
#include <ntos_wm.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../gui/shell/shell.h"
#include "../../gui/app/wallpaper.h"
#include "../../gui/image/image.h"
#include "../../lib/include/prefs.h"
#include "../../lib/include/pwhash.h"
#include "../../gui/app/addon.h"

static struct shell shell;
static struct app_fs afs;
static int afs_ok;

/* start-menu entries for the apps of installed add-ons (/addons/<name>/ADDON.INF) */
static int extra_apps(void *ctx, struct shell_extra_app *out, int max)
{
    (void)ctx;
    static struct addon_info ai[SHELL_EXTRA_MAX];
    if (!afs_ok) return 0;
    int n = addon_list_installed(&afs, ADDON_ROOT, ai, SHELL_EXTRA_MAX), k = 0;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < ai[i].napps && k < max; j++) {
            if (addon_app_path(ADDON_ROOT, &ai[i], j, out[k].id, sizeof out[k].id)) continue;
            snprintf(out[k].name, sizeof out[k].name, "%s", ai[i].apps[j].label);
            k++;
        }
    return k;
}

/* NTOS_EV_MEDIA: what the toast says (SYS_MEDIA_LIST has the label and the mount point) */
static int media_text(void *ctx, uint32_t id, int event, char *text, size_t tn, char *path, size_t pn, char *sub, size_t sn)
{
    (void)ctx;
    struct ntos_media_info mi[NTOS_MEDIA_MAX];
    long n = sys_call6(SYS_MEDIA_LIST, (long)mi, NTOS_MEDIA_MAX, 0, 0, 0, 0);
    for (long i = 0; i < n; i++) {
        if (mi[i].id != id) continue;
        int cd = !strncmp(mi[i].dev, "cd", 2) || !strncmp(mi[i].mount, "/cdrom", 6);         /* read only: nothing to lose when it goes */
        const char *name = mi[i].label[0] ? mi[i].label : cd ? "CD" : !strncmp(mi[i].dev, "sata", 4) ? "Disk" : "USB stick";
        if (event == NTOS_MEDIA_SETTINGS_LOADED || event == NTOS_MEDIA_SETTINGS_KEPT) {   /* started from a CD: a USB stick keeps the settings now */
            snprintf(text, tn, "Settings loaded from the USB stick");
            snprintf(sub, sn, event == NTOS_MEDIA_SETTINGS_KEPT ? "Changes made before it was plugged in were kept in /config/ram-backup"
                                                                : "Changes are saved to it from now on");
        } else if (mi[i].flags & NTOS_MEDIA_BOOT) {              /* the NTOS disk itself: settings and /home saves wait for it */
            struct ntos_persist_status ps;
            int waiting = sys_call6(SYS_PERSIST_STATUS, (long)&ps, 0, 0, 0, 0, 0) == 0 ? (int)ps.pending : 0;
            if (event == NTOS_MEDIA_EJECT_FAILED) {
                snprintf(text, tn, "Could not safely remove the NTOS disk");
                snprintf(sub, sn, "Leave it in: NTOS keeps saving your changes to it as usual");
            } else if (event == NTOS_MEDIA_INSERTED) {
                snprintf(text, tn, "The NTOS disk is back");
                if (waiting) snprintf(sub, sn, "Saving %d waiting change%s to it", waiting, waiting == 1 ? "" : "s");
            } else {
                snprintf(text, tn, event == NTOS_MEDIA_EJECTED ? "The NTOS disk can be taken out now" : "The NTOS disk was taken out");
                snprintf(sub, sn, "NTOS keeps running. Changes are saved when you put it back");
            }
        } else if (event == NTOS_MEDIA_INSERTED && (mi[i].flags & NTOS_MEDIA_MOUNTED)) {
            snprintf(text, tn, "%s is ready (%s)", name, mi[i].mount);
            snprintf(path, pn, "%s", mi[i].mount);
            struct ntos_stat st;
            char ad[40];
            snprintf(ad, sizeof ad, "%s/ADDONS", mi[i].mount);
            if (sys_stat(ad, &st) == 0) snprintf(sub, sn, "It has add-ons: see Settings > Add-ons");
        } else if (event == NTOS_MEDIA_INSERTED) {
            snprintf(text, tn, cd ? "%s: no readable files on this disc" : "%s: no FAT volume, not opened", name);
        } else if (event == NTOS_MEDIA_EJECT_FAILED) {
            snprintf(text, tn, "%s is in use", name);
            snprintf(sub, sn, "Close the files you opened on it, then eject it again");
        } else if (event == NTOS_MEDIA_EJECTED) {
            snprintf(text, tn, "%s can be taken out now", name);
        } else {
            snprintf(text, tn, "%s was removed", name);
            if (!cd) snprintf(sub, sn, "Eject it first next time, so no write is lost");
        }
        char msg[128];
        snprintf(msg, sizeof msg, "NTOS: desktop: toast: %s", text);
        sys_debug_log(msg);
        return 0;
    }
    return -1;
}

static void open_path(void *ctx, const char *path)
{
    (void)ctx;
    const char *argv[3] = { "/sys/bin/files", path, 0 };
    sys_spawn(argv[0], argv);
}

static void launch(void *ctx, const char *id)
{
    if (id[0] == '/') {                                   /* an add-on app: only paths inside /addons */
        char msg[160];
        struct ntos_stat st;
        if (!addon_path_ok(ADDON_ROOT, id) || sys_stat(id, &st) != 0) {
            snprintf(msg, sizeof msg, "desktop: add-on app %.100s is not installed", id);
            sys_debug_log(msg);
            return;
        }
        char magic[4] = { 0 };                            /* a document (readme, picture) opens in its viewer */
        int fd = sys_open(id, NTOS_O_READ);
        if (fd >= 0) { sys_read(fd, magic, 4); sys_close(fd); }
        const char *argv[3] = { id, 0, 0 };
        if (memcmp(magic, "\x7f" "ELF", 4)) {
            const char *dot = strrchr(id, '.');
            argv[0] = dot && (!strcmp(dot, ".png") || !strcmp(dot, ".jpg") || !strcmp(dot, ".jpeg") || !strcmp(dot, ".bmp")) ? "/sys/bin/imgview"
                    : dot && !strcmp(dot, ".avi") ? "/sys/bin/video" : "/sys/bin/editor";
            argv[1] = id;
        }
        int pid = sys_spawn(argv[0], argv);
        snprintf(msg, sizeof msg, "NTOS: desktop: started add-on app %.100s (%d)", id, pid);
        sys_debug_log(msg);
        return;
    }
    (void)ctx;
    char path[64];
    struct ntos_stat st;
    snprintf(path, sizeof path, "/sys/bin/%s", id);
    if (sys_stat(path, &st) != 0) {
        char msg[96];
        snprintf(msg, sizeof msg, "desktop: %s is not installed", id);
        sys_debug_log(msg);
        return;
    }
    const char *argv[2] = { path, 0 };
    sys_spawn(path, argv);
}

static uint32_t wm_get_theme(void *ctx)
{
    (void)ctx;
    struct ntos_screen_info si;
    memset(&si, 0, sizeof si);
    sys_call6(SYS_SCREEN_INFO, (long)&si, 0, 0, 0, 0, 0);
    return si.theme | (si.dark ? 1u : 0u);
}

/* accent colour and wallpaper style from /config/desktop.conf (written by Settings > Appearance) */
static uint32_t theme_conf(int dark)
{
    char b[NTOS_PREFS_MAX], v[16];
    int accent = 0, wall = 0;
    int fd = sys_open("/config/desktop.conf", NTOS_O_READ);
    if (fd >= 0) {
        long n = sys_read(fd, b, sizeof b - 1);
        sys_close(fd);
        b[n > 0 ? n : 0] = 0;
        if (!ntos_pref_get(b, "accent", v, sizeof v))
            for (int i = 0; i < NTOS_ACCENT_COUNT; i++) if (!strcmp(v, ntos_accent_names[i])) accent = i;
        wall = ntos_pref_int(b, "wallpaper", 0, NTOS_WALL_COUNT - 1, 0);
        struct ntos_stat st;
        static char pic[256];
        if (wall == NTOS_WALL_PICTURE && sys_stat(NTOS_WALLPAPER_FILE, &st) != 0 && !ntos_pref_get(b, "picture", pic, sizeof pic)) {
            const char *argv[4] = { "/sys/bin/imgview", "--wallpaper", pic, 0 };   /* /etc is RAM: make it again from the picture */
            sys_spawn(argv[0], argv);
        }
    }
    return NTOS_THEME_CODE(dark, accent, wall);
}

/* NTOS_WALL_PICTURE: /etc/wallpaper.bin (gui/app/wallpaper.h), made by Settings / Image Viewer / `imgview --wallpaper`.
 * Only the 16-byte header is read on each poll; the pixels when its serial changes. */
static uint32_t *wall_px; static int wall_w, wall_h; static uint32_t wall_serial;
static const uint32_t *wall_image(void *ctx, int *w, int *h, uint32_t *serial)
{
    (void)ctx;
    struct ntos_wall_hdr hd;
    int fd = sys_open(NTOS_WALLPAPER_FILE, NTOS_O_READ);
    if (fd < 0) { *serial = 0; return 0; }
    if (sys_read(fd, &hd, sizeof hd) != (long)sizeof hd || hd.magic != NTOS_WALLPAPER_MAGIC || !hd.width || !hd.height ||
        hd.width > 8192 || hd.height > 8192) { sys_close(fd); *serial = 0; return 0; }
    if (hd.serial != wall_serial) {
        size_t n = (size_t)hd.width * hd.height * 4;
        uint32_t *p = realloc(wall_px, n);
        size_t got = 0;
        if (p) {
            wall_px = p;
            for (long r; got < n && (r = sys_read(fd, (char *)p + got, n - got)) > 0; ) got += (size_t)r;
        }
        if (got != n) { sys_close(fd); *serial = wall_serial; wall_w = wall_h = 0; return 0; }   /* still being written: next poll */
        wall_w = (int)hd.width; wall_h = (int)hd.height; wall_serial = hd.serial;
        char msg[80];
        snprintf(msg, sizeof msg, "NTOS: desktop: picture wallpaper %dx%d", wall_w, wall_h);
        sys_debug_log(msg);
    }
    sys_close(fd);
    *w = wall_w; *h = wall_h; *serial = wall_serial;
    return wall_w ? wall_px : 0;
}

/* lock screen: /config/lock.conf (Settings > Lock screen) has salt=, hash= (lib/pwhash.c) and atstart=1 */
static int lock_conf(char *salt, char *hash, int *atstart)
{
    char b[NTOS_PREFS_MAX];
    int fd = sys_open("/config/lock.conf", NTOS_O_READ);
    if (fd < 0) return -1;
    long n = sys_read(fd, b, sizeof b - 1);
    sys_close(fd);
    b[n > 0 ? n : 0] = 0;
    if (atstart) *atstart = ntos_pref_int(b, "atstart", 0, 1, 0);
    if (ntos_pref_get(b, "salt", salt, 40) || ntos_pref_get(b, "hash", hash, 72) || strlen(hash) != 64) return -1;
    return 0;
}
static int lock_has_password(void *ctx) { (void)ctx; char s[40], h[72]; return lock_conf(s, h, 0) == 0; }
static int lock_check(void *ctx, const char *pw)
{
    (void)ctx;
    char s[40], h[72];
    if (lock_conf(s, h, 0)) return 1;                                /* the password was removed meanwhile */
    int ok = ntos_pw_check(s, h, pw);
    sys_debug_log(ok ? "NTOS: desktop: unlocked" : "NTOS: desktop: wrong password");
    return ok;
}

/* /etc/clock24 ("12" or "24") is written by Settings; the shell shows the clock accordingly */
/* Settings > Lock screen > "Lock after": idle= seconds in /config/lock.conf (0 or missing = never) */
static int read_lock_idle(void)
{
    char b[NTOS_PREFS_MAX];
    int fd = sys_open("/config/lock.conf", NTOS_O_READ);
    if (fd < 0) return 0;
    long n = sys_read(fd, b, sizeof b - 1);
    sys_close(fd);
    b[n > 0 ? n : 0] = 0;
    return ntos_pref_int(b, "idle", 0, 86400, 0);
}
static uint64_t idle_ms(void *ctx) { (void)ctx; return sys_input_idle(0); }
static int save_failed(void *ctx)
{
    (void)ctx;
    struct ntos_persist_status ps;
    memset(&ps, 0, sizeof ps);
    if (sys_persist_status(&ps) != 0) return 0;
    int f = (int)(ps.save_failed & 3);                                   /* SHELL_SAVE_CONFIG / SHELL_SAVE_HOME */
    if ((f & SHELL_SAVE_HOME) && ps.home_state == NTOS_HOME_FULL) f |= SHELL_SAVE_FULL;
    return f;
}

static int read_clock24(void)
{
    char b[8] = "";
    int fd = sys_open("/etc/clock24", NTOS_O_READ);
    if (fd < 0) return 1;
    long n = sys_read(fd, b, sizeof b - 1);
    sys_close(fd);
    return !(n >= 2 && b[0] == '1' && b[1] == '2');
}

static void get_time(void *ctx, struct shell_time *t)
{
    (void)ctx;
    struct ntos_time_config tc;                                      /* local time: UTC + the zone (Settings > Date & time) */
    memset(&tc, 0, sizeof tc);
    sys_time_config(0, &tc);
    int64_t utc = (int64_t)sys_rtc_time();
    uint64_t s = (uint64_t)(utc + ntos_utc_offset(&tc, utc)), d = s / 86400, sod = s % 86400;
    int64_t z = (int64_t)d + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    t->mday = (int)(doy - (153 * mp + 2) / 5 + 1);
    t->mon = (int)(mp < 10 ? mp + 2 : mp - 10);                       /* 0 = January */
    t->year = (int)(yoe + era * 400) + (mp >= 10 ? 1 : 0);
    t->wday = (int)((d + 4) % 7);                                     /* 1970-01-01 was a Thursday */
    t->hour = (int)(sod / 3600);
    t->min = (int)(sod / 60 % 60);
}

/* PrtSc (sent to the desktop whatever is focused): the screen as a PNG in /pictures (RAM; Files can copy it to a disk) */
static void *png_re(void *ctx, void *p, size_t n) { (void)ctx; if (!n) { free(p); return 0; } return realloc(p, n); }
static void screenshot(void *ctx, const struct ntos_rect *area)
{
    (void)ctx;
    struct ntos_screen_info si;
    memset(&si, 0, sizeof si);
    sys_call6(SYS_SCREEN_INFO, (long)&si, 0, 0, 0, 0, 0);
    size_t max = (size_t)(si.width > 0 ? si.width : 1) * (size_t)(si.height > 0 ? si.height : 1);
    uint32_t *px = malloc(max * 4);
    long r = px ? sys_call6(SYS_SCREEN_GRAB, (long)px, (long)max, 0, 0, 0, 0) : -NTOS_ENOMEM;
    uint8_t *png = 0; size_t n = 0;
    int w = (int)(r >> 16), h = (int)(r & 0xFFFF), stride = w, x0 = 0, y0 = 0;
    if (r > 0 && area && area->x >= 0 && area->y >= 0 && area->w > 0 && area->h > 0 && area->x + area->w <= w && area->y + area->h <= h) {
        x0 = area->x; y0 = area->y; w = area->w; h = area->h;       /* Alt+PrtSc: one window */
    }
    if (r > 0) r = ntos_png_encode(px + (size_t)y0 * (size_t)stride + (size_t)x0, w, h, stride, png_re, 0, &png, &n);
    free(px);
    char path[64], msg[128];
    if (r >= 0) {
        struct ntos_time_config tc;
        memset(&tc, 0, sizeof tc);
        sys_time_config(0, &tc);
        int64_t utc = (int64_t)sys_rtc_time(), t = utc + ntos_utc_offset(&tc, utc), days = t / 86400, sod = t % 86400;
        int y = ntos_year_of_days(days);
        int64_t doy = days - ntos_days_from_civil(y, 1, 1);
        int mo = 1;
        while (mo < 12 && ntos_days_from_civil(y, mo + 1, 1) - ntos_days_from_civil(y, 1, 1) <= doy) mo++;
        int md = (int)(days - ntos_days_from_civil(y, mo, 1)) + 1;
        sys_mkdir("/pictures");
        struct ntos_stat st;
        for (int k = 1; k < 100; k++) {
            int l = snprintf(path, sizeof path, "/pictures/screenshot-%04d-%02d-%02d-%02d%02d%02d", y, mo, md,
                             (int)(sod / 3600), (int)(sod / 60 % 60), (int)(sod % 60));
            if (k > 1) l += snprintf(path + l, sizeof path - (size_t)l, "-%d", k);
            snprintf(path + l, sizeof path - (size_t)l, ".png");
            if (sys_stat(path, &st) != 0) break;
        }
        int fd = sys_open(path, NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
        long wr = fd >= 0 ? sys_write(fd, png, n) : fd;
        if (fd >= 0) sys_close(fd);
        r = wr == (long)n ? 0 : wr < 0 ? wr : -NTOS_ENOSPC;
    }
    free(png);
    if (r < 0) snprintf(msg, sizeof msg, "NTOS: screenshot failed (%ld)", r);
    else snprintf(msg, sizeof msg, "NTOS: screenshot %s %dx%d %lu bytes", path, w, h, (unsigned long)n);
    sys_debug_log(msg);
}

static uint64_t now_ms(void *ctx) { (void)ctx; return sys_time_ms(); }

/* the shell has asked every app to close (or waited 3 s): hand over to the kernel. Returns only if it failed. */
static int power(void *ctx, int action)
{
    (void)ctx;
    sys_debug_log(action == NTOS_POWER_OFF ? "NTOS: desktop: powering off" : "NTOS: desktop: restarting");
    return sys_power(action);
}

/* the saved display mode (/config/display.conf "WxH", written by Settings) or --mode=WxH: switched to once the shell
 * is up, if a display driver can change modes live (SYS_DISPLAY_SET); the wall gets NTOS_EV_RESIZE and follows */
static void display_conf(const char *arg)
{
    char b[24];
    const char *s = arg;
    if (!s) {
        int fd = sys_open("/config/display.conf", NTOS_O_READ);
        if (fd < 0) return;
        long n = sys_read(fd, b, sizeof b - 1);
        sys_close(fd);
        if (n <= 0) return;
        b[n] = 0;
        s = b;
    }
    char *x = 0;
    long w = strtol(s, &x, 10), h = (x && (*x == 'x' || *x == 'X')) ? strtol(x + 1, 0, 10) : 0;
    if (w < 320 || h < 200) return;
    long r = sys_call6(SYS_DISPLAY_SET, w, h, 0, 0, 0, 0);
    char msg[80];
    snprintf(msg, sizeof msg, "NTOS: desktop: display %ldx%ld %s (%ld)", w, h, r == 0 ? "set" : "not set", r);
    sys_debug_log(msg);
}

int main(int argc, char **argv)
{
    int dark = 0, powertest = -1;
    const char *mode_arg = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dark")) dark = 1;
        if (!strcmp(argv[i], "--powertest=off")) powertest = NTOS_POWER_OFF;           /* qemutest / vmwaretest: shut down by the normal path */
        if (!strcmp(argv[i], "--powertest=restart")) powertest = NTOS_POWER_RESTART;
        if (!strncmp(argv[i], "--mode=", 7)) mode_arg = argv[i] + 7;
    }
    struct ntos_wm_client wm;
    ntos_wm_client_sys(&wm);
    wm.get_theme = wm_get_theme;                    /* the shell follows the system theme (NTOS_WINP_THEME) */
    struct shell_env env = { 0, launch, get_time, now_ms, power, wall_image, screenshot, lock_has_password, lock_check, extra_apps, media_text, open_path, idle_ms, save_failed };
    afs_ok = ntos_fs_backend_init(&afs) == 0;
    if (shell_init(&shell, &wm, &env, dark ? &ntos_theme_dark : &ntos_theme_light) != 0) {
        sys_debug_log("NTOS: desktop FAIL (shell_init)");
        return 1;
    }
    char msg[96];
    uint32_t code = theme_conf(dark);
    if (code != (uint32_t)dark) {
        sys_call6(SYS_WIN_SET, 0, NTOS_WINP_THEME, code, 0, 0, 0);
        shell_poll(&shell);
    }
    snprintf(msg, sizeof msg, "NTOS: desktop: theme %s accent=%s wallpaper=%s", dark ? "dark" : "light",
             ntos_accent_names[NTOS_THEME_ACCENT(code)], ntos_wall_names[NTOS_THEME_WALL(code)]);
    sys_debug_log(msg);
    struct wm_win_info list[16];
    int n = wm.list(0, list, 16);
    snprintf(msg, sizeof msg, "NTOS: desktop ok windows=%d", n);
    sys_debug_log(msg);
    display_conf(mode_arg);
    {
        struct ntos_stat st;                     /* add-ons installed before: /addons is RAM, so install them again */
        if (sys_stat("/config/addons.conf", &st) == 0) {
            const char *av[3] = { "/sys/bin/settings", "--addons-boot", 0 };
            sys_spawn(av[0], av);
        }
    }
    {
        char ls[40], lh[72]; int atstart = 0;
        if (lock_conf(ls, lh, &atstart) == 0 && atstart) { shell_lock(&shell); sys_debug_log("NTOS: desktop: locked at start"); }
    }
    uint64_t t0 = sys_time_ms(), idle_read = 0;
    for (;;) {
        if (sys_time_ms() - idle_read >= 2000) {                         /* Settings may change it at any time */
            int sec = read_lock_idle();
            if (sec != shell.lock_idle_s) {
                snprintf(msg, sizeof msg, "NTOS: desktop: lock after %d s idle", sec);
                sys_debug_log(msg);
            }
            shell_set_idle_lock(&shell, sec);
            idle_read = sys_time_ms();
        }
        if (powertest >= 0 && sys_time_ms() - t0 > 2500) {               /* a moment after the desktop is up */
            shell_power(&shell, powertest);
            powertest = -1;
        }
        shell_set_clock24(&shell, read_clock24());
        int was_locked = shell_locked(&shell);
        shell_poll(&shell);
        if (!was_locked && shell_locked(&shell) && shell.locked_idle) sys_debug_log("NTOS: desktop: locked after idle");
        ntos_wm_wait(shell.power_action || powertest >= 0 ? 50 : 1000);                    /* blocks in the kernel until an event arrives (or the clock needs a look) */
    }
}
