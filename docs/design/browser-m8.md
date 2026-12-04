<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 NTF307 and NTOS contributors -->
# M8: web browser (plan of record)

Branch `feat/browser`, worktree `.worktrees/boot`. Approved by the coordinator.
Status (2026-12-04): stages 1-2 done (html.c, css.c + style.c; host tests green, `python host/build_browser.py`).

`browser/` is the portable engine: freestanding C11, no kernel includes. It may use `gui/draw.h`, `gui/font.h`
and `gui/image/*`. Nothing is vendored; gzip/deflate wraps the existing `gui/image/inflate.c`.

## Stages
1. **html.c** (done): tokenizer and tree builder into an arena DOM. Tolerates tag soup (implied end tags,
   p/li/dt/dd/tr/td/th/option auto-close, void and raw-text elements, comments, doctype). ~250 named entities plus
   numeric; UTF-8 with Latin-1/windows-1252 fallback and a meta charset sniff.
2. **css.c + style.c** (done): tokenizer and parser into rules. Selectors: type/class/id/universal, descendant,
   child, adjacent, attribute presence/equality, :first-child/:hover/:link. Specificity cascade with !important, a
   built-in UA stylesheet, inheritance, `style=`, `<style>` and `<link rel=stylesheet>`. Units px, em, rem, %, pt and
   keywords; named, #rgb, #rrggbb and rgb() colours.
3. **layout.c**: box tree. Block and inline formatting with line breaking on our fonts, list markers, auto-layout
   tables, replaced images (width/height/max-width), simplified single-pass flexbox (row/column, gap,
   justify/align basics, wrap). CSS font-size maps to the nearest of the 5 faces (UI 12/14/20, UI bold 14, mono 13).
   Layout goldens compare serialised box trees, not pixels.
4. **paint.c**: draws the box tree through `ntos_gc` with a scroll offset; hit-testing (links, text selection),
   find-in-page, text extraction for copy.
5. **inflate wrapper**: gzip and deflate over the existing decoder; Python zlib round-trip tests.

## Network and UI
- The app is a netbox alias `browser` (GUI plus http/tls), alongside `claude-gui` in `apps/netbox`.
- Fetching runs in a worker thread so the window stays responsive. Accept-Encoding gzip, deflate; follows
  redirects; chunked encoding is already in `http/`; in-memory cookie jar per session.
- Chrome (toolbar, address bar) uses theme colours only. Images: PNG/JPEG/BMP; GIF first frame if time allows.

## Tests
- Host: parser conformance snippets, CSS cascade, ~30 layout goldens, ASan fuzzing of the HTML and CSS parsers,
  inflate round trips.
- qemutest: a host test server serving a page with an image and a link; click via QMP `move_abs`, back navigation,
  serial markers and a screendump pixel check. Three screendumps for review (text, images, CSS-heavy).

## Out of scope for v1
JavaScript; form submission (forms render only); fonts other than the 5 faces; float is a simple shrink-wrap
left/right, position:relative only (absolute/fixed are treated as static).
