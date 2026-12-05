/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Renders an HTML file with the browser engine to a PPM (no network, no images): render_page in.html out.ppm [width [height]].
 * For looking at how a page lays out while working on the engine; see host/render_page.py. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../browser/html.h"
#include "../browser/css.h"
#include "../browser/layout.h"
#include "../browser/paint.h"

static void *m_alloc(void *c, size_t n) { (void)c; return malloc(n); }
static void m_free(void *c, void *p) { (void)c; free(p); }
static const struct b_mem mem = { 0, m_alloc, m_free };

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: render_page in.html out.ppm [width [height]]\n"); return 2; }
    int vw = argc > 3 ? atoi(argv[3]) : 900, vh = argc > 4 ? atoi(argv[4]) : 600;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n + 1);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) return 1;
    fclose(f);
    struct b_doc *doc = b_html_parse(&mem, buf, (size_t)n, 0, 0);
    struct b_styles st;
    b_style_document(&st, doc, vw, vh, 0, 0, 0);
    struct b_layout L;
    b_layout_document(&L, &mem, &st, vw, vh, 0, 0);
    int h = L.height < vh ? vh : L.height;
    if (h > 4000) h = 4000;
    struct ntos_surface s = { calloc((size_t)vw * (size_t)h, 4), vw, h, vw, 0 };
    struct ntos_gc gc;
    ntos_gc_init(&gc, &s);
    struct b_view v;
    memset(&v, 0, sizeof v);
    v.theme = &ntos_theme_light;
    b_paint(&gc, &L, &v, 0);
    FILE *o = fopen(argv[2], "wb");
    fprintf(o, "P6\n%d %d\n255\n", vw, h);
    for (int i = 0; i < vw * h; i++) { uint32_t p = s.pixels[i]; fputc((p >> 16) & 255, o); fputc((p >> 8) & 255, o); fputc(p & 255, o); }
    fclose(o);
    printf("laid out %dx%d, document %dx%d\n", vw, vh, L.width, L.height);
    return 0;
}
