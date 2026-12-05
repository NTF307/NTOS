/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* guibox: one multi-call binary for the built-in GUI apps. The ramdisk installs it under the names listed in
 * ALIASES (editor, files, imgview, settings, video, taskmgr, calc, mines, terminal, paint); the program picks its app from basename(argv[0]). */
#include <string.h>
#include <stdio.h>
#include "../../gui/app/ntos_app.h"

extern const struct app_def app_editor, app_files, app_imgview, app_settings, app_video, app_taskmgr, app_calc, app_mines, app_term, app_paint;

int main(int argc, char **argv)
{
    const char *b = argc > 0 && argv[0] ? strrchr(argv[0], '/') : 0;
    b = b ? b + 1 : (argc > 0 && argv[0] ? argv[0] : "");
    static const struct app_def *const all[] = { &app_editor, &app_files, &app_imgview, &app_settings, &app_video, &app_taskmgr, &app_calc, &app_mines, &app_term, &app_paint };
    for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++)
        if (!strcmp(b, all[i]->id)) return ntos_app_main(all[i], argc, argv);
    printf("guibox: run as editor, files, imgview, settings, video, taskmgr, calc, mines, terminal or paint (got '%s')\n", b);
    return 2;
}
