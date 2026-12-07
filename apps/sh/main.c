/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Minimal shell. Usage: sh [-c line]. Builtins: help ls cat echo mkdir rm mv cd pwd mem uptime dmesg cpus date clear exit ifconfig net ps kill.
 * `echo text > file` and `>>` redirect echo/cat output. Anything else runs /sys/bin/<name> (or a path). */
#include <ntos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ntos/version.h>

#define MAXW 24

static int out_fd = 1;

static void out(const char *s) { sys_write(out_fd, s, strlen(s)); }

static int cmd_ls(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    int fd = sys_open(dir, NTOS_O_READ | NTOS_O_DIR);
    if (fd < 0) { printf("ls: %s: error %d\n", dir, fd); return 1; }
    struct ntos_dirent e[8];
    int n;
    while ((n = sys_readdir(fd, e, 8)) > 0)
        for (int i = 0; i < n; i++) {
            char line[96];
            if (e[i].mode & NTOS_S_DIR) snprintf(line, sizeof line, "%s/\n", e[i].name);
            else snprintf(line, sizeof line, "%-24s %8llu\n", e[i].name, (unsigned long long)e[i].size);
            out(line);
        }
    sys_close(fd);
    return 0;
}

static int cmd_cat(int argc, char **argv)
{
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        int fd = sys_open(argv[i], NTOS_O_READ);
        if (fd < 0) { printf("cat: %s: error %d\n", argv[i], fd); rc = 1; continue; }
        char buf[512];
        long n;
        while ((n = sys_read(fd, buf, sizeof buf)) > 0) sys_write(out_fd, buf, (size_t)n);
        sys_close(fd);
    }
    return rc;
}

static int cmd_echo(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (i > 1) out(" ");
        out(argv[i]);
    }
    out("\n");
    return 0;
}

static int cmd_mem(void)
{
    struct ntos_sysinfo si;
    sys_sysinfo(&si);
    printf("memory: %llu MiB total, %llu MiB free\n", (unsigned long long)(si.total_ram >> 20),
           (unsigned long long)(si.free_ram >> 20));
    return 0;
}

/* dmesg: the kernel log of this boot (what the serial port shows), through SYS_KLOG_READ; `dmesg > file` saves it */
static int cmd_dmesg(void)
{
    int64_t total = sys_klog_read(0, 0, 0);
    if (total < 0) { puts("dmesg: not available"); return 1; }
    uint64_t pos = (uint64_t)total > NTOS_KLOG_SIZE ? (uint64_t)total - NTOS_KLOG_SIZE : 0;
    static char buf[1024];
    while (pos < (uint64_t)total) {
        size_t want = (uint64_t)total - pos < sizeof buf ? (size_t)((uint64_t)total - pos) : sizeof buf;
        int64_t n = sys_klog_read(buf, want, pos);
        if (n <= 0) { if (n < 0) printf("dmesg: read error %lld\n", (long long)n); break; }
        sys_write(out_fd, buf, (size_t)n);
        pos += (uint64_t)n;
    }
    return 0;
}

static int cmd_uptime(void)
{
    uint64_t ms = sys_time_ms();
    printf("up %llu.%03llu s\n", (unsigned long long)(ms / 1000), (unsigned long long)(ms % 1000));
    return 0;
}

static int cmd_cpus(void)
{
    struct ntos_sysinfo si;
    sys_sysinfo(&si);
    printf("%u cpu(s), %s\n", si.cpu_count, si.version);
    return 0;
}

static void date_out(uint64_t t, const char *zone)
{
    uint64_t d = t / 86400, s = t % 86400;
    int64_t z = (int64_t)d + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int64_t day = doy - (153 * mp + 2) / 5 + 1, mon = mp < 10 ? mp + 3 : mp - 9;
    if (mon <= 2) y++;
    printf("%04lld-%02lld-%02lld %02llu:%02llu:%02llu %s\n", (long long)y, (long long)mon, (long long)day,
           (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60), zone);
}

