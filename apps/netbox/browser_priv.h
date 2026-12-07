/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Browser window internals shared by browser.c (chrome, navigation, painting the page) and browser_form.c (form controls). */
#ifndef NTOS_BROWSER_PRIV_H
#define NTOS_BROWSER_PRIV_H

#include "browser.h"
#include "../../browser/url.h"
#include "../../browser/form.h"

#define PAD 8
#define TB_H 44
#define BTN_H 32
#define FIND_H 38
#define TAB_H 28                                 /* tab strip under the toolbar (only with two tabs or more) */
#define BR_MAX_TABS 8
#define STATUS_H 24
#define SB_W 14
#define MAX_HIST 48
#define URL_MAX 1024
#define LINE_STEP 48

enum { F_PAGE = 0, F_ADDR, F_FIND, F_CTL };

struct hist { char url[URL_MAX]; int scroll; uint8_t posted; uint32_t doc, st; };      /* posted: the page was the result of a form POST. doc: serial of the document the entry belongs to
                                                                                         * (entries of the document on screen are reached without a reload); st: its history.state number */

struct bf;                                  /* form controls state, browser_form.c */

struct br {
    struct textedit addr, find;
    int focus, te_ok;
    struct hist hist[MAX_HIST];
    int nhist, hpos;
    void *tabs; int ntabs, tab, nclosed;            /* tabs (browser_tab.c): the strip, the slots of the tabs not on screen, and the last closed tabs (Ctrl+Shift+T) */
    int zoom;                                       /* page zoom in percent; 0 = 100 */
    uint32_t *zbuf; size_t zcap;                    /* offscreen page while zoomed (pixels) */
    struct b_page *pg;
    struct b_layout *lay;
    char url[URL_MAX];                      /* URL of the page on screen (final, no fragment) */
    char want[URL_MAX];                     /* URL being loaded */
    char err[160], status[160], anchor[96];
    uint32_t gen;
    int loading, have_err, got_first;
    int scroll, content_h, view_w, view_h, restore, restore_on, anchor_on;
    int w_seen, req_w, was_hidden;                    /* window width last seen / last width a relayout was asked for */
    uint64_t w_seen_at;                     /* when the width last changed (relayout waits until it settles) */
    struct b_pos sel_a, sel_b, find_cur;
    int selecting, moved, down_x, down_y;
    const struct b_node *down_link, *hover_link;
    int sb_drag, sb_grab;
    int in_drag;                            /* dragging the bar of an inner overflow box */
    uint32_t docser;                        /* serial of the document on screen (bumped for every new page) */
    int nojs;                               /* the page has scripts that do not run: 1 JavaScript is off, 2 the add-on is missing (hint in the status line) */
    int js_mask;                            /* what the page's script process listens for (BRE_JS): 1 click, 2 input/change, 4 keys, 8 submit */
    const struct b_node *pend_form, *pend_sub;   /* a form submission waiting for the script process to say whether it prevented it */
    uint64_t pend_form_at;
    const struct b_node *pend_link;         /* a link click waiting for the script process to say whether it prevented it */
    uint64_t pend_at;
    uint32_t down_el;                       /* element under the mouse button */
    uint32_t sum_id, down_sum;              /* <summary> node id last clicked (Enter toggles it) / under the mouse button */
    struct b_scroller *kb_sc;               /* the inner scroll box the keys scroll: the one last clicked in, or NULL = the page */
    struct b_sdrag in_sd;
    int find_open, find_count, find_ver;
    char find_text[128];
    char hover_url[URL_MAX];
    uint64_t user_ms;                               /* when the user last pressed a key or a mouse button (a script may open a tab only right after) */
    uint64_t last_click_ms; int last_x, last_y;     /* double-click detection on the page */
    int ctx_open, ctx_x, ctx_y, ctx_n, ctx_hover;      /* right-click menu */
    uint8_t ctx_act[4];
    char ctx_url[URL_MAX];
    struct hs *hs;                          /* history and address suggestions, browser_hist.c */
    struct bm *bm;                          /* bookmarks, browser_bm.c */
    struct dlp *dlp;                        /* the Downloads panel, browser_dl.c */
    struct bf *bf;                          /* live state of the page's form controls */
    char home[URL_MAX];                     /* start page (Alt+Home) */
    char warn[160];                         /* a form-submission warning kept in the status line until the next navigation */
    int dl_on, dl_logged; unsigned long dl_got, dl_total;   /* a download is running (status line shows a bar and Cancel) */
    int start_blank;                        /* start=blank: an empty page, no bookmark list */
    char dl_url[URL_MAX]; int dl_failed;                    /* the last download requested, and whether it failed (the status line offers Retry; the worker resumes it) */
    int post_note;                          /* the next page is a GET reload of a POST result: say so */
    uint32_t watch[B_RECT_MAX]; int nwatch, wdirty;     /* elements whose layout a script read: their boxes go to the script process after each layout */
    int wr[B_RECT_MAX][4]; uint8_t wknown[B_RECT_MAX];  /* what was sent last */
    const struct b_layout *wlay;                         /* the layout wr belongs to */
    int vsent[6], vknown;                                /* the view last sent */
    struct ntos_event kq[8]; int nkq, kskip;             /* key downs waiting for the script process to say whether it cancelled them (js_mask bit 128) */
    uint64_t kq_at;
};
#define B(a) ((struct br *)(a)->state)

