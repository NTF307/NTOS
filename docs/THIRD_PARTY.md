# Third-party components

Everything listed here keeps its own license. NTOS's own code is
GPL-3.0-or-later (see `LICENSE` and `NOTICE`).

| Component | Version / source | License | Location | Used how |
|---|---|---|---|---|
| Inter (Regular, SemiBold) | rsms/inter, variable TTF | SIL OFL 1.1 | `third_party/fonts/inter/` | Build time only: `tools/mkfont.py` (needs Pillow) rasterises it into `gui/fontdata.c` (12/14/20 px, SemiBold 14 px, Latin-1) |
| JetBrains Mono | JetBrains/JetBrainsMono, TTF | SIL OFL 1.1 | `third_party/fonts/jetbrains-mono/` | Build time only: rasterised into `gui/fontdata.c` (13 px, Latin-1) |
| Space Grotesk (Bold) | floriankarsten/space-grotesk, TTF | SIL OFL 1.1 | `third_party/fonts/space-grotesk/` | Build time only: the "NTOS" wordmark glyph outlines, converted to polygons in `gui/wordmark_data.c` |

The OFL applies to the font software. The pre-rendered glyph bitmaps in
`gui/fontdata.c` and the wordmark outlines in `gui/wordmark_data.c` are derived from it and are distributed under the same OFL
terms. The OFL permits bundling with GPL software, provided the fonts are not
sold on their own and the reserved font names are respected.

## Adding a component
1. Permissive licenses only: MIT, BSD, ISC, zlib or public domain. Font files may also be SIL OFL.
2. Vendor it under `third_party/<name>/` with its LICENSE file, unmodified headers.
3. Add a row to this table.
