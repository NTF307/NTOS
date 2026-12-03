/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* PID 1: runs the userspace self-test, then keeps a shell alive on the console. */
#include <ntos.h>
#include <stdio.h>
#include <string.h>

static int run(const char *path, const char *arg)
{
    const char *argv[3] = { path, arg, 0 };
    int pid = sys_spawn(path, argv);
    if (pid < 0) {
        printf("init: cannot start %s (%d)\n", path, pid);
        return pid;
    }
    int status = 0;
    sys_wait(pid, &status);
    return status;
}

int main(void)
{
    printf("NTOS init: pid %d\n", sys_getpid());
    struct ntos_stat st;
    if (sys_stat("/sys/bin/test", &st) == 0) run("/sys/bin/test", 0);
    for (;;) {
        int status = run("/sys/bin/sh", 0);
        printf("init: shell exited with status %d, restarting\n", status);
        sys_sleep_ms(200);
    }
}
