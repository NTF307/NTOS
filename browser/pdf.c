/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <stdio.h>
#include <string.h>
#include "pdf.h"
#include "url.h"
#include "../gui/draw.h"
#include "../gui/image/image.h"
#include "../include/ntos/types.h"

#define MARGIN 40                               /* page px around the content (the page is cw + 2*MARGIN wide) */
#define BAND_PX 300000                          /* pixels in one strip (memory: the strip, its RGB copy and its compressed form) */
#define MAXOBJ 1024

struct obuf { uint8_t *p; size_t n, cap; void *(*re)(void *, void *, size_t); void *ctx; int err; };

static void put(struct obuf *o, const void *s, size_t n)
{
    if (o->err) return;
    if (o->n + n > o->cap) {
        size_t nc = o->cap ? o->cap * 2 : 65536;
        while (nc < o->n + n) nc *= 2;
        uint8_t *np = o->re(o->ctx, o->p, nc);
        if (!np) { o->err = 1; return; }
        o->p = np; o->cap = nc;
    }
    memcpy(o->p + o->n, s, n);
    o->n += n;
}
static void puts_(struct obuf *o, const char *s) { put(o, s, strlen(s)); }

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* ---- page breaks -------------------------------------------------------------------------------------------------- */
/* the highest top of a line or image that the line y == cut would slice through (and that starts below lo) */
static void straddle(const struct b_box *b, int ox, int oy, int cut, int lo, int *best, int depth)
{
    int ax = ox + b->x, ay = oy + b->y;
    if (!b->pos && (b->kind == BK_LINE || b->kind == BK_IMG) && ay > lo && ay < cut && ay + b->h > cut && ay < *best) *best = ay;
    if (depth > 200 || b->kind == BK_TEXT || b->kind == BK_IMG || b->kind == BK_MARKER) return;
    int cx = ax, cy = ay;
    if (b->kind == BK_BLOCK) { cx += b->bor[3] + b->pad[3]; cy += b->bor[0] + b->pad[0]; }
    for (const struct b_box *c = b->first; c; c = c->next) if (!c->pos) straddle(c, cx, cy, cut, lo, best, depth + 1);
}
static int page_cut(const struct b_layout *L, int cut, int lo)
{
    for (int i = 0; i < 8 && L->root; i++) {
        int best = cut;
        straddle(L->root, 0, 0, cut, lo, &best, 0);
        if (best == cut) break;
        cut = best;
    }
    return cut;
}

/* ---- file ---------------------------------------------------------------------------------------------------------- */
static void fmt(char *o, size_t cap, long milli) { snprintf(o, cap, "%ld.%03ld", milli / 1000, milli % 1000); }

