/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
#include <string.h>
#include "about.h"
#include "logo.h"

/* text wrapped at word boundaries; returns the y after the last line */
static int wrapped(struct ntos_gc *gc, const struct ntos_font *f, int x, int y, int w, const char *text, ntos_color color)
{
    int len = (int)strlen(text);
    while (len > 0) {
        int n = ntos_font_fit(f, text, len, w);
        if (n < 1) n = 1;
        if (n < len) {
            int k = n;
            while (k > 0 && text[k] != ' ') k--;
            if (k > 0) n = k;
        }
        ntos_font_draw(gc, f, x, y, text, n, color);
        y += ntos_font_line(f);
        text += n; len -= n;
        while (len > 0 && *text == ' ') { text++; len--; }
    }
    return y;
}

int ntos_about_paint(struct ntos_gc *gc, const struct ntos_theme *th, int dark, int x, int y, int w)
{
    const struct ntos_font *b = ntos_font_get(NTOS_FONT_BODY), *cap_f = ntos_font_get(NTOS_FONT_CAPTION),
                           *bold = ntos_font_get(NTOS_FONT_TITLE);
    int lh = 76, lw = ntos_logo_width(lh);
    ntos_logo_draw(gc, th, dark ? NTOS_LOGO_DARK : NTOS_LOGO_LIGHT, x, y, lh);
    int tx = x + lw + NTOS_SPACE_L, cap = 30;
    ntos_wordmark_draw(gc, th, tx, y + 8, cap);
    ntos_font_draw(gc, b, tx, y + 8 + cap + 14, "NTF Operating System", -1, th->text_dim);
    ntos_font_draw(gc, cap_f, tx, y + 8 + cap + 14 + ntos_font_line(b), "Version " NTOS_VERSION, -1, th->text_dim);
    y += lh + NTOS_SPACE_L;
    ntos_hline(gc, x, y, w, th->border);
    y += NTOS_SPACE_M;

    ntos_font_draw(gc, b, x, y, NTOS_COPYRIGHT, -1, th->text);
    y += ntos_font_line(b);
    ntos_font_draw(gc, b, x, y, NTOS_URL, -1, th->link);
    y += ntos_font_line(b) + NTOS_SPACE_M;

    y = wrapped(gc, cap_f, x, y, w,
                "NTOS is free software, licensed under the GNU General Public License, version 3 or "
                "(at your option) any later version (GPL-3.0-or-later). This program comes with "
                "ABSOLUTELY NO WARRANTY; without even the implied warranty of MERCHANTABILITY or "
                "FITNESS FOR A PARTICULAR PURPOSE. See the LICENSE and NOTICE files for details.",
                th->text_dim);
    y += NTOS_SPACE_M;

    ntos_font_draw(gc, bold, x, y, "Credits", -1, th->text);
    y += ntos_font_line(bold);
    y = wrapped(gc, cap_f, x, y, w, "Inter - Copyright 2020 The Inter Project Authors. SIL Open Font License 1.1.", th->text_dim);
    y = wrapped(gc, cap_f, x, y, w, "JetBrains Mono - Copyright 2020 The JetBrains Mono Project Authors. SIL Open Font License 1.1.", th->text_dim);
    y = wrapped(gc, cap_f, x, y, w, "Space Grotesk - SIL Open Font License 1.1.", th->text_dim);
    return y;
}
