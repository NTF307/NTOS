/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "page.h"
#include "srcset.h"
#include "encoding.h"
#include "url.h"
#include "../gui/image/image.h"
#include "gif.h"
#include "webp.h"
#include "svg.h"
#include <stdio.h>
#include <string.h>

#define MAX_HTML (4u << 20)
#define MAX_CSS (512u << 10)
#define MAX_IMG_BYTES (4u << 20)
#define MAX_SVG_BYTES (512u << 10)               /* an SVG used as an image: larger files are not drawn */
#define MAX_SVG_ELEMS 20000
#define MAX_IMG_PIXELS (3u << 20)
#define MAX_IMG_TOTAL (40u << 20)
#define MAX_GIF_BYTES (8u << 20)                /* decoded frames of one animated GIF: above that only the first frame is shown */
#define MAX_GIF_FRAMES 256
#define MAX_HOPS 8

void b_page_ref(struct b_page *pg) { __atomic_add_fetch(&pg->refs, 1, __ATOMIC_ACQ_REL); }

void b_page_unref(struct b_page *pg)
{
    if (!pg || __atomic_sub_fetch(&pg->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    const struct b_mem *m = pg->mem;
    for (int i = 0; i < pg->nimg; i++) {
        if (pg->imgs[i].shared) continue;
        if (pg->imgs[i].frames) m->free(m->ctx, pg->imgs[i].frames);
        else if (pg->imgs[i].px) m->free(m->ctx, pg->imgs[i].px);
        if (pg->imgs[i].sdoc) b_doc_free(pg->imgs[i].sdoc);
    }
    if (pg->has_fav && pg->fav.px) m->free(m->ctx, pg->fav.px);
    for (int i = 0; i < B_MAX_SHEETS; i++) if (pg->sheets[i]) m->free(m->ctx, pg->sheets[i]);
    if (pg->doc) b_doc_free(pg->doc);
    m->free(m->ctx, pg);
}

const struct b_pimg *b_page_image(const struct b_page *pg, const struct b_node *img)
{
    int n = __atomic_load_n(&pg->nimg, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) if (pg->imgs[i].node == img) return &pg->imgs[i];
    return 0;
}

void b_page_anim_begin(struct b_page *pg)
{
    int n = __atomic_load_n(&pg->nimg, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) pg->imgs[i].shown = 0;
}

void b_page_anim_mark(struct b_page *pg, const struct b_node *img)
{
    int n = __atomic_load_n(&pg->nimg, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) if (pg->imgs[i].node == img) { pg->imgs[i].shown = 1; return; }
}

int b_page_animate(struct b_page *pg, uint64_t now, uint64_t *wake)
{
    int n = __atomic_load_n(&pg->nimg, __ATOMIC_ACQUIRE), changed = 0;
    *wake = 0;
    for (int i = 0; i < n; i++) {
        struct b_pimg *p = &pg->imgs[i];
        if (!p->frames || !p->shown || p->done || !p->node) continue;
        if (!p->due) p->due = now + p->delay[p->cur];
        if (now >= p->due) {
            if (++p->cur >= p->nframes) {
                p->played++;
                if (p->plays && p->played >= p->plays) { p->cur = p->nframes - 1; p->done = 1; }
                else p->cur = 0;
            }
            p->px = p->frames + (size_t)p->cur * (size_t)p->w * (size_t)p->h;
            for (int k = 0; k < n; k++) if (pg->imgs[k].shared && pg->imgs[k].uh == p->uh) pg->imgs[k].px = p->px;     /* the same file used again */
            p->due = now + p->delay[p->cur];
            changed = 1;
        }
        if (!p->done && (!*wake || p->due < *wake)) *wake = p->due;
    }
    return changed;
}

struct limg { const struct b_page *pg; };
static int env_image_size(void *user, const struct b_node *n, int *w, int *h)
{
    const struct b_pimg *p = b_page_image(((struct limg *)user)->pg, n);
    if (!p) return 0;
    *w = p->w; *h = p->h;
    if (p->dens > 0 && p->dens != 64) {                  /* a 2x file is shown at half its pixels */
        *w = (int)((int64_t)p->w * 64 / p->dens); *h = (int)((int64_t)p->h * 64 / p->dens);
        if (*w < 1) *w = 1;
        if (*h < 1) *h = 1;
    }
    return 1;
}

static int origin_of(const char *url, char *o, size_t cap);
/* what relative URLs of the document resolve against: its address after a script's pushState, else where it was loaded from */
static const char *doc_url(const struct b_page *pg) { return pg->base_url[0] ? pg->base_url : pg->url; }
int b_page_set_base(struct b_page *pg, const char *url)
{
    char o1[B_URL_MAX], o2[B_URL_MAX];
    if (!url || !*url) { pg->base_url[0] = 0; return 0; }
    if (strlen(url) >= sizeof pg->base_url || origin_of(pg->url, o1, sizeof o1) || origin_of(url, o2, sizeof o2) || strcmp(o1, o2)) return -1;     /* same origin only */
    strcpy(pg->base_url, url);
    return 0;
}
static const char *lock_origin;                         /* set while a script's request runs: every hop must stay on this origin */

static void resp_free(const struct b_mem *m, struct b_resp *r)
{
    if (r->data) m->free(m->ctx, r->data);
    r->data = 0; r->len = 0;
}

/* GET with redirects and content decoding. `from` is the page asking (NULL for a typed address): web pages may not read local
 * files, neither directly nor through a redirect. final_url receives the URL of the last response. Returns 0 (any HTTP status in
 * r->status), or a negative value with a message in err. */
static int fetch_follow(struct b_load *ld, const char *from, const char *url, size_t max, struct b_resp *r, char *final_url, char *err, size_t errcap,
                        const struct b_req *rq, int *posted)
{
    int post = rq && rq->post;
    const struct b_fetcher *f = ld->fetch;
    char cur[B_URL_MAX];
    if (strlen(url) >= sizeof cur) { strcpy(err, "URL too long"); return -1; }
    strcpy(cur, url);
    for (int hop = 0; hop <= MAX_HOPS; hop++) {
        if (f->cancelled && f->cancelled(f->ctx)) { strcpy(err, "cancelled"); return -2; }
        if (lock_origin) {
            char o[160];
            if (origin_of(cur, o, sizeof o) || strcmp(o, lock_origin)) { strcpy(err, "blocked: redirected to another origin"); return -1; }
        }
        memset(r, 0, sizeof *r);
        b_url_strip_fragment(cur);
        uint64_t now_s = f->now_s ? f->now_s(f->ctx) : 0;
        if (ld->jar) b_jar_header(ld->jar, cur, now_s, from, r->req_cookie, sizeof r->req_cookie);
        if (post) { r->req_post = 1; r->req_body = rq->body; r->req_len = rq->len; r->req_ctype = rq->ctype; }
        if (!b_url_is_http(cur) && !b_url_is_file(cur)) { strcpy(err, "unsupported URL scheme"); return -1; }
        if (b_url_is_file(cur) && !b_url_is_file(from ? from : url)) { strcpy(err, "blocked: web pages cannot read local files"); return -1; }
        if (f->get(f->ctx, cur, max, r) < 0) {
            size_t n = strlen(r->err);
            if (n >= errcap) n = errcap - 1;
            memcpy(err, r->err, n); err[n] = 0;
            if (!n) strcpy(err, "connection failed");
            resp_free(ld->mem, r);
            return -1;
        }
        if (ld->jar) for (int i = 0; i < r->nset && i < 6; i++) b_jar_set(ld->jar, cur, r->set_cookie[i], now_s, from);
        if ((r->status == 301 || r->status == 302 || r->status == 303 || r->status == 307 || r->status == 308) && r->location[0]) {
            char next[B_URL_MAX];
            int ok = b_url_resolve(cur, r->location, next, sizeof next) == 0;
            if (r->status != 307 && r->status != 308) post = 0;                    /* the usual browser behaviour: back to GET */
            resp_free(ld->mem, r);
            if (!ok) { strcpy(err, "bad redirect"); return -1; }
            strcpy(cur, next);
            continue;
        }
        int enc = b_encoding_parse(r->encoding);
        if (enc == B_ENC_GZIP || enc == B_ENC_DEFLATE) {
            uint8_t *out; size_t on;
            int rc = b_decode_body(ld->mem, r->data ? r->data : (const uint8_t *)"", r->len, enc, max * 8, &out, &on);
            resp_free(ld->mem, r);
            if (rc != B_ENC_OK) { strcpy(err, rc == B_ENC_TOO_BIG ? "response too large" : "bad compressed data"); return -1; }
            r->data = out; r->len = on;
        }
        strcpy(final_url, cur);
        if (posted) *posted = post;
        return 0;
    }
    strcpy(err, "too many redirects");
    return -1;
}

static char *build(const struct b_mem *m, const char *a, const char *esc_text, size_t esc_len, const char *b, size_t *outn)
{
    size_t cap = strlen(a) + esc_len * 5 + strlen(b) + 1, k = 0;
    char *o = m->alloc(m->ctx, cap);
    if (!o) return 0;
    size_t al = strlen(a);
    memcpy(o, a, al); k = al;
    for (size_t i = 0; i < esc_len; i++) {
        char c = esc_text[i];
        const char *rep = c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '&' ? "&amp;" : c == '"' ? "&quot;" : 0;
        if (rep) { size_t l = strlen(rep); memcpy(o + k, rep, l); k += l; } else o[k++] = c;
    }
    size_t bl = strlen(b);
    memcpy(o + k, b, bl); k += bl;
    o[k] = 0;
    *outn = k;
    return o;
}

static int starts_ci(const char *s, const char *p) { return b_strneq_ci(s, p, strlen(p)); }
static int has_ci(const char *s, const char *needle)
{
    size_t n = strlen(needle);
    for (; *s; s++) if (b_strneq_ci(s, needle, n)) return 1;
    return 0;
}

/* style the document, telling the CSS parser where each piece of CSS came from (so url() in /css/x.css resolves against /css/) */
static void style_doc(struct b_load *ld, struct b_page *pg, const char *const *ext, const size_t *extn)
{
    for (int i = 0; i < B_MAX_SHEETS; i++) pg->sheet_bp[i] = pg->sheet_base[i][0] ? pg->sheet_base[i] : 0;
    b_style_document_base(&pg->st, pg->doc, ld->viewport_w, ld->viewport_h, ext, extn, pg->nlinks, pg->doc_base[0] ? pg->doc_base : 0, pg->sheet_bp);
}

static struct b_layout *make_layout(struct b_load *ld, struct b_page *pg, int *err)
{
    struct b_layout *L = ld->mem->alloc(ld->mem->ctx, sizeof *L);
    *err = 0;
    if (!L) { *err = 1; return 0; }
    struct limg li = { pg };
    struct b_layout_env env = { env_image_size, &li };
    int rc = b_layout_document(L, ld->mem, &pg->st, ld->viewport_w, ld->viewport_h, &env, 24u << 20);
    if (rc < 0 && !L->root) { b_layout_free(L); ld->mem->free(ld->mem->ctx, L); *err = 1; return 0; }
    if (pg->doc && pg->doc->arena.oom) L->cut = 1;                   /* the parse or the styles hit the document budget */
    return L;
}

static const char *img_pick(const struct b_node *n, int vw, char *buf, size_t cap, int *dens);
static int load_image(struct b_load *ld, struct b_page *pg, const char *url, struct b_pimg *out, size_t maxb);
static uint32_t fnv(const char *s);

/* The window width changed: pick again for the images that have a srcset or sit in a <picture>. A candidate of another URL is fetched (or taken from an
 * entry that has it) and replaces the old one: the new entry is appended first, then the old one is retired (node = NULL, its pixels stay until the page
 * is freed, since a paint on another thread may still hold them). The same URL only gets its density updated. */
static void repick_images(struct b_load *ld, struct b_page *pg)
{
    if (pg->pick_w == ld->viewport_w) return;
    int first = pg->pick_w == 0;
    pg->pick_w = ld->viewport_w;
    if (first || !pg->doc) return;
    char base[B_URL_MAX];
    strcpy(base, doc_url(pg));
    if (pg->doc->base_href && *pg->doc->base_href) { char t[B_URL_MAX]; if (b_url_resolve(base, pg->doc->base_href, t, sizeof t) == 0) strcpy(base, t); }
    int n = pg->nimg;
    for (int i = 0; i < n; i++) {
        const struct b_node *nd = pg->imgs[i].node;
        char sb[B_URL_MAX], u[B_URL_MAX];
        int dn;
        if (!nd || nd->tag != B_T_img || pg->nimg >= B_MAX_IMG) continue;
        const char *src = img_pick(nd, ld->viewport_w, sb, sizeof sb, &dn);
        if (!src || b_url_resolve(base, src, u, sizeof u) != 0 || !(b_url_is_http(u) || b_url_is_file(u))) continue;
        b_url_strip_fragment(u);
        uint32_t h = fnv(u);
        if (h == pg->imgs[i].uh) { pg->imgs[i].dens = dn; continue; }
        if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) break;
        struct b_pimg pi;
        memset(&pi, 0, sizeof pi);
        pi.node = nd; pi.dens = dn; pi.uh = h;
        int dup = -1;
        for (int k = 0; k < pg->nimg; k++) if (pg->imgs[k].uh == h && (pg->imgs[k].px || pg->imgs[k].svg)) { dup = k; break; }
        if (dup >= 0) { pi.px = pg->imgs[dup].px; pi.sdoc = pg->imgs[dup].sdoc; pi.svg = pg->imgs[dup].svg; pi.w = pg->imgs[dup].w; pi.h = pg->imgs[dup].h; pi.shared = 1; }
        else if (load_image(ld, pg, u, &pi, MAX_IMG_BYTES) < 0) continue;     /* it failed: the image we have stays */
        pg->imgs[pg->nimg] = pi;
        __atomic_store_n(&pg->nimg, pg->nimg + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&pg->imgs[i].node, (const struct b_node *)0, __ATOMIC_RELEASE);
    }
}

int b_page_relayout(struct b_load *ld, struct b_page *pg)
{
    int err;
    repick_images(ld, pg);
    if (b_style_needs_restyle(&pg->st, ld->viewport_w, ld->viewport_h)) {
        const char *ext[B_MAX_SHEETS];
        size_t extn[B_MAX_SHEETS];
        for (int i = 0; i < B_MAX_SHEETS; i++) { ext[i] = pg->sheets[i]; extn[i] = pg->sheet_len[i]; }
        style_doc(ld, pg, ext, extn);
    }
    struct b_layout *L = make_layout(ld, pg, &err);
    if (!L) return -1;
    ld->publish(ld->user, pg, L, 1);
    return 0;
}


/* The source text of a <script> element: its own text, or the file its src names (fetched like a stylesheet, same-origin rules of
 * fetch_follow). Returns a NUL-terminated buffer from ld->mem (the caller frees it), or NULL when there is nothing to run. */
#define MAX_JS (1024u << 10)
char *b_page_script_source(struct b_load *ld, struct b_page *pg, const struct b_node *s, size_t *len)
{
    const struct b_mem *m = ld->mem;
    const char *src = b_attr(s, "src");
    if (!src || !*src) {
        size_t n = 0;
        for (const struct b_node *c = s->first; c; c = c->next) if (c->type == B_NODE_TEXT) n += c->len;
        char *o = n ? m->alloc(m->ctx, n + 1) : 0;
        if (!o) return 0;
        size_t k = 0;
        for (const struct b_node *c = s->first; c; c = c->next) if (c->type == B_NODE_TEXT) { memcpy(o + k, c->text, c->len); k += c->len; }
        o[k] = 0; *len = k;
        return o;
    }
    char base[B_URL_MAX], u[B_URL_MAX], f2[B_URL_MAX], e[96];
    strcpy(base, doc_url(pg));
    if (pg->doc->base_href && *pg->doc->base_href) { char t[B_URL_MAX]; if (b_url_resolve(base, pg->doc->base_href, t, sizeof t) == 0) strcpy(base, t); }
    if (b_url_resolve(base, src, u, sizeof u) != 0 || !(b_url_is_http(u) || b_url_is_file(u))) return 0;
    struct b_resp r;
    if (fetch_follow(ld, pg->url, u, MAX_JS, &r, f2, e, sizeof e, 0, 0) < 0) return 0;
    if (r.status != 200 || !r.data) { resp_free(m, &r); return 0; }
    *len = r.len;
    return (char *)r.data;
}

static int origin_of(const char *url, char *o, size_t cap)          /* "scheme://host:port", lower-case */
{
    const char *p = strstr(url, "://");
    if (!p) return -1;
    p += 3;
    size_t n;
    const char *e = p;
    while (*e && *e != '/' && *e != '?' && *e != '#') e++;
    n = (size_t)(e - url);
    if (n >= cap) return -1;
    for (size_t i = 0; i < n; i++) o[i] = (char)b_lower((unsigned char)url[i]);
    o[n] = 0;
    return 0;
}

void b_page_resp_free(struct b_load *ld, struct b_resp *r) { resp_free(ld->mem, r); }

int b_page_fetch(struct b_load *ld, struct b_page *pg, const char *method, const char *url, const void *body, size_t blen, const char *ctype,
                 size_t max, struct b_resp *r, char *err, size_t errcap)
{
    char base[B_URL_MAX], u[B_URL_MAX], fin[B_URL_MAX], o1[160], o2[160], e[96] = "";
    int post = method && b_streq_ci(method, "POST");
    if (!post && !(method && b_streq_ci(method, "GET"))) { snprintf(err, errcap, "method not supported"); return -1; }
    strcpy(base, doc_url(pg));
    if (pg->doc->base_href && *pg->doc->base_href) { char t[B_URL_MAX]; if (b_url_resolve(base, pg->doc->base_href, t, sizeof t) == 0) strcpy(base, t); }
    if (b_url_resolve(base, url, u, sizeof u) != 0 || !b_url_is_http(u)) { snprintf(err, errcap, "bad or unsupported URL"); return -1; }
    if (origin_of(pg->url, o1, sizeof o1) || origin_of(u, o2, sizeof o2) || strcmp(o1, o2)) { snprintf(err, errcap, "blocked: not the page's origin"); return -1; }
    struct b_req rq = { post, body, blen, ctype && *ctype ? ctype : "text/plain;charset=UTF-8" };
    lock_origin = o1;
    int rc = fetch_follow(ld, pg->url, u, max, r, fin, e, sizeof e, post ? &rq : 0, 0);
    lock_origin = 0;
    if (rc < 0) { snprintf(err, errcap, "%s", e[0] ? e : "network error"); return -1; }
    return 0;
}

/* Toggle the "open" attribute of the <details> element with document-order id `id` (or of its parent when `id` is a
 * <summary>), restyle, and publish a new layout. Returns 1 when something was toggled, 0 when not, -1 on failure. */
int b_page_toggle_details(struct b_load *ld, struct b_page *pg, uint32_t id)
{
    struct b_node *n = pg->doc->root;
    while (n && n->id != id) {
        if (n->first) { n = n->first; continue; }
        while (n && !n->next) n = n->parent;
        if (!n) break;
        n = n->next;
    }
    if (n && n->tag == B_T_summary && n->parent && n->parent->tag == B_T_details) {
        struct b_node *c = n->parent->first;                        /* only the first <summary> toggles */
        while (c && c->tag != B_T_summary) c = c->next;
        if (c != n) return 0;
        n = n->parent;
    }
    if (!n || n->type != B_NODE_ELEMENT || n->tag != B_T_details) return 0;
    struct b_attr **pp = &n->attrs;
    while (*pp && strcmp((*pp)->name, "open")) pp = &(*pp)->next;
    if (*pp) *pp = (*pp)->next;
    else {
        struct b_attr *a = b_alloc(&pg->doc->arena, sizeof *a);
        if (!a) return -1;
        a->name = "open"; a->value = ""; a->next = n->attrs; n->attrs = a;
    }
    return b_page_restyle(ld, pg) < 0 ? -1 : 1;
}

static uint32_t fnv(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619u;
    return h;
}

/* <link rel="icon"> / "shortcut icon" (not apple-touch or mask icons): the page's favicon, loaded like an image and shown in the tab strip */
static int link_is_icon(const struct b_node *n)
{
    const char *rel = b_attr(n, "rel");
    char buf[40];
    size_t k = 0;
    if (n->tag != B_T_link || !rel || !b_attr(n, "href")) return 0;
    for (; rel[k] && k + 1 < sizeof buf; k++) buf[k] = (char)b_lower((unsigned char)rel[k]);
    buf[k] = 0;
    return strstr(buf, "icon") && !strstr(buf, "apple") && !strstr(buf, "mask");
}

/* the file an <img> loads: the first usable <source> before it inside a <picture> (type= we can decode, media= that holds, a srcset), else its own
 * srcset, else src. *dens is the density of what was picked in 1/64. buf receives a URL taken from a srcset. */
static const char *img_pick(const struct b_node *n, int vw, char *buf, size_t cap, int *dens)
{
    const char *ss;
    *dens = 64;
    if (n->parent && n->parent->tag == B_T_picture)
        for (const struct b_node *s = n->parent->first; s && s != n; s = s->next) {
            if (s->type != B_NODE_ELEMENT || s->tag != B_T_source) continue;
            ss = b_attr(s, "srcset");
            if (!ss || !b_img_type_ok(b_attr(s, "type")) || !b_img_media_ok(b_attr(s, "media"), vw)) continue;
            if (b_srcset_pick(ss, vw, buf, cap, dens)) return buf;
        }
    ss = b_attr(n, "srcset");
    if (ss && b_srcset_pick(ss, vw, buf, cap, dens)) return buf;
    *dens = 64;
    return b_attr(n, "src");
}

/* what an element loads: an <img>'s src, or the url of its background-image */
static const char *img_src(const struct b_node *n, int vw, char *buf, size_t cap, int *dens)
{
    *dens = 64;
    if (n->tag == B_T_img) return img_pick(n, vw, buf, cap, dens);
    if (n->tag == B_T_link) return link_is_icon(n) ? b_attr(n, "href") : 0;
    const struct b_style *s = b_node_style(n);
    return s ? s->bg_image : 0;
}

static void collect_imgs(const struct b_node *root, const struct b_node **out, int *n, int max, int vw)
{
    char tmp[B_URL_MAX];
    int dd;
    const struct b_node *c = root;
    int icons = 0;                                              /* only the first favicon */
    while (c && *n < max) {
        if (c->type == B_NODE_ELEMENT && c->tag != B_T_svg) {
            const char *s = img_src(c, vw, tmp, sizeof tmp, &dd);
            if (s && *s && (c->tag != B_T_link || !icons++)) out[(*n)++] = c;
        }
        if (c->first) { c = c->first; continue; }
        while (c && !c->next) c = c->parent;
        if (!c) break;
        c = c->next;
    }
}

/* an SVG file: "<svg" among the first bytes (after a BOM, an XML declaration, comments or a doctype) */
static int looks_svg(const uint8_t *d, size_t n)
{
    size_t lim = n < 1024 ? n : 1024;
    for (size_t i = 0; i + 5 <= lim; i++) {
        if (d[i] != '<' || !b_strneq_ci((const char *)d + i, "<svg", 4)) continue;
        uint8_t q = d[i + 4];
        if (q == ' ' || q == '>' || q == '/' || q == 9 || q == 10 || q == 13) return 1;
    }
    return 0;
}
static int count_elems(const struct b_node *n, int limit)
{
    int k = 0;
    const struct b_node *c = n;
    while (c && k < limit) {                                    /* iterative: no recursion on hostile nesting */
        if (c->type == B_NODE_ELEMENT) k++;
        if (c->first) { c = c->first; continue; }
        while (c && c != n && !c->next) c = c->parent;
        if (!c || c == n) break;
        c = c->next;
    }
    return k;
}
static const struct b_node *find_svg(const struct b_node *n)
{
    for (const struct b_node *c = n->first; c; c = c->next) {
        if (c->type != B_NODE_ELEMENT) continue;
        if (c->tag == B_T_svg) return c;
        const struct b_node *r = find_svg(c);
        if (r) return r;
    }
    return 0;
}

static int load_image(struct b_load *ld, struct b_page *pg, const char *url, struct b_pimg *out, size_t maxb)
{
    struct b_resp r;
    char fin[B_URL_MAX], err[96];
    if (fetch_follow(ld, pg->url, url, maxb, &r, fin, err, sizeof err, 0, 0) < 0) return -1;
    int rc = -1;
    if (r.status == 200 && r.data && r.len > 22 && !r.data[0] && !r.data[1] && r.data[2] == 1 && !r.data[3]) {      /* an .ico: use its PNG image (the usual favicon) */
        unsigned cnt = r.data[4] | (unsigned)r.data[5] << 8;
        for (unsigned i = 0; i < cnt && i < 16 && 6 + 16 * (i + 1) <= r.len; i++) {
            const uint8_t *e = r.data + 6 + 16 * i;
            size_t sz = e[8] | (size_t)e[9] << 8 | (size_t)e[10] << 16 | (size_t)e[11] << 24, off = e[12] | (size_t)e[13] << 8 | (size_t)e[14] << 16 | (size_t)e[15] << 24;
            if (off < r.len && sz <= r.len - off && sz > 8 && r.data[off] == 0x89 && !memcmp(r.data + off + 1, "PNG", 3)) { memmove(r.data, r.data + off, sz); r.len = sz; break; }
        }
    }
    struct ntos_image_info info;
    int gw, gh;
    if (r.status == 200 && r.data && looks_svg(r.data, r.len)) {
        /* An SVG used as an image is a picture only: it is never styled or scripted, and nothing it names is fetched (no <image>, <use href=file>,
         * url(file), @import). Size and element count are capped, and b_svg_paint has a work budget for what is left. */
        struct b_doc *sd = r.len <= MAX_SVG_BYTES ? b_html_parse(ld->mem, r.data, r.len, "utf-8", 2u << 20) : 0;
        const struct b_node *sv = sd ? find_svg(sd->root) : 0;
        if (sv && count_elems(sd->root, MAX_SVG_ELEMS + 1) > MAX_SVG_ELEMS) sv = 0;
        if (sv) { b_svg_size(sv, &out->w, &out->h); out->sdoc = sd; out->svg = sv; rc = 0; }
        else if (sd) b_doc_free(sd);
    } else if (r.status == 200 && r.data && b_is_webp(r.data, r.len) && b_webp_info(r.data, r.len, &gw, &gh) == 0 && (uint64_t)gw * (uint64_t)gh <= MAX_IMG_PIXELS &&
        pg->img_bytes + (size_t)gw * (size_t)gh * 4 <= MAX_IMG_TOTAL) {
        size_t pxb = (size_t)gw * (size_t)gh * 4;
        uint32_t *px = ld->mem->alloc(ld->mem->ctx, pxb);
        if (px && b_webp_decode(ld->mem, r.data, r.len, px, gw) == 0) { out->px = px; out->w = gw; out->h = gh; pg->img_bytes += pxb; rc = 0; }
        else if (px) ld->mem->free(ld->mem->ctx, px);
    } else if (r.status == 200 && r.data && b_gif_info(r.data, r.len, &gw, &gh) == 0 && (uint64_t)gw * (uint64_t)gh <= MAX_IMG_PIXELS &&
        pg->img_bytes + (size_t)gw * (size_t)gh * 4 <= MAX_IMG_TOTAL) {
        size_t pxb = (size_t)gw * (size_t)gh * 4;
        int nf = 0, plays = 1;
        uint32_t *blk = 0;
        if (b_gif_scan(r.data, r.len, &nf, &plays) == 0 && nf > 1 && nf <= MAX_GIF_FRAMES && (size_t)nf * pxb <= MAX_GIF_BYTES) {
            size_t tot = (size_t)(nf + 1) * pxb + (size_t)nf * 2;
            if (pg->img_bytes + tot <= MAX_IMG_TOTAL && (blk = ld->mem->alloc(ld->mem->ctx, tot))) {
                uint16_t *dl = (uint16_t *)(blk + (size_t)(nf + 1) * (size_t)gw * (size_t)gh);
                int got = b_gif_decode_all(r.data, r.len, blk, nf, dl);
                if (got >= 2) {
                    out->px = out->frames = blk; out->delay = dl; out->nframes = got; out->plays = plays;
                    out->w = gw; out->h = gh; pg->img_bytes += tot; rc = 0;
                } else { ld->mem->free(ld->mem->ctx, blk); blk = 0; }
            }
        }
        if (!blk) {                                             /* one picture: a still GIF, or an animation that is too big or has bad frames */
            uint32_t *px = ld->mem->alloc(ld->mem->ctx, pxb);
            if (px && b_gif_decode(r.data, r.len, px, gw) == 0) { out->px = px; out->w = gw; out->h = gh; pg->img_bytes += pxb; rc = 0; }
            else if (px) ld->mem->free(ld->mem->ctx, px);
        }
    } else if (r.status == 200 && r.data && ntos_image_info(r.data, r.len, &info) == 0 && info.width > 0 && info.height > 0 &&
        (uint64_t)info.width * (uint64_t)info.height <= MAX_IMG_PIXELS && pg->img_bytes + (size_t)info.width * (size_t)info.height * 4 <= MAX_IMG_TOTAL) {
        size_t pxb = (size_t)info.width * (size_t)info.height * 4;
        uint32_t *px = ld->mem->alloc(ld->mem->ctx, pxb);
        void *work = ld->mem->alloc(ld->mem->ctx, info.work_size ? info.work_size : 1);
        if (px && work && ntos_image_decode(r.data, r.len, px, info.width, work, info.work_size) == 0) {
            out->px = px; out->w = info.width; out->h = info.height;
            pg->img_bytes += pxb;
            rc = 0;
        } else if (px) ld->mem->free(ld->mem->ctx, px);
        if (work) ld->mem->free(ld->mem->ctx, work);
    }
    resp_free(ld->mem, &r);
    return rc;
}

/* The document changed (a script, a toggled <details>): style it again from scratch, lay it out and publish. <link rel=stylesheet> and <img>
 * elements a script added are fetched first (relative to the document's address, which pushState may have changed); ones it took away are dropped. */
int b_page_restyle(struct b_load *ld, struct b_page *pg)
{
    const struct b_mem *m = ld->mem;
    char base[B_URL_MAX];
    strcpy(base, doc_url(pg));
    if (pg->doc->base_href && *pg->doc->base_href) { char t[B_URL_MAX]; if (b_url_resolve(base, pg->doc->base_href, t, sizeof t) == 0) strcpy(base, t); }
    const char *hrefs[B_MAX_SHEETS];
    int nl = b_style_links(pg->doc, hrefs, B_MAX_SHEETS);
    char *ns[B_MAX_SHEETS];
    size_t nsl[B_MAX_SHEETS];
    uint32_t nh[B_MAX_SHEETS];
    uint8_t used[B_MAX_SHEETS];
    char nb[B_MAX_SHEETS][B_URL_MAX];                                    /* the final address of each sheet, in the new order */
    memset(nb, 0, sizeof nb);
    memset(ns, 0, sizeof ns); memset(nsl, 0, sizeof nsl); memset(nh, 0, sizeof nh); memset(used, 0, sizeof used);
    for (int i = 0; i < nl; i++) {
        char u[B_URL_MAX], f2[B_URL_MAX], e[96];
        if (b_url_resolve(base, hrefs[i], u, sizeof u) != 0) continue;
        uint32_t h = fnv(u);
        nh[i] = h;
        int j = 0;
        while (j < pg->nlinks && j < B_MAX_SHEETS && !(pg->sheet_h[j] == h && !used[j])) j++;
        if (j < pg->nlinks && j < B_MAX_SHEETS) { used[j] = 1; ns[i] = pg->sheets[j]; nsl[i] = pg->sheet_len[j]; snprintf(nb[i], sizeof nb[i], "%s", pg->sheet_base[j]); continue; }       /* already have it */
        if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) continue;
        struct b_resp cr;
        if (fetch_follow(ld, pg->url, u, MAX_CSS, &cr, f2, e, sizeof e, 0, 0) < 0) continue;
        if (cr.status == 200 && cr.data) { ns[i] = (char *)cr.data; nsl[i] = cr.len; snprintf(nb[i], sizeof nb[i], "%s", f2); }
        else resp_free(m, &cr);
    }
    char *drop[B_MAX_SHEETS];
    int nd = 0;
    for (int j = 0; j < B_MAX_SHEETS; j++) if (pg->sheets[j] && !used[j]) drop[nd++] = pg->sheets[j];
    const char *ext[B_MAX_SHEETS];
    size_t extn[B_MAX_SHEETS];
    for (int i = 0; i < B_MAX_SHEETS; i++) { pg->sheets[i] = ns[i]; pg->sheet_len[i] = nsl[i]; pg->sheet_h[i] = nh[i]; ext[i] = ns[i]; extn[i] = nsl[i]; }
    pg->nlinks = nl;
    memcpy(pg->sheet_base, nb, sizeof nb);
    snprintf(pg->doc_base, sizeof pg->doc_base, "%s", base);
    style_doc(ld, pg, ext, extn);
    for (int i = 0; i < nd; i++) m->free(m->ctx, drop[i]);
    int rc = b_page_relayout(ld, pg);
    const struct b_node *imgs[B_MAX_IMG];
    int ni = 0, added = 0;
    collect_imgs(pg->doc->root, imgs, &ni, B_MAX_IMG, ld->viewport_w);
    for (int i = 0; i < ni && rc == 0; i++) {
        int tried = 0;
        for (int k = 0; k < pg->ntried && !tried; k++) tried = pg->img_tried[k] == imgs[i];
        if (tried) continue;
        if (pg->ntried >= B_MAX_IMG || pg->nimg >= B_MAX_IMG) break;
        if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) break;
        pg->img_tried[pg->ntried++] = imgs[i];
        char u[B_URL_MAX];
        char sb[B_URL_MAX];
        int dn;
        const char *src = img_src(imgs[i], ld->viewport_w, sb, sizeof sb, &dn);
        if (!src || b_url_resolve(base, src, u, sizeof u) != 0 || !(b_url_is_http(u) || b_url_is_file(u))) continue;
        b_url_strip_fragment(u);
        struct b_pimg pi;
        memset(&pi, 0, sizeof pi);
        pi.node = imgs[i]; pi.dens = dn; pi.uh = fnv(u);
        int dup = -1;
        for (int k = 0; k < pg->nimg; k++) if (pg->imgs[k].uh == pi.uh && (pg->imgs[k].px || pg->imgs[k].svg)) { dup = k; break; }
        if (dup >= 0) { pi.px = pg->imgs[dup].px; pi.sdoc = pg->imgs[dup].sdoc; pi.svg = pg->imgs[dup].svg; pi.w = pg->imgs[dup].w; pi.h = pg->imgs[dup].h; pi.shared = 1; }
        else if (load_image(ld, pg, u, &pi, imgs[i]->tag == B_T_link ? 65536 : MAX_IMG_BYTES) < 0) continue;
        pg->imgs[pg->nimg] = pi;
        __atomic_store_n(&pg->nimg, pg->nimg + 1, __ATOMIC_RELEASE);
        added = 1;
    }
    if (added) {
        int err;
        struct b_layout *L = make_layout(ld, pg, &err);
        if (L) { b_page_ref(pg); ld->publish(ld->user, pg, L, 1); b_page_unref(pg); }
    }
    return rc;
}

