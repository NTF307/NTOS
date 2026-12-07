/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include "btest.h"
#include "../srcset.h"
#include <string.h>
#include <stdint.h>

static const char *pick(const char *ss, int vw, int *d)
{
    static char o[64];
    return b_srcset_pick(ss, vw, o, sizeof o, d) ? o : 0;
}

void test_srcset(void)
{
    int d = 0;
    CHECK_STR(pick("a.png", 400, &d), "a.png");
    CHECK(d == 64);
    CHECK_STR(pick("a.png 1x, b.png 2x", 400, &d), "a.png");
    CHECK_STR(pick("b.png 2x, a.png 1x", 400, &d), "a.png");                      /* the smallest that is at least 1x */
    CHECK_STR(pick("lo.png 0.5x, hi.png 2x", 400, &d), "hi.png");
    CHECK(d == 128);
    CHECK_STR(pick("lo.png 0.5x, mid.png 0.75x", 400, &d), "mid.png");            /* none reaches 1x: the densest */
    CHECK_STR(pick("s.png 320w, m.png 640w, l.png 1280w", 600, &d), "m.png");
    CHECK(d == 64 * 640 / 600);
    CHECK_STR(pick("s.png 320w, m.png 640w", 2000, &d), "m.png");
    CHECK_STR(pick("  u1.png  ,u2.png 2x ,", 400, &d), "u1.png");                  /* no descriptor = 1x, loose spacing */
    CHECK_STR(pick("a.png 1.5x", 400, &d), "a.png");
    CHECK(d == 96);
    CHECK_STR(pick("a.png 2x junk, b.png 3x", 400, &d), "b.png");                 /* a bad candidate is skipped */
    CHECK_STR(pick("a.png 0x, b.png -1x, c.png 1x", 400, &d), "c.png");
    CHECK(pick("", 400, &d) == 0 && pick("   , ,", 400, &d) == 0 && pick(0, 400, &d) == 0);
    CHECK(pick("a.png 1x", 0, &d) != 0);                                           /* a zero viewport is clamped */
    char tiny[4];
    CHECK(b_srcset_pick("long-name.png", 400, tiny, sizeof tiny, &d) == 0);        /* does not fit: refused, not cut */
    char big[3000];
    memset(big, 'a', sizeof big - 1); big[sizeof big - 1] = 0;
    CHECK(pick(big, 400, &d) == 0);                                                /* a URL beyond the candidate limit */

    CHECK(b_img_type_ok(0) && b_img_type_ok("") && b_img_type_ok("image/png") && b_img_type_ok(" IMAGE/JPEG ; q=1") && b_img_type_ok("image/svg+xml"));
    CHECK(!b_img_type_ok("image/webp") && !b_img_type_ok("image/avif") && !b_img_type_ok("image/png2") && !b_img_type_ok("text/html"));

    CHECK(b_img_media_ok(0, 400) && b_img_media_ok("", 400));
    CHECK(b_img_media_ok("(min-width: 400px)", 400) && !b_img_media_ok("(min-width: 401px)", 400));
    CHECK(b_img_media_ok("(max-width:400px)", 400) && !b_img_media_ok("(max-width:399px)", 400));
    CHECK(b_img_media_ok("(min-width:300px) and (max-width:500px)", 400) && !b_img_media_ok("(min-width:300px) and (max-width:350px)", 400));
    CHECK(!b_img_media_ok("print", 400) && !b_img_media_ok("(orientation:landscape)", 400) && !b_img_media_ok("(min-width:", 400) && !b_img_media_ok("(", 400));

    /* deterministic noise: nothing may read out of bounds (ASan) or write past the buffer */
    static const char alpha[] = "ab1.9 ,,\t\nxwpm()-:;%/0e+";
    uint32_t r = 12345;
    for (int i = 0; i < 20000; i++) {
        char in[96], o[32];
        int n = (int)(r >> 16) % 90;
        for (int k = 0; k < n; k++) { r = r * 1664525u + 1013904223u; in[k] = alpha[(r >> 16) % (sizeof alpha - 1)]; }
        in[n] = 0;
        r = r * 1664525u + 1013904223u;
        if (b_srcset_pick(in, (int)(r >> 20) - 100, o, sizeof o, &d)) CHECK(strlen(o) < sizeof o && d > 0);
        b_img_media_ok(in, 400);
        b_img_type_ok(in);
    }
}
