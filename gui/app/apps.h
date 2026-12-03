/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The built-in apps. Each is an app_def (gui/app/app.h); a userspace binary is just
 * main() { return app_run(&env, &app_xxx, argv[1]); } once the runtime exists. */
#ifndef NTOS_GUI_APP_APPS_H
#define NTOS_GUI_APP_APPS_H

#include "app.h"

extern const struct app_def app_editor, app_imgview, app_files, app_settings;

/* Introspection hooks (tests, automation). Each takes an app created from the matching definition. */
/* text of the buffer (valid until the next edit), dirty flag, current path ("" if none) */
const char *editor_text(struct app *a, size_t *len, int *dirty, char *path, size_t cap);
/* 0 = nothing loaded, 1 = image loaded, 2 = load failed (err = reason); zoom in permille */
int  imgview_info(struct app *a, int *w, int *h, int *zoom, int *panx, char *err, size_t cap);
void files_info(struct app *a, char *dir, size_t cap, int *nitems, int *sel, int *readonly);

/* id ("editor", "imgview", "files", "settings") -> definition, NULL if unknown */
const struct app_def *app_find(const char *id);
/* which app opens a file with this name (by extension): "editor", "imgview" or NULL */
const char *app_for_file(const char *name);

#endif
