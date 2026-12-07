/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../page.h"
#include "../encoding.h"
#include "../jsbridge.h"

extern const char *bt_fixdir;

/* ---- an in-memory web site ---- */
struct site_ent { const char *url, *ctype, *enc, *loc; int status; const uint8_t *body; size_t len; };
static struct site_ent site[24];
static int nsite;
static int calls, cancel_after;
static char fetched[32][160];
static int nfetched;
static char fetched_cookie[32][200];                /* the Cookie header each request carried */
static char fetched_req[32][220];                      /* "GET" or "POST <ctype> <body>" for each request */
static const char *set_cookie_url, *set_cookie_val;    /* the response for this URL carries this Set-Cookie */

static void add(const char *url, int status, const char *ctype, const char *enc, const char *loc, const void *body, size_t len)
{
    struct site_ent e = { url, ctype, enc, loc, status, body, len };
    site[nsite++] = e;
}
static void adds(const char *url, int status, const char *ctype, const char *body) { add(url, status, ctype, 0, 0, body, strlen(body)); }

static int s_get(void *ctx, const char *url, size_t max, struct b_resp *r)
{
    (void)ctx;
    calls++;
    if (nfetched < 32) {
        if (r->req_post) snprintf(fetched_req[nfetched], sizeof fetched_req[0], "POST %s %.*s", r->req_ctype ? r->req_ctype : "-", (int)r->req_len, (const char *)r->req_body);
        else strcpy(fetched_req[nfetched], "GET");
    }
    if (nfetched < 32) { snprintf(fetched_cookie[nfetched], sizeof fetched_cookie[0], "%s", r->req_cookie); snprintf(fetched[nfetched++], sizeof fetched[0], "%s", url); }
    if (set_cookie_url && !strcmp(url, set_cookie_url)) { snprintf(r->set_cookie[0], sizeof r->set_cookie[0], "%s", set_cookie_val); r->nset = 1; }
    for (int i = 0; i < nsite; i++) {
        if (strcmp(site[i].url, url)) continue;
        if (!site[i].ctype) { snprintf(r->err, sizeof r->err, "connection refused"); return -1; }
        if (max && site[i].len > max) { snprintf(r->err, sizeof r->err, "response too large"); return -1; }       /* like the real fetcher */
        r->status = site[i].status;
        snprintf(r->ctype, sizeof r->ctype, "%s", site[i].ctype);
        if (site[i].enc) snprintf(r->encoding, sizeof r->encoding, "%s", site[i].enc);
        if (site[i].loc) snprintf(r->location, sizeof r->location, "%s", site[i].loc);
        r->data = malloc(site[i].len + 1);
        memcpy(r->data, site[i].body, site[i].len);
        r->data[site[i].len] = 0;
        r->len = site[i].len;
        return 0;
    }
    r->status = 404;
    snprintf(r->ctype, sizeof r->ctype, "text/html");
    r->data = malloc(16);
    strcpy((char *)r->data, "<p>not found");
    r->len = strlen((char *)r->data);
    return 0;
}
static int s_cancelled(void *ctx) { (void)ctx; return cancel_after && calls >= cancel_after; }
static uint64_t clock_ms;
static uint64_t s_now(void *ctx) { (void)ctx; return clock_ms += 400; }
static const struct b_fetcher fetcher = { 0, s_get, s_cancelled, s_now, 0 };

/* ---- publish sink ---- */
static int npub, last_final, first_final;
static int imgs_at_pub[16];
static struct b_layout *last_lay;
static void pub(void *u, struct b_page *pg, struct b_layout *lay, int final)
{
    (void)u;
    if (npub < 16) imgs_at_pub[npub] = __atomic_load_n(&pg->nimg, __ATOMIC_ACQUIRE);
    if (!npub) first_final = final;
    npub++; last_final = final;
    if (last_lay) { b_layout_free(last_lay); free(last_lay); }
    last_lay = lay;
}

static const struct b_box *find_id(const struct b_box *b, const char *id)
{
    if (b->node && b->kind == BK_BLOCK) { const char *v = b_attr(b->node, "id"); if (v && !strcmp(v, id)) return b; }
    for (const struct b_box *c = b->first; c; c = c->next) { const struct b_box *r = find_id(c, id); if (r) return r; }
    return 0;
}

static const struct b_box *find_img(const struct b_box *b, const char *id)
{
    if (b->kind == BK_IMG && b->node) { const char *v = b_attr(b->node, "id"); if (v && !strcmp(v, id)) return b; }
    for (const struct b_box *c = b->first; c; c = c->next) { const struct b_box *r = find_img(c, id); if (r) return r; }
    return 0;
}

static uint8_t *slurp(const char *name, size_t *n)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", bt_fixdir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { *n = 0; return 0; }
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)l + 1);
    *n = fread(b, 1, (size_t)l, f);
    fclose(f);
    return b;
}

/* gzip with one stored block */
static uint8_t *gz_stored(const char *s, size_t *n)
{
    size_t l = strlen(s);
    uint8_t *o = malloc(l + 32);
    size_t k = 0;
    static const uint8_t h[10] = { 0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3 };
    memcpy(o, h, 10); k = 10;
    o[k++] = 1; o[k++] = (uint8_t)l; o[k++] = (uint8_t)(l >> 8); o[k++] = (uint8_t)~l; o[k++] = (uint8_t)(~l >> 8);
    memcpy(o + k, s, l); k += l;
    uint32_t c = b_crc32(0, (const uint8_t *)s, l);
    for (int i = 0; i < 4; i++) o[k++] = (uint8_t)(c >> (8 * i));
    for (int i = 0; i < 4; i++) o[k++] = (uint8_t)(l >> (8 * i));
    *n = k;
    return o;
}

static struct b_load mkload(void)
{
    struct b_load ld;
    memset(&ld, 0, sizeof ld);
    ld.mem = &bt_mem; ld.fetch = &fetcher; ld.viewport_w = 400; ld.viewport_h = 300; ld.publish = pub;
    return ld;
}

static void reset(void)
{
    set_cookie_url = 0;
    nsite = 0; calls = 0; cancel_after = 0; nfetched = 0; npub = 0; last_final = 0; first_final = 0; clock_ms = 0;
    if (last_lay) { b_layout_free(last_lay); free(last_lay); last_lay = 0; }
}

