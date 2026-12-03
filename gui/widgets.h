/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Stateless widget painters: draw a widget in a given state; the caller owns state
 * and event handling. Used by apps and by the kernel compositor (window chrome). */
#ifndef NTOS_GUI_WIDGETS_H
#define NTOS_GUI_WIDGETS_H

#include "draw.h"
#include "font.h"
#include "theme.h"

#define NTOS_UI_HOVER    0x1
#define NTOS_UI_PRESSED  0x2
#define NTOS_UI_FOCUS    0x4
#define NTOS_UI_DEFAULT  0x8      /* accent-coloured primary button */
#define NTOS_UI_DISABLED 0x10
#define NTOS_UI_CHECKED  0x20

/* Window chrome. `outer` is the whole window incl. title bar. Returns the client
 * rectangle. Draws shadow (outside), body, title bar, title and buttons.
 * hover_btn: 0 none, 1 close, 2 minimise, 3 maximise. */
struct ntos_rect ntos_ui_window_frame(struct ntos_gc *gc, const struct ntos_theme *th,
                                      const struct ntos_rect *outer, const char *title,
                                      bool focused, int hover_btn);
/* Hit-test boxes of title bar buttons (for the compositor). */
void ntos_ui_titlebar_buttons(const struct ntos_rect *outer, struct ntos_rect *close,
                              struct ntos_rect *min, struct ntos_rect *max);

void ntos_ui_button(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                    const char *label, uint32_t state);
void ntos_ui_textfield(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                       const char *text, const char *placeholder, int caret_byte, uint32_t state);
void ntos_ui_list(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                  const char *const *items, int count, int selected, int hover, int first);
void ntos_ui_checkbox(struct ntos_gc *gc, const struct ntos_theme *th, int x, int y,
                      const char *label, uint32_t state);
void ntos_ui_progress(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                      int value, int max);
/* Vertical scrollbar thumb inside track rect r; pos/visible/total in arbitrary units. */
void ntos_ui_scrollbar(struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *r,
                       int pos, int visible, int total);

#endif