/* "YYYY-MM-DD HH:MM[:SS]" (local time) -> unix seconds UTC; -1 if malformed */
static int64_t date_parse(const char *s, const struct ntos_time_config *tc)
{
    int v[6] = { 0, 0, 0, 0, 0, 0 }, k = 0;
    for (const char *p = s; *p && k < 6; ) {
        if (*p < '0' || *p > '9') { p++; continue; }
        while (*p >= '0' && *p <= '9') v[k] = v[k] * 10 + (*p++ - '0');
        k++;
    }
    if (k < 5 || v[0] < 2000 || v[0] > 2099 || v[1] < 1 || v[1] > 12 || v[2] < 1 || v[2] > 31 || v[3] > 23 || v[4] > 59 || v[5] > 59) return -1;
    int64_t y = v[0] - (v[1] <= 2), era = y / 400, yoe = y - era * 400;
    int64_t doy = (153 * (v[1] + (v[1] > 2 ? -3 : 9)) + 2) / 5 + v[2] - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t l = (era * 146097 + doe - 719468) * 86400 + v[3] * 3600 + v[4] * 60 + v[5];
    return l - ntos_utc_offset(tc, l - (int64_t)tc->tz_min * 60);
}

/* date [-u] | date set "YYYY-MM-DD HH:MM[:SS]" (local time; writes the PC's hardware clock) */
static int cmd_date(int argc, char **argv)
{
    struct ntos_time_config tc;
    memset(&tc, 0, sizeof tc);
    sys_time_config(0, &tc);
    if (argc >= 3 && !strcmp(argv[1], "set")) {
        char line[64] = "";
        for (int i = 2; i < argc; i++) { strncat(line, argv[i], sizeof line - strlen(line) - 2); strcat(line, " "); }
        int64_t t = date_parse(line, &tc);
        if (t < 0) { puts("usage: date set YYYY-MM-DD HH:MM[:SS]   (local time, 2000..2099)"); return 1; }
        int r = sys_rtc_set((uint64_t)t, NTOS_RTC_HW);
        if (r < 0) { printf("date: could not set the clock (%d)\n", r); return 1; }
    }
    uint64_t t = sys_rtc_time();
    if (argc > 1 && !strcmp(argv[1], "-u")) { date_out(t, "UTC"); return 0; }
    char zone[16];
    int64_t off = ntos_utc_offset(&tc, (int64_t)t);
    int m = (int)(off / 60), a = m < 0 ? -m : m;
    if (!m) snprintf(zone, sizeof zone, "UTC");
    else snprintf(zone, sizeof zone, "UTC%c%02d:%02d", m < 0 ? '-' : '+', a / 60, a % 60);
    date_out((uint64_t)((int64_t)t + off), zone);
    return 0;
}

/* fsck [mount]: a read-only check of a FAT volume (default /disk); nothing is ever written */
static int cmd_fsck(int argc, char **argv)
{
    const char *mp = argc > 1 ? argv[1] : "/disk";
    struct ntos_fsck k;
    memset(&k, 0, sizeof k);
    int r = sys_fsck(mp, &k);
    if (r == -NTOS_ENOENT) { printf("fsck: %s is not a mounted FAT volume\n", mp); return 1; }
    if (r == -NTOS_EBUSY) { printf("fsck: %s is being checked already\n", mp); return 1; }
    if (r == -NTOS_ENOMEM) { printf("fsck: not enough memory to check %s\n", mp); return 1; }
    printf("fsck %s: FAT%u, %u clusters, %u files, %u directories, %u clusters in use\n", mp, k.fat_type, k.clusters, k.files, k.dirs, k.used_clusters);
    printf("  lost clusters %u, cross-linked %u, bad chains %u, size mismatches %u, FAT copy differences %u (bad-marked clusters %u)\n",
           k.lost_clusters, k.cross_links, k.bad_chains, k.size_mismatch, k.fat_diff, k.bad_marked);
    if (r || (k.flags & NTOS_FSCK_INCOMPLETE)) { printf("fsck: the check could not finish (%d); the counts above are partial\n", r); return 1; }
    if (!k.problems) { puts("fsck: clean"); return 0; }
    printf("fsck: %u problems found (read-only: nothing was changed; lost clusters and FAT copy differences are repaired at the next start)\n", k.problems);
    return 1;
}