/* A page without <link rel=icon>: ask its host for /favicon.ico (64 KB at most, like a linked icon). Once per host per session when the host has none
 * (ld->fav remembers the misses); a host that has one is asked again by each page, as a linked icon would be. Not for file: pages. */
static void fav_fallback(struct b_load *ld, struct b_page *pg)
{
    char o[B_URL_MAX], u[B_URL_MAX];
    if (!ld->fav || !b_url_is_http(pg->url) || origin_of(pg->url, o, sizeof o) || strlen(o) + 13 >= sizeof u) return;
    uint32_t h = fnv(o);
    for (int i = 0; i < ld->fav->n; i++) if (ld->fav->miss[i] == h) return;
    if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) return;
    snprintf(u, sizeof u, "%s/favicon.ico", o);
    struct b_pimg pi;
    memset(&pi, 0, sizeof pi);
    pi.uh = fnv(u);
    if (load_image(ld, pg, u, &pi, 65536) == 0 && pi.px && !pi.sdoc) { pg->fav = pi; __atomic_store_n(&pg->has_fav, 1, __ATOMIC_RELEASE); return; }
    if (pi.px) ld->mem->free(ld->mem->ctx, pi.px);
    if (pi.sdoc) b_doc_free(pi.sdoc);
    if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) return;                 /* cancelled is not a miss */
    if (ld->fav->n < B_FAV_MAX) ld->fav->miss[ld->fav->n++] = h;
    else { memmove(ld->fav->miss, ld->fav->miss + 1, sizeof ld->fav->miss[0] * (B_FAV_MAX - 1)); ld->fav->miss[B_FAV_MAX - 1] = h; }
}

