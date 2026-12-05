/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* PID 1. argv[1] is "--gui" (a framebuffer is present: run the desktop) or "--text" (console=1 on the
 * kernel command line, or no framebuffer: keep a shell on the console); "--dark" selects the dark theme.
 * Always runs the userspace self-test once. */
#include <ntos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int start2(const char *path, const char *a1, const char *a2)
{
    const char *argv[4] = { path, a1, a2, 0 };
    if (!a1) { argv[1] = a2; argv[2] = 0; }
    int pid = sys_spawn(path, argv);
    if (pid < 0) printf("init: cannot start %s (%d)\n", path, pid);
    return pid;
}

static int start(const char *path, const char *a1)
{
    const char *argv[3] = { path, a1, 0 };
    int pid = sys_spawn(path, argv);
    if (pid < 0) printf("init: cannot start %s (%d)\n", path, pid);
    return pid;
}

static int run(const char *path)
{
    int pid = start(path, 0), status = 0;
    if (pid < 0) return pid;
    sys_wait(pid, &status);
    return status;
}

/* /config/keyboard.conf (one layout id, written by Settings): applied before anything reads the keyboard */
static void keyboard_conf(void)
{
    char b[NTOS_KBD_LAYOUT_MAX + 4];
    int fd = sys_open("/config/keyboard.conf", NTOS_O_READ);
    if (fd < 0) return;
    long n = sys_read(fd, b, sizeof b - 1);
    sys_close(fd);
    if (n <= 0) return;
    b[n] = 0;
    for (long i = 0; i < n; i++) if (b[i] == '\n' || b[i] == '\r' || b[i] == ' ') { b[i] = 0; break; }
    if (sys_kbd_layout(b, 0, 0) < 0) printf("init: unknown keyboard layout '%s' in /config/keyboard.conf\n", b);
}

/* small /config file -> b (NUL-terminated); length or <= 0 */
static long conf_read(const char *path, char *b, long size)
{
    int fd = sys_open(path, NTOS_O_READ);
    if (fd < 0) return -1;
    long n = sys_read(fd, b, size - 1);
    sys_close(fd);
    if (n < 0) n = 0;
    b[n] = 0;
    return n;
}

/* /config/network.conf ("dhcp" or "static IP/LEN GW DNS", written by Settings): set before the link comes up */
static void network_conf(void)
{
    char b[NTOS_NETCONF_MAX];
    struct ntos_net_config c;
    if (conf_read("/config/network.conf", b, sizeof b) <= 0) return;
    if (ntos_netconf_parse(b, &c)) { printf("init: bad /config/network.conf, using DHCP\n"); return; }
    int r = sys_net_config(&c);
    if (r < 0) printf("init: network config not applied (%d)\n", r);
}

/* /config/sound.conf (master volume percent, written by Settings) */
static void sound_conf(void)
{
    char b[8];
    if (conf_read("/config/sound.conf", b, sizeof b) <= 0) return;
    int v = atoi(b);
    if (v >= 0 && v <= 100) sys_audio_volume(-1, v);
}

/* /config/desktop.conf (written by Settings): theme=light|dark and clock=12|24 for every app (/etc/clock24);
 * accent= and wallpaper= are read by the desktop itself */
