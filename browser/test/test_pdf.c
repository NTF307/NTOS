/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../pdf.h"
#include "../html.h"
#include "../css.h"

static void *rre(void *c, void *p, size_t n) { (void)c; if (!n) { free(p); return 0; } return realloc(p, n); }
static int img_cb2(void *u, const struct b_node *n, int *w, int *h) { (void)u; (void)n; *w = 4; *h = 4; return 1; }

static int build(const char *body, int vw, uint8_t **out, size_t *len, int *pages, int *cut, int *height)
{
    static char buf[400000];
    snprintf(buf, sizeof buf, "<html><head><style>body{margin:0}</style></head><body>%s</body></html>", body);
    struct b_doc *d = b_html_parse(&bt_mem, (const uint8_t *)buf, strlen(buf), 0, 0);
    struct b_styles st;
    struct b_layout lay;
    struct b_layout_env env = { img_cb2, 0 };
    memset(&lay, 0, sizeof lay);
    b_style_document(&st, d, vw, 600, 0, 0, 0);
    b_layout_document(&lay, &bt_mem, &st, vw, 600, &env, 0);
    *height = lay.height;
    struct b_view v;
    memset(&v, 0, sizeof v);
    v.theme = &ntos_theme_light;
    struct b_paint_env pe = { 0, 0, 0 };
    int rc = b_pdf_build(&lay, &v, &pe, rre, 0, out, len, pages, cut);
    b_layout_free(&lay);
    b_doc_free(d);
    return rc;
}

/* every xref entry points at "N 0 obj"; startxref points at "xref"; the streams end where their /Length says */
static int structure_ok(const uint8_t *p, size_t n, int pages)
{
    if (n < 100 || memcmp(p, "%PDF-1.4\n", 9) || memcmp(p + n - 6, "%%EOF\n", 6)) return 0;
    const char *sx = 0;
    for (size_t i = n - 20; i > 0; i--) if (!memcmp(p + i, "startxref\n", 10)) { sx = (const char *)p + i + 10; break; }
    if (!sx) return 0;
    size_t xo = (size_t)strtoul(sx, 0, 10);
    if (xo >= n || memcmp(p + xo, "xref\n0 ", 7)) return 0;
    int cnt = atoi((const char *)p + xo + 7);
    const char *e = strchr((const char *)p + xo + 7, 10) + 1;
    if (memcmp(e, "0000000000 65535 f \n", 20)) return 0;
    e += 20;
    int imgs = 0, pg = 0;
    for (int i = 1; i < cnt; i++, e += 20) {
        size_t off = (size_t)strtoul(e, 0, 10);
        char want[24];
        int wl = snprintf(want, sizeof want, "%d 0 obj\n", i);
        if (off >= n || memcmp(p + off, want, (size_t)wl) || e[17] != 'n') return 0;
        if (strstr((const char *)p + off, "/Subtype /Image") && (const uint8_t *)strstr((const char *)p + off, "/Subtype /Image") < p + off + 100) {
            const char *l = strstr((const char *)p + off, "/Length ");
            const char *st = strstr((const char *)p + off, "stream\n");
            size_t len = (size_t)strtoul(l + 8, 0, 10);
            if (!st || memcmp(st + 7 + len, "\nendstream", 10) || (uint8_t)st[7] != 0x78) return 0;      /* a zlib stream */
            imgs++;
        }
        if (!memcmp(p + off + wl, "<< /Type /Page ", 15)) pg++;
    }
    return pg == pages && imgs >= pages;
}

void test_pdf(void)
{
    uint8_t *pdf;
    size_t len;
    int pages, cut, h;
    static char body[200000];
    size_t k = 0;
    k += (size_t)snprintf(body + k, sizeof body - k, "<div style='background:rgb(200,40,40);height:30px'></div>");
    for (int i = 0; i < 150; i++) k += (size_t)snprintf(body + k, sizeof body - k, "<p>Line %d of the printed page: some words to fill the line up a little.</p>", i);
    int rc = build(body, 400, &pdf, &len, &pages, &cut, &h);
    int chh = (400 + 80) * 842 / 595 - 80;
    CHECK(rc == 0 && pdf && pages >= (h + chh - 1) / chh && pages <= (h + chh - 1) / chh + 2 && !cut);
    CHECK(rc == 0 && structure_ok(pdf, len, pages));
    if (rc == 0 && getenv("BT_PDF_OUT")) {                              /* for host/pdfcheck.py: decoded back to pixels */
        FILE *f = fopen(getenv("BT_PDF_OUT"), "wb");
        if (f) { fwrite(pdf, 1, len, f); fclose(f); }
    }
    free(pdf);

    /* nothing to print, too many pages */
    CHECK(build("", 400, &pdf, &len, &pages, &cut, &h) == -2);
    k = 0;
    for (int i = 0; i < 4000; i++) k += (size_t)snprintf(body + k, sizeof body - k, "<p>Row %d</p>", i);
    rc = build(body, 400, &pdf, &len, &pages, &cut, &h);
    CHECK(rc == 0 && pages == B_PDF_MAX_PAGES && cut && structure_ok(pdf, len, pages));
    free(pdf);

    /* names: cleaned like a download name, a host when there is no title, never a path */
    char nm[64];
    b_pdf_name("My Page: <b>news</b>", "http://a.test/", nm, sizeof nm); CHECK_STR(nm, "b_.pdf");
    b_pdf_name("../../etc/passwd", "http://a.test/", nm, sizeof nm); CHECK_STR(nm, "passwd.pdf");
    b_pdf_name("C:\\evil\\x", "http://a.test/", nm, sizeof nm); CHECK_STR(nm, "x.pdf");
    b_pdf_name("", "http://news.example.org:8080/a", nm, sizeof nm); CHECK_STR(nm, "news.example.org.pdf");
    b_pdf_name("...", "http://a.test/", nm, sizeof nm); CHECK_STR(nm, "a.test.pdf");
    b_pdf_name("", 0, nm, sizeof nm); CHECK_STR(nm, "page.pdf");
    b_pdf_name("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789", 0, nm, sizeof nm); CHECK(strlen(nm) == 36 + 4);
}
