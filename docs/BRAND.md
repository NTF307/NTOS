# NTOS brand

Source files: `assets/branding/`. Splash reference: `docs/design/splash-mockup.png`.
Logo and splash design by NTF307.

## Logo
The fox is built only from straight-edged polygons: a head with two triangular
eye cut-outs (even-odd fill) and a diamond nose. That means NTOS can draw it at
any size with an anti-aliased polygon fill, with no image file on the floppy.

| File | Use |
|---|---|
| `ntos-logo-light.svg` | Black fox (`ink`), red nose (`red`). For light backgrounds (light theme, splash). |
| `ntos-logo-dark.svg` | Red fox (`red`), cream nose (`cream`). For dark backgrounds (dark theme). |
| `ntos-icon-tile-dark.svg` | Deep-red rounded tile, black fox, cream nose. App icon / start button / dark-theme mark. |

Geometry (SVG units, viewBox 75 75 250 265):
- Head: `95,85 165,150 235,150 305,85 315,215 200,330 85,215`
- Eyes (holes): `135,205 180,217 165,235` and `265,205 220,217 235,235`
- Nose: `176,306 200,292 224,306 200,330`

## Palette
| Name | Hex | Where |
|---|---|---|
| cream | `#f2efea` | Light-theme background, dark-theme text/nose |
| ink | `#0b0b0c` | Light-theme text and fox, dark-theme background base |
| red | `#b02228` | Logo red, nose, alerts |
| deep red | `#8f1a20` | Accent: "OS" in the wordmark, progress bar, icon tile, selection |
| muted | `#55555a` | Subtitles, secondary text (light theme) |
| track | `#d9d4cc` | Progress track, separators (light theme) |

All values were sampled from the mockup. The code copies all of
these into `gui/theme.h`, which stays the only place colours live in the code.

## Themes
- **Light** = the splash look: cream background, ink text, black fox with a red
  nose, deep-red accent.
- **Dark** = the icon tile look: near-black background, cream text, red fox
  with a cream nose, deep-red / red accent.

## Wordmark and splash
- Wordmark: "NT" in ink (cream on dark), "OS" in deep red, heavy geometric sans.
- Subtitle "NTF OPERATING SYSTEM": small, wide letter-spacing, muted.
- Splash: logo centred above the wordmark, thin rounded progress bar
  (deep red on track), status line ("Starting up…") below.
