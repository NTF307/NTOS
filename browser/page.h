/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Page loader: fetches a document through an abstract fetcher, follows redirects, decodes gzip/deflate, parses, fetches
 * the stylesheets and images it references, styles and lays it out, and publishes layouts as the page fills in. Portable:
 * the app supplies the network (a worker thread over the HTTP client), the tests supply an in-memory web site.
 * Threading contract: everything here runs on the loader's thread. Published pages are immutable (doc, styles, boxes);
 * only the image table grows, and entries [0, nimg) are complete once nimg is read with acquire semantics. */
#ifndef BROWSER_PAGE_H
#define BROWSER_PAGE_H

#include "layout.h"
#include "cookie.h"

#define B_MAX_IMG 48
#define B_MAX_SHEETS 8
#define B_URL_MAX 1024

struct b_pimg {
    const struct b_node *node;
    uint32_t *px;                           /* ARGB, w*h, owned by the page unless shared */
    int w, h;
    int shared;                             /* px belongs to an earlier entry (same URL) */
    uint32_t uh;                            /* hash of the URL it came from (images a script adds are matched against it) */
    struct b_doc *sdoc;                     /* an SVG file: its parsed document (px is NULL), owned by the page unless shared */
    const struct b_node *svg;               /* its <svg> element */
    /* an animated GIF: frames is one block (nframes canvases of w*h, one spare, then the delays); px points into it at the frame shown now. The paint marks
     * shown for the images that are on screen, and only those are advanced (b_page_animate). */
    uint32_t *frames;
    uint16_t *delay;                        /* ms per frame, >= 20 */
    int nframes, cur, plays, played;        /* plays: how many times it runs, 0 = forever */
    uint8_t shown, done;
    uint64_t due;                           /* when the next frame is due (ms), 0 = not started */
    int dens;                               /* density of the file picked from a srcset, in 1/64 (0 and 64: 1x): the image is shown that much smaller */
};

/* Hosts whose /favicon.ico was asked for and was not there: not asked again this session (the caller keeps one for all loads). */
#define B_FAV_MAX 64
struct b_favcache { uint32_t miss[B_FAV_MAX]; int n; };

struct b_page {
    int refs;
    const struct b_mem *mem;
    struct b_doc *doc;
    struct b_styles st;
    char url[B_URL_MAX];                    /* final URL (after redirects) */
    char title[128];
    int status;
    struct b_pimg imgs[B_MAX_IMG];
    int nimg;                               /* complete entries; see the threading contract above */
    struct b_pimg fav;                      /* the host's /favicon.ico, for a page without <link rel=icon>; valid when has_fav (set once, before the page is published final) */
    int has_fav;
    int nimg_wanted;                        /* images the loader will try */
    char *sheets[B_MAX_SHEETS]; size_t sheet_len[B_MAX_SHEETS];
    size_t img_bytes;
    uint32_t sheet_h[B_MAX_SHEETS];         /* hash of each loaded stylesheet's URL (0 = none): <link>s a script adds are fetched, known ones kept */
    const struct b_node *img_tried[B_MAX_IMG];   /* <img> elements already fetched (or given up on): a restyle loads the ones not in here */
    int ntried;
    int pick_w;                             /* the window width the srcset candidates were last picked for (0: not yet) */
    int nlinks;                             /* stylesheet <link>s (slots of sheets[]), for restyling */
    char doc_base[B_URL_MAX];               /* what url() in <style> and style="" resolves against: the document address after <base> */
    char sheet_base[B_MAX_SHEETS][B_URL_MAX];   /* the final address of each loaded sheet ("" = unknown): its url()s resolve against it */
    const char *sheet_bp[B_MAX_SHEETS];     /* pointers into sheet_base for b_style_document_base (NULL = unknown) */
    char base_url[B_URL_MAX];               /* the document's address after history.pushState / replaceState ("" = url): relative URLs resolve against it */
    int posted;                             /* the document is the response to a POST (history must not resend it) */
};

/* A request other than a plain GET (form submissions). body/ctype are copied by nobody: they must outlive the load. */
struct b_req {
    int post;
    const void *body; size_t len;
    const char *ctype;
};

struct b_resp {
    uint8_t *data; size_t len;              /* body from mem->alloc, NUL after len; free with mem->free */
    int status;
    char ctype[96], encoding[24], location[B_URL_MAX];
    char disp[200];                         /* Content-Disposition value (the file name for a download) */
    char err[96];                           /* transport failure text */
    char req_cookie[768];                   /* in: the Cookie header value to send ("" = none) */
    int req_post;                           /* in: 1 = POST req_body/req_len with Content-Type req_ctype (the loader follows the redirect rules) */
    const void *req_body; size_t req_len; const char *req_ctype;
    char set_cookie[6][320];                /* out: Set-Cookie header values of the response, first nset entries */
    int nset;
};

