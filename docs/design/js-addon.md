# JavaScript add-on

Status: M1 done (ntos-e1, feat/js1, batch 23); M2 (DOM mutation, `<noscript>`, on/off switch) done (feat/js2, batch 25). Decision 58: JavaScript runs in a separate process, `qjs`,
on the "javascript" add-on disk. The browser keeps the document, the cascade and the layout; qjs keeps a mirror of
the tree and QuickJS. They talk over two pipes.

## Why a process
A script engine bug or a runaway script can only hurt qjs. It holds no cookies, TLS state or sockets: its whole world
is stdin and stdout (SYS_SPAWN_EX gives it fds 0, 1, 2 and nothing else; 2 is the same pipe as 1). The browser binary
stays one build; the main floppy only carries the small protocol side (~6 KB of code: `browser/jsbridge.c` 3.2 KB,
`apps/netbox/browser_js.c` 2.3 KB, plus a few lines in page.c, browser.c, browser_os.c). The add-on carries QuickJS-ng,
musl's libm and the DOM glue (`dom.js`).

## Files
- `browser/jsbridge.c/.h`: portable; DOM -> lines, lines -> changes of the DOM (host-tested, `browser/test/test_js.c`).
- `apps/netbox/browser_js.c`: spawn, pipes, deadlines, kill; runs on the browser worker thread.
- `addons/javascript/main.c`: qjs: QuickJS host, event loop, watchdog; also builds for Windows (`-DJS_HOST`) for
  `host/test_js.py`.
- `addons/javascript/files/dom.js`: DOM, events, timers, window/document/console; installed as `/addons/javascript/dom.js`.
- `addons/javascript/shim/` + `libcshim.c`: the little libc QuickJS needs (headers, strtod, UTC-only time, entropy).
- `third_party/quickjs-ng`, `third_party/musl-math`: vendored unchanged (MIT), pinned in `README.ntos`.

The add-on installs `/addons/javascript/bin/qjs`. The browser starts a process only when that file exists and the page
has a classic script; otherwise nothing here happens (tested: `browserjsoff`).

