# Ideas and feature notes

Every feature talked about, so it can be picked up later. Newest decisions at the top of each section.
Status: **done** (on main), **doing** (someone is on it), **planned** (agreed, not started), **idea** (discussed,
not decided), **no** (decided against, with the reason). Detailed plans live in `docs/design/`.

## Releases
- **done** 0.5.0 tagged (`v0.5.0`); version lives in `include/ntos/version.h`, history in `CHANGELOG.md`.
- **idea** GitHub Release page with `ntos.img` attached for each tag.
- **idea** CI: build the image and run the host tests on every push.
- **planned** 0.6.0 when forms, floppy support and the add-on disk land.

## Browser
- **done** 1.1: `file://`, session cookies, debounced resize re-layout, position:relative (block), anchors.
- **done** 1.2: SameSite cookies, @media re-evaluated on resize, inline position:relative.
- **doing** 2.0 forms (ntos-e1, in review): inputs, textarea, checkbox/radio/select, GET/POST, DuckDuckGo HTML
  as start page. Known limits: no file inputs, no JS validation, select shows 8 rows, multipart only unit-tested.
- **doing** Browser completion (ntos-e1, feat/browser5): done so far: absolute/fixed positioning + z-index, inline
  margin/padding/border, colspan fix, CSS grid (columns, fr, minmax, repeat/auto-fill, span), calc() with %,
  gradient first stop as background, bookmarks (Ctrl+D / Ctrl+B, /config/bookmarks.txt), mouse back/forward +
  Alt+Left/Right, downloads (Ctrl+S, to /disk, 16 MB), error page with advice / Try again / Save.
- **done** position:fixed stays put while the page scrolls; text-overflow:ellipsis (ntos-e1, feat/browser5).
- **done** Positioned boxes painted by global z-order across stacking contexts (ntos-e1, browser6). **done** z-index:auto boxes join the parent context, relative/sticky boxes in the z-order (browser19). **done** stacking contexts from opacity<1 / transform (context only, browser20). **idea** real opacity compositing and transforms.
- **done** position:sticky for block boxes with `top` (ntos-e1). **done** sticky on all four sides and inside scrolling overflow boxes (browser19). **idea** inline sticky.
- **done** overflow:auto/scroll inner scrolling (wheel, bar click, thumb drag). **done** overflow-x scrolling (browser6). **idea** remember inner scroll per DOM node; keyboard scrolling for inner boxes. **idea** line-clamp (multi-line ellipsis).
- **done** details/summary toggle (click, Tab + Enter/Space on the first summary). **idea** multi-column.
- **done** linear and radial gradients; inline SVG (rect, circle, ellipse, line, poly*, path M/L/H/V/C/Q/Z, fill/stroke/
  opacity, <g> translate/scale/matrix); aspect-ratio on blocks; download names from Content-Disposition, sanitised
  (ntos-e1). **done** SVG arcs, S/T curves, rotate/matrix, <use>, <text>; repeating-linear/radial and conic gradients;
  aspect-ratio on img/svg (ntos-e1). **done** <img src=x.svg>, SVG gradients (browser10). **idea** CSS rules for SVG children.
- **done** Bookmarks listed on the start page; download progress bar + Cancel (button or Esc) (browser6).
- **done** Bookmark list is the default start page when you have bookmarks, else DuckDuckGo (decision 60).
- **done** Settings > Browser: start page (automatic, bookmarks, DuckDuckGo, empty page or an address) as start= in
  browser.conf (ntos-f1); mouse side buttons 4/5 reach apps, so back/forward works (gfxsrv + wm fix, ntos-f1).
- **done** (browser7-9, ntos-e1) streaming downloads to disk with .part, Range resume and Retry, also across reboots
  (NAME.part.url; the path comes from the file name, decision 78); redirects followed; start= key; keyboard navigation
  of start-page bookmarks; Downloads panel (Ctrl+J: Open, Show in Files, Retry, Cancel, Clear finished, Delete orphans);
  disk-full and side-button tests. **done** (browser10) <img src=x.svg> and SVG backgrounds (fetch nothing, size and
  paint caps); background-image/repeat/size/position (raster too); SVG linear/radial gradients; url() in a stylesheet
  resolves against the sheet; bookmark export/import as a Netscape file (untrusted input checks). **done** (browser11)
  per-page paint budget, spreadMethod/gradientTransform, gradient strokes, <clipPath> (fixed 2x256 KB scratch).
  **idea** <pattern>; focal point; clipPathUnits=objectBoundingBox; nested clip-path; <mask>/<filter>; import bookmark
  folders as lists.
