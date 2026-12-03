/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* demo_splash.exe --theme light|dark --size WxH [--progress 0..1000] [--status text] --out file.png
 * Draws the boot splash once, then moves the progress bar with the cheap update path. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host.h"
#include "../gui/splash.h"

int main(int argc, char **argv)
{
    int theme = NTOS_SPLASH_LIGHT, w = 1024, h = 768, progress = 300;
    const char *out = NULL, *status = "Starting up...";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--theme") && i + 1 < argc) theme = !strcmp(argv[++i], "dark");
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &w, &h);
        else if (!strcmp(argv[i], "--progress") && i + 1 < argc) progress = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--status") && i + 1 < argc) status = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
    }
    struct ntos_surface s;
    if (host_surface_alloc(&s, w, h)) return 1;
    struct ntos_gc gc;
    ntos_gc_init(&gc, &s);
    ntos_splash_draw(&gc, theme, 0, "Starting up...");
    struct ntos_rect dirty;
    ntos_splash_update_progress(&gc, theme, progress, status, &dirty);     /* the boot-stage path */
    if (!out || host_save_image(&s, out)) return 1;
    printf("wrote %s (%dx%d, update rect %dx%d)\n", out, w, h, dirty.w, dirty.h);
    return 0;
}