struct b_fetcher {
    void *ctx;
    /* One GET, redirects NOT followed. Returns 0 when a response arrived (any status), < 0 on transport failure (r->err
     * says why). The body may be gzip/deflate: report Content-Encoding in r->encoding, the loader decodes it. */
    int (*get)(void *ctx, const char *url, size_t max_body, struct b_resp *r);
    int (*cancelled)(void *ctx);            /* nonzero: abandon the load */
    uint64_t (*now_ms)(void *ctx);          /* optional: rate-limits relayouts while images arrive */
    uint64_t (*now_s)(void *ctx);           /* optional: wall clock (unix seconds) for cookie expiry */
};

struct b_load {
    const struct b_mem *mem;
    const struct b_fetcher *fetch;
    int viewport_w, viewport_h;
    /* Receives each finished layout. lay is allocated with mem and owned by the callee (b_layout_free, then mem->free);
     * the callee takes its own reference on pg with b_page_ref if it keeps it. final = nothing more will arrive. */
    void (*publish)(void *user, struct b_page *pg, struct b_layout *lay, int final);
    void *user;
    struct b_favcache *fav;                 /* optional: with it a page without <link rel=icon> asks for /favicon.ico once per host (misses are remembered) */
    struct b_jar *jar;                      /* optional session cookie jar (kept by the caller across loads) */
    char err[128];                          /* set when b_page_load fails */
};

/* Blocking. Returns the page (caller owns one reference) or NULL (ld->err). Cancelled loads return NULL with err "cancelled". */
struct b_page *b_page_load(struct b_load *ld, const char *url);
/* Same with a request (rq NULL = GET). 301/302/303 after a POST become a GET without body; 307/308 repeat the POST. */
struct b_page *b_page_load_req(struct b_load *ld, const char *url, const struct b_req *rq);
/* New layout of an already loaded page at another width, published as final. When the width crosses an @media breakpoint the
 * styles are computed again first (from the sheets already fetched). 0 or -1. */
int b_page_relayout(struct b_load *ld, struct b_page *pg);
int b_page_restyle(struct b_load *ld, struct b_page *pg);          /* restyle from scratch, lay out, publish (after the DOM was changed) */
/* A script's fetch()/XMLHttpRequest: GET or POST of `url` (resolved against the page, same origin only: scheme, host and port must match,
 * also after redirects) with the page's cookies. On success returns 0 with the response in *r (r->data from ld->mem, free with
 * b_page_resp_free); on refusal or failure returns -1 with a message in err. */
int b_page_fetch(struct b_load *ld, struct b_page *pg, const char *method, const char *url, const void *body, size_t blen, const char *ctype,
                 size_t max, struct b_resp *r, char *err, size_t errcap);
void b_page_resp_free(struct b_load *ld, struct b_resp *r);
char *b_page_script_source(struct b_load *ld, struct b_page *pg, const struct b_node *script, size_t *len);   /* text or fetched src; free with ld->mem */
int b_page_toggle_details(struct b_load *ld, struct b_page *pg, uint32_t id);   /* <details>/<summary> open/close; 1 = toggled */
/* The address relative URLs resolve against from now on (a script's pushState); the page's own url stays what was loaded. Worker thread only; another origin is refused (-1). */
int b_page_set_base(struct b_page *pg, const char *url);
void b_page_ref(struct b_page *pg);
void b_page_unref(struct b_page *pg);
/* The decoded image of an <img> element or of an element with a background-image url (for paint), or 0. */
const struct b_pimg *b_page_image(const struct b_page *pg, const struct b_node *img);
/* Called by the paint for an image that is on screen (it clears no marks itself; b_page_anim_begin does at the start of a paint). */
void b_page_anim_mark(struct b_page *pg, const struct b_node *img);
void b_page_anim_begin(struct b_page *pg);
/* Advances the animated images that were painted since the last b_page_anim_begin: returns 1 if some frame changed (repaint), and in *wake the time
 * (ms) the next one is due (0 = nothing is running). Images off screen, and pages that are not painted (background tabs), do not advance. */
int b_page_animate(struct b_page *pg, uint64_t now_ms, uint64_t *wake);
/* Page-coordinate top of the block with this id (or <a name>); 0 if absent. */
int b_layout_anchor_y(const struct b_layout *L, const char *name, int *page_y);

#endif