static void desktop_conf(int *dark)
{
    char b[NTOS_PREFS_MAX], v[16];
    if (conf_read("/config/desktop.conf", b, sizeof b) <= 0) return;
    if (!ntos_pref_get(b, "theme", v, sizeof v)) *dark = !strcmp(v, "dark");
    if (!ntos_pref_get(b, "clock", v, sizeof v) && (!strcmp(v, "12") || !strcmp(v, "24"))) {
        int fd = sys_open("/etc/clock24", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
        if (fd >= 0) { sys_write(fd, v, 2); sys_close(fd); }
    }
}

/* /config/time.conf: tz=<minutes east of UTC>, dst=<NTOS_DST_* rule>, rtc=utc|local, ntp=0|1. Internet time is on unless ntp=0; it only
 * corrects NTOS's clock (never the hardware clock), from a background shell once the network is up */
static int time_conf(void)
{
    char b[NTOS_PREFS_MAX] = "", v[16];
    conf_read("/config/time.conf", b, sizeof b);
    struct ntos_time_config tc;
    memset(&tc, 0, sizeof tc);
    tc.tz_min = (int16_t)ntos_pref_int(b, "tz", -720, 840, 0);
    tc.rtc_local = !ntos_pref_get(b, "rtc", v, sizeof v) && !strcmp(v, "local");
    if (!ntos_pref_get(b, "dst", v, sizeof v)) tc.dst = (uint8_t)ntos_pref_int(b, "dst", 0, NTOS_DST_COUNT - 1, 0);
    else {                                            /* saved before summer time existed: the zone's usual rule */
        int z = tc.tz_min;
        tc.dst = z == 60 || z == 120 ? NTOS_DST_EU : z >= -540 && z <= -210 ? NTOS_DST_US
               : z == 570 || z == 600 ? NTOS_DST_AU : z == 720 ? NTOS_DST_NZ : NTOS_DST_NONE;
    }
    if (tc.tz_min || tc.rtc_local || tc.dst) sys_time_config(&tc, 0);
    return ntos_pref_int(b, "ntp", 0, 1, 1);
}

/* /config/mouse.conf: speed=1..10 accel=0|1 left=0|1 natural=0|1 dblclick=200..900 (ms) */
static void mouse_conf(void)
{
    char b[NTOS_PREFS_MAX];
    if (conf_read("/config/mouse.conf", b, sizeof b) <= 0) return;
    struct ntos_input_config c;
    memset(&c, 0, sizeof c);
    c.speed = (uint8_t)ntos_pref_int(b, "speed", 1, 10, 5);
    c.accel = (uint8_t)ntos_pref_int(b, "accel", 0, 1, 1);
    c.left_handed = (uint8_t)ntos_pref_int(b, "left", 0, 1, 0);
    c.natural_scroll = (uint8_t)ntos_pref_int(b, "natural", 0, 1, 0);
    c.dblclick_ms = (uint16_t)ntos_pref_int(b, "dblclick", NTOS_DBLCLICK_MIN, NTOS_DBLCLICK_MAX, NTOS_DBLCLICK_DEFAULT);
    sys_input_config(&c, 0);
}

/* nettest=<url> on the kernel command line: fetch it once (qemutest's network test) */
static void nettest(const char *url)
{
    const char *argv[5] = { "/sys/bin/fetch", "-o", "/tmp/nettest.out", url, 0 };
    int pid = sys_spawn(argv[0], argv), status = 0;
    if (pid < 0) { printf("init: cannot start fetch (%d)\n", pid); return; }
    sys_wait(pid, &status);
}

/* claudegui=<base url>: open the Claude window against a mock API server; does not wait (qemutest types into it) */
static void claudegui(const char *base)
{
    char burl[200], key[] = "--key=mock-key-not-a-real-key";
    snprintf(burl, sizeof burl, "--base-url=%s", base);
    const char *argv[4] = { "/sys/bin/claude-gui", key, burl, 0 };
    int pid = sys_spawn(argv[0], argv);
    if (pid < 0) printf("init: cannot start claude-gui (%d)\n", pid);
}

/* browsertest=<url>: open the browser on a page; does not wait (qemutest clicks in it) */
static void browsertest(const char *url)
{
    char home[220];
    const char *argv[3] = { "/sys/bin/browser", url, 0 };
    if (!strncmp(url, "bookmarks:", 10)) {          /* browsertest=bookmarks:<url>: one bookmark, browser started with no address */
        char line[260];
        int n = snprintf(line, sizeof line, "%s\tMock page\n", url + 10), fd = sys_open("/config/bookmarks.txt", NTOS_O_WRITE | NTOS_O_CREATE | NTOS_O_TRUNC);
        if (fd >= 0) { sys_write(fd, line, (size_t)n); sys_close(fd); }
        argv[1] = 0;                                  /* no argument: with a bookmark saved, the list is the start page */
        sys_spawn(argv[0], argv);
        return;
    }
    if (!strncmp(url, "home:", 5)) {                 /* browsertest=home:<url>: the start page, no navigation argument */
        snprintf(home, sizeof home, "--home=%s", url + 5);
        argv[1] = home;
    }
    int pid = sys_spawn(argv[0], argv);
    if (pid < 0) printf("init: cannot start browser (%d)\n", pid);
}

/* playtest=<hz>: play a 1.5 s tone through the mixer (qemutest records it with -audiodev wav) */
static void playtest(const char *hz)
{
    if (!strcmp(hz, "mix")) {                    /* 440 Hz stereo, 1000 Hz stereo at half volume, 2000 Hz mono at 11.025 kHz at a quarter */
        const char *a1[6] = { "/sys/bin/play", "-t", "440", "1500", "100", 0 };
        const char *a2[6] = { "/sys/bin/play", "-t", "1000", "1500", "50", 0 };
        const char *a3[7] = { "/sys/bin/play", "-m", "11025", "2000", "1500", "25", 0 };
        int p1 = sys_spawn(a1[0], a1), p2 = sys_spawn(a2[0], a2), p3 = sys_spawn(a3[0], a3), st = 0;
        sys_wait(p1, &st); sys_wait(p2, &st); sys_wait(p3, &st);
        return;
    }
    if (!strcmp(hz, "wav")) {                    /* make a 22.05 kHz mono 800 Hz WAV in /tmp, then play that file */
        const char *a1[7] = { "/sys/bin/play", "-mkwav", "/tmp/t.wav", "800", "1500", "22050", 0 };
        const char *a2[3] = { "/sys/bin/play", "/tmp/t.wav", 0 };
        int st = 0, p1 = sys_spawn(a1[0], a1);
        sys_wait(p1, &st);
        int p2 = sys_spawn(a2[0], a2);
        sys_wait(p2, &st);
        return;
    }
    if (!strcmp(hz, "sat")) {                    /* two constant 30000 streams: the sum must clip at 32767, not wrap */
        const char *a1[5] = { "/sys/bin/play", "-dc", "30000", "600", 0 };
        int p1 = sys_spawn(a1[0], a1), p2 = sys_spawn(a1[0], a1), st = 0;
        sys_wait(p1, &st); sys_wait(p2, &st);
        return;
    }
    if (!strcmp(hz, "rec")) {                    /* record 1 s from the default input (micsim: a 440 Hz source) */
        const char *a1[4] = { "/sys/bin/play", "rec", "1", 0 };
        int p1 = sys_spawn(a1[0], a1), st = 0;
        sys_wait(p1, &st);
        return;
    }
    const char *argv[5] = { "/sys/bin/play", "-t", hz, "1500", 0 };
    int pid = sys_spawn(argv[0], argv), status = 0;
    if (pid < 0) { printf("init: cannot start play (%d)\n", pid); return; }
    sys_wait(pid, &status);
}

/* claudetest=<base url>: one-shot claude against a mock API server; the key is a dummy, not a real secret */
static void claudetest(const char *base)
{
    char burl[200], key[] = "--key=mock-key-not-a-real-key";
    snprintf(burl, sizeof burl, "--base-url=%s", base);
    const char *argv[8] = { "/sys/bin/claude", "--yes", key, burl, "-p", "Read /sys/etc/version and tell me what it says.", 0, 0 };
    int pid = sys_spawn(argv[0], argv), status = 0;
    if (pid < 0) { printf("init: cannot start claude (%d)\n", pid); return; }
    sys_wait(pid, &status);
}

int main(int argc, char **argv)
{
    int gui = 0, dark = 0;
    const char *nt = 0, *ct = 0, *pt = 0, *cgu = 0, *pwt = 0, *brt = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--gui")) gui = 1;
        if (!strcmp(argv[i], "--dark")) dark = 1;
        if (!strncmp(argv[i], "--nettest=", 10)) nt = argv[i] + 10;
        if (!strncmp(argv[i], "--claudetest=", 13)) ct = argv[i] + 13;
        if (!strncmp(argv[i], "--playtest=", 11)) pt = argv[i] + 11;
        if (!strncmp(argv[i], "--claudegui=", 12)) cgu = argv[i] + 12;
        if (!strncmp(argv[i], "--browsertest=", 14)) brt = argv[i] + 14;
        if (!strncmp(argv[i], "--powertest=", 12)) pwt = argv[i];       /* handed to the desktop as is */
        if (!strncmp(argv[i], "--mode=", 7) && !pwt) pwt = argv[i];       /* mode=WxH: the desktop switches to it (qemutest) */
    }
    printf("NTOS init: pid %d (%s)\n", sys_getpid(), gui ? "desktop" : "text console");
    keyboard_conf();
    network_conf();
    sound_conf();
    mouse_conf();
    desktop_conf(&dark);
    if (time_conf()) start2("/sys/bin/sh", "-c", "timesync --boot");      /* runs on its own; init does not wait */
    struct ntos_stat st;
    int have_test = sys_stat("/sys/bin/test", &st) == 0;
    if (gui) {
        int dpid = start2("/sys/bin/desktop", dark ? "--dark" : 0, pwt);
        if (have_test) run("/sys/bin/test");           /* runs while the desktop is already on screen */
        if (nt) nettest(nt);
        if (ct) claudetest(ct);
        if (cgu) claudegui(cgu);
        if (brt) browsertest(brt);
        if (pt) playtest(pt);
        for (;;) {
            int status = 0;
            int pid = sys_wait(-1, &status);
            if (pid == dpid || pid < 0) {
                printf("init: desktop exited with status %d, restarting\n", status);
                sys_sleep_ms(500);
                dpid = start2("/sys/bin/desktop", dark ? "--dark" : 0, 0);        /* the power test must not run twice */
            }
        }
    }
    if (have_test) run("/sys/bin/test");
    if (nt) nettest(nt);
    if (ct) claudetest(ct);
    if (pt) playtest(pt);
    for (;;) {
        int status = run("/sys/bin/sh");
        printf("init: shell exited with status %d, restarting\n", status);
        sys_sleep_ms(200);
    }
}