## Life of a page
1. The page loads and is published as usual (scripts do not delay the first paint).
2. The worker starts qjs, waits up to 3 s for its `R` line (dom.js loaded), then sends the whole DOM, every script in
   document order (inline text, or `src` fetched by the browser with the page's same-origin rules), and `L`.
3. qjs answers each script and `L` with a batch ending in `. <flags>`. The browser applies a batch's changes, restyles
   from scratch and lays out once when the last expected start-up reply has arrived (not once per script).
4. Later batches come from timers (spontaneous) and clicks (answers).
5. Navigating away, a failed process or an unanswered request kills qjs (BRE_JS final=0); the page keeps what it has.

## Protocol
Text lines ending in `\n`, tokens separated by single spaces. In a token the bytes 0x00-0x20, `%` and 0x7f are written
`%xx` (lower-case hex); everything else, UTF-8 included, is literal. An empty token is two spaces in a row. Node ids are
the browser's document-order ids (`b_node.id`); 0 = no parent.

Browser -> qjs:
- `e <id> <parent> <tag> [<name> <value>]...`: an element with its attributes.
- `t <id> <parent> <text>`: a text node (script/style contents are not sent).
- `x <id> <code>`: run a classic script in global scope (`<id>` = the `<script>` element).
- `L`: DOMContentLoaded, then load.
- `c <id>`: a click on element `<id>` (bubbles to document and window).
- `i <id> <value>` / `g <id> <value>`: input / change on a form control (value; "1"/"0" for check boxes and radios).
  Fast typing is coalesced: only the latest queued `i` for the same control is sent.
- `K <id> <key> <mods>` / `k <id> <key> <mods>`: keydown / keyup on the focused element (`<id>` 0 = body); mods bits
  1 shift, 2 ctrl, 4 alt, 8 meta (M4).
- `u <url>`: the page's URL, sent before the tree (location.*) (M4).
- `p <seq> <url>`: popstate after back/forward between entries of the same document (M4).
- `s <id>`: a form is about to be submitted (answered like a click: `.` bit 0 = prevented).
- `f <id> <status> <content-type> <body>`: the answer to an `F` request; status 0 = failed, the body is then the message (M3).

qjs -> browser:
- `R`: ready (once, first).
- `a <id> <name> <value>` / `r <id> <name>`: setAttribute / removeAttribute.
- `T <id> <text> [<textid>]`: textContent replaced by one text node (id `<textid>` if given); on a text node: its data.
- `A <parent> <before> <id> <tag> [<name> <value>]...`: a new element, inserted before child `<before>` (0 = at the end).
- `S <parent> <before> <id> <text>`: a new text node, inserted the same way.
- `D <id>`: remove the node (never html, head or body).
- `H <id> <html>`: innerHTML set. The browser parses the fragment, copies it into the page and sends the new children
  back as `e`/`t` lines (so they appear in qjs after the current run). Scripts inserted this way do not run.
- `h [<mask>]`: listeners exist; the UI now sends those events. Mask bits: 1 click, 2 input/change, 4 keys,
  8 submit (no mask = 1, the M2 form).
- `F <id> <method> <url> <content-type> <body>`: fetch()/XMLHttpRequest. GET or POST, same origin only (scheme, host and
  port of the page). The browser makes the request with its own HTTP stack (cookies of the page's site) and answers
  `f`. Request body at most 64 KB, response at most 256 KB (larger = status 0). The content type must pass
  `b_js_ctype_ok` (token/token[;param=value], printable, <= 95 bytes) and the HTTP layer refuses control bytes and
  space/colon in header names and percent-encodes bytes <= 0x20 and 0x7f in the path, so a script cannot add
  headers or split the request (decision 67).
- `N <mode> <url>`: location: 0 assign, 1 replace, 2 reload, 3 history.go (the delta in the url field). (M4)
- `P <mode> <url> <seq>`: history.pushState (0) / replaceState (1): the address bar changes, no reload. (M4)
- `W <id>`: form.submit() (no submit event, as in other browsers). (M4)
- `h` mask bit 16: popstate listeners (M4); bit 32: hashchange listeners (M5). `p` is sent when either is set; a
  same-document fragment change also sends `p 0 <url>` (hashchange fires when only the hash changed).
- `V <id> <value>` / `C <id> <0|1>`: a script set a control's value (text, or the option with that value) / checked.
- `l <msg>` / `E <msg>`: console output / uncaught error, to the serial log as `NTOS: js ...`.
- `. <flags>`: end of a batch; bit 0 = the click's default action was prevented.

Ids: the browser's own nodes have ids below 2^24 (document order; nodes it creates for innerHTML take the next one). Nodes
a script creates get ids from 2^24 up, chosen by qjs, so createElement needs no round trip.

Style changes are sent as the element's whole `style` attribute. Repeated changes of the same attribute or text reuse
their storage in the document arena (no growth while a script animates). Everything qjs sends is treated as untrusted:
unknown node ids are ignored, attribute values are capped at 64 KB, and a full arena makes the change fail, not the page.

## Clicks and links
Once an `h` line has arrived the UI sends `c <id>` for every plain click (mouse up without drag) and holds a link click
back until the answer: bit 0 set = not followed, otherwise followed. After at most 800 ms without an answer it is
followed.

## Limits and the watchdog
- Each script, handler or timer run may use 1.5 s (QuickJS interrupt handler, clock checked every ~160k bytecodes).
  Past that the run throws an uncatchable `InternalError: interrupted`; qjs reports it and goes on (tested with
  `while(true){}`). After three interrupted runs qjs exits.
- The browser expects a reply within 5 s of what it sent, else it kills the process ("js unresponsive, killed"; tested
  by `browserjskill` with a raised qjs budget).
- QuickJS memory limit 24 MB, stack 96 KB (the main thread has 128 KB).
- Pipes are 4 KB rings; each side keeps reading while it writes, so they cannot deadlock.
- The DOM keeps up to 256 KB of text per inline script.

## What M1 supports in the page
document.getElementById/querySelector(All) (tags, #id, .class, [attr op value], :first-child, :last-child, and
`,` ` ` `>` `+`), getElementsByClassName/TagName, body/head/documentElement/title/readyState. Element: attributes, id,
className, classList, style (properties, setProperty), dataset, textContent/innerText, tree navigation,
matches/closest/contains, addEventListener/removeEventListener/dispatchEvent/click()/onclick. Events DOMContentLoaded,
load, click with preventDefault/stopPropagation/stopImmediatePropagation and `once`. setTimeout/setInterval/clear*,
requestAnimationFrame (16 ms timer), promises and microtasks, console, localStorage (memory only), navigator,
matchMedia (never matches), getComputedStyle (inline style only). Date is UTC.

M2 adds: createElement, createTextNode, createDocumentFragment, appendChild, insertBefore, removeChild, replaceChild,
remove, append/prepend/before/after/replaceWith, cloneNode, Text.data/nodeValue, innerHTML (set and get), outerHTML (get).
`<noscript>` gets `hidden` when the script process starts (UA rule `[hidden]{display:none}`).

M3 adds: fetch() (Response.text/json/status/ok/headers.get('content-type')) and XMLHttpRequest (open/send,
onload/onreadystatechange, responseText, status); form controls' value and checked (read and write);
input, change, keydown, keyup and submit events with preventDefault. Queued DOM changes are flushed after the
promise jobs of each run, so `fetch(...).then(...)` updates show without waiting for a timer.

M4 adds: URLSearchParams, FormData (from a form, with submitter; sent urlencoded), Headers; key modifiers;
form.elements/length/submit()/requestSubmit()/reset(), element.form/name/type, select options/selectedIndex/
selectedOptions, option.selected; location (href/assign/replace/reload and the URL parts) and history
(pushState/replaceState/back/forward/go/state/length, popstate). Navigation and pushState are same-origin only, checked in
qjs (SecurityError) and again in the browser ("Blocked: a script tried to leave this site"; decision 69). Back/forward
between entries of one document does not reload. When a page has scripts but js=0 or the add-on is missing or does not
start, the status line says so ("JavaScript is off" / "JavaScript add-on not available").

M5 adds: a script-initiated form submit (form.submit(), requestSubmit()) to another site or a non-http(s) action is
refused like script navigation ("NTOS: browser blocked script form"); forms the user submits are unchanged.
Script-set values up to 64 KB (lines from qjs up to 256 KB; longer values travel in br_event.blob); `.checked` on a
radio unchecks its group; hashchange (oldURL/newURL); relative links and form actions resolve against the URL pushState
set; keyCode/code/which on key events (US layout).

M6 adds layout reads, document.cookie, cancelable keys and resources after pushState.

Layout reads use snapshots, not a synchronous round trip: the boxes live on the UI thread, and a synchronous request
would make qjs, the worker and the UI wait on each other. A script's first read of an element sends `Y <id>` (watch);
after every layout the UI sends `b <id> <x> <y> <w> <h>` (page coordinates) for watched elements whose box changed, and
`v <w> <h> <sx> <sy> <dw> <dh>` when the view changes (sent before the first script, so innerWidth/innerHeight are right
from the start). Reads answer from the latest snapshot, so they can be one layout old; the very first read of an element
is 0. At most 64 watched elements; the newest snapshot of an element replaces a queued one. Supported:
offset*/client*/scroll* sizes, getBoundingClientRect/getClientRects, scrollTop/Left on the root, window inner/outer
sizes, scrollX/Y, devicePixelRatio, screen, scroll and resize events.

document.cookie: `O <set-cookie string>` from qjs, `o <cookies>` from the browser (also at load and after each fetch).
The browser's jar is used for the page's URL; HttpOnly cookies are never shown to scripts and a script cannot set,
replace or delete one; Secure and SameSite follow Set-Cookie rules. qjs keeps a local mirror until the answer comes.

Cancelable keys: `h` bit 128 = keydown/keypress/beforeinput listeners. The UI then holds each key for the focused page
element until `Z 0|1` (1 = cancelled) and replays it otherwise; at most 8 held keys, let through after 800 ms without an
answer. Browser shortcuts (Ctrl+L/S/D/B/F/R/Q, F3/F5, Alt+arrows, Alt+Home) are handled first and never reach the page.
keypress and beforeinput (insertText, deleteContent*, insertLineBreak) are new.

After pushState, images, stylesheets, script src and fetch resolve against the new URL (b_page_set_base, same origin).
Images and stylesheets a script adds are now fetched (once each).

Not yet: cross-origin fetch and navigation, multipart FormData and files, Request, script scrolling
(scrollTo/scrollIntoView), scrollTop of inner boxes, ResizeObserver/IntersectionObserver, CSS url() and iframe images
added by scripts; innerHTML children are not readable in the same run.

## Settings switch (M2)
`/config/browser.conf`: plain text, one `key=value` per line; `js=1` or `js=0` (hidden test key: `js_budget_ms=N`, passed
to qjs as `--budget=N`). Unknown keys and lines starting with
`#` are ignored by the reader and kept by any writer. A missing file or key means on. The browser reads it when a
page's scripts would start, so a change applies from the next page load. `js=0` behaves as if the add-on were not
installed. Settings shows the switch only when `/addons/javascript/bin/qjs` exists.

## Tests
`python host/test_js.py` (23 checks; qjs built for Windows, virtual clock); `browser/test/test_js.c` (bridge);
qemutest `browserjs`, `browserjsloop`, `browserjsoff`, `browserjsdom`, `browserjsconf`, `browserjskill` (BIOS and UEFI).
At boot the desktop installs add-ons in parallel with the first page: the browser waits up to 8 s for qjs when
/config/addons.conf lists the add-on and NTOS started less than 90 s ago.