static inline int iabs(int v) { return v < 0 ? -v : v; }
static inline void *te_ra(void *ctx, void *p, size_t n) { struct app *a = ctx; return n ? app_realloc(a, p, n) : (app_free(a, p), (void *)0); }
extern void br_log(const char *m);

static inline struct ntos_rect r_page(const struct app *a, const struct br *b)
{
    int y0 = TB_H + (b->ntabs > 1 ? TAB_H : 0) + (b->find_open ? FIND_H : 0);
    return ntos_rect_make(0, y0, a->content.w, a->content.h - y0 - STATUS_H);
}
/* Zoom: the page is laid out and painted in page px (a virtual page rect of size screen*100/zoom, same origin) and scaled to the screen. */
#define ZOOM_MIN 50
#define ZOOM_MAX 300
#define ZOOM_MAX_PX (4200000)                                                   /* offscreen page budget: 16 MB */
static inline int zoom_of(const struct br *b) { return b->zoom ? b->zoom : 100; }
static inline struct ntos_rect r_vpage(const struct app *a, const struct br *b)
{
    struct ntos_rect p = r_page(a, b);
    int z = zoom_of(b);
    if (z == 100) return p;
    p.w = SB_W + (p.w - SB_W > 1 ? p.w - SB_W : 1) * 100 / z;
    p.h = p.h * 100 / z;
    return p;
}
static inline int max_scroll(const struct br *b) { int m = b->content_h - b->view_h; return m > 0 ? m : 0; }
static inline void set_scroll(struct br *b, int s)
{
    int m = max_scroll(b);
    b->scroll = s < 0 ? 0 : s > m ? m : s;
}

/* history (browser_hist.c) */
void hs_record(struct app *a, const char *url, const char *title);
void hs_set_title(struct app *a, const char *url, const char *title);
void hs_toggle(struct app *a);
int hs_open(struct app *a);
void hs_clear(struct app *a);
void hs_session_save(struct app *a);                             /* /config/session.txt: the open tabs (not with history=0) */
int hs_session_restore(struct app *a);                           /* open the tabs of the last session; 0 = nothing offered or not on the start page */
void hs_session_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *pr);   /* "Restore last session (N tabs)" */
int hs_session_mouse(struct app *a, const struct ntos_event *e, const struct ntos_rect *pr);
int hs_zoom_get(struct app *a, const char *url);
void hs_zoom_set(struct app *a, const char *url, int z);
int hs_count(struct app *a);
void hs_free(struct app *a);
void hs_tick(struct app *a, uint64_t now);
void hs_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);
int hs_mouse(struct app *a, const struct ntos_event *e);
int hs_key(struct app *a, const struct ntos_event *e);
int hs_sug_visible(struct app *a);
void hs_sug_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);
int hs_sug_mouse(struct app *a, const struct ntos_event *e);
int hs_sug_key(struct app *a, const struct ntos_event *e);
int bm_entry(struct app *a, int i, const char **url, const char **title);

