/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "apps.h"
#include "../../apps/netbox/claude_gui.h"

static const struct app_def *const ALL[] = { &app_files, &app_editor, &app_imgview, &app_settings, &app_claude, &app_video, &app_taskmgr, &app_calc, &app_mines, &app_term, &app_paint };

const struct app_def *app_find(const char *id)
{
    for (unsigned i = 0; i < sizeof ALL / sizeof ALL[0]; i++) if (!strcmp(ALL[i]->id, id)) return ALL[i];
    return NULL;
}