struct b_page *b_page_load(struct b_load *ld, const char *url) { return b_page_load_req(ld, url, 0); }

struct b_page *b_page_load_req(struct b_load *ld, const char *url, const struct b_req *rq)
{
    const struct b_mem *m = ld->mem;
    struct b_resp r;
    char fin[B_URL_MAX];
    ld->err[0] = 0;
    int posted = 0;
    if (fetch_follow(ld, 0, url, MAX_HTML, &r, fin, ld->err, sizeof ld->err, rq, &posted) < 0) return 0;
    struct b_page *pg = m->alloc(m->ctx, sizeof *pg);
    if (!pg) { resp_free(m, &r); strcpy(ld->err, "out of memory"); return 0; }
    memset(pg, 0, sizeof *pg);
    pg->refs = 1; pg->mem = m; pg->status = r.status; pg->posted = posted;
    strcpy(pg->url, fin);

    /* what kind of document is it */
    const uint8_t *body = r.data ? r.data : (const uint8_t *)"";
    size_t blen = r.len;
    char *synth = 0;
    char charset[32] = "";
    const char *cs = strstr(r.ctype, "charset=");
    if (cs) { cs += 8; size_t k = 0; while (cs[k] && cs[k] != ';' && cs[k] != ' ' && k < sizeof charset - 1) { charset[k] = cs[k]; k++; } charset[k] = 0; }
    int html = has_ci(r.ctype, "html") || has_ci(r.ctype, "xml") || !r.ctype[0];
    if (!html && starts_ci(r.ctype, "image/")) {
        size_t n;
        char *s = build(m, "<html><body style=\"margin:0\"><img src=\"", fin, strlen(fin), "\"></body></html>", &n);
        if (s) { synth = s; body = (const uint8_t *)s; blen = n; html = 1; }
    } else if (!html && (starts_ci(r.ctype, "text/") || has_ci(r.ctype, "json") || has_ci(r.ctype, "javascript"))) {
        size_t n;
        char *s = build(m, "<html><body><pre>", (const char *)body, blen, "</pre></body></html>", &n);
        if (s) { synth = s; body = (const uint8_t *)s; blen = n; html = 1; charset[0] = 0; }
    }
    if (!html) {
        snprintf(ld->err, sizeof ld->err, "cannot display content of type %s", r.ctype);
        resp_free(m, &r); b_page_unref(pg);
        return 0;
    }
    pg->doc = b_html_parse(m, body, blen, charset[0] ? charset : 0, 16u << 20);
    if (synth) m->free(m->ctx, synth);
    resp_free(m, &r);
    if (!pg->doc) { strcpy(ld->err, "out of memory"); b_page_unref(pg); return 0; }
    snprintf(pg->title, sizeof pg->title, "%s", pg->doc->title ? pg->doc->title : "");

