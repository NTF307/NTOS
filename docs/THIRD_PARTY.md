# Third-party components

Everything listed here keeps its own license. NTOS's own code is
GPL-3.0-or-later (see `LICENSE` and `NOTICE`).

| Component | Version / source | License | Location | Used how |
|---|---|---|---|---|
| Inter (Regular, SemiBold) | rsms/inter, variable TTF | SIL OFL 1.1 | `third_party/fonts/inter/` | Build time only: `tools/mkfont.py` (needs Pillow) rasterises it into `gui/fontdata.c` (12/14/20 px, SemiBold 14 px, Latin-1) |
| JetBrains Mono | JetBrains/JetBrainsMono, TTF | SIL OFL 1.1 | `third_party/fonts/jetbrains-mono/` | Build time only: rasterised into `gui/fontdata.c` (13 px, Latin-1) |
| Space Grotesk (Bold) | floriankarsten/space-grotesk, TTF | SIL OFL 1.1 | `third_party/fonts/space-grotesk/` | Build time only: the "NTOS" wordmark glyph outlines, converted to polygons in `gui/wordmark_data.c` |
| BearSSL | bearssl.org/git, commit 7bea48e5e850ab4cafbe68d3765cdaba13a86d6f | MIT | `third_party/bearssl/` | TLS 1.2 client, linked into apps via `tls/`; pruned to the 57 .c files the link uses (see `README.ntos`) |
| QuickJS-ng | quickjs-ng/quickjs, commit 6ec23107805f2bec02cd06d70eceee037c6095b9 (2026-12-03) | MIT | `third_party/quickjs-ng/` | JavaScript engine of the "javascript" add-on only (`python build.py addons`), never on the main floppy; engine files unchanged, no quickjs-libc (see `README.ntos`) |
| musl libm (double precision) | musl, commit 7813e9119eb5fe681b6750b8a033a0490bca0941 (2026-10-14) | MIT | `third_party/musl-math/` | `sin`, `exp`, `pow`, `floor` and the rest of what QuickJS's `Math` needs; linked only into the add-on's `qjs`; files unchanged (see `README.ntos`) |
| VP8 probability and mode tables | RFC 6386 (the VP8 specification; reference code under the libvpx BSD-3 licence), values checked against libwebp 1.6 | BSD-3-Clause (spec data) | `gui/image/webp.c` (tables only) | Default/update coefficient probabilities and the sub-block mode table of the WebP lossy decoder; the decoder itself is our own code written from RFC 6386 and the WebP spec |
| Root CA certificates (20) | Each CA's own published repository, verified by pinned SHA-256 | Public certificate data (no licence) | `tls/roots/` → `tls/trust_anchors.c` | Trust store; regenerate and verify with `python tls/gen_anchors.py --check` |

### Trust store

No Mozilla certdata/certifi material is used. Each root was downloaded from its
CA and pinned by SHA-256 in `tls/gen_anchors.py`.

| # | Root | Source | Expires |
|---|---|---|---|
| 0 | Amazon Root CA 1 | amazontrust.com | 2038-01-17 |
| 1 | Amazon Root CA 2 | amazontrust.com | 2040-05-26 |
| 2 | Amazon Root CA 3 | amazontrust.com | 2040-05-26 |
| 3 | Amazon Root CA 4 | amazontrust.com | 2040-05-26 |
| 4 | DigiCert Global Root CA | cacerts.digicert.com | 2031-11-10 |
| 5 | DigiCert Global Root G2 | cacerts.digicert.com | 2038-01-15 |
| 6 | DigiCert Global Root G3 | cacerts.digicert.com | 2038-01-15 |
| 7 | GlobalSign ECC Root CA - R5 | secure.globalsign.com | 2038-01-19 |
| 8 | GlobalSign Root E46 | secure.globalsign.com | 2046-03-20 |
| 9 | GlobalSign Root R46 | secure.globalsign.com | 2046-03-20 |
| 10 | GTS Root R1 | pki.goog | 2036-06-22 |
| 11 | GTS Root R2 | pki.goog | 2036-06-22 |
| 12 | GTS Root R3 | pki.goog | 2036-06-22 |
| 13 | GTS Root R4 | pki.goog | 2036-06-22 |
| 14 | ISRG Root X1 | letsencrypt.org | 2035-06-04 |
| 15 | ISRG Root X2 | letsencrypt.org | 2040-09-17 |
| 16 | SSL.com TLS ECC Root CA 2022 | cert.ssl.com | 2046-08-19 |
| 17 | SSL.com TLS RSA Root CA 2022 | cert.ssl.com | 2046-08-19 |
| 18 | USERTrust ECC Certification Authority | crt.sectigo.com | 2038-01-18 |
| 19 | USERTrust RSA Certification Authority | crt.sectigo.com | 2038-01-18 |

SHA-256 fingerprints are in `tls/gen_anchors.py` and at the top of `tls/trust_anchors.c`.

The OFL applies to the font software. The pre-rendered glyph bitmaps in
`gui/fontdata.c` and the wordmark outlines in `gui/wordmark_data.c` are derived from it and are distributed under the same OFL
terms. The OFL permits bundling with GPL software, provided the fonts are not
sold on their own and the reserved font names are respected.

## Adding a component
1. Permissive licenses only: MIT, BSD, ISC, zlib or public domain. Font files may also be SIL OFL.
2. Vendor it under `third_party/<name>/` with its LICENSE file, unmodified headers.
3. Add a row to this table.