void test_page(void)
{
    size_t pn, gn;
    uint8_t *png = slurp("tiny.png", &pn);
    CHECK(png != 0);
    if (!png) return;
    struct b_load ld = mkload();
    struct b_page *pg;

    /* a full page: gzip HTML, base href, two stylesheets (one missing), images (one duplicated, one broken), redirect */
    reset();
    uint8_t *gz = gz_stored("<html><head><title> Test  Page </title><base href=\"/dir/\">"
                            "<link rel=stylesheet href=s.css><link rel=stylesheet href=gone.css></head>"
                            "<body><h1 id=top>Hi</h1><p>text <a href=x>link</a></p>"
                            "<img id=a src=pic.png><img id=b src=pic.png><img id=c src=broken.png alt=oops><img id=d src=pic.png width=40></body></html>", &gn);
    add("http://t/old", 301, "text/html", 0, "/dir/", "", 0);
    add("http://t/dir/", 200, "text/html; charset=utf-8", "gzip", 0, gz, gn);
    adds("http://t/dir/s.css", 200, "text/css", "h1{color:rgb(255,0,0);margin:0} img{display:block}");
    add("http://t/dir/pic.png", 200, "image/png", 0, 0, png, pn);
    adds("http://t/dir/broken.png", 200, "image/png", "not an image");
    pg = b_page_load(&ld, "http://t/old");
    CHECK(pg != 0);
    if (pg) {
        CHECK_STR(pg->url, "http://t/dir/");
        CHECK_STR(pg->title, "Test  Page");
        CHECK(pg->status == 200 && pg->doc->base_href != 0);
        CHECK(pg->nimg == 3 && pg->nimg_wanted == 4);                  /* broken.png failed, pic.png shared */
        CHECK(pg->imgs[0].w == 2 && pg->imgs[0].h == 2 && pg->imgs[0].px && pg->imgs[0].px[0] == 0xFFC81E1Eu);
        CHECK(pg->imgs[1].shared && pg->imgs[1].px == pg->imgs[0].px);
        int pic_fetches = 0;
        for (int i = 0; i < nfetched; i++) if (strstr(fetched[i], "pic.png")) pic_fetches++;
        CHECK(pic_fetches == 1);                                        /* same URL fetched once */
        CHECK(npub >= 2 && !first_final && last_final);
        CHECK(imgs_at_pub[0] == 0 && imgs_at_pub[npub - 1] == 3);
        CHECK(last_lay && last_lay->root);
        if (last_lay) {
            const struct b_box *a = find_img(last_lay->root, "a"), *d = find_img(last_lay->root, "d");
            CHECK(a && a->w == 2 && a->h == 2);
            CHECK(d && d->w == 40 && d->h == 40);
            CHECK(!find_img(last_lay->root, "c"));                     /* failed image: alt text instead of a box */
            int y;
            CHECK(b_layout_anchor_y(last_lay, "top", &y) && y >= 0 && !b_layout_anchor_y(last_lay, "nope", &y));
        }
        const struct b_pimg *pi = b_page_image(pg, pg->imgs[2].node);
        CHECK(pi == &pg->imgs[2]);
        int pub_before = npub;
        ld.viewport_w = 200;
        CHECK(b_page_relayout(&ld, pg) == 0 && npub == pub_before + 1 && last_final && last_lay->viewport_w == 200);
        b_page_unref(pg);
    }

    /* SVG files: an <img> and a CSS background-image take the vector document, sized by width/height or the viewBox */
    reset();
    ld = mkload();
    adds("http://t/v/", 200, "text/html", "<html><head><style>.bg{width:50px;height:20px;background:url(bg.svg) no-repeat}</style></head><body>"
         "<img id=a src=ic.svg><img id=b src=ic.svg width=40><div class=bg id=c></div></body></html>");
    adds("http://t/v/ic.svg", 200, "image/svg+xml", "<?xml version=\"1.0\"?><!-- x --><svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 12\"><rect width=\"24\" height=\"12\"/></svg>");
    adds("http://t/v/bg.svg", 200, "image/svg+xml", "<svg width=\"30\" height=\"10\"><circle cx=\"5\" cy=\"5\" r=\"5\"/></svg>");
    pg = b_page_load(&ld, "http://t/v/");
    CHECK(pg != 0);
    if (pg) {
        CHECK(pg->nimg == 3 && pg->imgs[0].svg && !pg->imgs[0].px && pg->imgs[0].w == 24 && pg->imgs[0].h == 12);
        CHECK(pg->imgs[1].shared && pg->imgs[1].svg == pg->imgs[0].svg);                 /* the same file is fetched and parsed once */
        CHECK(pg->imgs[2].svg && pg->imgs[2].w == 30 && pg->imgs[2].h == 10);          /* width/height attributes give the size */
        if (last_lay) {
            const struct b_box *a = find_img(last_lay->root, "a"), *b = find_img(last_lay->root, "b");
            CHECK(a && a->w == 24 && a->h == 12);
            CHECK(b && b->w == 40 && b->h == 20);                                       /* ratio from the viewBox */
        }
        const struct b_node *c = pg->imgs[2].node;
        CHECK(c && b_page_image(pg, c) == &pg->imgs[2]);
        b_page_unref(pg);
    }

    /* favicon: the first <link rel=icon> is loaded as an image (an .ico holding a PNG works); apple-touch icons and later icons are not fetched */
    reset();
    ld = mkload();
    {
        static uint8_t ico[4096];
        memset(ico, 0, sizeof ico);
        ico[2] = 1; ico[4] = 1;                                                    /* ICONDIR: type 1, one image */
        ico[6 + 8] = (uint8_t)(pn & 255); ico[6 + 9] = (uint8_t)(pn >> 8);         /* bytes in the image */
        ico[6 + 12] = 22;                                                          /* its offset */
        CHECK(22 + pn <= sizeof ico);
        memcpy(ico + 22, png, pn);
        adds("http://t/f/", 200, "text/html", "<html><head><link rel=\"apple-touch-icon\" href=a.png><link rel=\"shortcut icon\" href=fav.ico><link rel=icon href=second.png></head><body>x</body></html>");
        add("http://t/f/fav.ico", 200, "image/x-icon", 0, 0, ico, 22 + pn);
        pg = b_page_load(&ld, "http://t/f/");
        CHECK(pg != 0);
        if (pg) {
            CHECK(pg->nimg == 1 && pg->imgs[0].node && pg->imgs[0].node->tag == B_T_link && pg->imgs[0].px && pg->imgs[0].w > 0);
            int extra = 0;
            for (int i = 0; i < nfetched; i++) if (strstr(fetched[i], "a.png") || strstr(fetched[i], "second.png")) extra++;
            CHECK(extra == 0);
            b_page_unref(pg);
        }
        /* an icon over 64 KB is not loaded */
        static uint8_t bigico[70000];
        memset(bigico, 0, sizeof bigico);
        reset();
        ld = mkload();
        adds("http://t/g/", 200, "text/html", "<html><head><link rel=icon href=big.png></head><body>x</body></html>");
        add("http://t/g/big.png", 200, "image/png", 0, 0, bigico, sizeof bigico);
        pg = b_page_load(&ld, "http://t/g/");
        CHECK(pg != 0);
        if (pg) { CHECK(pg->nimg == 0); b_page_unref(pg); }

        /* no <link rel=icon>: the host's /favicon.ico, once per host when it has none, 64 KB at most, only when the caller keeps a cache */
        static struct b_favcache fc;
        int n1;
        memset(&fc, 0, sizeof fc);
        reset();
        ld = mkload(); ld.fav = &fc;
        adds("http://t/h1/", 200, "text/html", "<html><body>no link</body></html>");
        add("http://t/favicon.ico", 200, "image/x-icon", 0, 0, ico, 22 + pn);
        pg = b_page_load(&ld, "http://t/h1/");
        CHECK(pg && pg->has_fav && pg->fav.px && pg->fav.w > 0 && pg->nimg == 0 && fc.n == 0);
        if (pg) b_page_unref(pg);
        reset();
        ld = mkload(); ld.fav = &fc;
        adds("http://u/h2/", 200, "text/html", "<html><body>x</body></html>");
        adds("http://u/h3/", 200, "text/html", "<html><body>y</body></html>");
        pg = b_page_load(&ld, "http://u/h2/");                                       /* the host has no icon: asked, remembered */
        CHECK(pg && !pg->has_fav && fc.n == 1);
        if (pg) b_page_unref(pg);
        n1 = 0; for (int i = 0; i < nfetched; i++) if (strstr(fetched[i], "http://u/favicon.ico")) n1++;
        CHECK(n1 == 1);
        pg = b_page_load(&ld, "http://u/h3/");                                       /* a second page of the host: not asked again */
        CHECK(pg && !pg->has_fav && fc.n == 1);
        if (pg) b_page_unref(pg);
        n1 = 0; for (int i = 0; i < nfetched; i++) if (strstr(fetched[i], "http://u/favicon.ico")) n1++;
        CHECK(n1 == 1);
        reset();                                                                      /* over 64 KB: a miss, not shown */
        ld = mkload(); ld.fav = &fc;
        adds("http://v/h/", 200, "text/html", "<html><body>x</body></html>");
        add("http://v/favicon.ico", 200, "image/png", 0, 0, bigico, sizeof bigico);
        pg = b_page_load(&ld, "http://v/h/");
        CHECK(pg && !pg->has_fav && fc.n == 2);
        if (pg) b_page_unref(pg);
        reset();                                                                      /* a linked icon: no fallback; no cache: no fallback */
        ld = mkload(); ld.fav = &fc;
        adds("http://w/h/", 200, "text/html", "<html><head><link rel=icon href=i.ico></head><body>x</body></html>");
        add("http://w/h/i.ico", 200, "image/x-icon", 0, 0, ico, 22 + pn);
        pg = b_page_load(&ld, "http://w/h/");
        CHECK(pg && !pg->has_fav && pg->nimg == 1);
        if (pg) b_page_unref(pg);
        n1 = 0; for (int i = 0; i < nfetched; i++) if (strstr(fetched[i], "favicon.ico")) n1++;
        CHECK(n1 == 0);
        reset();
        ld = mkload();
        adds("http://x/h/", 200, "text/html", "<html><body>x</body></html>");
        add("http://x/favicon.ico", 200, "image/x-icon", 0, 0, ico, 22 + pn);
        pg = b_page_load(&ld, "http://x/h/");
        CHECK(pg && !pg->has_fav);
        if (pg) b_page_unref(pg);
        n1 = 0; for (int i = 0; i < nfetched; i++) if (strstr(fetched[i], "favicon.ico")) n1++;
        CHECK(n1 == 0);
    }

    /* an SVG used as an image fetches nothing it names: <image>, <use href=file>, url(file) fills, @import, <link>, <script src> */
    reset();
    ld = mkload();
    adds("http://t/s/", 200, "text/html", "<html><body><img id=a src=evil.svg width=20 height=20></body></html>");
    adds("http://t/s/evil.svg", 200, "image/svg+xml",
         "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 10 10\"><style>@import url(http://t/s/imp.css); rect{fill:url(http://t/s/g.svg#g)}</style>"
         "<link rel=stylesheet href=\"http://t/s/l.css\"><script src=\"http://t/s/x.js\"></script>"
         "<image href=\"http://t/s/ext.png\" width=\"10\" height=\"10\"/><use href=\"http://t/s/other.svg#a\"/><use href=\"other.svg#a\"/>"
         "<rect width=\"10\" height=\"10\" fill=\"url(http://t/s/g.svg#g)\"/><rect width=\"5\" height=\"5\" style=\"fill:url(other.svg#q)\"/>"
         "<svg><image href=\"nested.svg\"/></svg></svg>");
    pg = b_page_load(&ld, "http://t/s/");
    CHECK(pg && pg->nimg == 1 && pg->imgs[0].svg);
    int extra = 0;
    for (int i = 0; i < nfetched; i++) if (strcmp(fetched[i], "http://t/s/") && strcmp(fetched[i], "http://t/s/evil.svg")) extra++;
    CHECK(extra == 0);                                                          /* only the page and the image itself */
    if (pg) b_page_unref(pg);
    /* an SVG that is too big or has too many elements is not drawn (and nothing breaks) */
    reset();
    ld = mkload();
    adds("http://t/s/", 200, "text/html", "<html><body><img src=huge.svg></body></html>");
    static char many[200000];
    size_t mk = (size_t)snprintf(many, sizeof many, "<svg viewBox=\"0 0 10 10\">");
    for (int i = 0; i < 25000 && mk + 20 < sizeof many; i++) mk += (size_t)snprintf(many + mk, sizeof many - mk, "<g/>");
    snprintf(many + mk, sizeof many - mk, "</svg>");
    adds("http://t/s/many.svg", 200, "image/svg+xml", many);
    static char huge[600 * 1024];
    memset(huge, ' ', sizeof huge - 1);
    { const char *h0 = "<svg viewBox=\"0 0 10 10\"><rect width=\"5\" height=\"5\"/></svg>"; memcpy(huge, h0, strlen(h0)); }
    huge[sizeof huge - 1] = 0;
    adds("http://t/s/huge.svg", 200, "image/svg+xml", huge);
    pg = b_page_load(&ld, "http://t/s/");
    CHECK(pg && pg->nimg == 0);                                                 /* 600 KB: over the 512 KB cap */
    if (pg) b_page_unref(pg);
    reset();
    ld = mkload();
    adds("http://t/s/", 200, "text/html", "<html><body><img src=many.svg></body></html>");
    adds("http://t/s/many.svg", 200, "image/svg+xml", many);
    pg = b_page_load(&ld, "http://t/s/");
    CHECK(pg != 0);                                                             /* 25000 elements: capped by the parser or refused, never a hang */
    if (pg) b_page_unref(pg);

    /* url() in CSS resolves against the CSS's own address: a <link>ed sheet in /css/, <style> and style="" against the document (after <base>) */
    reset();
    ld = mkload();
    adds("http://t/doc/p.html", 200, "text/html", "<html><head><link rel=stylesheet href=/css/x.css><style>.i{background:url(i.png)}</style></head>"
         "<body><div class=a id=a>a</div><div class=i id=i>i</div><div id=s style=\"background-image:url(s.png)\">s</div></body></html>");
    adds("http://t/css/x.css", 200, "text/css", ".a{background:url(\"../img/y.png\") no-repeat} .b{background:url(/abs/z.png)}");
    pg = b_page_load(&ld, "http://t/doc/p.html");
    int hy = 0, hi = 0, hs = 0, hwrong = 0;
    for (int i = 0; i < nfetched; i++) {
        if (!strcmp(fetched[i], "http://t/img/y.png")) hy = 1;
        else if (!strcmp(fetched[i], "http://t/doc/i.png")) hi = 1;
        else if (!strcmp(fetched[i], "http://t/doc/s.png")) hs = 1;
        else if (strstr(fetched[i], ".png")) hwrong = 1;
    }
    CHECK(hy && hi && hs && !hwrong);
    if (pg) b_page_unref(pg);

    /* 404 still displays; transport failure, unsupported type and bad URL fail with a message */
    reset();
    ld = mkload();
    pg = b_page_load(&ld, "http://t/missing");
    CHECK(pg && pg->status == 404 && last_final);
    b_page_unref(pg);
    add("http://t/down", 0, 0, 0, 0, "", 0);
    pg = b_page_load(&ld, "http://t/down");
    CHECK(!pg && !strcmp(ld.err, "connection refused"));
    adds("http://t/pdf", 200, "application/pdf", "%PDF");
    pg = b_page_load(&ld, "http://t/pdf");
    CHECK(!pg && strstr(ld.err, "application/pdf"));
    pg = b_page_load(&ld, "ftp://t/x");
    CHECK(!pg && strstr(ld.err, "scheme"));
    add("http://t/loop", 302, "text/html", 0, "/loop", "", 0);
    pg = b_page_load(&ld, "http://t/loop");
    CHECK(!pg && strstr(ld.err, "redirects"));
    add("http://t/badgz", 200, "text/html", "gzip", 0, "garbagegarbagegarbage", 21);
    pg = b_page_load(&ld, "http://t/badgz");
    CHECK(!pg && strstr(ld.err, "compressed"));

    /* plain text and direct images become documents */
    reset();
    ld = mkload();
    adds("http://t/a.txt", 200, "text/plain; charset=utf-8", "a < b & c\nline2");
    pg = b_page_load(&ld, "http://t/a.txt");
    CHECK(pg != 0);
    if (pg) {
        char buf[64];
        b_text_content(pg->doc->body, buf, sizeof buf);
        CHECK(!strncmp(buf, "a < b & c", 9));
        b_page_unref(pg);
    }
    add("http://t/pic", 200, "image/png", 0, 0, png, pn);
    pg = b_page_load(&ld, "http://t/pic");
    CHECK(pg && pg->nimg == 1 && last_lay && find_img(last_lay->root, "") == 0);
    b_page_unref(pg);

    /* deflate-encoded document, deflate = zlib wrapped */
    {
        size_t zn;
        uint8_t *zz = slurp("hello.l6.zz", &zn);
        reset();
        ld = mkload();
        add("http://t/z", 200, "text/plain", "deflate", 0, zz, zn);
        pg = b_page_load(&ld, "http://t/z");
        char buf[64];
        CHECK(pg != 0);
        if (pg) { b_text_content(pg->doc->body, buf, sizeof buf); CHECK_STR(buf, "hello, world"); b_page_unref(pg); }
        free(zz);
    }

    /* cancellation stops the load without a page, and nothing leaks (ASan checks the frees) */
    reset();
    ld = mkload();
    add("http://t/", 200, "text/html", 0, 0, "<img src=a.png><img src=b.png><img src=c.png>", 45);
    add("http://t/a.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/b.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/c.png", 200, "image/png", 0, 0, png, pn);
    cancel_after = 3;
    pg = b_page_load(&ld, "http://t/");
    CHECK(!pg && !strcmp(ld.err, "cancelled"));
    cancel_after = 0; calls = 0; npub = 0; nfetched = 0;
    pg = b_page_load(&ld, "http://t/");
    CHECK(pg && pg->nimg == 3 && last_final);
    b_page_unref(pg);

    /* form submissions: POST with a body, 303/302 become GET, 307 repeats the POST, a plain 200 stays a POST result */
    {
        static const char BODY[] = "u=ann&p=s%26cret";
        struct b_req rq = { 1, BODY, sizeof BODY - 1, "application/x-www-form-urlencoded" };
        reset();
        ld = mkload();
        add("http://t/login", 303, "text/html", 0, "/home", "", 0);
        adds("http://t/home", 200, "text/html", "<p>welcome</p>");
        pg = b_page_load_req(&ld, "http://t/login", &rq);
        CHECK(pg && nfetched == 2 && !strcmp(fetched_req[0], "POST application/x-www-form-urlencoded u=ann&p=s%26cret") && !strcmp(fetched_req[1], "GET"));
        CHECK(pg && !pg->posted && !strcmp(pg->url, "http://t/home"));
        if (pg) b_page_unref(pg);
        reset();
        ld = mkload();
        adds("http://t/result", 200, "text/html", "<p>posted</p>");
        pg = b_page_load_req(&ld, "http://t/result", &rq);
        CHECK(pg && pg->posted && nfetched == 1);
        if (pg) b_page_unref(pg);
        pg = b_page_load(&ld, "http://t/result");                       /* a plain load is not a POST result */
        CHECK(pg && !pg->posted && !strcmp(fetched_req[nfetched - 1], "GET"));
        if (pg) b_page_unref(pg);
        reset();
        ld = mkload();
        add("http://t/api", 307, "text/html", 0, "/api2", "", 0);
        adds("http://t/api2", 200, "text/html", "<p>ok</p>");
        pg = b_page_load_req(&ld, "http://t/api", &rq);
        CHECK(pg && pg->posted && nfetched == 2 && !strcmp(fetched_req[1], "POST application/x-www-form-urlencoded u=ann&p=s%26cret"));
        if (pg) b_page_unref(pg);
        reset();
        ld = mkload();
        add("http://t/old", 302, "text/html", 0, "http://t/new", "", 0);
        adds("http://t/new", 200, "text/html", "<p>new</p>");
        pg = b_page_load_req(&ld, "http://t/old", &rq);
        CHECK(pg && !pg->posted && nfetched == 2 && !strcmp(fetched_req[1], "GET"));
        if (pg) b_page_unref(pg);
    }

    /* @media re-evaluated on resize: styles are redone only when the width crosses a breakpoint */
    reset();
    ld = mkload();
    ld.viewport_w = 500;
    adds("http://t/m", 200, "text/html", "<body style=margin:0><link rel=stylesheet href=m.css><p id=a>x</p>"
         "<style>@media (min-width: 700px) { #a { padding-left: 90px } }</style>");
    adds("http://t/m.css", 200, "text/css", "#a{margin:0 0 0 5px} @media (max-width:300px){#a{margin-left:50px}}");
    pg = b_page_load(&ld, "http://t/m");
    CHECK(pg != 0 && last_lay != 0);
    if (pg && last_lay) {
        const struct b_box *pa;
        pa = find_id(last_lay->root, "a");
        CHECK(pa && pa->x == 5 && pa->pad[3] == 0);
        ld.viewport_w = 600;                                            /* no breakpoint crossed: no restyle */
        int vw0 = pg->st.viewport_w;
        CHECK(b_page_relayout(&ld, pg) == 0 && pg->st.viewport_w == vw0 && last_lay->viewport_w == 600);
        ld.viewport_w = 250;                                            /* crosses max-width:300px */
        CHECK(b_page_relayout(&ld, pg) == 0 && pg->st.viewport_w == 250);
        pa = find_id(last_lay->root, "a");
        CHECK(pa && pa->x == 50);
        ld.viewport_w = 800;                                            /* back over 300 and over min-width:700px */
        CHECK(b_page_relayout(&ld, pg) == 0);
        pa = find_id(last_lay->root, "a");
        CHECK(pa && pa->x == 5 && pa->pad[3] == 90);
        ld.viewport_w = 500;
        CHECK(b_page_relayout(&ld, pg) == 0);
        pa = find_id(last_lay->root, "a");
        CHECK(pa && pa->x == 5 && pa->pad[3] == 0);
    }
    if (pg) b_page_unref(pg);

    /* <details>/<summary>: closed hides the body, toggling by the summary's node id opens and closes it */
    reset();
    ld = mkload();
    adds("http://t/d", 200, "text/html", "<body style=margin:0><details><summary id=s>Sum</summary><p id=p>Body</p></details>"
         "<details open><summary id=s2>Two</summary><p id=p2>Body2</p></details>");
    pg = b_page_load(&ld, "http://t/d");
    CHECK(pg != 0 && last_lay != 0);
    if (pg && last_lay) {
        const struct b_box *bs = find_id(last_lay->root, "s");
        CHECK(bs && !find_id(last_lay->root, "p") && find_id(last_lay->root, "p2"));
        int h1 = last_lay->root->h;
        CHECK(b_page_toggle_details(&ld, pg, bs->node->id) == 1);
        CHECK(find_id(last_lay->root, "p") && last_lay->root->h > h1);
        const struct b_box *bp = find_id(last_lay->root, "p");
        CHECK(bp && b_page_toggle_details(&ld, pg, bp->node->id) == 0);       /* not a summary */
        const struct b_box *b2 = find_id(last_lay->root, "s2");
        CHECK(b2 && b_page_toggle_details(&ld, pg, b2->node->id) == 1 && !find_id(last_lay->root, "p2") && find_id(last_lay->root, "p"));
        bs = find_id(last_lay->root, "s");
        CHECK(bs && b_page_toggle_details(&ld, pg, bs->node->id) == 1 && !find_id(last_lay->root, "p"));
    }
    if (pg) b_page_unref(pg);

    /* fragment anchors: any id, <a name>, inline targets resolve to the first box at or after them */
    reset();
    ld = mkload();
    adds("http://t/anc", 200, "text/html", "<body style=margin:0><p style=margin:0>top</p><div style=height:300px></div>"
         "<p style=margin:0>x <a name=n1></a><span id=n2>target</span> y</p><h2 id=blk style=margin:0>h</h2>"
         "<p id=last style=margin:0>end <b id=bold>bb</b></p></body>");
    pg = b_page_load(&ld, "http://t/anc");
    CHECK(pg != 0 && last_lay != 0);
    if (pg && last_lay) {
        int y1 = -1, y2 = -1, yb = -1, yl = -1, yg = -1, yz = -1;
        CHECK(b_layout_anchor_y(last_lay, "n1", &y1) && b_layout_anchor_y(last_lay, "n2", &y2) && b_layout_anchor_y(last_lay, "blk", &yb));
        CHECK(b_layout_anchor_y(last_lay, "last", &yl) && b_layout_anchor_y(last_lay, "bold", &yg));
        CHECK(y1 >= 300 && y1 == y2 && yb > y2 && yl > yb && yg >= yl);
        CHECK(!b_layout_anchor_y(last_lay, "missing", &yz) && !b_layout_anchor_y(last_lay, "", &yz));
    }
    if (pg) b_page_unref(pg);

    /* file: pages load file: images and sheets; web pages cannot reach local files, not even through a redirect */
    reset();
    ld = mkload();
    adds("file:///disk/d/p.html", 200, "text/html", "<link rel=stylesheet href=s.css><p>local</p><img src=pic.png>");
    adds("file:///disk/d/s.css", 200, "text/css", "p{margin:0}");
    add("file:///disk/d/pic.png", 200, "image/png", 0, 0, png, pn);
    pg = b_page_load(&ld, "file:///disk/d/p.html");
    CHECK(pg && pg->nimg == 1 && !strcmp(pg->url, "file:///disk/d/p.html"));
    CHECK(pg && pg->sheets[0] != 0);
    if (pg) b_page_unref(pg);
    /* srcset and <picture>: viewport 400; a 2x file is shown at half size; an avif source is skipped for the next source or the <img> */
    reset();
    ld = mkload();
    adds("http://t/", 200, "text/html", "<img id=a src=a1.png srcset=\"a1.png 1x, a2.png 2x\"><img id=b srcset=\"b2.png 2x\">"
         "<picture><source type=image/avif srcset=p.avif><source media=\"(min-width:900px)\" srcset=wide.png><source srcset=\"p2.png 2x\"><img id=c src=pfall.png></picture>"
         "<picture><source type=image/avif srcset=q.avif><img id=d src=qfall.png></picture>");
    add("http://t/a1.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/b2.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/p2.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/qfall.png", 200, "image/png", 0, 0, png, pn);
    pg = b_page_load(&ld, "http://t/");
    int f_a1 = 0, f_a2 = 0, f_b2 = 0, f_p2 = 0, f_pf = 0, f_q = 0, f_w = 0, f_wide = 0;
    for (int i = 0; i < nfetched; i++) {
        f_a1 += strstr(fetched[i], "a1.png") != 0; f_a2 += strstr(fetched[i], "a2.png") != 0; f_b2 += strstr(fetched[i], "b2.png") != 0;
        f_p2 += strstr(fetched[i], "p2.png") != 0; f_pf += strstr(fetched[i], "pfall.png") != 0; f_q += strstr(fetched[i], "qfall.png") != 0;
        f_w += strstr(fetched[i], ".webp") != 0 || strstr(fetched[i], ".avif") != 0; f_wide += strstr(fetched[i], "wide.png") != 0;
    }
    CHECK(f_a1 == 1 && f_a2 == 0 && f_b2 == 1 && f_p2 == 1 && f_pf == 0 && f_q == 1 && f_w == 0 && f_wide == 0);
    CHECK(pg && pg->nimg == 4 && pg->imgs[0].dens == 64 && pg->imgs[1].dens == 128 && pg->imgs[2].dens == 128 && pg->imgs[3].dens == 64 && pg->imgs[0].w == 2);
    if (pg) b_page_unref(pg);
    /* WebP: a lossless file decodes into the page like a PNG; one the decoder cannot read (bad data) is an image that failed */
    {
        extern const char *bt_testdir;
        char path[640];
        snprintf(path, sizeof path, "%s/../../host/testdata/webp/ll_alpha.webp", bt_testdir ? bt_testdir : ".");
        FILE *wf = fopen(path, "rb");
        uint8_t wb[2048];
        size_t wn = wf ? fread(wb, 1, sizeof wb, wf) : 0;
        if (wf) fclose(wf);
        CHECK(wn > 100 && wn < sizeof wb);
        reset();
        ld = mkload();
        adds("http://t/", 200, "text/html", "<img id=a src=a.webp><img id=b src=b.webp><picture><source type=image/webp srcset=c.webp><img src=nofall.png></picture>");
        add("http://t/c.webp", 200, "image/webp", 0, 0, wb, wn);
        add("http://t/a.webp", 200, "image/webp", 0, 0, wb, wn);
        adds("http://t/b.webp", 200, "image/webp", "RIFF....WEBPVP8L garbage garbage");
        pg = b_page_load(&ld, "http://t/");
        int f_nf = 0, f_c = 0;
        for (int i = 0; i < nfetched; i++) { f_nf += strstr(fetched[i], "nofall") != 0; f_c += strstr(fetched[i], "c.webp") != 0; }
        CHECK(f_nf == 0 && f_c == 1);                                              /* a webp source is taken now */
        CHECK(pg && pg->nimg == 2 && pg->imgs[0].w == 40 && pg->imgs[0].h == 40 && pg->imgs[0].px && (pg->imgs[0].px[0] >> 24) == 0);
        if (pg) b_page_unref(pg);
    }
    /* animated GIF: kept as frames with delays and a loop count; only images that were painted advance; 2 plays then it rests on the last frame;
     * above 8 MB of frames only the first one is kept */
    {
        static const uint8_t ag[] = { 0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x02, 0x00, 0x02, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x21, 0xFF, 0x0B, 0x4E, 0x45, 0x54, 0x53, 0x43, 0x41, 0x50, 0x45, 0x32, 0x2E, 0x30, 0x03, 0x01, 0x01, 0x00, 0x00, 0x21, 0xF9, 0x04, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00, 0x02, 0x03, 0x4C, 0x98, 0x14, 0x00, 0x21, 0xF9, 0x04, 0x00, 0x1E, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00, 0x02, 0x03, 0x94, 0x28, 0x15, 0x00, 0x3B };
        uint8_t big[sizeof ag];
        memcpy(big, ag, sizeof ag);
        big[6] = 0xDC; big[7] = 0x05; big[8] = 0xDC; big[9] = 0x05;               /* a 1500 x 1500 canvas: two frames are 18 MB */
        reset();
        ld = mkload();
        adds("http://t/", 200, "text/html", "<img id=a src=a.gif><img id=b src=a.gif><img id=c src=big.gif>");
        add("http://t/a.gif", 200, "image/gif", 0, 0, ag, sizeof ag);
        add("http://t/big.gif", 200, "image/gif", 0, 0, big, sizeof big);
        pg = b_page_load(&ld, "http://t/");
        CHECK(pg && pg->nimg == 3 && pg->imgs[0].frames && pg->imgs[0].nframes == 2 && pg->imgs[0].plays == 2 && pg->imgs[0].delay[0] == 100 && pg->imgs[0].delay[1] == 300);
        CHECK(pg && pg->imgs[0].w == 2 && pg->imgs[0].px == pg->imgs[0].frames && pg->imgs[0].px[0] == 0xFFFF0000u && pg->imgs[0].px[4] == 0xFF00FF00u);
        CHECK(pg && pg->imgs[1].shared && pg->imgs[1].frames == 0 && pg->imgs[1].px == pg->imgs[0].px);
        CHECK(pg && pg->imgs[2].frames == 0 && pg->imgs[2].px && pg->imgs[2].w == 1500 && pg->imgs[2].px[0] == 0xFFFF0000u);
        if (pg) {
            uint64_t wake = 99;
            const struct b_node *na = pg->imgs[0].node;
            CHECK(b_page_animate(pg, 1000, &wake) == 0 && wake == 0);               /* nothing painted: nothing runs */
            b_page_anim_begin(pg); b_page_anim_mark(pg, na);
            CHECK(b_page_animate(pg, 1000, &wake) == 0 && wake == 1100);
            CHECK(b_page_animate(pg, 1099, &wake) == 0 && wake == 1100);
            CHECK(b_page_animate(pg, 1100, &wake) == 1 && wake == 1400 && pg->imgs[0].px == pg->imgs[0].frames + 4 && pg->imgs[1].px == pg->imgs[0].px);
            CHECK(b_page_animate(pg, 1400, &wake) == 1 && wake == 1500 && pg->imgs[0].px == pg->imgs[0].frames);                 /* round again */
            b_page_anim_begin(pg);                                                  /* scrolled away: it waits */
            CHECK(b_page_animate(pg, 5000, &wake) == 0 && wake == 0 && pg->imgs[0].px == pg->imgs[0].frames);
            b_page_anim_mark(pg, na);
            CHECK(b_page_animate(pg, 5000, &wake) == 1 && pg->imgs[0].px == pg->imgs[0].frames + 4);                           /* back: moves on */
            CHECK(b_page_animate(pg, 5300, &wake) == 1);
            CHECK(pg->imgs[0].done && pg->imgs[0].px == pg->imgs[0].frames + 4 && b_page_animate(pg, 9999, &wake) == 0 && wake == 0);   /* 2 plays done: rests on the last frame */
            b_page_unref(pg);
        }
    }
    /* a resize picks again: another URL is fetched once and replaces the old entry; the same pick fetches nothing */
    reset();
    ld = mkload();
    adds("http://t/", 200, "text/html", "<img id=a srcset=\"s.png 320w, m.png 640w, l.png 1280w\"><img id=b src=pic.png>");
    add("http://t/s.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/m.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/l.png", 200, "image/png", 0, 0, png, pn);
    add("http://t/pic.png", 200, "image/png", 0, 0, png, pn);
    pg = b_page_load(&ld, "http://t/");
    CHECK(pg && pg->nimg == 2 && pg->imgs[0].dens == 64 * 640 / 400);
    if (pg) {
        const struct b_node *na = pg->imgs[0].node;
        int before = nfetched;
        ld.viewport_w = 450;                                                    /* m.png still the pick: no fetch, the density follows */
        CHECK(b_page_relayout(&ld, pg) == 0 && nfetched == before && pg->nimg == 2 && pg->imgs[0].dens == 64 * 640 / 450);
        ld.viewport_w = 200;                                                    /* s.png */
        CHECK(b_page_relayout(&ld, pg) == 0 && nfetched == before + 1 && strstr(fetched[before], "s.png"));
        CHECK(pg->nimg == 3 && pg->imgs[0].node == 0 && pg->imgs[2].node == na && b_page_image(pg, na) == &pg->imgs[2] && pg->imgs[2].dens == 64 * 320 / 200);
        ld.viewport_w = 450;                                                    /* back to m.png: found among the entries, not fetched again */
        CHECK(b_page_relayout(&ld, pg) == 0 && nfetched == before + 1 && pg->nimg == 4 && b_page_image(pg, na) == &pg->imgs[3] && pg->imgs[3].shared);
        b_page_unref(pg);
    }
    reset();
    ld = mkload();
    adds("http://t/", 200, "text/html", "<p>web</p><img src=\"file:///disk/d/pic.png\">");
    add("file:///disk/d/pic.png", 200, "image/png", 0, 0, png, pn);
    pg = b_page_load(&ld, "http://t/");
    int file_fetches = 0;
    for (int i = 0; i < nfetched; i++) if (!strncmp(fetched[i], "file:", 5)) file_fetches++;
    CHECK(pg && pg->nimg == 0 && file_fetches == 0);
    if (pg) b_page_unref(pg);
    reset();
    ld = mkload();
    add("http://t/go", 302, "text/html", 0, "file:///disk/secret.html", "", 0);
    adds("file:///disk/secret.html", 200, "text/html", "<p>secret</p>");
    pg = b_page_load(&ld, "http://t/go");
    CHECK(!pg && strstr(ld.err, "blocked") != 0);

    /* cookies: stored from a response (also from a redirect), sent on later requests, subresources included */
    {
        static struct b_jar jar;
        b_jar_init(&jar);
        reset();
        ld = mkload();
        ld.jar = &jar;
        add("http://t/start", 302, "text/html", 0, "http://t/page", "", 0);
        set_cookie_url = "http://t/start"; set_cookie_val = "sid=s1; Path=/";
        adds("http://t/page", 200, "text/html", "<p>x</p><img src=pic.png>");
        add("http://t/pic.png", 200, "image/png", 0, 0, png, pn);
        pg = b_page_load(&ld, "http://t/start");
        CHECK(pg != 0);
        CHECK(nfetched >= 3 && !fetched_cookie[0][0] && !strcmp(fetched_cookie[1], "sid=s1") && !strcmp(fetched_cookie[2], "sid=s1"));
        if (pg) b_page_unref(pg);
        reset();
        ld = mkload();
        ld.jar = &jar;
        adds("http://t/page", 200, "text/html", "<p>again</p>");
        set_cookie_url = "http://t/page"; set_cookie_val = "sid=gone; Path=/; Max-Age=0";
        pg = b_page_load(&ld, "http://t/page");
        CHECK(pg && !strcmp(fetched_cookie[0], "sid=s1"));              /* the second visit sends it ... */
        if (pg) b_page_unref(pg);
        set_cookie_url = 0;
        nfetched = 0;
        pg = b_page_load(&ld, "http://t/page");
        CHECK(pg && !fetched_cookie[0][0]);                             /* ... and the Max-Age=0 reply deleted it */
        if (pg) b_page_unref(pg);
        /* SameSite: a third-party image gets only SameSite=None cookies; a same-site one gets all of them */
        b_jar_init(&jar);
        b_jar_set(&jar, "https://cdn.other.example/", "lax=1", 0, 0);
        b_jar_set(&jar, "https://cdn.other.example/", "none=1; SameSite=None; Secure", 0, 0);
        b_jar_set(&jar, "https://img.shop.example/", "own=1", 0, 0);
        reset();
        ld = mkload();
        ld.jar = &jar;
        adds("https://www.shop.example/", 200, "text/html", "<img src=\"https://cdn.other.example/a.png\"><img src=\"https://img.shop.example/b.png\">");
        add("https://cdn.other.example/a.png", 200, "image/png", 0, 0, png, pn);
        add("https://img.shop.example/b.png", 200, "image/png", 0, 0, png, pn);
        pg = b_page_load(&ld, "https://www.shop.example/");
        CHECK(pg && nfetched == 3 && !fetched_cookie[0][0]);
        CHECK(nfetched == 3 && !strcmp(fetched_cookie[1], "none=1") && !strcmp(fetched_cookie[2], "own=1"));
        if (pg) b_page_unref(pg);
        reset();
        ld = mkload();                                                  /* no jar: nothing is sent or kept */
        adds("http://t/page", 200, "text/html", "<p>x</p>");
        set_cookie_url = "http://t/page"; set_cookie_val = "a=b";
        pg = b_page_load(&ld, "http://t/page");
        CHECK(pg && !fetched_cookie[0][0]);
        if (pg) b_page_unref(pg);
    }

    /* fetch()/XMLHttpRequest of a script: same origin only, cookies and redirects of the page's rules */
    {
        struct b_jar jar;
        b_jar_init(&jar);
        b_jar_set(&jar, "http://app.test/", "sid=42", 0, 0);
        reset();
        ld = mkload();
        ld.jar = &jar;
        adds("http://app.test/dir/page", 200, "text/html", "<p>x</p>");
        adds("http://app.test/api/data", 200, "application/json", "{\"v\":1}");
        adds("http://app.test/dir/rel", 200, "text/plain", "relative");
        add("http://app.test/api/go", 302, "text/plain", 0, "http://evil.test/steal", "", 0);
        adds("http://evil.test/steal", 200, "text/plain", "secret");
        add("http://app.test/api/hop", 302, "text/plain", 0, "/api/data", "", 0);
        pg = b_page_load(&ld, "http://app.test/dir/page");
        CHECK(pg != 0);
        if (pg) {
            struct b_resp r;
            char err[96];
            memset(&r, 0, sizeof r);
            nfetched = 0;
            CHECK(b_page_fetch(&ld, pg, "GET", "/api/data", 0, 0, 0, 4096, &r, err, sizeof err) == 0 && r.status == 200 && r.len == 7 && !memcmp(r.data, "{\"v\":1}", 7));
            CHECK(nfetched == 1 && !strcmp(fetched_cookie[0], "sid=42"));                  /* the page's cookie went along */
            b_page_resp_free(&ld, &r);
            CHECK(b_page_fetch(&ld, pg, "get", "rel", 0, 0, 0, 4096, &r, err, sizeof err) == 0 && r.len == 8);   /* relative to the page, method case-insensitive */
            b_page_resp_free(&ld, &r);
            CHECK(b_page_fetch(&ld, pg, "GET", "/api/hop", 0, 0, 0, 4096, &r, err, sizeof err) == 0 && r.len == 7);    /* same-origin redirect followed */
            b_page_resp_free(&ld, &r);
            nfetched = 0;
            CHECK(b_page_fetch(&ld, pg, "POST", "/api/data", "a=1", 3, "text/plain", 4096, &r, err, sizeof err) == 0);
            CHECK(nfetched == 1 && !strncmp(fetched_req[0], "POST text/plain a=1", 19));
            b_page_resp_free(&ld, &r);
            nfetched = 0;
            CHECK(b_page_fetch(&ld, pg, "GET", "http://evil.test/steal", 0, 0, 0, 4096, &r, err, sizeof err) < 0 && strstr(err, "origin") && nfetched == 0);     /* nothing is even sent */
            CHECK(b_page_fetch(&ld, pg, "GET", "https://app.test/api/data", 0, 0, 0, 4096, &r, err, sizeof err) < 0);          /* other scheme = other origin */
            CHECK(b_page_fetch(&ld, pg, "GET", "http://app.test:8080/api/data", 0, 0, 0, 4096, &r, err, sizeof err) < 0);      /* other port */
            CHECK(b_page_fetch(&ld, pg, "GET", "/api/go", 0, 0, 0, 4096, &r, err, sizeof err) < 0 && strstr(err, "another origin") && !strstr(fetched[nfetched - 1], "evil"));   /* redirect off site: not even requested */
            CHECK(b_page_fetch(&ld, pg, "PUT", "/api/data", 0, 0, 0, 4096, &r, err, sizeof err) < 0);
            CHECK(b_page_fetch(&ld, pg, "GET", "file:///etc/x", 0, 0, 0, 4096, &r, err, sizeof err) < 0);
            /* after history.pushState: relative URLs resolve against the document's new address (same origin only) */
            adds("http://app.test/other/rel", 200, "text/plain", "moved!!!!");
            CHECK(b_page_set_base(pg, "http://app.test/other/x?q#f") == 0);
            CHECK(b_page_fetch(&ld, pg, "GET", "rel", 0, 0, 0, 4096, &r, err, sizeof err) == 0 && r.len == 9);
            b_page_resp_free(&ld, &r);
            CHECK(b_page_set_base(pg, "http://evil.test/x") < 0 && b_page_set_base(pg, "https://app.test/x") < 0);
            CHECK(b_page_fetch(&ld, pg, "GET", "rel", 0, 0, 0, 4096, &r, err, sizeof err) == 0 && r.len == 9);        /* the refused address changed nothing */
            b_page_resp_free(&ld, &r);
            CHECK(b_page_set_base(pg, "") == 0 && b_page_fetch(&ld, pg, "GET", "rel", 0, 0, 0, 4096, &r, err, sizeof err) == 0 && r.len == 8);
            b_page_resp_free(&ld, &r);
            b_page_unref(pg);
        }
    }

    /* a script adds an <img> and a <link rel=stylesheet> after pushState: both are fetched against the document's new address, once */
    {
        reset();
        ld = mkload();
        adds("http://app.test/dir/page", 200, "text/html", "<html><head></head><body><p id=p>x</p></body></html>");
        add("http://app.test/new/pic.png", 200, "image/png", 0, 0, png, pn);
        adds("http://app.test/new/s.css", 200, "text/css", "p { color: red }");
        add("http://app.test/dir/pic.png", 200, "image/png", 0, 0, png, pn);
        pg = b_page_load(&ld, "http://app.test/dir/page");
        CHECK(pg != 0 && pg->nimg == 0 && pg->nlinks == 0);
        if (pg) {
            struct b_js_msg m;
            memset(&m, 0, sizeof m);
            struct b_node *head = pg->doc->head;
            CHECK(head != 0);
            char l2b[64];
            snprintf(l2b, sizeof l2b, "A %u 0 16777218 link rel stylesheet href s.css", head ? head->id : 0);
            char l1b[64];
            snprintf(l1b, sizeof l1b, "A %u 0 16777217 img src pic.png", pg->doc->body->id);
            CHECK(b_js_line(pg->doc, l1b, &m) == B_JS_CHANGED && b_js_line(pg->doc, l2b, &m) == B_JS_CHANGED);
            CHECK(b_page_set_base(pg, "http://app.test/new/p") == 0);
            nfetched = 0;
            CHECK(b_page_restyle(&ld, pg) == 0);
            int pic = 0, css = 0, old = 0;
            for (int i = 0; i < nfetched; i++) { pic += !strcmp(fetched[i], "http://app.test/new/pic.png"); css += !strcmp(fetched[i], "http://app.test/new/s.css"); old += !strcmp(fetched[i], "http://app.test/dir/pic.png"); }
            CHECK(pic == 1 && css == 1 && old == 0);
            CHECK(pg->nimg == 1 && pg->nlinks == 1 && pg->sheets[0] != 0);
            nfetched = 0;
            CHECK(b_page_restyle(&ld, pg) == 0 && nfetched == 0 && pg->nimg == 1);          /* nothing new: nothing fetched again */
            b_page_unref(pg);
        }
    }

    if (last_lay) { b_layout_free(last_lay); free(last_lay); last_lay = 0; }
    free(png);
    free(gz);
}