/* timesync [--boot] [server]: SNTP, corrects NTOS's clock (not the hardware clock). --boot waits for the network */
static int cmd_timesync(int argc, char **argv)
{
    const char *server = 0;
    int boot = 0;
    for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "--boot")) boot = 1; else server = argv[i]; }
    if (boot) {                                            /* up to 60 s for DHCP / the link */
        struct ntos_net_info ni;
        for (int i = 0; i < 120; i++) {
            memset(&ni, 0, sizeof ni);
            if (sys_net_info(&ni) == 0 && ni.configured) break;
            sys_sleep_ms(500);
        }
        if (!ni.configured) { sys_debug_log("NTOS: timesync: no network, skipped"); return 1; }
    }
    int64_t delta = 0;
    int r = ntos_time_sync(server, 6000, &delta);
    char msg[96];
    if (r < 0) snprintf(msg, sizeof msg, "NTOS: timesync: failed (%d)", r);
    else snprintf(msg, sizeof msg, "NTOS: timesync: ok, clock moved %lld s", (long long)delta);
    sys_debug_log(msg);
    puts(msg + 6);
    return r < 0;
}

/* devices: what NTOS found (PCI devices with their drivers, disks); `devices > /disk/DEVICES.TXT` keeps a copy */
static int cmd_ps(void)
{
    static struct ntos_proc_info pl[64];
    int n = sys_proc_list(pl, 64);
    if (n < 0) { printf("ps: error %d\n", n); return 1; }
    printf("  PID  PPID THR      CPU s   MEM KiB  NAME\n");
    for (int i = 0; i < n; i++)
        printf("%5d %5d %3u %10llu.%01llu %9llu  %s%s\n", pl[i].pid, pl[i].ppid, pl[i].threads,
               (unsigned long long)(pl[i].cpu_ms / 1000), (unsigned long long)(pl[i].cpu_ms / 100 % 10),
               (unsigned long long)(pl[i].mem_bytes >> 10), pl[i].name,
               pl[i].flags & NTOS_PROC_EXITING ? " (exiting)" : pl[i].flags & NTOS_PROC_DESKTOP ? " (desktop)" : "");
    return 0;
}

static int cmd_kill(int argc, char **argv)
{
    if (argc < 2) { puts("usage: kill PID"); return 1; }
    int pid = atoi(argv[1]), r = pid > 0 ? sys_kill(pid) : -NTOS_EINVAL;
    if (r < 0) printf("kill %s: %s\n", argv[1], r == -NTOS_EPERM ? "not allowed" : r == -NTOS_ENOENT ? "no such process" : "failed");
    return r < 0;
}

/* eject MOUNT: safely remove a USB stick, a CD (opens the tray) or the NTOS disk (saves first); eject -c /disk cancels that */
static int cmd_eject(int argc, char **argv)
{
    int cancel = argc > 2 && !strcmp(argv[1], "-c");
    if (argc < 2 || (cancel && argc < 3)) { puts("usage: eject MOUNT (e.g. /usb, /cdrom, /disk) | eject -c /disk"); return 1; }
    const char *m = argv[cancel ? 2 : 1];
    long r = sys_call6(SYS_MEDIA_EJECT, (long)m, cancel ? NTOS_MEDIA_EJECT_CANCEL : 0, 0, 0, 0, 0);
    if (r == -NTOS_EBUSY) printf("eject %s: busy (a file on it is open, or it is too late to cancel)\n", m);
    else if (r == -NTOS_ENOENT) printf("eject %s: nothing to eject there\n", m);
    else if (r < 0) printf("eject %s: error %ld\n", m, r);
    else if (cancel) printf("eject %s: cancelled\n", m);
    else if (!strcmp(m, "/disk")) printf("eject %s: saving first; a message says when it can be taken out\n", m);
    else printf("eject %s: done, it can be taken out\n", m);
    return r < 0;
}

