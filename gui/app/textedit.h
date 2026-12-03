/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/*
 * Text editing widget: a gap buffer holding UTF-8, caret + selection, undo/redo, clipboard,
 * word wrap on/off, optional line numbers, mono or proportional font, scrollbar and wheel.
 * Used by the Text Editor and (later) by the Claude app and browser text fields.
 * TE_SINGLE turns it into a one-line field (no newlines, no gutter or scrollbar).
 *
 * Portable and freestanding: memory comes from a realloc-style callback (n == 0 frees), no libc
 * beyond memcpy/memmove/memchr-free string.h. Only the first-level data (lines index) is
 * proportional to the number of lines, so a 1 MB file stays smooth: painting touches only the
 * visible rows, and word wrap is laid out lazily per visible paragraph.
 *
 * No locking. Not re-entrant per instance.
 */
#ifndef NTOS_GUI_APP_TEXTEDIT_H
#define NTOS_GUI_APP_TEXTEDIT_H

#include "../widgets.h"
#include "clip.h"

#define TE_WRAP      0x01
#define TE_LINENUM   0x02
#define TE_MONO      0x04
#define TE_SINGLE    0x08
#define TE_READONLY  0x10

/* te_event() result bits */
#define TE_HANDLED   0x01     /* the event was for this widget */
#define TE_CHANGED   0x02     /* the text changed */
#define TE_MOVED     0x04     /* caret, selection or scroll position changed (repaint) */
#define TE_ENTER     0x08     /* TE_SINGLE: Enter pressed */
#define TE_ESCAPE    0x10     /* Esc pressed (not consumed) */

/* te_find flags */
#define TE_FIND_CASE 0x01     /* case sensitive (default folds ASCII) */
#define TE_FIND_BACK 0x02

typedef void *(*te_realloc_fn)(void *ctx, void *p, size_t n);

struct te_edit;

struct textedit {
    te_realloc_fn mrealloc; void *mctx;
    const struct app_clip *clip;
    uint32_t flags;
    const struct ntos_font *font;
    /* gap buffer: text = buf[0..gs) + buf[ge..cap) */
    char *buf; size_t cap, gs, ge;
    size_t caret, anchor;
    /* logical line index (offsets of line starts), rebuilt lazily */
    uint32_t *lines; int nlines, lines_cap; int lines_ok;
    /* view */
    struct ntos_rect view;                 /* outer rectangle in window coordinates */
    int top_line, top_sub, scroll_x, goal_x;
    int tab8;                              /* tab stop width, 1/8 px */
    /* undo */
    struct te_edit *undo; int nundo, undo_cap, redo_top;   /* records [0..nundo) applied, [nundo..redo_top) redoable */
    int clean_n, no_merge; uint32_t group_seq, group_open;
    size_t undo_bytes;
    unsigned version;                      /* bumps on every text change */
    /* mouse */
    int drag, sb_drag, sb_grab;
    uint64_t last_click_ms; int click_count, last_cx, last_cy;
    int hover_sb;
};

void te_init(struct textedit *t, te_realloc_fn mrealloc, void *mctx, const struct app_clip *clip, uint32_t flags);
void te_free(struct textedit *t);
void te_set_flags(struct textedit *t, uint32_t flags);        /* e.g. toggle TE_WRAP */

/* Replaces the whole text (clears undo, caret at 0, marks clean). 0 or -NTOS_ENOMEM. */
int  te_set_text(struct textedit *t, const char *s, size_t n);
size_t te_len(const struct textedit *t);
size_t te_copy(const struct textedit *t, size_t from, size_t to, char *out);   /* returns bytes copied */
/* Whole text as one contiguous NUL-terminated buffer, valid until the next edit. NULL on OOM. */
const char *te_flatten(struct textedit *t, size_t *len);

/* edits (all undoable; replace the selection when there is one) */
int  te_insert(struct textedit *t, const char *s, size_t n);
int  te_delete_selection(struct textedit *t);
int  te_replace_range(struct textedit *t, size_t from, size_t to, const char *s, size_t n);
void te_group_begin(struct textedit *t);                       /* later edits undo as one step */
void te_group_end(struct textedit *t);
int  te_undo(struct textedit *t);
int  te_redo(struct textedit *t);
int  te_can_undo(const struct textedit *t);
int  te_can_redo(const struct textedit *t);
int  te_dirty(const struct textedit *t);
void te_mark_clean(struct textedit *t);

/* selection / caret */
int  te_has_selection(const struct textedit *t);
void te_selection(const struct textedit *t, size_t *from, size_t *to);
void te_select(struct textedit *t, size_t anchor, size_t caret);
void te_select_all(struct textedit *t);
void te_set_caret(struct textedit *t, size_t pos, int extend);
void te_cut(struct textedit *t);
void te_copy_sel(struct textedit *t);
void te_paste(struct textedit *t);

/* lines (1-based for display) */
int  te_line_count(struct textedit *t);
void te_caret_line_col(struct textedit *t, int *line, int *col);   /* col counts code points, 1-based */
int  te_goto_line(struct textedit *t, int line1);                  /* clamps; caret to line start */

/* search: 1 and *at set if found. Searches from `from` (forward: match starting at >= from;
 * backward: match ending at <= from). Does not wrap. */
int  te_find(struct textedit *t, const char *needle, size_t n, unsigned flags, size_t from, size_t *at);
/* Replace every match of needle (as one undo step). Returns number replaced. */
int  te_replace_all(struct textedit *t, const char *needle, size_t n, const char *repl, size_t rn, unsigned flags);

/* view + painting + input */
void te_set_view(struct textedit *t, const struct ntos_rect *r);
void te_scroll_to_caret(struct textedit *t);
int  te_event(struct textedit *t, const struct ntos_event *e, uint64_t now_ms);
/* focused: draws caret (when caret_on) and a stronger selection; fills the background itself. */
void te_paint(struct textedit *t, struct ntos_gc *gc, const struct ntos_theme *th, int focused, int caret_on);

#endif
