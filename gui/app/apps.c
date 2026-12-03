/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "apps.h"

static const struct app_def *const ALL[] = { &app_files, &app_editor, &app_imgview, &app_settings };

const struct app_def *app_find(const char *id)
{
    for (unsigned i = 0; i < sizeof ALL / sizeof ALL[0]; i++) if (!strcmp(ALL[i]->id, id)) return ALL[i];
    return NULL;
}

const char *app_for_file(const char *name)
{
    if (fs_ext_is(name, "png,jpg,jpeg,bmp")) return "imgview";
    if (fs_ext_is(name, "txt,md,c,h,py,log,ini,cfg,json,xml,html,css,js,asm,sh,csv,conf,s")) return "editor";
    return NULL;
}