/* usestick MOUNT: when NTOS runs from a CD, make this USB stick the place settings are saved (writes NTOSCFG.TXT, loads its settings) */
static int cmd_usestick(int argc, char **argv)
{
    if (argc < 2) { puts("usage: usestick MOUNT (e.g. /usb): save settings on this stick (needs NTOS started from a CD)"); return 1; }
    long r = sys_call6(SYS_MEDIA_STORE, (long)argv[1], 0, 0, 0, 0, 0);
    if (r == -NTOS_ENOENT) printf("usestick %s: no such stick\n", argv[1]);
    else if (r == -NTOS_EINVAL) printf("usestick %s: NTOS did not start from a CD, or it is the settings stick already\n", argv[1]);
    else if (r == -NTOS_EPERM) printf("usestick %s: write protected\n", argv[1]);
    else if (r == -NTOS_EBUSY) printf("usestick %s: busy (a file on it is open)\n", argv[1]);
    else if (r < 0) printf("usestick %s: error %ld\n", argv[1], r);
    else printf("usestick %s: done, settings are saved on it from now on\n", argv[1]);
    return r < 0;
}

static int cmd_devices(void)
{
    static struct ntos_dev_info d[NTOS_DEV_MAX];
    int n = sys_dev_list(d, NTOS_DEV_MAX);
    if (n < 0) { printf("devices: error %d\n", n); return 1; }
    char line[160];
    for (int g = 0; g < NTOS_DEVGRP_COUNT; g++) {
        int first = 1;
        for (int i = 0; i < n; i++) {
            if (ntos_dev_group(&d[i]) != g) continue;
            if (first) { printf("%s:\n", ntos_dev_group_name(g)); first = 0; }
            ntos_dev_line(&d[i], line, sizeof line);
            printf("  %s\n", line);
        }
    }
    return 0;
}

static int onoff(const char *s) { return !strcmp(s, "on") || !strcmp(s, "1") || !strcmp(s, "yes"); }

/* mouse [speed 1-10] [accel on|off] [left on|off] [natural on|off]: live, not saved (Settings > Mouse saves) */
static int cmd_mouse(int argc, char **argv)
{
    struct ntos_input_config c;
    memset(&c, 0, sizeof c);
    sys_input_config(0, &c);
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "speed")) c.speed = (uint8_t)atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "accel")) c.accel = (uint8_t)onoff(argv[i + 1]);
        else if (!strcmp(argv[i], "left")) c.left_handed = (uint8_t)onoff(argv[i + 1]);
        else if (!strcmp(argv[i], "natural")) c.natural_scroll = (uint8_t)onoff(argv[i + 1]);
        else { puts("usage: mouse [speed 1-10] [accel on|off] [left on|off] [natural on|off]"); return 1; }
    }
    if (argc > 1 && sys_input_config(&c, 0) < 0) { puts("mouse: speed must be 1..10"); return 1; }
    printf("mouse: speed %d, acceleration %s, %s-handed, %s scrolling\n", c.speed, c.accel ? "on" : "off",
           c.left_handed ? "left" : "right", c.natural_scroll ? "natural" : "normal");
    return 0;
}

static void ip_out(const char *label, uint32_t ip_be)
{
    const uint8_t *b = (const uint8_t *)&ip_be;
    printf("  %-8s %u.%u.%u.%u\n", label, b[0], b[1], b[2], b[3]);
}