/* tabs (browser_tab.c) */
void tab_new(struct app *a, const char *url);
void tab_switch(struct app *a, int i);
void tab_close(struct app *a, int i);
void tab_free(struct app *a);
void tab_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);
int tab_mouse(struct app *a, const struct ntos_event *e);
int tab_key(struct app *a, const struct ntos_event *e);
int tab_reopen(struct app *a);                                   /* Ctrl+Shift+T: the last closed tab comes back (URL and history); 0 = none */
struct b_hf_entry;
int tab_snapshot(struct app *a, struct b_hf_entry *out, int max);  /* url and title of every tab that has a page (for the session file) */
void tab_restore(struct app *a, const struct b_hf_entry *e, int n); /* session restore: e[0] loads in this tab, the others become background tabs */
void drop_page(struct app *a);
void set_addr_text(struct app *a, const char *s);
void update_geometry(struct app *a);

/* navigation (browser.c) */
void br_navigate(struct app *a, const char *url, const struct b_req *post, int push, int restore, int redact);
void br_say(struct app *a, const char *text);                    /* status line text */

/* form controls (browser_form.c) */
void bf_new_doc(struct app *a);                                  /* a different page is on screen: forget the field state */
void bf_layout(struct app *a);                                   /* the layout changed: find the controls again */
void bf_free(struct app *a);
/* bookmarks (browser_bm.c) */
void bm_free(struct app *a);
void bm_toggle(struct app *a);
void bm_toggle_page(struct app *a);
int  bm_open(struct app *a);
int  bm_count(struct app *a);                                    /* saved bookmarks */
int  bm_has(struct app *a);
struct ntos_rect bm_button(const struct app *a);
void bm_paint_button(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);
void bm_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);
int  bm_mouse(struct app *a, const struct ntos_event *e);
int  bm_key(struct app *a, const struct ntos_event *e);
void bm_export(struct app *a);
void bm_import(struct app *a);
int  bm_dialog_done(struct app *a, int id, int result, const char *path);
int  bf_dialog_done(struct app *a, int id, int result, const char *path);                              /* the file dialog of an <input type=file> */
void bm_start_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *pr);   /* bookmarks on the empty start page */
int  bm_start_mouse(struct app *a, const struct ntos_event *e, const struct ntos_rect *pr);
int  bm_start_key(struct app *a, const struct ntos_event *e);
/* Downloads panel (Ctrl+J), browser_dl.c */
void dl_free(struct app *a);
void dl_started(struct app *a, const char *url);                  /* a download was handed to the worker */
void dl_finished(struct app *a, const char *msg);                 /* the worker's outcome line ("Saved <path> (<n> bytes)" / "Not saved: ...") */
void dl_toggle(struct app *a);
int  dl_open(struct app *a);
void dl_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th);
int  dl_mouse(struct app *a, const struct ntos_event *e);
int  dl_key(struct app *a, const struct ntos_event *e);
void br_retry_url(struct app *a, const char *url);                /* fetch this download URL again (the worker resumes a half file) */        /* arrows + Enter on the start page list */

void bf_paint(struct app *a, struct ntos_gc *gc, const struct ntos_theme *th, const struct ntos_rect *pr);
int  bf_mouse(struct app *a, const struct ntos_event *e);        /* 1 = consumed */
int  bf_key(struct app *a, const struct ntos_event *e);          /* focus is a control, or Tab from the page */
void bf_blur(struct app *a);
uint32_t bf_cur_id(const struct app *a);                         /* node id of the focused control, 0 = none */
void bf_submit_now(struct app *a, const struct b_node *form, const struct b_node *submitter);   /* the scripts did not veto it */
int br_same_origin(const char *x, const char *y);                                               /* same scheme, host and port */
void bf_submit_id(struct app *a, uint32_t id);                                                  /* a script called form.submit() */
void bf_set_value(struct app *a, uint32_t id, int kind, const char *text, size_t len);                       /* a script set a value ('V') or ticked box ('C') */
int  bf_has_controls(const struct app *a);

#endif
