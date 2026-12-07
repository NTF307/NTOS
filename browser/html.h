/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* HTML parser: a tolerant tokenizer plus tree builder in the spirit of the HTML5 algorithm (implied html/head/body,
 * implied end tags for p/li/dd/dt/tr/td/option, void and raw-text elements, entities), without the adoption agency
 * and foster parenting rules. Input is bytes in UTF-8 or Latin-1/windows-1252 (detected); the DOM holds UTF-8. */
#ifndef BROWSER_HTML_H
#define BROWSER_HTML_H

#include "mem.h"

enum { B_NODE_DOC = 0, B_NODE_ELEMENT = 1, B_NODE_TEXT = 2 };

/* known element ids; B_T_OTHER for everything else (the name string is still kept) */
#define B_TAGS(X) \
    X(a) X(abbr) X(address) X(area) X(article) X(aside) X(audio) X(b) X(base) X(bdi) X(bdo) X(big) X(blockquote) X(body) X(br) \
    X(button) X(canvas) X(caption) X(center) X(cite) X(code) X(col) X(colgroup) X(dd) X(del) X(details) X(dfn) X(dialog) X(dir) \
    X(div) X(dl) X(dt) X(em) X(embed) X(fieldset) X(figcaption) X(figure) X(font) X(footer) X(form) X(frame) X(frameset) \
    X(h1) X(h2) X(h3) X(h4) X(h5) X(h6) X(head) X(header) X(hgroup) X(hr) X(html) X(i) X(iframe) X(img) X(input) X(ins) X(kbd) \
    X(label) X(legend) X(li) X(link) X(main) X(map) X(mark) X(menu) X(meta) X(nav) X(noframes) X(noscript) X(object) X(ol) \
    X(optgroup) X(option) X(output) X(p) X(param) X(picture) X(pre) X(q) X(rp) X(rt) X(ruby) X(s) X(samp) X(script) X(section) \
    X(select) X(small) X(source) X(span) X(strike) X(strong) X(style) X(sub) X(summary) X(sup) X(svg) X(table) X(tbody) X(td) \
    X(template) X(textarea) X(tfoot) X(th) X(thead) X(time) X(title) X(tr) X(track) X(tt) X(u) X(ul) X(var) X(video) X(wbr) X(xmp)

enum {
    B_T_OTHER = 0,
#define X(n) B_T_##n,
    B_TAGS(X)
#undef X
    B_T_COUNT
};

struct b_attr { const char *name, *value; struct b_attr *next; uint16_t cap; };      /* cap: bytes of value storage we own (script changes reuse it) */

struct b_node {
    uint8_t type;
    uint8_t tag;                                /* B_T_* for elements */
    uint8_t selfclosed;
    uint8_t synth;                              /* 1 = a ::before box, 2 = an ::after box made by the style pass (not part of the document for scripts and selectors) */
    uint32_t len;                               /* text length */
    const char *name;                           /* lower-case element name */
    const char *text;                           /* text nodes: UTF-8, entities decoded */
    struct b_attr *attrs;
    struct b_node *parent, *first, *last, *next, *prev;
    void *style;                                /* set by the style pass */
    void *box;                                  /* set by layout */
    uint32_t id;                                /* document order */
    uint32_t tcap;                              /* text nodes: bytes of text storage we own (script changes reuse it), else 0 */
};

struct b_doc {
    struct b_arena arena;
    struct b_node *root;                        /* B_NODE_DOC */
    struct b_node *html, *head, *body;
    const char *title;                          /* text of the first <title>, whitespace-trimmed, or "" */
    const char *base_href;                      /* <base href> or NULL */
    uint32_t nnodes;
    uint32_t js_nodes;                          /* nodes the script process created (A/S lines), capped */
    int truncated;                              /* hit a size limit while parsing */
    int utf8_input;                             /* 1 = input was valid UTF-8 (or declared so) */
};

/* charset_hint: charset from the HTTP Content-Type or NULL. Returns NULL only when out of memory. */
struct b_doc *b_html_parse(const struct b_mem *mem, const uint8_t *data, size_t len, const char *charset_hint, size_t mem_limit);
void b_doc_free(struct b_doc *d);

const char *b_attr(const struct b_node *n, const char *name);          /* NULL if absent */
const char *b_tag_name(int tag);
int b_tag_by_name(const char *name);                                    /* B_T_OTHER if unknown */

/* Text of a subtree: the concatenated text nodes, UTF-8, into buf (NUL-terminated, truncated at cap). Returns the length. */
size_t b_text_content(const struct b_node *n, char *buf, size_t cap);

/* Encoding helpers shared with other modules */
int b_utf8_encode(uint32_t cp, char *out);                              /* 1..4 bytes */
int b_utf8_valid(const uint8_t *s, size_t n);

/* Decode entities of a string (text or attribute) into out; returns the decoded length. out may equal s. */
size_t b_decode_entities(const char *s, size_t n, char *out, int in_attr);

#endif