/* ifconfig dhcp | ifconfig static IP[/LEN] [GATEWAY [DNS [DNS2]]]: live, not saved (Settings > Network saves) */
static int cmd_netset(int argc, char **argv)
{
    char line[NTOS_NETCONF_MAX * 2];
    size_t n = 0;
    for (int i = 1; i < argc; i++) {
        size_t l = strlen(argv[i]);
        if (n + l + 2 > sizeof line) break;
        memcpy(line + n, argv[i], l);
        n += l;
        line[n++] = ' ';
    }
    line[n] = 0;
    struct ntos_net_config c;
    if (ntos_netconf_parse(line, &c)) {
        puts("usage: ifconfig [dhcp | static IP[/LEN] [GATEWAY [DNS [DNS2]]]]");
        return 1;
    }
    int r = sys_net_config(&c);
    if (r) { printf("ifconfig: error %d\n", r); return 1; }
    printf("ifconfig: %s\n", c.mode == NTOS_NET_STATIC ? "static address set" : "DHCP started");
    return 0;
}

/* ifconfig / net: the stack's view of the first NIC (SYS_NET_INFO) */
static int cmd_net(void)
{
    struct ntos_net_info ni;
    int r = sys_net_info(&ni);
    if (r < 0) { printf("net: error %d\n", r); return 1; }
    printf("eth0  mac %02x:%02x:%02x:%02x:%02x:%02x  %s\n", ni.mac[0], ni.mac[1], ni.mac[2], ni.mac[3], ni.mac[4], ni.mac[5],
           ni.configured ? (ni.dhcp ? "configured (DHCP)" : "configured (static)") : "not configured");
    if (!ni.configured) return 0;
    ip_out("ip", ni.ip_be);
    ip_out("mask", ni.mask_be);
    ip_out("gateway", ni.gateway_be);
    ip_out("dns", ni.dns_be[0]);
    if (ni.dns_be[1]) ip_out("dns", ni.dns_be[1]);
    if (ni.dhcp) printf("  lease    %u s left\n", (unsigned)ni.lease_left_s);
    return 0;
}

static int help(void)
{
    puts("builtins: help ls cat echo mkdir rm mv cd pwd mem uptime sync fsck dmesg cpus date clear exit ifconfig/net ver timesync mouse devices eject usestick ps kill");
    puts("programs: any file in /sys/bin (e.g. test), or a path to an executable; `cmd > file` redirects output");
    return 0;
}

static int run_program(int argc, char **argv)
{
    char path[128];
    if (strchr(argv[0], '/')) snprintf(path, sizeof path, "%s", argv[0]);
    else snprintf(path, sizeof path, "/sys/bin/%s", argv[0]);
    (void)argc;
    int pid = sys_spawn(path, (const char *const *)argv);
    if (pid < 0) { printf("%s: cannot run (%d)\n", argv[0], pid); return 127; }
    int st = 0;
    sys_wait(pid, &st);
    if (st >= 128) printf("[%s killed, status %d]\n", argv[0], st);
    return st;
}

