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
    struct b_paint_env pe = { 0, 0, 0, 0 };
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

/* ---- the file store, with a fake disk that can fail anywhere ----------------------------------------------------------- */
struct fk { char files[8][96]; int nf; unsigned char *data[8]; size_t len[8]; uint64_t room, fail_after; int opens, removes, fail_close, nodisk, allexist, fds[8], nfd; long wrote; };
static int fk_exists(void *c, const char *p) { struct fk *f = c; if (!strcmp(p, "/disk")) return !f->nodisk; if (f->allexist) return 1; for (int i = 0; i < f->nf; i++) if (!strcmp(f->files[i], p)) return 1; return 0; }
static int fk_open(void *c, const char *p) { struct fk *f = c; f->opens++; strcpy(f->files[f->nf], p); f->len[f->nf] = 0; f->data[f->nf] = 0; return f->nf++; }
static long fk_write(void *c, int fd, const void *b, size_t n)
{
    struct fk *f = c;
    if (f->wrote >= (long)f->fail_after) return -NTOS_ENOSPC;                     /* the disk filled up: nothing more fits */
    size_t k = n;
    if (f->wrote + (long)k > (long)f->fail_after) k = (size_t)((long)f->fail_after - f->wrote);      /* a short write first */
    f->data[fd] = realloc(f->data[fd], f->len[fd] + k);
    memcpy(f->data[fd] + f->len[fd], b, k);
    f->len[fd] += k; f->wrote += (long)k;
    return (long)k;
}
static int fk_close(void *c, int fd) { struct fk *f = c; (void)fd; return f->fail_close ? -NTOS_EIO : 0; }
static void fk_remove(void *c, const char *p)
{
    struct fk *f = c;
    f->removes++;
    for (int i = 0; i < f->nf; i++) if (!strcmp(f->files[i], p)) { free(f->data[i]); for (int j = i; j + 1 < f->nf; j++) { memcpy(f->files[j], f->files[j + 1], sizeof f->files[0]); f->data[j] = f->data[j + 1]; f->len[j] = f->len[j + 1]; } f->nf--; return; }
}
static uint64_t fk_free(void *c) { return ((struct fk *)c)->room; }

void test_pdf_store(void)
{
    static struct fk f;
    struct b_fsops ops = { &f, fk_exists, fk_open, fk_write, fk_close, fk_remove, fk_free };
    static uint8_t big[300000];
    char nm[96], msg[160];
    memset(big, 7, sizeof big);
    memset(&f, 0, sizeof f);
    f.room = 10u << 20; f.fail_after = 1u << 30;
    CHECK(b_pdf_store(&ops, "Report", "http://a/", big, sizeof big, nm, sizeof nm) == 0);
    CHECK_STR(nm, "Report.pdf");
    CHECK(f.nf == 1 && f.len[0] == sizeof big && !memcmp(f.data[0], big, sizeof big));
    f.wrote = 0;
    CHECK(b_pdf_store(&ops, "Report", "http://a/", big, 1000, nm, sizeof nm) == 0);
    CHECK_STR(nm, "Report-1.pdf");                                                /* never over the first one */
    /* the disk fills up partway: the half file is removed, the message says nothing was kept */
    f.wrote = 0; f.fail_after = 100000;
    int removes0 = f.removes, nf0 = f.nf;
    int rc = b_pdf_store(&ops, "Big one", "http://a/", big, sizeof big, nm, sizeof nm);
    CHECK(rc == -NTOS_ENOSPC && f.removes == removes0 + 1 && f.nf == nf0);
    CHECK(!fk_exists(&f, "/disk/Big one.pdf"));
    b_pdf_message(1, rc, nm, 3, 0, sizeof big, msg, sizeof msg);
    CHECK_STR(msg, "Not printed: the disk is full (nothing was kept)");
    /* a close that fails (the last block did not reach the disk) */
    f.wrote = 0; f.fail_after = 1u << 30; f.fail_close = 1; removes0 = f.removes; nf0 = f.nf;
    rc = b_pdf_store(&ops, "Closing", "http://a/", big, 5000, nm, sizeof nm);
    CHECK(rc == -NTOS_EIO && f.removes == removes0 + 1 && f.nf == nf0);
    b_pdf_message(1, rc, nm, 1, 0, 5000, msg, sizeof msg);
    CHECK_STR(msg, "Not printed: cannot write the file (nothing was kept)");
    f.fail_close = 0;
    /* not enough room before starting: nothing is opened */
    f.room = sizeof big + 1000; f.opens = 0;
    CHECK(b_pdf_store(&ops, "Room", "http://a/", big, sizeof big, nm, sizeof nm) == -NTOS_ENOSPC && f.opens == 0);
    CHECK(b_pdf_store(&ops, 0, 0, 0, 0, nm, sizeof nm) == 0);                       /* the pre-check alone: 64 KB are free */
    f.room = 1000;
    CHECK(b_pdf_store(&ops, 0, 0, 0, 0, nm, sizeof nm) == -NTOS_ENOSPC);
    /* no /disk, and every name taken */
    f.nodisk = 1; f.room = 10u << 20;
    rc = b_pdf_store(&ops, "x", 0, big, 100, nm, sizeof nm);
    CHECK(rc == -NTOS_ENOENT);
    b_pdf_message(1, rc, nm, 1, 0, 100, msg, sizeof msg);
    CHECK_STR(msg, "Not printed: no /disk to save to");
    f.nodisk = 0; f.fail_after = 1u << 30; f.wrote = 0;
    f.allexist = 1; f.opens = 0;                                                    /* every name taken: refuse, never overwrite */
    CHECK(b_pdf_store(&ops, "n", 0, big, 10, nm, sizeof nm) == -NTOS_EEXIST && f.opens == 0);
    f.allexist = 0;
    b_pdf_message(1, 0, "A.pdf", 2, 1, 2048, msg, sizeof msg);
    CHECK_STR(msg, "Saved /disk/A.pdf (2 pages, the rest left out, 2 KB)");
    b_pdf_message(0, -1, 0, 0, 0, 0, msg, sizeof msg);
    CHECK_STR(msg, "Not printed: out of memory");
    for (int i = 0; i < f.nf; i++) free(f.data[i]);
}