    /* base for relative references */
    char base[B_URL_MAX];
    strcpy(base, doc_url(pg));
    if (pg->doc->base_href && *pg->doc->base_href) { char t[B_URL_MAX]; if (b_url_resolve(base, pg->doc->base_href, t, sizeof t) == 0) strcpy(base, t); }

    /* stylesheets */
    const char *hrefs[B_MAX_SHEETS];
    int nl = b_style_links(pg->doc, hrefs, B_MAX_SHEETS);
    const char *ext[B_MAX_SHEETS];
    size_t extn[B_MAX_SHEETS];
    memset(ext, 0, sizeof ext);
    for (int i = 0; i < nl; i++) {
        char u[B_URL_MAX], f2[B_URL_MAX], e[96];
        struct b_resp cr;
        if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) { strcpy(ld->err, "cancelled"); b_page_unref(pg); return 0; }
        if (b_url_resolve(base, hrefs[i], u, sizeof u) != 0) continue;
        pg->sheet_h[i] = fnv(u);
        if (fetch_follow(ld, pg->url, u, MAX_CSS, &cr, f2, e, sizeof e, 0, 0) < 0) continue;
        if (cr.status == 200 && cr.data) { pg->sheets[i] = (char *)cr.data; pg->sheet_len[i] = cr.len; ext[i] = pg->sheets[i]; extn[i] = cr.len; snprintf(pg->sheet_base[i], sizeof pg->sheet_base[i], "%s", f2); }
        else resp_free(m, &cr);
    }
    pg->nlinks = nl;
    snprintf(pg->doc_base, sizeof pg->doc_base, "%s", base);
    style_doc(ld, pg, ext, extn);

    /* images wanted */
    const struct b_node *imgs[B_MAX_IMG];
    int ni = 0;
    collect_imgs(pg->doc->root, imgs, &ni, B_MAX_IMG, ld->viewport_w);
    pg->nimg_wanted = ni;
    pg->pick_w = ld->viewport_w;
    for (int i = 0; i < ni; i++) pg->img_tried[pg->ntried++] = imgs[i];

    int err;
    if (ni == 0) fav_fallback(ld, pg);                          /* no images at all: the first layout is the final one, so the icon comes first */
    struct b_layout *L = make_layout(ld, pg, &err);
    if (!L) { strcpy(ld->err, "out of memory"); b_page_unref(pg); return 0; }
    b_page_ref(pg);
    ld->publish(ld->user, pg, L, ni == 0);
    b_page_unref(pg);

    uint64_t last = ld->fetch->now_ms ? ld->fetch->now_ms(ld->fetch->ctx) : 0;
    int dirty = 0, final_sent = 0;
    int has_icon = 0;
    for (int i = 0; i < ni; i++) if (imgs[i]->tag == B_T_link) has_icon = 1;
    if (ni > 0 && !has_icon) { fav_fallback(ld, pg); dirty = pg->has_fav; }      /* with images the layouts that follow carry it */
    uint32_t seen[B_MAX_IMG];
    for (int i = 0; i < ni; i++) {
        if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) break;
        char sb[B_URL_MAX];
        int dn;
        const char *src = img_src(imgs[i], ld->viewport_w, sb, sizeof sb, &dn);
        char u[B_URL_MAX];
        seen[i] = 0;
        if (!src || b_url_resolve(base, src, u, sizeof u) != 0 || !(b_url_is_http(u) || b_url_is_file(u))) continue;
        b_url_strip_fragment(u);
        seen[i] = fnv(u);
        struct b_pimg pi;
        memset(&pi, 0, sizeof pi);
        pi.node = imgs[i]; pi.dens = dn; pi.uh = seen[i];
        int dup = -1;
        for (int k = 0; k < pg->nimg; k++) if (seen[k] == seen[i] && (pg->imgs[k].px || pg->imgs[k].svg)) { dup = k; break; }
        if (dup >= 0) { pi.px = pg->imgs[dup].px; pi.sdoc = pg->imgs[dup].sdoc; pi.svg = pg->imgs[dup].svg; pi.w = pg->imgs[dup].w; pi.h = pg->imgs[dup].h; pi.shared = 1; }
        else if (load_image(ld, pg, u, &pi, imgs[i]->tag == B_T_link ? 65536 : MAX_IMG_BYTES) < 0) continue;
        pg->imgs[pg->nimg] = pi;
        seen[pg->nimg] = seen[i];
        __atomic_store_n(&pg->nimg, pg->nimg + 1, __ATOMIC_RELEASE);
        dirty = 1;
        int lastimg = i == ni - 1;
        uint64_t now = ld->fetch->now_ms ? ld->fetch->now_ms(ld->fetch->ctx) : 0;
        if (!lastimg && ld->fetch->now_ms && now - last < 300) continue;
        last = now;
        L = make_layout(ld, pg, &err);
        if (L) { b_page_ref(pg); ld->publish(ld->user, pg, L, lastimg); b_page_unref(pg); dirty = 0; if (lastimg) final_sent = 1; }
    }
    if (!final_sent && (dirty || ni)) {                     /* final layout (also covers failed last images) */
        L = make_layout(ld, pg, &err);
        if (L) { b_page_ref(pg); ld->publish(ld->user, pg, L, 1); b_page_unref(pg); }
    }
    if (ld->fetch->cancelled && ld->fetch->cancelled(ld->fetch->ctx)) { strcpy(ld->err, "cancelled"); b_page_unref(pg); return 0; }
    return pg;
}

