/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Program entry: the kernel calls _start(argc, argv) like a function (rsp % 16 == 8). */
#include <ntos.h>

extern int main(int argc, char **argv);

NTOS_NORETURN void _start(int argc, char **argv) { sys_exit(main(argc, argv)); }