- **done** (browser12, ntos-e1) zoom (Ctrl +/-/0, Ctrl+wheel, 50-300%); HTTPS error page ("Your connection is not
  private": cause, host, Go back / Try again, no bypass) and "Secure (HTTPS)" / "Not secure" in the status line; tabs
  (up to 8, Ctrl+T/W/Tab/1-8, Ctrl+click, middle-click; a background tab reloads with GET, never re-sends a form).
  **done** Settings > Browser "Keep a history of visited pages" (history=, ntos-f1). **done** (browser13) double-click
  selects a word, Shift+click extends, right-click menu (Copy, Select all, open link in new tab, copy link address);
  history page (Ctrl+H, last 200 in /config/history.txt, Clear); address-bar suggestions from bookmarks and history.
  **done** (browser14) target=_blank and window.open open a tab (a script needs a click in the last 2 s, else "Blocked");
  per-site zoom (64 sites; session-only with history=0; Clear wipes it); tab icons (<link rel=icon>, PNG/ICO, 64 KB cap);
  history file hardening (browser/histfile.c). **done** (browser15) seeded fuzz harness under ASan/UBSan over 14 targets (HTML, CSS, layout/paint, SVG,
  images, deflate, bookmark/history/zoom files, JS bridge, page loads with a mock fetcher; 280,000 inputs clean after
  11 fixes, each kept as a regression file); large-page check (2 MB / 20k elements). **done** (browser16) style
  interning (20k elements in 9 MB; before, content past ~4,000 elements was silently dropped); exact-size table arrays;
  "page too large: shown in part" status; JS add-on fuzz harness (fixed: script error text could forge protocol lines);
  QEMU monkey test (2000 seeded clicks/keys/wheel). **idea** coverage-guided fuzzing; larger layout budget or shared
  line data for very heavy tables; UEFI monkey run. **idea**
  SVG icons; live background tabs; tab reorder/pin. **done** (browser17) Ctrl+Shift+T reopens the last 8 closed tabs;
  session restore offered on the start page (/config/session.txt; not with history=0; wiped by Clear history);
  /favicon.ico fallback with a per-host miss cache. **idea** cache favicon hits per host.
  **idea** triple-click paragraph; cut/paste; search for selection; history search and date groups. **idea** per-site zoom; live background tabs; tab
  reorder/pin/session restore.
  **planned** (browser28, owner decided yes) "proceed anyway" on certificate errors: per host+port, session-only, RAM
  only, behind Details, "Not secure" while active. **no** (owner) form autofill / saved passwords, in any form. **done** print to PDF (Ctrl+P: raster A4 pages to /disk/<title>.pdf, cleaned name, never
  overwrites, disk-full safe; ntos-e1). **idea** PDF text layer; "Print..." menu entry; paper size/margins; print selection.
  **idea**  favicon in the bar; target=_blank as a new tab/window; reader mode; forced dark pages; page-info panel.
  **idea** auto-clean .part files older than 30 days; download history kept in /config.
- **done** JavaScript add-on M1 (decision 58, docs/design/js-addon.md): qjs process over pipes, mirror DOM, watchdog;
  classes, attributes, styles, text, clicks, timers, promises (ntos-e1). **done** M2: DOM mutation (createElement,
  appendChild, innerHTML...), <noscript> hidden, on/off switch (Settings > Add-ons), kill-path test. **done** M3: fetch/XHR
  through the browser (same origin, GET/POST, 256 KB cap), form values, input/change/key/submit events, header-injection
  hardening (decision 67). **done** M4: URLSearchParams/FormData/Headers, key modifiers, form.elements/submit/
  requestSubmit/reset, select options, location + history with popstate (same-origin, decision 69), "JavaScript is
  off" hint (ntos-e1). **done** M5: script-submitted forms same-origin too, 64 KB script values (and the 8 KB line limit that dropped big
  fetch bodies fixed), radio groups, hashchange, relative URLs after pushState, keyCode/code (ntos-e1).
  **done** M6: layout reads (snapshots), document.cookie (HttpOnly protected), cancelable keys with keypress/beforeinput,
  resources after pushState, script-added images loaded (ntos-e1). **planned** ResizeObserver/IntersectionObserver.
  **idea** scrollTo/scrollIntoView; scrollTop of overflow boxes; cookieStore; exact first layout read.
  **idea** cross-origin fetch with CORS and cross-site navigation by scripts; Request object, multipart FormData and
  files; keyCode and cancelable key events (stop the browser's own shortcut); hashchange; relative links after
  pushState; document.cookie; layout reads via a round trip; synchronous innerHTML (JS-side parser); id->node index;
  "JavaScript is off/missing" hint on pages with scripts; Settings hint "install JavaScript". Background: QuickJS-ng (MIT). Size test done (ntos-e1): ~610 KB code + ~145 KB data raw, est. 250-330 KB
  LZMA. Decision: if built, it ships on an add-on disk, trimmed (no BigInt/Proxy/Intl/normalisation tables), with
  lib/ shims (setjmp, malloc, math, strtod, formatting) and SSE state saved for user threads. Big sites will still
  not work. Alternative idea: a tiny custom JS subset interpreter.
- **done** CSS grid (templates with px/%/em/fr/auto/minmax/repeat incl. auto-fill/fit, gaps, line numbers and span,
  grid-template-areas, row-by-row auto-placement, justify/align items and self), @media range syntax and real
  min/max-height queries (relayout on height-only resize when used), float wrap/clear regression tests (ntos-e1).
  **done** grid limits raised to 256 columns / 1000 rows / 1000 items with work caps; place-items/place-self (browser23).
  **idea** grid-template/grid shorthands, grid auto-flow column/dense, named lines, implicit columns, align-content; a float met mid-line placed at
  that line's top (as browsers do); list markers beside floats; aspect-ratio; container queries. **no** subgrid.
- **idea** SameSite on top-level cross-site navigation; a public suffix list for the site heuristic.
- **done** Select popup with more than 8 rows: scroll thumb, wheel, PgUp/PgDn/Home/End, type-to-find (browser6).
- **done** <input type=file> uploads (system file dialog, multipart with the file name only, 16 MB cap, scripts cannot
  set it or open the dialog); type-to-select on a closed <select>; grid-template/grid shorthands, grid-auto-columns,
  grid-auto-flow column/dense (browser24). **done** apps are told about minimise/restore (NTOS_EV_VISIBLE, app.hidden;
  ntos-f1). **done** animations pause while the window is minimised; accept= maps to the file dialog filter, unknown
  types drop it (browser25); the file dialog has an "All files" box (ntos-f1). **done** floats met mid-line go to that line's top,
  list markers beside floats, grid named lines, CSS custom properties and var() (browser26). **done** (browser27)
  border-radius (anti-aliased, rounded images), box-shadow (outer, up to 4 layers), ::before/::after with content,
  attr(), counter(), counter-reset/increment, :is/:where/:not with lists. **planned** object-fit/object-position,
  word-break/overflow-wrap. **idea** inset shadows; rounded clipping of children; rounded shadow shape; elliptical radii;
  gradients with radius; ::marker/::first-line/::placeholder; counters() and nested counter scopes; combinators inside
  :is(). **planned** (browser28) "proceed anyway", see the HTTPS line. **idea** @property, JS
  setProperty('--x'), var() in media queries; :has(); @font-face; @supports; column-count. **idea** file input `multiple`/`capture` and drag-and-drop; occlusion
  (a fully covered window) as hidden.
- **done** srcset, <picture>/<source> (type= skips webp/avif, min/max-width media; dpr 1, sizes= ignored; browser20).
  **done** animated GIF (delays >= 20 ms, disposal, loop count, paused off screen and in background tabs, 8 MB/256 frame
  cap); srcset re-pick on window resize; select popup shrinks on short pages (browser21). **done** WebP: VP8L lossless +
  alpha and VP8 lossy, bit-exact against libwebp, Accept: image/webp, webp <source> taken (browser22, +13.7 KB packed).
  **done** .webp in the image viewer, Paint (open), wallpaper picker and file icons (decoder in gui/image, browser23). **idea** pause animation when the window is
  hidden; APNG; animated WebP; recycle the 48-entry image table; a fuller media query evaluator shared with CSS.
- **idea** Host page renderer (host/render_page.py, HTML to PNG) for visual layout checks (ntos-e1).
- **no** "Full HTML5 + CSS + JS" (every major site): far beyond a floppy-sized browser.

## Display
- **done** Native resolution at boot from EDID, `res=WxH` override, 1920x1200 cap keeping the aspect.
- **done** Live mode change: Bochs/QEMU DISPI driver, compositor + wm resize, SYS_DISPLAY_MODES/SET;
  Settings > Display mode picker saved to `/config/display.conf`, re-applied by the desktop at boot.
- **done** VMware SVGA II driver: live modes in VMware and QEMU `-vga vmware`, FIFO UPDATE per blit (tested in
  real VMware Workstation and QEMU, BIOS + UEFI).
- **idea** VMware SVGA hardware cursor (smoother pointer, no software cursor redraws).
- **done** "Keep this resolution?": after a mode change Settings asks Keep / Go back and reverts by itself after 15 s.
- **idea** UEFI: OVMF does not publish EDID to loaders, real firmware usually does; check on the owner's PCs.
- **idea** VMware "fit guest to window" (needs the VMware tools RPC protocol).
- **idea** UI scaling 1.5x/2x for high-DPI screens.
- **idea** SIMD (SSE2/AVX2) for compositing, image/video decoding and fonts: 2-4x faster drawing.
- **done** virtio-gpu driver (2D): live mode changes in QEMU/KVM guests with virtio-vga (ntos-f1). **idea** virtio-gpu cursor queue (hardware pointer).
- **idea** Intel display control on real PCs (~30 KB; Haiku `intel_extreme`, MIT, as reference).
- **idea** VRAM drive: spare memory of AMD/NVIDIA cards as a RAM drive (~3 KB, no firmware).
- **idea** Intel blitter (2D on the GPU) and hand-written Intel compute kernels: showpieces, low value.
- **no** CUDA (proprietary, impossible); full GPU stacks (5-25 MB per vendor).

## Add-on disks
- **done** Add-on format: `ADDONS/<NAME>.NPK` (manifest + one LZMA stream, `gui/app/addon.h`), `tools/mkaddon.py`,
  `python build.py addons` (packages + a 1.44 MB add-on floppy `build/addons/ADDONS.IMG`). Settings > Add-ons lists
  packages on /disk, /floppy, /cdrom, /usb*, installs into /addons (RAM), removes; add-on apps appear in the Start
  menu; "copy to the NTOS disk" + /config/addons.conf bring them back after a restart (ntos-f1).
- **done** First add-on: **Games** 1.1 (Snake, Solitaire, Blocks: our own designs), 51 KB packed. **idea** more games
  for it (a word game, a sliding puzzle), a "Fonts" add-on, a "Demo videos" add-on.
- **done** /floppy (read-only) for non-boot floppies, FDC drive B, disk-change detection, and swapping the boot
  floppy for an add-on floppy after boot: /config saves wait in a queue until the NTOS floppy is back (ntos-51).
  Settings > Storage says how many changes wait. **idea** writable /floppy; re-queue a save that was in flight
  when the disk was pulled.
- **idea** Add-ons spread over several floppies (for firmware packs over 1.4 MB); signed packages; an add-on that
  adds a driver (kernel modules do not exist yet: drivers would need a module loader first).
- **planned** AMD-Driver add-on: AMD GPU firmware + loader (`docs/design/amd-driver.md`; waiting for the GPU model).
- **idea** Wi-Fi add-on, Bluetooth add-on, Intel SOF audio add-on (all need vendor firmware).
- **idea** Extras that may not fit the main floppy: full font set, demo videos, more apps.

## Drivers
Full list, sizes and owners: `docs/design/drivers.md` (phase 1 emulator-testable, phase 2 real PC).
- **done** Intel igb NIC (82576 / I350 / I210 / I211; I210/I211 are common on desktop boards). Tested on QEMU `igb`
  (PIIX + Q35); real I210/I211 untested.

## Storage and persistence
- **done** /disk + /config write-through (ATA, AHCI, floppy), Claude API key saved with /config.
- **done** Write-behind for slow media (`persist-async`), USB mass storage (boot from a stick), `log=disk`,
  NVMe, ATAPI CD-ROM + ISO9660 at /cdrom (ntos-51). Settings > Storage shows where settings are saved + Save now.
- **doing** (ntos-51, feat/persist, rebasing onto the USB core): blk unregister + pinning (USB stick replug reuses the
  name), panic dump to PANIC.LOG with log=disk (ATA/AHCI/NVMe), AHCI ATAPI, virtio-blk (modern + legacy), SD host
  controller (SDHCI, PIO), write-behind /config on every medium by default (`persist-sync` turns it off).
- **done** Failed saves are not silent: write-behind retries a failed save once, SYS_SYNC / shell `sync` / Settings
  "Save now" report it; FAT failure injection (every write and read position, FAT12/16/32) in the host tests;
  /dev/failwrite test hook behind `failinject` (ntos-51, ntos-f1). **done** a desktop toast when a background
  save keeps failing (/config, /home error, disk full). **done** USB/UAS write and read failure injection (/dev/failwrite, /dev/failread with a device prefix; storage22).
  **idea** injection for barrier/flush failures.
- **done** Panic dump on floppy and USB-stick boots (log=disk; 18 KiB PANIC.LOG on a floppy) with screen text,
  registers and trace; the panic screen says "log saved to disk" (ntos-51, in review). Re-queue of a /config save
  interrupted by a floppy swap (done). Writable /floppy with `floppyrw=1` (done; default read-only).
- **idea** Panic dump without log=disk; USB panic path for EHCI/UHCI/OHCI (xHCI only so far); lock-free xHCI event
  poll for the panic path.
- **done** virtio-blk: completion interrupts (MSI-X/MSI/INTx, polling fallback; legacy I/O-port
  devices too), 4K logical blocks. **idea** virtio-blk: multiqueue, discard. **idea (deferred, decision 73)** block request queue (several
  requests in flight) together with readahead in the ISO/FAT readers; AHCI NCQ. SD: ADMA, 4-bit bus, high speed, hot insertion,
  Intel/Realtek card-reader specifics. ATAPI/SD/virtio hot insertion. A generic `blkio` self-test for new drivers.
- **limit** A pulled boot stick leaves a pinned (dead) blk entry in memory (8 USB storage slots).
- **doing** USB storage (ntos-51): multi-LUN card readers, 1K/2K/4K blocks, READ CAPACITY(16).
- **doing** USB storage (ntos-51, feat/persist in review): READ/WRITE(16) for disks over 2 TB, card insertion polling
  (TEST UNIT READY) with back-off, multi-LUN.
- **done** Removable USB sticks mount at /usb, /usb2... with media events, SYS_MEDIA_LIST / SYS_MEDIA_EJECT (ntos-51);
  a desktop toast (ready / can be taken out / removed; click opens it in Files; "it has add-ons") (ntos-f1).
  **idea** an Eject button in Files and in the toast; Files drive list entries for media.
- **idea** UASP (USB Attached SCSI) for fast USB 3 disks; UEFI multi-LUN test.
- **done** EHCI (USB 2.0) controller driver (ntos-f1): high-speed devices on old PCs and on QEMU's usb-ehci, hubs
  with split transactions; full/low-speed devices handed to the companion UHCI/OHCI (no driver yet).
- **done** UHCI + OHCI drivers (ntos-f1): USB 1.1 controllers, standalone and as EHCI companions; keyboards, mice,
  full-speed hubs, storage.
- **idea** Isochronous on EHCI/UHCI/OHCI (USB audio on old PCs), interrupt-driven completion on all controllers.
- **doing** USB audio class 1 (ntos-e1, in review); CDC-ECM USB Ethernet (ntos-e1) + netdev_unregister for hot-unplug.
- **done** USB Ethernet dongles: Realtek RTL8152/8153/8153B (54 IDs incl. Lenovo/Microsoft docks) and ASIX AX88179/178A,
  OpenBSD ure/axen as reference, framing fuzzed on the host; not yet run on hardware; xHCI picks the vendor config
  (ntos-51). **idea** RTL8156/8157/8159 and RTL8153D; vendor config on EHCI/OHCI/UHCI; interrupt-endpoint link status;
  a dynamic USB driver table (6 of 8 slots used).
- **idea** ECM link-state notifications. **no** (for now) CDC-NCM: QEMU has no
  NCM device to test against, and we do not ship untested drivers.
- **done** virtio-sound playback driver for QEMU/KVM guests (ntos-f1). **idea** virtio-sound capture.
- **done** USB audio Feature Unit volume/mute (ntos-e1). **done** the master volume drives devices with a hardware volume
  control (`hw_volume`). **done** recording: kernel capture path, SYS_AUDIO_CAPTURE/READ, `play rec`, a `micsim` test source (ntos-e1, in review). **idea** `play rec` saves a WAV file; a dropped-frame counter on capture status. **done** HDA capture (hda-duplex; ntos-e1, in review). **idea** AC'97 and virtio-snd capture; mic gain and mute. **idea** USB mic driver, blocked on a test device (QEMU usb-audio is output-only). **idea** UAC2, per-channel balance, HDA/AC'97 codec hardware volume (same `hw_volume` flag).
- **idea** Choose the sound output in Settings when there are several (HDA + USB + HDMI); the mixer drives one today. **idea** UAC2; mixer unregister for unplugged DACs.
- **done** NVMe completion interrupts (polling fallback); NVMe 4K logical blocks for data disks (ntos-51). **idea** boot
  from a 4K NVMe; NVMe: more namespaces, several queues and requests in flight. **no (for now, owner)** virtio-blk/NVMe TRIM:
  needs a blk discard op plus run merging in free_chain, small gain on these volume sizes (idea: blk.discard for runs >= 8). **idea** a request queue in blk.c so a device can have several requests outstanding.
- **done** CD Joliet names (UCS-2 to UTF-8; Rock Ridge preferred when both); El Torito boot catalogue read and logged
  (information only); multi-extent files, contiguous or scattered (up to 8 extents after merging; ntos-51).
  **done** CD media change on IDE, AHCI and USB CD drives (a disc put in mounts at /cdrom and the desktop says
  "CD is ready"; taken out or swapped: unmounted), AHCI error recovery (engine restart, COMRESET) (ntos-51).
  **done** the drive's eject button (GET EVENT STATUS) with the tray locked while a disc is in:
  pressing it ejects like Files does, or refuses while a file is open (ntos-51). **done** bootable NTOS CD (`build.py iso`, ~1.5 MB:
  BIOS floppy emulation + UEFI entry sharing one image; booted from it, settings are read-only and the disc cannot be
  ejected) and a toast when the eject button is refused (ntos-51, ntos-f1). **done** hybrid ISO (dd/Rufus DD mode to a USB
  stick boots on BIOS and UEFI) and settings on a USB stick with NTOSCFG.TXT when booted from CD; Settings > Storage says
  where they go (ntos-51, ntos-f1). **done** "Use USB stick for settings" in Settings > Storage and the shell `usestick MOUNT`
  (SYS_MEDIA_STORE); changes made before the stick took over are kept in /config/ram-backup (ntos-51, ntos-f1).
  **idea** several backup generations or "restore from backup" in Settings. **idea** GPT hybrid. **done** PANIC.LOG always contiguous, created in one step under the volume lock (fat_create_contig; ntos-51). **done** fat_create_contig refuses duplicates and rolls back exactly on a failed write (failure-injection host test on FAT12/16/32; commit() failures deliberately not injected; ntos-51). **done** write-failure injection for every FAT op (injops): fixed directory-before-FAT order, links to unflushed clusters, lost evictions, entry update after a failed commit, rename duplicates, free count drift; mkfat writes FAT32 FSInfo (ntos-51). **idea** failures inside commit() and failing reads in the crash tests; a lost-cluster sweep at mount for a truncate that failed half way. **idea** fat_create_contig for other sector-addressed files.
  **idea** reserve + first allocation under one lock (a boot-time save cannot take the run). **idea** boot from a USB CD drive; audio/blank
  discs in the media table. **done** Eject for a CD in Files and the shell `eject MOUNT` command
  (opens the tray; tested end to end in QEMU, ntos-f1). **done** AHCI SATA hot-plug (port-change interrupts, removable "sataN";
  tested with a simulated unplug only: QEMU cannot hot-plug AHCI, the interrupt path is untested on real hardware).
  **no** hot-plug for ATAPI drives and port multipliers. **done** "Saving N" counts save operations exactly (a /home
  mirror counts as 1). **idea** count files in "Saving N" (per-tree file count for the /home op).
- **done** virtio-blk and NVMe completion interrupts (ntos-51): in QEMU (TCG, 1 CPU) sequential reads went from 36-39 to
  164-181 MiB/s (virtio) and 125-134 to 162-187 MiB/s (NVMe), with the CPU 85-90% idle instead of 100% busy. `blkpoll` on
  the command line forces polling.
- **no** FAT12 loses about 1 cluster in 341 (straddling entries never allocated, for crash safety): analysed by ntos-51,
  ~4 KiB / 0.3% of a floppy; a fix would reorder FAT flushes and leave non-standard disks after a crash. Not worth it.
- **done** Save user files (/home) to disk: opt-in in Settings > Storage ("Save my files"), 1 MiB cap on a floppy /
  64 MiB elsewhere, restored into RAM at boot, full-disk safe (ntos-51 kernel, ntos-f1 Settings). **idea** a size
  limit chooser in Settings; a per-drive "save this drive" flag for /ram drives; /home saves in persist-sync mode;
  re-queue saves when a USB boot stick comes back (done: same serial + label remounts /disk and drains the queue).
- **done** Floppy swap test with /home files; names deleted during the /home restore are not brought back (32-path set).
- **done** "Safely remove" (ntos-51 kernel, ntos-f1 UI): eject refused (-EBUSY, log names the file) while a file is open;
  the NTOS disk on a floppy/USB stick can be ejected from Files (saves written first, async), desktop toasts when it is
  taken out / can be taken out / is back. **done** Cancel eject (Files) and a 60 s no-progress give-up, toast "Could not
  safely remove"; directory handles do not block an eject. **planned** "saving N files" on the busy state (ntos-51 checks the count).
- **idea** Boot-disk identity by serial only for re-formatted sticks.
- **idea** A journal so power cuts cannot tear FAT12 entries at all.

## Networking
- **done** Settings > Network (DHCP / manual), `ifconfig dhcp|static`, network.conf applied at boot.
- **idea** Avoid the brief DHCP request at boot when a static address is saved (kernel could read the config).
- **done** vmxnet3 driver (VMware's fast virtual NIC): QEMU DHCP tested; real VMware activates (host NAT off here).

## Input
- **done** Bigger input queues (typed paste from VMware).
- **done** USB HID report parser (ntos-e1): NKRO keyboards, gaming mice, absolute tablets, media keys.
- **done** Volume/mute keys work everywhere (USB and PS/2 laptop keys); 5-button PS/2 mice; NTOS_KEY_* media codes
  and NTOS_BTN_BACK/FORWARD in include/ntos.
- **done** Settings > Mouse: speed, acceleration, left-handed, natural scrolling (/config/mouse.conf, `mouse` command).
- **done** Shared USB core (`usb_dev` layer, ntos-e1): HID and USB storage are class drivers on it.
- **planned** USB audio (UAC1) on the core (ntos-e1).
- **idea** USB core: interrupt-driven transfer completion instead of polling in usb_bulk, once xHCI has MSI.
- **idea** Play/pause/next/previous keys have no consumer yet (a music player would use them).
- **idea** Horizontal wheel (AC Pan), touchscreens/digitizers, multi-touch. Per-key repeat state for several keys.
- **done** Double-click speed in Settings > Mouse (200-900 ms, with a test box); compositor and apps follow it.
- **idea** Check VMware typed paste again with the bigger queues (owner to test).
- **idea** Audio test "3-stream mix" failed once under heavy host load (11924 of ~16000): make it more tolerant.

## Apps
Candidates discussed (sizes are compressed estimates):
- **done** Terminal app in a window (Start menu): runs /sys/bin/sh over pipes, line editing + history, Ctrl+C ends the running program, Ctrl+L, paste, scrollback 1000 lines; closes on `exit`. **done** ANSI colours (SGR fg/bg, bright, bold, reverse, ESC [ K; palettes per theme in gui/theme.h). **idea** colour `ls`
  output and SGR in the text console (it would print the codes today); cursor movement for full-screen programs.
- **done** Task Manager (ntos-f1): CPU graph (last minute), memory, processes with CPU time + memory, End task;
  shell `ps` / `kill`. **idea** per-thread view, priorities, disk/network graphs.
- **done** Calculator (ntos-f1): decimal arithmetic (16 digits, 0.1+0.2=0.3), %, sqrt, x², 1/x, keyboard, Ctrl+C/V; ~3.5 KB.
- **done** Calendar: click the taskbar clock (month view, today marked, < > / arrows / wheel, Home = today) (ntos-f1).
- **done** Paint (ntos-f1): pen, line, box, oval (Shift: filled), fill, eraser, 4 sizes, 16 colours, right-click
  picks a colour, undo x8, opens PNG/JPEG/BMP, saves PNG (~5 KB). **done** text tool (T; 4 fonts); zoom 100-800% (Ctrl+wheel, View menu). **idea** Paint: select/move/crop,
  resize canvas, pixel grid at 800%. **done** Image Viewer > File > Edit in Paint (Ctrl+E).
- **idea** Notes app; scientific calculator mode; calendar events/reminders.
- **done** Screenshots (ntos-f1): PrtSc saves the screen as a PNG in /pictures (own ~3 KB PNG encoder).
  **done** Alt+PrtSc for one window. **idea** a snipping tool, dynamic-Huffman PNG (~20% smaller files).
- **done** ZIP in Files: extract (double-click / Extract here) and Compress to ZIP; hostile archives refused.
- **idea** GZIP/TAR, ZIP64, an archive icon in Files.
- **idea** Music player: MP3 + OGG, ~30-50 KB.
- **idea** MPEG-1 video, ~30-40 KB (was on hold).
- **idea** PDF viewer (text + images), ~60-100 KB.
- **done** Mines (ntos-f1): 3 board sizes, safe first click, marks, chording; ~3 KB.
- **done** Best times for Mines (per size, /config/mines.conf).
- **done** More games: Snake, Solitaire and Blocks, in the Games add-on (not on the main floppy).
- **done** Picture wallpapers: any PNG/JPEG/BMP from Settings or Image Viewer (ntos-f1). Bundled pictures on the
  add-on disk: **idea**.
- **idea** More fonts (bold/italic families, monospace, wider Unicode), ~50-150 KB.
- **idea** Package-free app installer from /disk, ~5 KB.

## Settings
- **done** Date & time: time zone (34 UTC offsets), PC clock in local time (Windows dual-boot), internet time
  (SNTP, pool.ntp.org, on by default; only corrects NTOS's own clock), set the hardware clock, live seconds.
- **done** Every setting survives a restart: theme and clock format in /config/desktop.conf (they used to live in
  RAM-only /etc), plus time.conf and mouse.conf, applied by init.
- **done** Devices page: PCI devices with their driver (or "No driver"), disks; "Save list to a file" writes
  /disk/DEVICES.TXT so a real PC's hardware list can be brought back. Shell: `devices`.
- **done** Sound: Play test sound; Test microphone (records 3 s with a level bar, plays it back, warns if silent).
  **idea** mic gain/mute; save the recording as WAV; AC'97 / virtio-snd capture; USB microphones.
- **done** Storage: where settings are saved, Save now.
- **done** Appearance: 7 accent colours and 4 drawn wallpaper styles (Shapes, Gradient, Plain, Fox), live in every
  window, saved in desktop.conf (ntos-f1).
- **done** Summer time: EU, US, Australia (south-east) and New Zealand rules; each time zone has its rule; an old
  time.conf is given a rule (ntos-f1).
- **idea** Full tz database (historic rules, more regions) on the add-on disk.
- **done** USB devices in the Devices page and `devices`: port, vendor:product, vendor name, kind, speed, driver.
- **done** Picture wallpaper: Settings > Appearance "Picture" tile and Image Viewer "File > Set as wallpaper";
  the picture is remembered (desktop.conf picture=) and made again at boot.
- **done** Picture tile in Settings shows the chosen picture (follows Image Viewer's Set as wallpaper too).
- **done** Lock screen: Win+L or Shut down > Lock; password set/changed/removed in Settings > Lock screen (salted,
  iterated SHA-256 in /config/lock.conf, never the password); optional lock when NTOS starts (ntos-f1).
- **done** Lock after N minutes idle (Settings > Lock screen > Lock after: Never/1/5/10/15/30 min; SYS_INPUT_IDLE).
  A playing video keeps the screen awake (env.keep_awake). **done** the lock screen shows your
  wallpaper picture, veiled with the theme colour so the text stays readable. **idea** several user accounts.
- **idea** Default apps; notifications settings.

## System / power
- **done** ACPI fixed-feature power and sleep buttons, no AML (ntos-51): power opens Shut down, a second press or a
  press on the lock screen shuts down cleanly; in the text shell the kernel syncs and powers off; sleep says it is not
  available (ntos-f1 desktop side). `noacpibtn` turns it off. **done** RAID-mode storage controller hint (log, Devices
  page in red, saved list). **done** Intel I217/I218/I219 Ethernet (e1000e PCH family, 45 device IDs, every init step logged; written fresh, not yet
  run on real hardware; ntos-51). **done** RTL8125 2.5 GbE (10EC:8125/3000; logged init, not yet run on hardware) and a FAT lost-cluster sweep +
  FAT2 resync once at mount on a writable /disk (walks raw entries; any doubt abandons it; ntos-51). **no** sweeping
  other USB sticks at mount. **done** USB UAS over xHCI streams (QEMU usb-uas: mount, raw verify, FAT write + strict fatcheck; BOT fallback;
  `nouas`); igc I225/I226 2.5 GbE (14 IDs, logged init, not yet run on hardware); kernel log readable: SYS_KLOG_READ
  (256 KiB ring), shell `dmesg`, Settings > Devices "Save system report" (device list + kernel log, for checking
  the untested drivers on a real machine) (ntos-51, ntos-f1). **no** booting from UAS (QEMU firmware cannot).
  **done** console echo of user programs kept out of the kernel log; loader lines (BIOS/UEFI) at the top of it via bootinfo v3 (ntos-51). **done** RTL8126 5 GbE on the RTL8125 path (no microcode; not run on hardware). **done** read-only disk check:
  SYS_FSCK, shell `fsck`, Settings > Storage > Check disk (lost space, cross-links, broken chains, size mismatch,
  FAT copies; ntos-51, ntos-f1). **idea** repair from the check (beyond what the mount sweep fixes). **idea** NIC/PCI
  hot-remove (needs PCI hot-unplug first).
  **done** 19 newest I219 IDs (0x550A-0x5511, 0x57A0/1, 0x57B3-0x57B8); I219 Tx-hang descriptor-flush workaround (not run on
  hardware) (ntos-51). **done** NIC probe guards: PCI class 0x02 and BAR kind/size checked before any register access;
  a failed probe stops the device, then frees rings, mappings and the driver struct (ntos-51, storage21). **idea** NIC
  hot-remove reusing the release functions. **no** per-speed K1 (owner has no datasheet; not guessed). **idea** ASPM. **idea** ACPI interpreter (AML) for
  laptop buttons via EC, battery, AC, lid; sleep (S3); USB system-control power/sleep keys.
- **idea** CPU frequency and temperatures.

## Owner to test on real hardware
- Front-panel USB mouse with hub support (if it fails: board/CPU model).
- VMware typed paste with the bigger input queues.
- Device Manager list (network, sound, storage, touchpad, display) to choose phase 2 drivers. Easier now: boot
  NTOS on the PC, Settings > Devices > "Save list to a file" puts DEVICES.TXT on the boot floppy/stick.
- AMD GPU model for AMD-Driver.