static int split(char *line, char **argv)
{
    int n = 0;
    char *p = line;
    while (*p && n < MAXW - 1) {
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        if (!*p) break;
        if (*p == '"') {
            argv[n++] = ++p;
            while (*p && *p != '"') p++;
        } else {
            argv[n++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
        }
        if (*p) *p++ = 0;
    }
    argv[n] = 0;
    return n;
}

static int exec_line(char *line)
{
    char *argv[MAXW];
    int argc = split(line, argv);
    if (!argc) return 0;
    int redirect_fd = -1;
    for (int i = 0; i + 1 < argc; i++) {                  /* > file, >> file */
        int app = !strcmp(argv[i], ">>");
        if (app || !strcmp(argv[i], ">")) {
            redirect_fd = sys_open(argv[i + 1], NTOS_O_WRITE | NTOS_O_CREATE | (app ? NTOS_O_APPEND : NTOS_O_TRUNC));
            if (redirect_fd < 0) { printf("cannot open %s (%d)\n", argv[i + 1], redirect_fd); return 1; }
            argv[i] = 0;
            argc = i;
            break;
        }
    }
    if (redirect_fd >= 0) out_fd = redirect_fd;
    int rc = 0;
    const char *c = argv[0];
    if (!c) rc = 0;
    else if (!strcmp(c, "help")) rc = help();
    else if (!strcmp(c, "ver")) { puts("NTOS " NTOS_VERSION); rc = 0; }
    else if (!strcmp(c, "ls")) rc = cmd_ls(argc, argv);
    else if (!strcmp(c, "cat")) rc = cmd_cat(argc, argv);
    else if (!strcmp(c, "echo")) rc = cmd_echo(argc, argv);
    else if (!strcmp(c, "mkdir")) { for (int i = 1; i < argc; i++) { int r = sys_mkdir(argv[i]); if (r) { printf("mkdir: %s: error %d\n", argv[i], r); rc = 1; } } }
    else if (!strcmp(c, "rm")) { for (int i = 1; i < argc; i++) { int r = sys_unlink(argv[i]); if (r) { printf("rm: %s: error %d\n", argv[i], r); rc = 1; } } }
    else if (!strcmp(c, "mv")) { if (argc != 3) { puts("usage: mv from to"); rc = 1; } else { rc = sys_rename(argv[1], argv[2]); if (rc) printf("mv: error %d\n", rc); } }
    else if (!strcmp(c, "cd")) { int r = sys_chdir(argc > 1 ? argv[1] : "/"); if (r) { printf("cd: error %d\n", r); rc = 1; } }
    else if (!strcmp(c, "pwd")) { char b[256]; sys_getcwd(b, sizeof b); out(b); out("\n"); }
    else if (!strcmp(c, "mem")) rc = cmd_mem();
    else if (!strcmp(c, "ifconfig") || !strcmp(c, "net")) rc = argc > 1 ? cmd_netset(argc, argv) : cmd_net();
    else if (!strcmp(c, "uptime")) rc = cmd_uptime();
    else if (!strcmp(c, "sync")) {
        int r = sys_sync();
        if (r) { printf("sync: error %d (a save to the disk failed; it was tried again, run sync once more to be sure)\n", r); rc = 1; }
        else puts("sync: ok");
    }
    else if (!strcmp(c, "fsck")) rc = cmd_fsck(argc, argv);
    else if (!strcmp(c, "dmesg")) rc = cmd_dmesg();
    else if (!strcmp(c, "cpus")) rc = cmd_cpus();
    else if (!strcmp(c, "date")) rc = cmd_date(argc, argv);
    else if (!strcmp(c, "timesync")) rc = cmd_timesync(argc, argv);
    else if (!strcmp(c, "mouse")) rc = cmd_mouse(argc, argv);
    else if (!strcmp(c, "devices") || !strcmp(c, "lspci")) rc = cmd_devices();
    else if (!strcmp(c, "eject")) rc = cmd_eject(argc, argv);
    else if (!strcmp(c, "usestick")) rc = cmd_usestick(argc, argv);
    else if (!strcmp(c, "ps")) rc = cmd_ps();
    else if (!strcmp(c, "kill")) rc = cmd_kill(argc, argv);
    else if (!strcmp(c, "clear")) out("\f");
    else if (!strcmp(c, "exit")) exit(argc > 1 ? atoi(argv[1]) : 0);
    else rc = run_program(argc, argv);
    if (redirect_fd >= 0) { sys_close(redirect_fd); out_fd = 1; }
    return rc;
}

int main(int argc, char **argv)
{
    char line[1024];
    if (argc >= 3 && !strcmp(argv[1], "-c")) {                 /* sh -c "command": run one line and exit (used by the claude app) */
        strncpy(line, argv[2], sizeof line - 1);
        line[sizeof line - 1] = 0;
        return exec_line(line);
    }
    puts("NTOS shell - type help");
    for (;;) {
        char cwd[128];
        sys_getcwd(cwd, sizeof cwd);
        printf("ntos:%s> ", cwd);
        if (!fgets(line, sizeof line, stdin)) { sys_sleep_ms(50); continue; }
        exec_line(line);
    }
}
