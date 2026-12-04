/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* One multi-call binary for the programs that link BearSSL (fetch, claude, later the browser): the ramdisk holds a
 * single copy and several names (bin/fetch, bin/claude) pointing at it; argv[0] picks the program. */
#include <ntos.h>
#include <stdio.h>
#include <string.h>

int fetch_main(int argc, char **argv);
int claude_main(int argc, char **argv);
int claude_gui_main(int argc, char **argv);
int browser_main(int argc, char **argv);

int main(int argc, char **argv)
{
    const char *b = argc > 0 && argv[0] ? strrchr(argv[0], '/') : 0;
    b = b ? b + 1 : (argc > 0 && argv[0] ? argv[0] : "");
    if (!strcmp(b, "fetch")) return fetch_main(argc, argv);
    if (!strcmp(b, "claude")) return claude_main(argc, argv);
    if (!strcmp(b, "claude-gui")) return claude_gui_main(argc, argv);
    if (!strcmp(b, "browser")) return browser_main(argc, argv);
    printf("netbox: run as 'fetch', 'claude', 'claude-gui' or 'browser' (got '%s')\n", b);
    return 2;
}
