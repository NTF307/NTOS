/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The "Games" add-on: one multi-call binary (like guibox), installed as /addons/games/bin/<game>. */
#include <string.h>
#include <stdio.h>
#include "../../gui/app/ntos_app.h"

extern const struct app_def app_snake, app_solitaire, app_blocks;

int main(int argc, char **argv)
{
    const char *b = argc > 0 && argv[0] ? strrchr(argv[0], '/') : 0;
    b = b ? b + 1 : (argc > 0 && argv[0] ? argv[0] : "");
    static const struct app_def *const all[] = { &app_snake, &app_solitaire, &app_blocks };
    for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++)
        if (!strcmp(b, all[i]->id)) return ntos_app_main(all[i], argc, argv);
    printf("games: run as snake, solitaire or blocks (got '%s')\n", b);
    return 2;
}
