/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The built-in apps. Each is an app_def (gui/app/app.h); a userspace binary is just
 * main() { return app_run(&env, &app_xxx, argv[1]); } once the runtime exists. */
#ifndef NTOS_GUI_APP_APPS_H
#define NTOS_GUI_APP_APPS_H

#include "app.h"

extern const struct app_def app_editor, app_imgview, app_files, app_settings, app_video, app_taskmgr, app_calc, app_mines, app_term, app_paint;

/* Introspection hooks (tests, automation). Each takes an app created from the matching definition. */
/* text of the buffer (valid until the next edit), dirty flag, current path ("" if none) */
const char *editor_text(struct app *a, size_t *len, int *dirty, char *path, size_t cap);
/* 0 = nothing loaded, 1 = image loaded, 2 = load failed (err = reason); zoom in permille */
int  imgview_info(struct app *a, int *w, int *h, int *zoom, int *panx, char *err, size_t cap);
/* video player state for tests */
struct video_info {
    int loaded, failed, playing, ended, w, h, has_audio, silent, vol, ui_hidden, bad_frames;
    uint32_t nframes, shown, dropped;
    uint64_t pos_ms, dur_ms;
    char err[200];
};
void video_info(struct app *a, struct video_info *vi);
void files_info(struct app *a, char *dir, size_t cap, int *nitems, int *sel, int *readonly);
/* task manager: processes shown, selected pid (-1 none), total CPU percent, memory used percent */
void taskmgr_info(struct app *a, int *nprocs, int *sel_pid, int *cpu_pct, int *mem_pct);
void calc_display(struct app *a, char *out, size_t cap);              /* what the calculator shows */
/* paint: a pixel of the picture; size, tool, undo steps kept, unsaved changes; where the picture's top left is drawn */
uint32_t paint_pixel(struct app *a, int x, int y);
void paint_info(struct app *a, int *w, int *h, int *tool, int *undos, int *dirty);
void paint_view_origin(struct app *a, int *x, int *y);
int  paint_typing(struct app *a);                                     /* the text tool is taking keys */
int  paint_zoom(struct app *a);                                       /* 1, 2, 4 or 8 */
int  settings_storage_line(struct app *a, char *line, size_t n);      /* the "Settings are saved on ..." text; -1 = no status yet */
void mines_seed(struct app *a, uint32_t seed);
void mines_info(struct app *a, int *state, int *opened, int *flags, int *cells_left);   /* state: 0 ready, 1 playing, 2 won, 3 lost */
int  mines_cell(struct app *a, int x, int y);                         /* -1 mine, else the neighbour count */
void mines_cell_center(struct app *a, int x, int y, int *px, int *py);
void term_line(struct app *a, int from_end, char *out, size_t cap);   /* Terminal buffer line, 0 = current */
int  term_cell(struct app *a, int from_end, int col);                 /* its colour codes: fg | bg << 8, -1 past the end */

/* id ("editor", "imgview", "files", "settings") -> definition, NULL if unknown */
const struct app_def *app_find(const char *id);
/* which app opens a file with this name (by extension): "editor", "imgview" or NULL */
const char *app_for_file(const char *name);

#endif
