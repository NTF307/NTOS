/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* PID 1. argv[1] is "--gui" (a framebuffer is present: run the desktop) or "--text" (console=1 on the
 * kernel command line, or no framebuffer: keep a shell on the console); "--dark" selects the dark theme.
 * Always runs the userspace self-test once. */
#include <ntos.h>
#include <stdio.h>
#include <string.h>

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

/* nettest=<url> on the kernel command line: fetch it once (qemutest's network test) */
static void nettest(const char *url)
{
    const char *argv[5] = { "/sys/bin/fetch", "-o", "/tmp/nettest.out", url, 0 };
    int pid = sys_spawn(argv[0], argv), status = 0;
    if (pid < 0) { printf("init: cannot start fetch (%d)\n", pid); return; }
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
    const char *nt = 0, *ct = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--gui")) gui = 1;
        if (!strcmp(argv[i], "--dark")) dark = 1;
        if (!strncmp(argv[i], "--nettest=", 10)) nt = argv[i] + 10;
        if (!strncmp(argv[i], "--claudetest=", 13)) ct = argv[i] + 13;
    }
    printf("NTOS init: pid %d (%s)\n", sys_getpid(), gui ? "desktop" : "text console");
    struct ntos_stat st;
    int have_test = sys_stat("/sys/bin/test", &st) == 0;
    if (gui) {
        int dpid = start("/sys/bin/desktop", dark ? "--dark" : 0);
        if (have_test) run("/sys/bin/test");           /* runs while the desktop is already on screen */
        if (nt) nettest(nt);
        if (ct) claudetest(ct);
        for (;;) {
            int status = 0;
            int pid = sys_wait(-1, &status);
            if (pid == dpid || pid < 0) {
                printf("init: desktop exited with status %d, restarting\n", status);
                sys_sleep_ms(500);
                dpid = start("/sys/bin/desktop", dark ? "--dark" : 0);
            }
        }
    }
    if (have_test) run("/sys/bin/test");
    if (nt) nettest(nt);
    if (ct) claudetest(ct);
    for (;;) {
        int status = run("/sys/bin/sh");
        printf("init: shell exited with status %d, restarting\n", status);
        sys_sleep_ms(200);
    }
}
