/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Minimal shell. Usage: sh [-c line]. Builtins: help ls cat echo mkdir rm mv cd pwd mem uptime cpus date clear exit ifconfig net.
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

static int cmd_date(void)
{
    uint64_t t = sys_rtc_time(), d = t / 86400, s = t % 86400;
    int64_t z = (int64_t)d + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int64_t day = doy - (153 * mp + 2) / 5 + 1, mon = mp < 10 ? mp + 3 : mp - 9;
    if (mon <= 2) y++;
    printf("%04lld-%02lld-%02lld %02llu:%02llu:%02llu UTC\n", (long long)y, (long long)mon, (long long)day,
           (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60), (unsigned long long)(s % 60));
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
    puts("builtins: help ls cat echo mkdir rm mv cd pwd mem uptime cpus date clear exit ifconfig/net ver");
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
    else if (!strcmp(c, "cpus")) rc = cmd_cpus();
    else if (!strcmp(c, "date")) rc = cmd_date();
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
