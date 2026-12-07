/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* which app opens a file: by extension (used by Files; separate so OS apps do not link every app) */
#include "apps.h"

const char *app_for_file(const char *name)
{
    if (fs_ext_is(name, "png,jpg,jpeg,bmp,webp")) return "imgview";
    if (fs_ext_is(name, "avi")) return "video";
    if (fs_ext_is(name, "html,htm")) return "browser";
    if (fs_ext_is(name, "txt,md,c,h,py,log,ini,cfg,json,xml,css,js,asm,sh,csv,conf,s")) return "editor";
    return NULL;
}
