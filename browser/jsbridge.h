/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The browser's half of the JavaScript add-on protocol (docs/design/js-addon.md): the DOM as lines for the script process,
 * and the lines it sends back applied to the DOM. Portable: no I/O, the caller owns the pipes. */
#ifndef BROWSER_JSBRIDGE_H
#define BROWSER_JSBRIDGE_H

#include <stddef.h>
#include "html.h"

typedef void (*b_js_sink)(void *user, const char *line, size_t len);        /* one complete line, "\n" included */

/* The "e"/"t" lines for the whole tree (script and style contents left out). Returns the number of nodes sent. */
int b_js_send_dom(const struct b_doc *d, b_js_sink sink, void *user);
/* Script elements to run, in document order: classic JavaScript only (no type, or text/javascript, application/javascript). */
int b_js_scripts(const struct b_doc *d, const struct b_node **out, int max);
/* An "x <id> <code>" line for a script's source. */
void b_js_send_script(const struct b_node *n, const char *code, size_t len, b_js_sink sink, void *user);

enum { B_JS_NONE = 0, B_JS_CHANGED, B_JS_LOG, B_JS_ERROR, B_JS_HANDLER, B_JS_FLUSH, B_JS_READY, B_JS_FETCH, B_JS_VALUE, B_JS_NAV, B_JS_PUSH, B_JS_FORM, B_JS_WATCH, B_JS_COOKIE, B_JS_KEYA };
/* WATCH ('Y id'): the script read the layout of element fetch[0]. COOKIE ('O string'): document.cookie was set, string = fetch[0]. KEYA ('Z n'): the answer to a key down, flags = 1 when it was cancelled. */
/* HANDLER: flags = what the script listens for (1 click, 2 input/change, 4 keys, 8 submit). VALUE: flags = 'V' (set value) or 'C' (set checked), fetch[0] = node id, fetch[1] = value. */
struct b_js_msg { char text[256]; int flags; unsigned reply; const char *fetch[5]; };      /* FETCH: id, method, url, content type, body (valid until the next line) */          /* LOG / ERROR: the message; FLUSH: bit 0 = the click's default action was prevented */
/* One line from the script process (modified in place). Changes of attributes ("a", "r"), text ("T") and structure ("A", "S", "D", "H") are applied to d. */
int b_js_line(struct b_doc *d, char *line, struct b_js_msg *m);

/* After an "H" line (innerHTML set) b_js_line returns B_JS_CHANGED and sets m->reply to the element's id: send its new children back. */
int b_js_send_children(const struct b_doc *d, unsigned id, b_js_sink sink, void *user);
/* Lines for the script process about the page: "i id value" (input), "g id value" (change), "K id key" / "k id key" (key down / up), "s id" (submit). */
void b_js_send_event(int kind, unsigned id, const char *text, b_js_sink sink, void *user);
/* "K id key mods" / "k id key mods": mods = bits 1 shift, 2 ctrl, 4 alt, 8 meta. */
void b_js_send_key(int kind, unsigned id, const char *key, unsigned mods, b_js_sink sink, void *user);
/* "u url": the page's address, sent before the tree. */
void b_js_send_url(const char *url, b_js_sink sink, void *user);
/* "o cookies": what document.cookie reads (the jar's cookies for the page without the HttpOnly ones). */
void b_js_send_cookies(const char *cookies, b_js_sink sink, void *user);
/* "b id x y w h": the page-coordinate box of a watched element. "v w h sx sy dw dh": the viewport, scroll offset and document size. */
void b_js_send_box(unsigned id, int x, int y, int w, int h, b_js_sink sink, void *user);
void b_js_send_view(int w, int h, int sx, int sy, int dw, int dh, b_js_sink sink, void *user);
/* A Content-Type a script may send: empty, or token/token with optional ";param=value" parts of printable ASCII, at most 95 bytes in all.
 * Anything else (control bytes, CR LF) is refused so a script cannot add headers to the request. */
int b_js_ctype_ok(const char *ct);
/* The answer to an "F" line: "f <id> <status> <content type> <body>"; status 0 = failed, the body is then the message. */
void b_js_send_fetch(unsigned id, int status, const char *ctype, const char *body, size_t len, b_js_sink sink, void *user);
/* Scripts run on this page: <noscript> content is hidden. */
void b_js_hide_noscript(struct b_doc *d);

#endif