int b_pdf_build(struct b_layout *L, const struct b_view *v0, const struct b_paint_env *env, void *(*re)(void *, void *, size_t), void *ctx,
                uint8_t **out, size_t *len, int *pages, int *cut)
{
    *out = 0; *len = 0; *pages = 0; *cut = 0;
    int cw = L->viewport_w, H = L->height;
    if (!L->root || H < 1 || cw < 50 || cw > 4000) return -2;
    int pw = cw + 2 * MARGIN, ph = (int)((long long)pw * 842 / 595), chh = ph - 2 * MARGIN;
    int brows = BAND_PX / cw;
    if (brows < 16) brows = 16;
    uint32_t *px = re(ctx, 0, (size_t)cw * (size_t)brows * 4);
    struct obuf o = { 0, 0, 0, re, ctx, 0 };
    uint32_t offs[MAXOBJ];
    int pids[B_PDF_MAX_PAGES], npg = 0, id = 3, rc = 0;
    if (!px) return -1;
    b_layout_scroll(L, 0, 0);
    puts_(&o, "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");
    offs[1] = (uint32_t)o.n; puts_(&o, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    for (int y0 = 0; y0 < H && rc == 0;) {
        if (npg >= B_PDF_MAX_PAGES) { *cut = 1; break; }
        int y1 = y0 + chh;
        if (y1 >= H) y1 = H; else { y1 = page_cut(L, y1, y0 + chh / 2); }
        int nb = (y1 - y0 + brows - 1) / brows, pid = id;
        if (id + 2 + nb >= MAXOBJ) { *cut = 1; break; }
        char cs[2048];
        size_t cl = 0;
        cs[0] = 0;
        for (int b = 0; b < nb && rc == 0; b++) {
            int ys = y0 + b * brows, rows = y1 - ys < brows ? y1 - ys : brows;
            struct ntos_surface sf = { px, cw, rows, cw, 0 };
            struct ntos_gc gc;
            ntos_gc_init(&gc, &sf);
            struct b_view v;
            memset(&v, 0, sizeof v);
            v.theme = v0->theme; v.x = 0; v.y = -ys;
            b_paint(&gc, L, &v, env);
            uint8_t *png;
            size_t pl;
            if (ntos_png_encode(px, cw, rows, cw, re, ctx, &png, &pl) != 0) { rc = -1; break; }
            size_t dl = be32(png + 33);                              /* the IDAT chunk: a zlib stream of filtered rows */
            char hd[256];
            int hn = snprintf(hd, sizeof hd, "%d 0 obj\n<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB /BitsPerComponent 8 "
                              "/Filter /FlateDecode /DecodeParms << /Predictor 15 /Colors 3 /Columns %d >> /Length %zu >>\nstream\n", pid + 2 + b, cw, rows, cw, dl);
            offs[pid + 2 + b] = (uint32_t)o.n;
            put(&o, hd, (size_t)hn); put(&o, png + 41, dl); puts_(&o, "\nendstream\nendobj\n");
            re(ctx, png, 0);
            char xs[16], ws[16], ys_[16], hs[16];
            fmt(xs, sizeof xs, MARGIN * 595000L / pw); fmt(ws, sizeof ws, cw * 595000L / pw);
            fmt(hs, sizeof hs, rows * 595000L / pw); fmt(ys_, sizeof ys_, 842000L - (MARGIN + (ys - y0) + rows) * 595000L / pw);
            cl += (size_t)snprintf(cs + cl, sizeof cs - cl, "q %s 0 0 %s %s %s cm /I%d Do Q\n", ws, hs, xs, ys_, b);
        }
        if (rc) break;
        char hd[512];
        int hn = snprintf(hd, sizeof hd, "%d 0 obj\n<< /Length %zu >>\nstream\n", pid + 1, cl);
        offs[pid + 1] = (uint32_t)o.n;
        put(&o, hd, (size_t)hn); put(&o, cs, cl); puts_(&o, "endstream\nendobj\n");
        char xo[400];
        size_t xl = 0;
        for (int b = 0; b < nb; b++) xl += (size_t)snprintf(xo + xl, sizeof xo - xl, "/I%d %d 0 R ", b, pid + 2 + b);
        hn = snprintf(hd, sizeof hd, "%d 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents %d 0 R /Resources << /XObject << %s>> >> >>\nendobj\n", pid, pid + 1, xo);
        offs[pid] = (uint32_t)o.n;
        put(&o, hd, (size_t)hn);
        pids[npg++] = pid;
        id += 2 + nb;
        y0 = y1;
    }
    re(ctx, px, 0);
    if (rc || o.err || !npg) { re(ctx, o.p, 0); return rc ? rc : o.err ? -1 : -2; }
    char kids[B_PDF_MAX_PAGES * 12 + 64];
    size_t kl = 0;
    for (int i = 0; i < npg; i++) kl += (size_t)snprintf(kids + kl, sizeof kids - kl, "%d 0 R ", pids[i]);
    char hd[B_PDF_MAX_PAGES * 12 + 128];
    int hn = snprintf(hd, sizeof hd, "2 0 obj\n<< /Type /Pages /Kids [%s] /Count %d >>\nendobj\n", kids, npg);
    offs[2] = (uint32_t)o.n;
    put(&o, hd, (size_t)hn);
    size_t xref = o.n;
    hn = snprintf(hd, sizeof hd, "xref\n0 %d\n0000000000 65535 f \n", id);
    put(&o, hd, (size_t)hn);
    for (int i = 1; i < id; i++) { hn = snprintf(hd, sizeof hd, "%010u 00000 n \n", (unsigned)offs[i]); put(&o, hd, (size_t)hn); }
    hn = snprintf(hd, sizeof hd, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", id, xref);
    put(&o, hd, (size_t)hn);
    if (o.err) { re(ctx, o.p, 0); return -1; }
    *out = o.p; *len = o.n; *pages = npg;
    return 0;
}

void b_pdf_name(const char *title, const char *url, char *out, size_t cap)
{
    char base[48], host[96];
    if (cap < 8) { if (cap) out[0] = 0; return; }
    if (!(title && b_name_from_text(title, base, sizeof base, 36)) &&
        !(url && b_url_host(url, host, sizeof host) == 0 && b_name_from_text(host, base, sizeof base, 36))) strcpy(base, "page");
    snprintf(out, cap, "%.*s.pdf", (int)(cap - 5), base);
}

int b_pdf_store(const struct b_fsops *fs, const char *title, const char *url, const void *buf, size_t len, char *name, size_t cap)
{
    if (!fs->exists(fs->ctx, "/disk")) return -NTOS_ENOENT;                        /* never /config: a page could plant a file the system reads at boot */
    if (fs->free_bytes(fs->ctx) < (uint64_t)len + 65536) return -NTOS_ENOSPC;      /* refuse before the work is done */
    if (!buf) return 0;
    char base[64], path[96];
    b_pdf_name(title, url, base, sizeof base);
    base[strlen(base) - 4] = 0;                                                   /* the stem: ".pdf" is added back */
    int i = 0;
    for (; i < 100; i++) {                                                        /* never overwrite a file */
        if (i) snprintf(path, sizeof path, "/disk/%s-%d.pdf", base, i); else snprintf(path, sizeof path, "/disk/%s.pdf", base);
        if (!fs->exists(fs->ctx, path)) break;
    }
    if (i == 100) return -NTOS_EEXIST;
    int fd = fs->open_new(fs->ctx, path);
    if (fd < 0) return fd;
    size_t off = 0;
    int err = 0;
    while (off < len) {
        long w = fs->write(fs->ctx, fd, (const char *)buf + off, len - off);
        if (w <= 0) { err = w < 0 ? (int)w : -NTOS_EIO; break; }
        off += (size_t)w;
    }
    if (fs->close(fs->ctx, fd) < 0 && !err) err = -NTOS_EIO;
    if (err) { fs->remove(fs->ctx, path); return err; }                           /* disk full partway: no half file stays */
    snprintf(name, cap, "%s", path + 6);
    return 0;
}

void b_pdf_message(int stage, int rc, const char *name, int pages, int cut, size_t len, char *out, size_t cap)
{
    if (stage == 0 && rc) snprintf(out, cap, "%s", rc == -1 ? "Not printed: out of memory" : "Nothing to print here");
    else if (rc == 0) snprintf(out, cap, "Saved /disk/%s (%d page%s%s, %lu KB)", name, pages, pages == 1 ? "" : "s", cut ? ", the rest left out" : "", (unsigned long)(len >> 10));
    else if (rc == -NTOS_ENOSPC) snprintf(out, cap, "%s", "Not printed: the disk is full (nothing was kept)");
    else if (rc == -NTOS_ENOENT) snprintf(out, cap, "%s", "Not printed: no /disk to save to");
    else snprintf(out, cap, "%s", "Not printed: cannot write the file (nothing was kept)");
}
