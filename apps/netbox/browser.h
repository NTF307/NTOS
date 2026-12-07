/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Browser window (portable GUI front end). All loading goes through struct br_backend: the OS glue (browser_os.c) runs
 * the page loader on a worker thread over the HTTP client; hosted tests run it synchronously on an in-memory site.
 * The UI thread never blocks on the network: it asks the backend to navigate and polls for published layouts. */
#ifndef NTOS_BROWSER_H
#define NTOS_BROWSER_H

#include "../../gui/app/app.h"
#include "../../browser/page.h"
#include "../../browser/paint.h"

enum { BRE_PAGE = 1, BRE_ERROR, BRE_DOWNLOAD, BRE_JS, BRE_CLICK, BRE_SUBMIT, BRE_VALUE, BRE_NAV, BRE_PUSH, BRE_FORM, BRE_NOJS, BRE_WATCH, BRE_KEYA };      /* BRE_DOWNLOAD: err holds the outcome ("Saved ..." or the failure); gen is not checked.
                                                     BRE_JS: the page's script process is running and wants clicks (final = 1) or is gone (0).
                                                     BRE_CLICK: the script process answered a click (final = 1: it called preventDefault).
                                                     BRE_SUBMIT: the same for a form submission. BRE_VALUE: a script set a control: final = its node id, gen = 'V' (value, in err) or 'C' (checked, "1"/"0").
                                                     BRE_NAV: a script navigates: final = 0 assign, 1 replace, 2 reload, 3 history (err = the delta); err = the absolute URL.
                                                     BRE_PUSH: history.pushState (final 0) / replaceState (1): gen = the state number, err = the URL. BRE_FORM: form.submit(): final = the form's node id.
                                                     BRE_NOJS: the page has scripts that do not run: final = 1 JavaScript is switched off, 2 the add-on is missing.
                                                     BRE_WATCH: a script read the layout of element final (the UI then sends its box). BRE_KEYA: the answer to a key down sent to the scripts (final = 1: cancelled).
                                                     Backend event kinds 'b' (node = element id, text = "x y w h") and 'v' (text = "w h sx sy dw dh") carry the page's boxes and view to the scripts. */

struct br_event {
    int kind;
    uint32_t gen;                           /* the navigation it belongs to */
    struct b_page *pg;                      /* BRE_PAGE: a reference the UI owns and must release */
    struct b_layout *lay;                   /* BRE_PAGE: owned by the UI, freed with b_layout_free + mem->free */
    int final;                              /* BRE_PAGE: nothing more will follow for this navigation */
    char *blob;                             /* BRE_VALUE: the value (malloc'd by the sender, freed by the UI after the event; NULL = none) */
    char err[1024];                         /* BRE_ERROR; the URL of BRE_NAV / BRE_PUSH */
};

struct br_backend {
    void *ctx;
    const struct b_mem *mem;
    /* Start loading url, abandoning anything in flight. Results come back through poll() tagged with gen. */
    /* post: a form submission (copied before navigate returns), or NULL for GET. */
    void (*navigate)(void *ctx, const char *url, const struct b_req *post, int viewport_w, int viewport_h, uint32_t gen);
    /* Lay the current page out again at a new size (published as BRE_PAGE final with the same gen). */
    void (*relayout)(void *ctx, int viewport_w, int viewport_h);
    void (*cancel)(void *ctx);
    /* Next finished result for the UI, or 0. Called from the UI thread. */
    int  (*poll)(void *ctx, struct br_event *ev);
    void (*log)(void *ctx, const char *msg);
    /* Small persistent files of the browser (bookmarks): read up to cap bytes (returns the length or < 0), write all of it. May be NULL. */
    long (*load)(void *ctx, const char *name, char *buf, size_t cap);
    int  (*save)(void *ctx, const char *name, const char *buf, size_t len);
    /* Fetch url and store the body as a file in /disk (or /config). The outcome comes back as BRE_DOWNLOAD. May be NULL. */
    void (*download)(void *ctx, const char *url);
    /* Open/close the <details> whose <summary> has document-order id `node` and lay the page out again (published like relayout). May be NULL. */
    void (*toggle)(void *ctx, uint32_t node, int viewport_w, int viewport_h);
    /* Tell the page's script process the element with document-order id `node` was clicked; answered by BRE_CLICK. May be NULL. */
    void (*click)(void *ctx, uint32_t node);
    /* A download is in flight: returns 1 and the bytes received / expected (0 = unknown). May be NULL. */
    int (*dl_progress)(void *ctx, unsigned long *got, unsigned long *total);
    /* An event for the page's scripts: kind 'i' input / 'g' change (node = the control, text = its value, "1"/"0" for a box), 'K' / 'k' key down /
     * up (node = the focused control or 0, text = one hex digit of modifiers (1 shift, 2 ctrl, 4 alt, 8 meta) then the key name),
     * 'p' popstate (node = the state number, text = the URL), 's' submit (node = the form; answered by BRE_SUBMIT). May be NULL. */
    void (*event)(void *ctx, int kind, uint32_t node, const char *text);
    /* Delete the .part files in the download folder that have no .part.url (nothing can resume them). Returns how many went, or < 0 while a download runs. May be NULL. */
    int (*clean_parts)(void *ctx);
    /* Bookmark files: write /disk/bookmarks.html (the export, returns 0 or < 0); read up to cap bytes of a file the user picked (returns the length or < 0). May be NULL. */
    int (*bm_export)(void *ctx, const char *buf, size_t len);
    long (*file_read)(void *ctx, const char *path, char *buf, size_t cap);
    /* Print to PDF: store buf as a new file in /disk named after the title (untrusted: cleaned, never overwrites, "-1", "-2" ... added), its name
     * (without the folder) in name; 0 or < 0 (-NTOS_ENOSPC: the disk is full, the half file is removed). With buf NULL it only checks that there is
     * room (len 0) and a folder. May be NULL. */
    int (*save_pdf)(void *ctx, const char *title, const char *url, const void *buf, size_t len, char *name, size_t cap);
    /* The size of a regular file, or < 0 (a file the user picked for a form upload). May be NULL. */
    long (*file_size)(void *ctx, const char *path);
};

extern const struct br_backend *br_backend;
extern const struct app_def app_browser;

/* Introspection for tests */
struct br_info {
    int loading, has_page, has_error, scroll, content_h, view_h, view_w, nhist, hpos, find_open, find_count;
    char url[1024], title[128], status[160], err[160];
    struct ntos_rect page, addr, back, fwd, reload;
    const struct b_layout *lay;
};
void br_info(struct app *a, struct br_info *out);

#endif