/* ---- anchors ----------------------------------------------------------------------------------------------- */
/* The element a fragment names: id="name" on any element, or <a name="name">; first in document order. */
static const struct b_node *anchor_node(const struct b_node *root, const char *name)
{
    const struct b_node *c = root;
    while (c) {
        if (c->type == B_NODE_ELEMENT) {
            const char *id = b_attr(c, "id"), *nm = c->tag == B_T_a ? b_attr(c, "name") : 0;
            if ((id && !strcmp(id, name)) || (nm && !strcmp(nm, name))) return c;
        }
        if (c->first) { c = c->first; continue; }
        while (c && !c->next) c = c->parent;
        if (!c) break;
        c = c->next;
    }
    return 0;
}

/* Page y of the first box made from `want` (a block or atom of that element, or a text fragment of that text node). */
static int locate(const struct b_box *b, const struct b_node *want, int oy, int depth, int *y)
{
    int ay = oy + b->y;
    if ((b->node == want && b->kind != BK_LINE) || b->tn == want) { *y = ay; return 1; }
    if (depth > 100) return 0;
    int cy = b->kind == BK_LINE ? ay : ay + b->bor[0] + b->pad[0];
    for (const struct b_box *c = b->first; c; c = c->next) if (locate(c, want, cy, depth + 1, y)) return 1;
    return 0;
}

int b_layout_anchor_y(const struct b_layout *L, const char *name, int *page_y)
{
    if (!L->root || !L->root->node || !name || !*name) return 0;
    const struct b_node *top = L->root->node;
    while (top->parent) top = top->parent;
    const struct b_node *t = anchor_node(top, name);
    /* an inline element has no box of its own: scroll to the first thing laid out at or after it, in document order */
    const struct b_node *c = t;
    for (int tries = 0; c && tries < 64; tries++) {
        int y;
        if (locate(L->root, c, 0, 0, &y)) { *page_y = y; return 1; }
        if (c->first) { c = c->first; continue; }
        while (c && !c->next) c = c->parent;
        if (!c) break;
        c = c->next;
    }
    return 0;
}
