/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Mutation fuzzing of everything in the browser engine that reads bytes somebody else wrote: HTML, CSS (parser, cascade), layout + paint of the
 * result, SVG, GIF/PNG/JPEG/BMP/ICO, gzip/zlib bodies, the bookmark/history/zoom files, the JS bridge lines, URLs and cookies.
 *
 * Deterministic: every target has a small built-in corpus, a fixed seed list, and input number i of seed s is always the same bytes. All
 * memory the engine asks for comes from a counting allocator, so a leak (live bytes after an iteration), a runaway allocation (a byte cap) and an
 * unchecked out-of-memory (every sixth input fails one chosen allocation) are caught without LeakSanitizer (which Windows does not have).
 * ASan/UBSan catch the rest; a watchdog thread and a per-input time limit catch hangs.
 *
 * Regression corpus: every input that ever found a bug is a file in browser/test/fuzzcorpus/<target>.<name>; the normal run replays them all.
 *
 *   browser_test --fuzz N          N inputs per target (spread over the seed list), default 20000
 *   browser_test --fuzz N T        only target T
 *   browser_test --fuzz-one T S I  write input I of seed S for target T to fuzz_one.bin and run it
 *   browser_test --fuzz-from I     with --fuzz: skip the first I inputs of each seed and print every input number */
#include "btest.h"
#include <stdint.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#endif
#include "../html.h"
#include "../css.h"
#include "../layout.h"
#include "../paint.h"
#include "../svg.h"
#include "../gradient.h"
#include "../gif.h"
#include "../encoding.h"
#include "../bmfile.h"
#include "../histfile.h"
#include "../jsbridge.h"
#include "../url.h"
#include "../cookie.h"
#include "../form.h"
#include "../page.h"
#include "../../gui/image/image.h"

extern const char *bt_fixdir, *bt_testdir;
extern int bt_verbose;

/* ---- the counting allocator ---------------------------------------------------------------------------------------------- */
#define FZ_CAP (96u << 20)                                       /* no iteration may hold more than this */
static struct { size_t live, peak; unsigned long calls, fail_at; int capped; } fm;
struct fzh { size_t n, magic; };                                 /* 16 bytes: keeps the user pointer aligned */
#define FZ_MAGIC 0xF00DFACEu
static void *fz_alloc(void *c, size_t n)
{
    (void)c;
    fm.calls++;
    if (fm.fail_at && fm.calls == fm.fail_at) return 0;          /* the injected out-of-memory */
    if (fm.live + n > FZ_CAP) { fm.capped = 1; return 0; }
    struct fzh *h = malloc(sizeof *h + n);
    if (!h) return 0;
    h->n = n; h->magic = FZ_MAGIC;
    fm.live += n;
    if (fm.live > fm.peak) fm.peak = fm.live;
    return h + 1;
}
static void fz_free(void *c, void *p)
{
    (void)c;
    if (!p) return;
    struct fzh *h = (struct fzh *)p - 1;
    if (h->magic != FZ_MAGIC) { printf("FUZZ: free of a pointer that was not ours\n"); abort(); }
    h->magic = 0;
    fm.live -= h->n;
    free(h);
}
static const struct b_mem fzmem = { 0, fz_alloc, fz_free };

/* ---- random numbers ------------------------------------------------------------------------------------------------------ */
struct rng { uint64_t s; };
static uint32_t rnd(struct rng *r)
{
    uint64_t x = r->s;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    r->s = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}
static uint32_t rn(struct rng *r, uint32_t n) { return n ? rnd(r) % n : 0; }
static void rseed(struct rng *r, uint64_t a, uint64_t b) { r->s = (a * 0x9E3779B97F4A7C15ull) ^ (b * 0xD1B54A32D192ED03ull) ^ 0x1234567; if (!r->s) r->s = 1; for (int i = 0; i < 4; i++) rnd(r); }
static uint64_t fnv(const uint8_t *d, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= d[i]; h *= 1099511628211ull; } return h; }

/* ---- corpus and dictionaries --------------------------------------------------------------------------------------------- */
struct item { uint8_t *d; size_t n; };
#define MAXCORP 64
struct target {
    const char *name;
    void (*run)(const uint8_t *d, size_t n);
    const char *const *seeds;                 /* NULL-terminated built-in corpus */
    const char *const *dict;                  /* NULL-terminated tokens to splice in */
    size_t maxlen;
    struct item corp[MAXCORP];
    int ncorp;
    unsigned long runs; size_t peak; double maxms;
};

static void add_item(struct target *t, const void *d, size_t n)
{
    if (t->ncorp >= MAXCORP || n > t->maxlen) return;
    t->corp[t->ncorp].d = malloc(n + 1);
    memcpy(t->corp[t->ncorp].d, d, n);
    t->corp[t->ncorp].n = n;
    t->ncorp++;
}

static uint8_t *slurp(const char *dir, const char *name, size_t *n)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)l + 1);
    *n = fread(b, 1, (size_t)l, f);
    fclose(f);
    return b;
}

static const char *const html_seeds[] = {
    "<div style='opacity:.5;transform:rotate(3deg)'><div style='position:absolute;z-index:9;width:5px;height:5px'></div></div><div style='opacity:0;transform:none;z-index:auto'>t</div><div style='position:relative;z-index:1;opacity:1;transform:translate(1px,2px) scale(2)'>u</div>"
    "<picture><source type=image/webp srcset='a.webp 2x'><source media='(min-width:100px)' srcset='b.png 1.5x, c.png 640w'><img src=d.png srcset='e.png 1x, f.png 2x, g.png 99999w'></picture>",
    "<!DOCTYPE html><html><head><title>T &amp; t</title><meta charset=utf-8><base href=/x/><style>body{margin:0;background:#eef}p.a>b{color:red}</style></head>"
    "<body><h1 id=top class='a b'>Head</h1><p style='margin:4px;padding:2px'>text <a href=x>link</a> &lt;&#65;&#x42;&copy;&bogus; <b>bold <i>it</b> x</i></p>"
    "<ul><li>one<li>two<ul><li>three</ul></ul><img src=a.png width=20 alt=x><hr><br></body></html>",
    "<table border=1><caption>c</caption><colgroup><col span=2></colgroup><tr><th>a<th>b<tr><td colspan=2>x<td rowspan=3>y<tr><td>z</table><table><td>stray<tr><td>q</table>",
    "<form method=post enctype=multipart/form-data><input type=file name=\"q\\\"x\"><input type=file name=b disabled><input name=a value=1><input type=file name=c></form><form method=get><input type=file name=g></form>",
    "<form action=/go method=post><input name=a value=1><input type=checkbox name=c checked><select name=s><option>1<option selected>2</select>"
    "<textarea name=t>line\n  two</textarea><button name=b value=v>Go</button><input type=file name=f></form>",
    "<div style='display:flex;flex-wrap:wrap;gap:4px'><div style='flex:1 1 50px;height:20px;background:#0f0'>a</div><div style='flex:2;order:-1'>b</div></div>"
    "<div style='display:grid;grid-template-columns:repeat(100000,1px);grid-template-rows:repeat(99999,minmax(1px,1fr));place-items:center end'><p style='grid-column:1/span 99999;grid-row:-99999/5'>x</p><p style='grid-area:2/3/99999/-5;place-self:start'>y</p><p>z</p><p>w</p></div>",
    "<div style='display:grid;grid-template-columns:repeat(2,repeat(2,1fr));grid-template-areas:\"a a\" \"b\" \"\";gap:3px 9px'><i style='grid-area:b'></i><i style='grid-area:nope'></i><i style='grid-row:span 5;grid-column:span 7'></i></div>",
    "<div style='display:grid;grid:auto-flow dense 20px / repeat(3,1fr);gap:2px'><p>a</p><p style='grid-column:span 9'>b</p><p style='grid-row:-3'>c</p></div><div style='display:grid;grid:\"a a\" 30px \"b c\" / auto-flow 1fr;grid-auto-flow:column dense'><i></i><i style='grid-row:5'></i><i style='grid-column:7/span 3'></i></div>",
    "<div style='display:grid;grid-template:\"x\" \"y\" 1fr \"\" / 1fr /;grid-auto-columns:minmax(1px,2fr) 5px;grid-auto-flow:column'><i style='grid-area:y'></i><i></i><i style='grid-row:span 99999'></i></div><div style='display:inline-grid;grid:/auto-flow;grid-auto-flow:dense'></div>",
    "<p style='font:16px/20px monospace'>ab<i style='float:left;width:30px;height:40px'></i>cd<b style='float:right;width:9999px;height:3px'></b>ef<u style='float:left;clear:both;width:5px'></u> gh</p><ul style='padding:0'><li>one<li style='float:left'>two<ol><li>x</ol></ul><div style='float:left;width:50px;height:50px'></div><ul><li>y<li>z</ul>",
    "<div style='display:grid;grid-template-columns:[a] 1fr [b c] repeat(2,[x] 10px) [e-end];grid-template-rows:repeat(99999,[r] 1px) [z];grid-template-areas:\"e e\"'><i style='grid-column:a / x 2'></i><i style='grid-column:e;grid-row:r 99999 / z'></i><i style='grid-area:b / c 5 / x / e-start'></i><i style='grid-column:[ / span 2'></i><i style='grid-column:x 0 / x -3'></i></div>",
    "<div style='width:90px;height:60px;background:#f00;border:5px solid #00f;border-radius:50% 1000px 3px 0/5px'><img src=a.png width=40 height=30 style='border-radius:99999px 0 -5px 50%'><b style='display:block;height:0;border-radius:7px;border:9px dotted'></b><i style='display:inline-block;width:1px;height:1px;border-radius:calc(2px + 3em);border-width:30px 0 40px 1px;border-style:solid'></i><p style='border-top-left-radius:inherit;border-bottom-right-radius:100%;background:rgba(0,0,0,.5);border:1px dashed'>x</p></div>",
    "<div style='width:60px;height:40px;margin:30px;box-shadow:inset 1px 1px red,10px -10px 99999px 99999px rgba(0,0,0,.5),-3px 2px 0 -40px #00f,0 0 8px currentColor, 5px 5px 5px 5px 5px, 1px;border-radius:50%'><i style='box-shadow:inherit;display:block;width:0;height:0'></i><b style='box-shadow:none, 1px 1px;display:block;height:9999px'></b><u style='box-shadow:1px 1px 1px 1px 1px 1px 1px 1px,,;display:block'></u></div>",
    "<style>*::before{content:'['counter(n)']' attr(id);counter-increment:n 5 m;}p::after,p:after{content:'\2022 \41 \';display:block;float:left;position:absolute}li::before{content:counter(a,upper-alpha) counters(a,'.') open-quote;counter-reset:a 99999999999 b -3}ul::before::after{content:'x'}::after::before{content:attr(}</style><ul id=u><li id=a>1<li>2<ol><li>3</ol></ul><p>t<b>b</b></p><div style='counter-reset:n'><i></i></div>",
    "<div style='display:grid;grid-template-columns:1fr 2fr 50px;grid-template-areas:\"a b\" \"c c\"'><p style='grid-area:a'>x</p><p style='grid-column:2/4'>y</p></div>",
    "<div style='position:relative;width:100px;height:60px;overflow:auto'><div style='position:absolute;left:10px;top:5px;width:200px;height:200px;float:left;z-index:-1'></div>"
    "<p style='float:right;width:30%'>f</p><p style='clear:both;text-indent:2em;text-align:justify;line-height:1.5;letter-spacing:1px'>long text long text long text long text long text long text</p></div>",
    "<div style='height:300px;overflow:auto'><div style='position:sticky;top:5px;left:2px;right:3px;bottom:4px;height:20px;width:50%'>s</div><div style='position:relative;z-index:2'>"
    "<div style='position:absolute;z-index:99;left:0;top:0;width:40px;height:40px'></div></div><div style='position:relative'><div style='position:sticky;bottom:0'>b</div>"
    "<div style='position:absolute;z-index:-3;width:9px;height:9px'></div><div style='position:relative;z-index:auto'><div style='position:absolute;z-index:7;top:3px'>d</div></div></div>"
    "<div style='height:900px;width:3000px'></div></div><div style='position:sticky;top:0;left:0;z-index:5'>x</div><div style='position:relative;z-index:1;height:30px;margin-top:-20px'>r</div>",
    "<svg width=40 height=30 viewBox='0 0 40 30'><rect x=1 y=1 width=20 height=10 fill=red /><circle cx=20 cy=15 r=8 stroke=blue fill=none /><path d='M1 1 L10 10 Q 15 20 20 1 C 1 2 3 4 5 6 z' /></svg>"
    "<pre>pre\n  formatted\ttext</pre><textarea><b>raw</textarea><script>if (a<b) x=\"</scr\"+\"ipt>\";</script><!-- comment --><!-- unterminated",
    "<p>unclosed <div><span><a href=#>deep</a></span><center><font size=7 color=red>f</font><marquee>m<blink>b<big><small><sup><sub>s</sub></sup></small></big></blink></marquee></center></div>"
    "<ruby>漢<rt>kan</ruby>\xE2\x82\xAC\xF0\x9F\x98\x80\xC3\x28 bad utf8 <iframe src=x></iframe><object><embed><video controls><source src=a.mp4></video><details open><summary>s</summary>d</details>",
    "<h1>a</h1><h2>b</h2><blockquote>q<cite>c</cite></blockquote><dl><dt>t<dd>d</dl><ol start=3 reversed><li value=9>n</ol><label for=x>l</label><fieldset><legend>l</legend></fieldset>"
    "<p style='background:linear-gradient(to right,#f00 10%,#00f 90%);width:80px;height:30px'></p><p style='background:radial-gradient(circle at 10px 10px,red,blue)'>g</p>",
    0
};
static const char *const html_dict[] = {
    "<div>", "</div>", "<p>", "</p>", "<table>", "<tr>", "<td>", "</table>", "<a href=", "<img src=", " style='", "'", "\"", "<!--", "-->", "<![CDATA[", "]]>", "&amp;", "&#",
    "&#x", "&#0;", "&#xD800;", "&#1114112;", "<svg>", "</svg>", "<style>", "</style>", "<script>", "</script>", "<textarea>", "<select>", "<option>", "<form>", "<input>", "<li>",
    "<br>", "<b>", "</b>", "<i>", "</a>", "<body>", "<html>", "<head>", "<frameset>", "<noscript>", "<title>", "</title>", "<plaintext>", "<xmp>", "<template>", "<?php ?>", "<!DOCTYPE",
    "display:", "none", "float:", "position:absolute", "width:", "100%", "calc(", "px", "em", "-1", "99999999", "2147483647", "\xFF\xFE", "\xC0\x80", "\x00", "\r\n", " colspan=", " rowspan=",
    " id=", " class=", " hidden", " dir=rtl", "=", ">", "<", "/", "\\", 0
};

static const char *const css_seeds[] = {
    "body{margin:0;font:14px/1.4 sans-serif;color:#333;background:#fff url(a.png) no-repeat 10px 20px}h1,h2{margin:.5em 0;border-bottom:1px solid #ccc}a:hover{text-decoration:underline}",
    "@media (min-width:600px) and (max-width:900px){.x{display:none}} @media screen{#a{width:calc(100% - 20px)}} @import url(b.css); @font-face{font-family:f;src:url(f.woff)} @page{margin:1in}",
    "<style>:is(h1,.a,#b,:not(.c,.d)):where(p,:is(i,b)):not(:is(:not(:is(:not(a)))),,){x:y}li:is(:first-child,:nth-child(2n+1)):not([a],[b=c]){a:b}:is(:is(:is(:is(:is(:is(p))))))::before{content:'x'}:is(a b,>c){q:r}:not(){}:is(,{z:z}</style><h1 id=b class=a>x<p><i>y</i></p><ul><li>1<li>2</ul>",
    "div>p+span~b{color:rgba(1,2,3,.5)} ul li:first-child:not(.x)::before{content:'\\2022 ';} [href^='http'][target=_blank]{x:y} :nth-child(2n+1){a:b} p:nth-of-type(odd){c:d} *{box-sizing:border-box}",
    ":root{--a:var(--b,3px);--b:var(--a);--c:rgb(1,2,3);--d: 1fr [x]}.v{width:var(--a);margin:var(--a) var(--zz,4px);color:var(--c);background:var(--c) url(var(--c));grid-template-columns:var(--d) var(--d);font:var(--f,12px serif)}p{--a:1;--a:2px !important;height:calc(var(--a) + var(--b,var(--a,var(--a))))}",
    "p{width:var(} q{width:var(--x,} r{height:var(--x,var(--y,var(--z,var(--w,var(--v,var(--u,var(--t,var(--s,var(--r,1px)))))))))}} s{--:1;---:2;--x:var(;margin:var(--x)var(--x)}",
    ".g{display:grid;grid-template-columns:repeat(3,1fr) minmax(10px,auto);grid-template-rows:auto 1fr;grid-gap:5px 10px;grid-template-areas:'a a b' 'c d d'}.g>*{grid-column:1/-1;grid-row:span 2}",
    ".f{display:flex;flex:1 1 0;flex-flow:row-reverse wrap;justify-content:space-between;align-items:baseline;gap:1em}.t{display:table;border-collapse:collapse;border-spacing:2px 4px}",
    ".bg{background:linear-gradient(45deg,rgba(255,0,0,.8) 0%,#00f 50%,transparent 100%),radial-gradient(ellipse farthest-corner at 50% 50%,red,blue);background-size:cover;aspect-ratio:16/9}",
    "a{color:#f;color:#12345;color:rgb(1,2);color:hsl(400,200%,-5%);margin:1px 2px 3px 4px 5px;padding:-1px;width:1e999px;height:--5px;z-index:99999999999;font-size:999999999pt;line-height:-1}",
    "/* c */ p{color:red !important;color:blue}@media{}@{}}{;;;p{}\"unterminated string url(unterminated .a{x:y",
    0
};
static const char *const css_dict[] = {
    "{", "}", ";", ":", "(", ")", "[", "]", ",", ">", "+", "~", "*", ".", "#", "@media ", "@import ", "@font-face", "@keyframes ", "@supports ", "!important", "calc(", "var(--x)", "url(", "\"", "'", "\\", "/*", "*/",
    ":is(", ":where(", ":not(.a, .b)", "::before", "::after{content:", "content:attr(x)", "content:counter(n)", "counter-increment:n", "counter-reset:n 3", "var(--a)", "var(--b, 1px)", "border-radius:50%", "box-shadow:0 0 5px red", "box-shadow:inset 1px 1px", "border-radius:9999px 1px / 3px", "border-top-left-radius:", "--a:", "--b:var(--a);", "px", "em", "rem", "%", "vh", "vw", "pt", "auto", "inherit", "initial", "none", "block", "inline-block", "flex", "grid", "table", "absolute", "fixed", "sticky", "relative", "float:left", "clear:both",
    "linear-gradient(", "radial-gradient(", "to right", "circle", "ellipse", "rgba(", "hsl(", "#fff", "-1", "0", "999999999", "2147483647", "-2147483648", "1e308", ".5", "span ", "repeat(", "minmax(", "fr",
    ":not(", ":nth-child(", ":hover", "::before", "content:", "background:", "margin:", "padding:", "width:", "height:", "display:", "font:", "border:", "line-height:", "position:", "overflow:", "z-index:", 0
};

static const char *const svg_seeds[] = {
    "<svg xmlns='http://www.w3.org/2000/svg' width='40' height='30' viewBox='0 0 40 30'><rect x='1' y='1' width='20' height='10' rx='2' fill='red' stroke='#000' stroke-width='2'/>"
    "<circle cx='20' cy='15' r='8' fill='rgba(0,0,255,.5)'/><ellipse cx='5' cy='5' rx='3' ry='2'/><line x1='0' y1='0' x2='40' y2='30' stroke='green'/>"
    "<polygon points='1,1 10,1 5,10'/><polyline points='0,0 5,5 10,0' fill='none' stroke='black'/></svg>",
    "<svg viewBox='0 0 100 100'><defs><linearGradient id='g' x1='0' x2='1'><stop offset='0' stop-color='red'/><stop offset='1' stop-color='blue'/></linearGradient><clipPath id='c'><circle cx='50' cy='50' r='30'/></clipPath></defs>"
    "<g transform='translate(10,10) scale(.5) rotate(30) skewX(5) matrix(1 0 0 1 2 3)' opacity='.5'><path d='M10 10 H 90 V 90 h -80 z M 50 50 A 20 20 0 1 1 51 50 S 1 2 3 4 T 5 6' fill='url(#g)' clip-path='url(#c)'/></g>"
    "<use href='#c' x='3'/><text x='1' y='9' font-size='9'>hi</text><image href='x.png'/></svg>",
    "<svg width='1e9' height='-5' viewBox='0 0 0 0'><path d='M 1e308 1e308 L -1e308 5 C 1 2 3 4 5 6 A 1e9 1e9 0 1 1 1 1 Q'/><rect width='-1' height='1e99' rx='1e99'/><circle r='1e99'/>"
    "<g><g><g><g><g><g><g><g><rect width='5' height='5'/></g></g></g></g></g></g></g></g><path d='M0 0 L'/><path d=''/><path d='M'/><path d='z'/><polygon points='1,2,3'/></svg>",
    0
};
static const char *const svg_dict[] = {
    "<svg", "</svg>", "<g ", "</g>", "<path d='", "<rect ", "<circle ", "<use href='#", "<defs>", "<linearGradient ", "<stop ", "<clipPath ", "<text>", " transform='", "translate(", "scale(", "rotate(", "matrix(",
    " viewBox='", " width='", " height='", " fill='", " stroke='", " stroke-width='", " opacity='", " points='", " d='", "url(#", "M ", "L ", "C ", "A ", "Q ", "Z ", "z", "H ", "V ", "S ", "T ", "m ", "l ",
    "1e308", "-1e308", "nan", "inf", "0", "-1", "99999999", "2147483647", ".", "e", "%", "'", "\"", ">", "/>", 0
};

static const char *const bmf_seeds[] = {
    "<!DOCTYPE NETSCAPE-Bookmark-file-1><TITLE>Bookmarks</TITLE><H1>Bookmarks</H1><DL><p><DT><A HREF=\"http://a.example/\" ADD_DATE=\"1\">A &amp; B</A>\n<DT><H3>Folder</H3><DL><p>"
    "<DT><A HREF=\"https://b.example/p?q=1&amp;r=2\">Two</A></DL><p><DT><A HREF=\"javascript:alert(1)\">bad</A><DT><A HREF='ftp://x/'>ftp</A><DT><A HREF=http://c.example/>no quotes</A></DL>",
    "<a href=\"http://x/\">t</a><a href=\"http://y/\"><b>nested</b> t</a><A HREF=\"\">empty</A><a>no href</a><a href=\"http://z/\">unterminated",
    0
};
static const char *const bmf_dict[] = { "<A HREF=\"", "</A>", "\">", "<DT>", "<DL>", "</DL>", "<H3>", "&amp;", "&#", "http://", "https://", "javascript:", "\"", "'", "<", ">", "\r\n", "\t", 0 };

static const char *const hf_seeds[] = {
    "http://a.example/\tA page\nhttps://b.example/p?q=1\tPlain\r\nftp://bad/\tx\nnotab\n\n\t\nhttp://c.example/\ttab\ttab\n",
    "http://h.example/a\tT\x01\x7f\nhttp://i.example/\t\n", 0
};
static const char *const hf_dict[] = { "http://", "https://", "\t", "\n", "\r", "\x00", "\x01", "\x7f", " ", "a", "javascript:", "file:///", "/", "?", "#", 0 };

static const char *const zm_seeds[] = { "a.example\t150\nb.example\t75\nbad host\t120\nc.example\t100\nd.example\t5000\ne.example\t12a\nf/g\t90\n\t80\nh\t\n", "x.org\t300\r\ny.org\t50\n", 0 };
static const char *const zm_dict[] = { "\t", "\n", "\r", "\x00", " ", "/", "0", "1", "9", "99999", "-1", "300", "50", "100", ".", "a", 0 };

static const char *const js_seeds[] = {
    "a 3 class x%20y\nr 3 class\nT 3 hello%20world\nA 3 0 16777217 li class z id new\nS 16777217 0 16777218 text\nD 16777217\nH 3 <b>x</b>%20and%20<i%20title=t>y</i>\nl log%20me\nE err\nh\nR\n. 1\n",
    "F 7 POST http://t/x text/plain body\nN 4 http://t/y\nN 0 /rel\nN 3 -1\nP 0 /p/1 5\nW 3\nY 4\nO a=b;path=/\nZ 1\nV 5 value\nC 5 1\nA 1 0 16777300 div\nA 16777300 0 16777301 span a b c d e f g h i j k l m n o p\n",
    "a 1 style left:1px\nA 4 0 16777400 table\nA 16777400 0 16777401 tr\nA 16777401 0 16777402 td\nS 16777402 0 16777403 cell\nH 16777400 <tr><td>q</td></tr>\nH 3 \nD 4\nD 1\nT 16777403 x\nr 2 id\n",
    0
};
static const char *const js_dict[] = {
    "a ", "r ", "T ", "A ", "S ", "D ", "H ", "F ", "N ", "P ", "W ", "Y ", "O ", "Z ", "V ", "C ", "l ", "E ", "h ", "R ", ". ", " ", "\n", "%20", "%0a", "%", "%zz", "%00", "%25", "1", "2", "3", "4", "5", "0", "-1",
    "16777217", "4294967295", "99999999999", "class", "id", "style", "div", "table", "tr", "td", "script", "style", "<b>", "</b>", "<table>", "http://t/", "javascript:", "data:", 0
};

static const char *const misc_seeds[] = {
    "http://User:pw@Host.Example:8080/a/b/../c/./d?q=1&r=%20x#frag", "../x/y?z#w", "//other.example/p", "javascript:alert(1)", "file:///C:/dir/f.txt", "http://[::1]:80/", "a b c", "HTTP://X/%zz%", "?q", "#f", "",
    "id=1; Path=/a; Domain=.example.com; Expires=Wed, 21 Oct 2037 07:28:00 GMT; Max-Age=60; Secure; HttpOnly; SameSite=Lax", "k=v; Domain=com", "k=; Path=/;", "=x", "a=b; Expires=garbage", 0
};
static const char *const misc_dict[] = { "http://", "https://", "/", "../", "./", "?", "#", "@", ":", "%", "%2e%2e", "\\", "[", "]", "..", ";", "=", ",", " ", "Domain=", "Path=", "Max-Age=", "Expires=", "Secure", "Mon, 01 Jan 1970 00:00:00 GMT", "\x01", 0 };

static const char *const gz_seeds[] = { 0 };
static const char *const bin_dict[] = { "\x00", "\xFF", "\x80", "\x7F", "\x01", "\xFE", "IHDR", "IDAT", "IEND", "PLTE", "tRNS", "\xFF\xD8", "\xFF\xC0", "\xFF\xC4", "\xFF\xDB", "\xFF\xDA", "\xFF\xD9", "GIF89a", "BM", "\x89PNG", 0 };

/* ---- mutation ------------------------------------------------------------------------------------------------------------ */
static size_t mutate(struct rng *r, const struct target *t, uint8_t *buf, size_t n, size_t cap)
{
    static const uint8_t interesting[] = { 0, 1, 0x7F, 0x80, 0xFF, '<', '>', '"', '\'', '&', '{', '}', '(', ')', '\\', ';', ':', '%', '#', '/', '*', '-', ' ', '\n', '\t', '0', '9', 'e', '.' };
    int k = 1 + (int)rn(r, 8);
    while (k--) {
        uint32_t op = rn(r, 12);
        if (!n && op != 5 && op != 2) op = 2;
        switch (op) {
        case 0: buf[rn(r, (uint32_t)n)] ^= (uint8_t)(1u << rn(r, 8)); break;
        case 1: buf[rn(r, (uint32_t)n)] = (uint8_t)rnd(r); break;
        case 2: {                                                   /* insert random bytes */
            size_t at = rn(r, (uint32_t)n + 1), l = 1 + rn(r, 8);
            if (n + l > cap) break;
            memmove(buf + at + l, buf + at, n - at);
            for (size_t i = 0; i < l; i++) buf[at + i] = rn(r, 3) ? interesting[rn(r, sizeof interesting)] : (uint8_t)rnd(r);
            n += l;
            break;
        }
        case 3: {                                                   /* delete a range */
            size_t at = rn(r, (uint32_t)n), l = 1 + rn(r, 1 + (uint32_t)(n - at > 40 ? 40 : n - at));
            if (l > n - at) l = n - at;
            memmove(buf + at, buf + at + l, n - at - l);
            n -= l;
            break;
        }
        case 4: {                                                   /* duplicate a chunk, sometimes many times (deep nesting, long runs) */
            size_t at = rn(r, (uint32_t)n), l = 1 + rn(r, 1 + (uint32_t)(n - at > 48 ? 48 : n - at));
            if (l > n - at) l = n - at;
            uint32_t times = rn(r, 6) ? 1 : 2 + rn(r, 60);
            for (uint32_t i = 0; i < times && n + l <= cap; i++) { memmove(buf + at + l, buf + at, n - at); memcpy(buf + at, buf + at + l, l); n += l; }
            break;
        }
        case 5: case 6: case 7: {                                   /* splice a dictionary token */
            if (!t->dict) break;
            int nd = 0;
            while (t->dict[nd]) nd++;
            const char *tok = t->dict[rn(r, (uint32_t)nd)];
            size_t l = strlen(tok);
            if (!l) l = 1;                                          /* the "\x00" entry */
            size_t at = rn(r, (uint32_t)n + 1);
            if (n + l > cap) break;
            memmove(buf + at + l, buf + at, n - at);
            memcpy(buf + at, tok, l);
            n += l;
            break;
        }
        case 8: buf[rn(r, (uint32_t)n)] = interesting[rn(r, sizeof interesting)]; break;
        case 9: if (n > 1) n = 1 + rn(r, (uint32_t)n - 1); break;                                       /* truncate */
        case 10: {                                                  /* swap two chunks */
            if (n < 4) break;
            size_t a = rn(r, (uint32_t)n / 2), b = n / 2 + rn(r, (uint32_t)n / 2), l = 1 + rn(r, 16);
            if (b + l > n) l = n - b;
            if (a + l > b) l = b - a;
            for (size_t i = 0; i < l; i++) { uint8_t x = buf[a + i]; buf[a + i] = buf[b + i]; buf[b + i] = x; }
            break;
        }
        default: {                                                  /* overwrite with a number: sizes, counts, offsets */
            static const uint32_t nums[] = { 0, 1, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF, 0x80000000u, 0xFFFFFFFFu };
            uint32_t v = nums[rn(r, sizeof nums / sizeof nums[0])];
            size_t at = rn(r, (uint32_t)n);
            for (int i = 0; i < 4 && at + (size_t)i < n; i++) buf[at + (size_t)i] = (uint8_t)(v >> (8 * i));
            break;
        }
        }
    }
    return n;
}

/* ---- helpers shared by the targets --------------------------------------------------------------------------------------- */
static struct rng xr;                                               /* extra randomness of the running input: derived from its bytes, so replays agree */
static void sink_count(void *u, const char *l, size_t n) { (void)l; *(size_t *)u += n; }

#define SW 640
#define SH 480
static uint32_t fpix[SW * SH];
static struct ntos_surface fsurf = { fpix, SW, SH, SW, 0 };
static uint32_t fimg[8 * 8];

static int f_img_cb(void *u, const struct b_node *n, int *w, int *h) { (void)u; (void)n; *w = 1 + (int)rn(&xr, 300); *h = 1 + (int)rn(&xr, 200); return rn(&xr, 4) != 0; }
static int f_pix_cb(void *u, const struct b_node *n, const uint32_t **px, int *w, int *h, int *stride) { (void)u; (void)n; if (!fimg[0]) for (int i = 0; i < 64; i++) fimg[i] = 0xFF000000u | (uint32_t)i * 0x030201u; *px = fimg; *w = 8; *h = 8; *stride = 8; return 1; }
static int f_svg_cb(void *u, const struct b_node *n, const struct b_node **sv) { (void)u; (void)n; (void)sv; return 0; }

/* style + layout + paint + interact with the result. Returns nothing; everything it allocates is freed. */
static void exercise(struct b_doc *doc, int vw, int vh, int deep)
{
    struct b_styles st;
    struct b_layout lay;
    memset(&st, 0, sizeof st);
    memset(&lay, 0, sizeof lay);
    if (b_style_document(&st, doc, vw, vh, 0, 0, 0) != 0 && !doc->arena.oom) { /* style failure is allowed (out of memory) */ }
    struct b_layout_env lenv = { f_img_cb, 0 };
    int rc = b_layout_document(&lay, &fzmem, &st, vw, vh, &lenv, 0);
    if (rc == 0 && lay.root) {
        struct b_view v;
        memset(&v, 0, sizeof v);
        v.theme = &ntos_theme_light;
        v.x = -(int)rn(&xr, 200); v.y = -(int)rn(&xr, 200);
        struct b_paint_env pe = { f_pix_cb, 0, f_svg_cb, 0 };
        struct ntos_gc gc;
        ntos_gc_init(&gc, &fsurf);
        b_paint(&gc, &lay, &v, &pe);
        if (deep) {
            for (int i = 0; i < 6; i++) {
                int px = (int)rn(&xr, (uint32_t)vw + 40) - 20, py = (int)rn(&xr, (uint32_t)lay.height + 40) - 20;
                struct b_hit h;
                struct b_pos p;
                memset(&h, 0, sizeof h);
                b_hit_test(&lay, px, py, &h);
                if (b_nearest_pos(&lay, px, py, &p)) {
                    struct b_pos a, b;
                    b_word_at(p, &a, &b);
                    char tb[256];
                    b_extract_text(&lay, a, b, tb, sizeof tb);
                    v.sel_a = a; v.sel_b = p;
                    v.find = "a";
                }
                b_scroll_wheel(&lay, px, py, (int)rn(&xr, 100) - 50, (int)rn(&xr, 100) - 50);
            }
            b_layout_scroll(&lay, (int)rn(&xr, 3000) - 100, (int)rn(&xr, (uint32_t)lay.height + 100) - 50);        /* sticky and fixed boxes move */
            for (struct b_scroller *sc = lay.scrollers; sc; sc = sc->next) { b_scroller_set(sc, (int)rn(&xr, 2000) - 100); b_scroller_setx(sc, (int)rn(&xr, 2000) - 100); }
            ntos_gc_init(&gc, &fsurf);
            b_paint(&gc, &lay, &v, &pe);
            for (int i = 0; i < 4; i++) { struct b_hit h2; b_hit_test(&lay, (int)rn(&xr, (uint32_t)vw + 40) - 20, (int)rn(&xr, (uint32_t)lay.height + 40) - 20, &h2); }
            struct b_pos np;
            int py2 = 0;
            b_find_next(&lay, "a", 0, 0, &np, &py2);
            b_find_count(&lay, "e");
            struct b_ctlbox cb[16];
            b_layout_controls(&lay, cb, 16);
            ntos_gc_init(&gc, &fsurf);
            b_paint(&gc, &lay, &v, &pe);
        }
    }
    b_layout_free(&lay);
}

/* ---- the targets --------------------------------------------------------------------------------------------------------- */
static void t_html(const uint8_t *d, size_t n)
{
    static const char *const cs[] = { 0, "utf-8", "windows-1252", "iso-8859-1", "shift_jis", "x" };
    struct b_doc *doc = b_html_parse(&fzmem, d, n, cs[rn(&xr, 6)], rn(&xr, 3) ? 0 : 2u << 20);
    if (!doc) return;
    char tb[512];
    b_text_content(doc->root, tb, sizeof tb);
    size_t cnt = 0;
    b_js_send_dom(doc, sink_count, &cnt);
    b_doc_free(doc);
}

static void t_css(const uint8_t *d, size_t n)
{
    /* the sheet alone, as a style attribute, and as an author sheet in a document with elements to match */
    struct b_arena a;
    b_arena_init(&a, &fzmem, 4u << 20);
    struct b_sheet sh;
    b_sheet_init(&sh, &a, 100 + (int)rn(&xr, 1500));
    b_css_parse(&sh, (const char *)d, n, 1);
    b_sheet_index(&sh);
    b_css_parse_decls(&a, (const char *)d, n);
    b_css_parse_decls_base(&a, (const char *)d, n, "http://h/dir/");
    b_arena_free(&a);

    static const char pre[] = "<html><head><style>", mid[] = "</style></head><body class='a b' id=x><div class=a id=b style='";
    static const char post[] = "'><p class='a'><span id=b>t</span><a href=x>l</a></p><ul><li class=b>1<li>2</ul><table><tr><td>c</table></div><input name=q></body></html>";
    size_t cap = sizeof pre + sizeof mid + sizeof post + 2 * n + 8;
    uint8_t *h = malloc(cap);
    size_t o = 0;
    memcpy(h + o, pre, sizeof pre - 1); o += sizeof pre - 1;
    memcpy(h + o, d, n); o += n;
    memcpy(h + o, mid, sizeof mid - 1); o += sizeof mid - 1;
    for (size_t i = 0; i < n; i++) if (d[i] != '\'' && d[i] != '<') h[o++] = d[i];
    memcpy(h + o, post, sizeof post - 1); o += sizeof post - 1;
    struct b_doc *doc = b_html_parse(&fzmem, h, o, "utf-8", 0);
    free(h);
    if (!doc) return;
    exercise(doc, 100 + (int)rn(&xr, 900), 100 + (int)rn(&xr, 700), 0);
    /* a gradient text straight from the input */
    char g[400];
    size_t gl = n < sizeof g - 1 ? n : sizeof g - 1;
    memcpy(g, d, gl); g[gl] = 0;
    struct ntos_gc gc;
    ntos_gc_init(&gc, &fsurf);
    b_gradient_paint(&gc, g, 5, 5, 1 + (int)rn(&xr, 300), 1 + (int)rn(&xr, 300));
    b_doc_free(doc);
}

static void t_layout(const uint8_t *d, size_t n)
{
    struct b_doc *doc = b_html_parse(&fzmem, d, n, "utf-8", 4u << 20);
    if (!doc) return;
    static const int ws[] = { 1, 20, 120, 320, 480, 640, 1024, 1920 };
    exercise(doc, ws[rn(&xr, 8)], 50 + (int)rn(&xr, 800), 1);
    b_doc_free(doc);
}

static const struct b_node *find_svg(const struct b_node *n)
{
    for (; n; n = n->next) {
        if (n->type == B_NODE_ELEMENT && n->tag == B_T_svg) return n;
        const struct b_node *r = n->first ? find_svg(n->first) : 0;
        if (r) return r;
    }
    return 0;
}
static void t_svg(const uint8_t *d, size_t n)
{
    struct b_doc *doc = b_html_parse(&fzmem, d, n, "utf-8", 2u << 20);
    if (!doc) return;
    const struct b_node *sv = find_svg(doc->root);
    if (sv) {
        int w = 0, h = 0;
        b_svg_size(sv, &w, &h);
        for (int i = 0; i < 3; i++) {
            int pw = 1 + (int)rn(&xr, 400), ph = 1 + (int)rn(&xr, 300);
            struct ntos_gc gc;
            ntos_gc_init(&gc, &fsurf);
            b_svg_frame_begin();
            b_svg_paint(&gc, sv, 0xFF336699u, (int)rn(&xr, 200) - 20, (int)rn(&xr, 200) - 20, pw, ph);
        }
    }
    /* as an inline <svg> of a page: through style + layout + paint */
    exercise(doc, 320, 240, 0);
    b_doc_free(doc);
}

static void t_image(const uint8_t *d, size_t n)
{
    struct ntos_image_info info;
    if (ntos_image_info(d, n, &info) == 0 && info.width > 0 && info.height > 0 && (uint64_t)info.width * (uint64_t)info.height <= 4000000u) {
        size_t pxb = (size_t)info.width * (size_t)info.height * 4;
        uint32_t *px = fz_alloc(0, pxb);
        void *work = fz_alloc(0, info.work_size ? info.work_size : 1);
        if (px && work) ntos_image_decode(d, n, px, info.width, work, info.work_size);
        fz_free(0, px); fz_free(0, work);
    }
    int gw, gh;
    if (b_gif_info(d, n, &gw, &gh) == 0 && gw > 0 && gh > 0 && (uint64_t)gw * (uint64_t)gh <= 4000000u) {
        uint32_t *px = fz_alloc(0, (size_t)gw * (size_t)gh * 4);
        if (px) b_gif_decode(d, n, px, gw);
        fz_free(0, px);
    }
    b_is_gif(d, n);
}

/* the animation decoder: scan, then every frame onto canvases (the caller sizes them from the header, like the page does) */
static void t_gif(const uint8_t *d, size_t n)
{
    int w, h, nf, plays;
    if (b_gif_info(d, n, &w, &h) != 0 || (uint64_t)w * (uint64_t)h > 1000000u) return;
    if (b_gif_scan(d, n, &nf, &plays) != 0) return;
    if (nf > 24) nf = 24;
    size_t wh = (size_t)w * (size_t)h;
    uint32_t *out = fz_alloc(0, ((size_t)nf + 1) * wh * 4 + (size_t)nf * 2);
    if (!out) return;
    b_gif_decode_all(d, n, out, nf, (uint16_t *)(out + ((size_t)nf + 1) * wh));
    fz_free(0, out);
}

/* WebP: the container and the lossless/lossy decoders, into a buffer sized from the header like the page does */
static void t_webp(const uint8_t *d, size_t n)
{
    struct ntos_image_info ii;
    if (ntos_image_info(d, n, &ii) != 0 || (uint64_t)ii.width * (uint64_t)ii.height > 1000000u) return;
    uint32_t *px = fz_alloc(0, (size_t)ii.width * (size_t)ii.height * 4);
    void *wk = fz_alloc(0, ii.work_size ? ii.work_size : 1);
    if (px && wk) ntos_image_decode(d, n, px, ii.width, wk, ii.work_size);
    fz_free(0, wk); fz_free(0, px);
}

static void t_body(const uint8_t *d, size_t n)
{
    for (int enc = 0; enc < 3; enc++) {
        uint8_t *out = 0;
        size_t on = 0;
        if (b_decode_body(&fzmem, d, n, enc, rn(&xr, 2) ? 0 : 1 + rn(&xr, 5000), &out, &on) == B_ENC_OK) fz_free(0, out);
    }
}

static int bm_add(void *u, const char *url, const char *title) { (*(int *)u)++; (void)url; (void)title; return 1; }
struct bmcol { struct b_bmf_entry *e; int n; };
static int bm_keep(void *u, const char *url, const char *title)
{
    struct bmcol *c = u;
    if (c->n >= 300) return 0;
    snprintf(c->e[c->n].url, sizeof c->e[0].url, "%s", url);
    snprintf(c->e[c->n].title, sizeof c->e[0].title, "%s", title);
    c->n++;
    return 1;
}
static void t_bmfile(const uint8_t *d, size_t n)
{
    int cnt = 0, rej = 0;
    char *t = malloc(n + 1);
    memcpy(t, d, n); t[n] = 0;
    b_bmf_import(t, n, bm_add, &cnt, &rej);
    static struct b_bmf_entry ent[300];
    struct bmcol c = { ent, 0 };
    b_bmf_import(t, n, bm_keep, &c, &rej);
    free(t);
    static char out[300 * 400];
    size_t on = b_bmf_export(ent, c.n, out, sizeof out);
    int again = 0;                                                  /* what we export we can read back, entry for entry */
    b_bmf_import(out, on, bm_add, &again, &rej);
    if (again != c.n) { printf("FUZZ: bookmark export/import round trip %d != %d\n", again, c.n); bt_fails++; }
}

static void t_histfile(const uint8_t *d, size_t n)
{
    static struct b_hf_entry e[200], e2[200];
    int got = b_hf_parse((const char *)d, n, e, 200);
    static char out[200 * (B_HF_URL + B_HF_TITLE + 8)];
    size_t on = b_hf_format(e, got, out, sizeof out);
    int got2 = b_hf_parse(out, on, e2, 200);
    if (got2 != got) { printf("FUZZ: history round trip %d != %d\n", got2, got); bt_fails++; }
    for (int i = 0; i < got && i < got2; i++) if (strcmp(e[i].url, e2[i].url) || strcmp(e[i].title, e2[i].title)) { printf("FUZZ: history entry %d changed on a round trip\n", i); bt_fails++; break; }
    for (size_t i = 0; i < on; i++) if (out[i] == '\r' || out[i] == 0) { printf("FUZZ: history file has a CR/NUL\n"); bt_fails++; break; }
}

static void t_zoom(const uint8_t *d, size_t n)
{
    struct b_hf_zoom z[64];
    int got = b_hf_zoom_parse((const char *)d, n, z, 64, 50, 300);
    for (int i = 0; i < got; i++) {
        if (z[i].z < 50 || z[i].z > 300 || z[i].z == 100 || !z[i].host[0] || strchr(z[i].host, '/') || strlen(z[i].host) >= B_HF_ZHOST) { printf("FUZZ: bad zoom entry %d\n", i); bt_fails++; }
        for (const char *p = z[i].host; *p; p++) if ((unsigned char)*p <= 32 || (unsigned char)*p >= 127) { printf("FUZZ: zoom host has a control byte\n"); bt_fails++; break; }
    }
}

static void t_js(const uint8_t *d, size_t n)
{
    static const char tpl[] = "<html><head><title>x</title></head><body id=b><div id=a class='x y'>hi <b>there</b><script>1</script></div><p id=c>t</p><table id=t><tr><td>c</table>"
                              "<form id=f action=/g><input name=i value=v><textarea>t</textarea></form><ul><li>1<li>2</ul><noscript><p>ns</p></noscript></body></html>";
    struct b_doc *doc = b_html_parse(&fzmem, (const uint8_t *)tpl, sizeof tpl - 1, "utf-8", 4u << 20);
    if (!doc) return;
    size_t i = 0;
    int lines = 0;
    while (i < n && lines < 400) {
        size_t s = i;
        while (i < n && d[i] != '\n') i++;
        size_t l = i - s;
        if (i < n) i++;
        char buf[1100];
        if (l > sizeof buf - 1) l = sizeof buf - 1;
        memcpy(buf, d + s, l);
        buf[l] = 0;
        for (size_t k = 0; k < l; k++) if (!buf[k]) buf[k] = ' ';    /* the real transport is a text line */
        struct b_js_msg m;
        memset(&m, 0, sizeof m);
        b_js_line(doc, buf, &m);
        lines++;
    }
    size_t cnt = 0;
    b_js_send_dom(doc, sink_count, &cnt);
    for (int k = 0; k < 4; k++) b_js_send_children(doc, 1 + rn(&xr, 40), sink_count, &cnt);
    b_js_hide_noscript(doc);
    exercise(doc, 400, 300, 1);
    b_doc_free(doc);
}

static void t_misc(const uint8_t *d, size_t n)
{
    char a[600], out[600];
    size_t l = n < sizeof a - 1 ? n : sizeof a - 1;
    memcpy(a, d, l); a[l] = 0;
    size_t cut = l ? rn(&xr, (uint32_t)l) : 0;                      /* the first part is a base, the second a reference */
    char base[300], ref[300];
    snprintf(base, sizeof base, "%.*s", (int)(cut < 299 ? cut : 299), a);
    snprintf(ref, sizeof ref, "%s", a + cut);
    b_url_resolve(base, ref, out, sizeof out);
    b_url_resolve("http://base.example/dir/page?x#y", a, out, sizeof out);
    b_url_resolve(a, "../z?q", out, 16);
    b_url_from_input(a, out, sizeof out);
    b_url_from_input(a, out, 8);
    b_url_host(a, out, 40);
    b_url_file_path(a, out, sizeof out);
    b_url_is_http(a); b_url_is_file(a);
    char u[600];
    snprintf(u, sizeof u, "%s", a);
    b_url_strip_fragment(u);
    b_download_name(a, base, out, 64);
    b_urlencode(a, l, out, sizeof out);
    b_urlencode(a, l, out, 7);
    struct b_jar jar;
    b_jar_init(&jar);
    char hdr[800];
    for (int i = 0; i < 6; i++) {
        b_jar_set(&jar, i & 1 ? "https://www.example.com/a/b" : "http://sub.example.com/", a + (i * 7 < (int)l ? i * 7 : 0), 1000 + (uint64_t)i, "http://top.example.com/");
        b_jar_script_set(&jar, "http://www.example.com/", a + (i * 5 < (int)l ? i * 5 : 0), 1000);
    }
    b_jar_header(&jar, "https://www.example.com/a/b/c", 1001, "https://www.example.com/", hdr, sizeof hdr);
    b_jar_header(&jar, a, 1001, a, hdr, sizeof hdr);
    b_jar_script_header(&jar, "http://sub.example.com/", 99999999999ull, hdr, 20);
    b_same_site(a, base);
    b_http_date(a);
    b_jar_clear(&jar);
}

/* ---- whole pages through b_page_load: the image, ICO, SVG and stylesheet paths of page.c ---------------------------------- */
static const uint8_t *pg_body; static size_t pg_len; static int pg_mode;
static int pg_get(void *ctx, const char *url, size_t max, struct b_resp *r)
{
    (void)ctx;
    const uint8_t *src = 0; size_t sl = 0; const char *ct = "text/html";
    static const char html[] = "<html><head><title>T</title><link rel=stylesheet href=s.css><link rel=icon href=/favicon.ico></head><body><h1>x</h1><img src=i.png width=20><img src=j.gif><img src=k.svg>"
                               "<div style='background:url(i.png)'>t</div></body></html>";
    if (!strcmp(url, "http://f/")) {
        if (pg_mode == 0) { src = pg_body; sl = pg_len; } else { src = (const uint8_t *)html; sl = sizeof html - 1; }
    } else if (!strcmp(url, "http://f/s.css")) {
        if (pg_mode == 1) { src = pg_body; sl = pg_len; ct = "text/css"; } else { src = (const uint8_t *)"h1{color:red}"; sl = 13; ct = "text/css"; }
    } else if (pg_mode == 2) {                                       /* every other file is the fuzzed image: it may be PNG, JPEG, GIF, BMP, ICO or SVG */
        src = pg_body; sl = pg_len; ct = "image/png";
    } else { r->status = 404; ct = "text/html"; src = (const uint8_t *)"nf"; sl = 2; }
    if (max && sl > max) { snprintf(r->err, sizeof r->err, "too large"); return -1; }
    if (!r->status) r->status = 200;
    snprintf(r->ctype, sizeof r->ctype, "%s", ct);
    r->data = fz_alloc(0, sl + 1);
    if (!r->data) { snprintf(r->err, sizeof r->err, "out of memory"); return -1; }
    if (sl) memcpy(r->data, src, sl);
    r->data[sl] = 0; r->len = sl;
    return 0;
}
static int pg_cancel(void *c) { (void)c; return 0; }
static void pg_pub(void *u, struct b_page *pg, struct b_layout *lay, int final) { (void)u; (void)pg; (void)final; b_layout_free(lay); fz_free(0, lay); }
static const struct b_fetcher pg_fetch = { 0, pg_get, pg_cancel, 0, 0 };
static void page_run(const uint8_t *d, size_t n, int mode)
{
    pg_body = d; pg_len = n; pg_mode = mode;
    struct b_load ld;
    memset(&ld, 0, sizeof ld);
    ld.mem = &fzmem; ld.fetch = &pg_fetch; ld.viewport_w = 320; ld.viewport_h = 240; ld.publish = pg_pub;
    struct b_page *pg = b_page_load(&ld, "http://f/");
    if (pg) b_page_unref(pg);
}
/* forms: the request a submission builds, with a file picked in every file input (the input's own bytes as name and contents), into buffers of any size */
static int ff_file(void *u, const struct b_node *n, const char **name, const uint8_t **data, size_t *len)
{
    const struct { const uint8_t *d; size_t n; } *in = u;
    if (n->id & 1) return 0;
    static char nm[64];                                                 /* the name must be NUL-terminated */
    size_t k = in->n < sizeof nm - 1 ? in->n : sizeof nm - 1;
    memcpy(nm, in->d, k); nm[k] = 0;
    *name = nm; *data = in->d; *len = in->n;
    return 1;
}
static void ff_walk(const struct b_node *n, const void *in, uint32_t *r, int depth)
{
    if (depth > 100) return;
    for (const struct b_node *c = n; c; c = c->next) {
        if (c->type == B_NODE_ELEMENT && c->tag == B_T_form) {
            struct b_form_state st = { (void *)in, 0, 0, 0, ff_file };
            static struct b_formreq rq;                                  /* ~17 KB: static, the walk recurses */
            size_t up = b_form_upload_size(c, &st), cap = up == (size_t)-1 ? 0 : B_FORM_BODY_MAX + up;
            char *buf = cap ? malloc(cap) : 0;
            *r = *r * 1664525u + 1013904223u;
            if (buf) {
                size_t use = (*r >> 8) % 3 == 0 ? (*r >> 12) % cap : cap;                  /* sometimes too small: an error, never an overrun (ASan) */
                if (b_form_request_big(c, 0, &st, "http://h/p", *r, &rq, buf, use) == 0 && rq.len > use) abort();
                free(buf);
            }
            b_form_request(c, 0, &st, "http://h/p", *r, &rq);
        }
        if (c->first) ff_walk(c->first, in, r, depth + 1);
    }
}
static void t_form(const uint8_t *d, size_t n)
{
    struct b_doc *doc = b_html_parse(&fzmem, d, n, "utf-8", 2u << 20);
    if (!doc) return;
    {                                                                    /* accept= lists: the input as text, into buffers of any size */
        char *z = malloc(n + 1), fl[64];
        if (z) {
            memcpy(z, d, n); z[n] = 0;
            for (size_t cap = 0; cap < sizeof fl; cap += 7) { size_t k = b_accept_filter(z, fl, cap); if (cap && (k >= cap || (k && fl[k]) || strlen(fl) != k)) abort(); }
            free(z);
        }
    }
    struct { const uint8_t *d; size_t n; } in = { d, n };
    uint32_t r = (uint32_t)n * 2654435761u;
    ff_walk(doc->root, &in, &r, 0);
    b_doc_free(doc);
}

static void t_page(const uint8_t *d, size_t n) { page_run(d, n, 0); }
static void t_pagecss(const uint8_t *d, size_t n) { page_run(d, n, 1); }
static void t_pageimg(const uint8_t *d, size_t n) { page_run(d, n, 2); }

/* ---- the driver ---------------------------------------------------------------------------------------------------------- */
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
static struct target targets[] = {
    { "html", t_html, html_seeds, html_dict, 24000 },
    { "css", t_css, css_seeds, css_dict, 8000 },
    { "layout", t_layout, html_seeds, html_dict, 24000 },
    { "svg", t_svg, svg_seeds, svg_dict, 8000 },
    { "image", t_image, 0, bin_dict, 14000 },
    { "gif", t_gif, 0, bin_dict, 4000 },
    { "webp", t_webp, 0, bin_dict, 24000 },
    { "body", t_body, gz_seeds, bin_dict, 60000 },
    { "bmfile", t_bmfile, bmf_seeds, bmf_dict, 8000 },
    { "histfile", t_histfile, hf_seeds, hf_dict, 8000 },
    { "zoom", t_zoom, zm_seeds, zm_dict, 4000 },
    { "jsbridge", t_js, js_seeds, js_dict, 8000 },
    { "misc", t_misc, misc_seeds, misc_dict, 600 },
    { "form", t_form, html_seeds, html_dict, 16000 },
    { "page", t_page, html_seeds, html_dict, 16000 },
    { "pagecss", t_pagecss, css_seeds, css_dict, 8000 },
    { "pageimg", t_pageimg, 0, bin_dict, 14000 },
};
#define NT ((int)(sizeof targets / sizeof targets[0]))
static const uint64_t fz_seeds[] = { 0x1u, 0x9E3779B9u, 0xC0FFEEu, 0xBADC0DEu };
#define NSEED ((int)(sizeof fz_seeds / sizeof fz_seeds[0]))

static const char *fz_cur_target = "?";
static const uint8_t *fz_cur; static size_t fz_cur_n;
static const char *fz_outdir = ".";
static volatile unsigned long long fz_t0;                          /* start of the running input (ms), 0 = idle */

static unsigned long long now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000;
#endif
}

static void save_cur(const char *tag)
{
    char p[600];
    snprintf(p, sizeof p, "%s/fuzz_%s_%s.bin", fz_outdir, tag, fz_cur_target);
    FILE *f = fopen(p, "wb");
    if (f) { fwrite(fz_cur, 1, fz_cur_n, f); fclose(f); printf("FUZZ: input saved to %s (%zu bytes)\n", p, fz_cur_n); fflush(stdout); }
}

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FZ_ASAN 1
void __sanitizer_set_death_callback(void (*cb)(void));
static void on_death(void) { if (fz_cur) save_cur("crash"); }
#endif
#endif

#ifdef _WIN32
static DWORD WINAPI watchdog(LPVOID p)
{
    (void)p;
    for (;;) {
        Sleep(1000);
        unsigned long long t = fz_t0;
        if (t && now_ms() - t > 60000) {
            printf("FUZZ: HANG: target %s, an input has run for more than 60 s\n", fz_cur_target);
            save_cur("hang");
            fflush(stdout);
            _exit(3);
        }
    }
}
#endif

static int fz_fail;
static void run_input(struct target *t, const uint8_t *d, size_t n, const char *what)
{
    uint8_t *copy = malloc(n + 1);                                  /* exact-size heap copy: reads past the end are ASan errors */
    memcpy(copy, d, n);
    copy[n] = 0;
    fz_cur = copy; fz_cur_n = n; fz_cur_target = t->name;
    rseed(&xr, fnv(d, n), 77);
    size_t live0 = fm.live;
    fm.peak = fm.live; fm.calls = 0; fm.capped = 0;
    fm.fail_at = rn(&xr, 6) == 0 ? 1 + rn(&xr, 400) : 0;             /* one input in six: the Nth allocation fails */
    unsigned long long t0 = now_ms();
    fz_t0 = t0 ? t0 : 1;
    t->run(copy, n);
    fz_t0 = 0;
    double ms = (double)(now_ms() - t0);
    fm.fail_at = 0;
    t->runs++;
    if (fm.peak > t->peak) t->peak = fm.peak;
    if (ms > t->maxms) t->maxms = ms;
    if (fm.live != live0) {
        printf("FUZZ: LEAK target %s %s: %zu bytes live after the input (fail_at=%lu)\n", t->name, what, fm.live - live0, fm.fail_at);
        save_cur("leak");
        fm.live = live0;
        fz_fail++;
    }
    if (ms > 4000.0) { printf("FUZZ: SLOW target %s %s: %.0f ms\n", t->name, what, ms); save_cur("slow"); fz_fail++; }
    free(copy);
    fz_cur = 0;
}

static void load_corpus(struct target *t)
{
    if (t->ncorp) return;
    for (int i = 0; t->seeds && t->seeds[i]; i++) add_item(t, t->seeds[i], strlen(t->seeds[i]));
    if (t->run == t_image || t->run == t_pageimg) {
        static const char *const files[] = { "bmp_24_bu.bmp", "bmp_pal8_td.bmp", "jpeg_64x48_420.jpg", "png_pal4_i1f5.png", "png_pillow_rgb.png" };
        char dir[512];
        snprintf(dir, sizeof dir, "%s/../../host/testdata", bt_testdir ? bt_testdir : ".");
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) { size_t n; uint8_t *b = slurp(dir, files[i], &n); if (b) { add_item(t, b, n); free(b); } }
        size_t n;
        uint8_t *b = bt_fixdir ? slurp(bt_fixdir, "tiny.png", &n) : 0;
        if (b) {
            add_item(t, b, n);
            uint8_t ico[22 + 4096];                                  /* an .ico wrapping the PNG */
            memset(ico, 0, 22);
            ico[2] = 1; ico[4] = 1; ico[6] = 2; ico[7] = 2; ico[8] = 0; ico[12] = (uint8_t)n; ico[14] = 22;
            ico[18] = 22;
            ico[14] = (uint8_t)n; ico[15] = (uint8_t)(n >> 8); ico[18] = 22;
            ico[12] = 0;
            ico[14] = (uint8_t)n; ico[15] = (uint8_t)(n >> 8);
            /* ICONDIRENTRY at 6: w h colors res planes(2) bpp(2) size(4) offset(4) */
            memset(ico + 6, 0, 16);
            ico[6] = 2; ico[7] = 2; ico[10] = 1; ico[12] = 32;
            ico[14] = (uint8_t)n; ico[15] = (uint8_t)(n >> 8); ico[18] = 22;
            memcpy(ico + 22, b, n);
            add_item(t, ico, 22 + n);
            free(b);
        }
        static const uint8_t gif[] = { 'G', 'I', 'F', '8', '9', 'a', 2, 0, 2, 0, 0x80, 0, 0, 0, 0, 0, 255, 255, 255, 0x2C, 0, 0, 0, 0, 2, 0, 2, 0, 0, 2, 3, 0x44, 0x82, 0x02, 0, 0x3B };
        add_item(t, gif, sizeof gif);
        add_item(t, "<svg width=4 height=4><rect width=4 height=4 fill=red /></svg>", 61);
    }
    if (t->run == t_webp) {
        static const char *const files[] = { "ll_grad", "ll_alpha", "ll_pal2", "ll_pal16", "ll_noise", "ll_size3x2", "ll_text", "ll_photo", "ll_photo_big", "lo_tiny", "lo_photo_odd", "lo_alpha_q", "lo_filter", "lo_simple", "lo_grad", 0 };
        char dir[512];
        snprintf(dir, sizeof dir, "%s/../../host/testdata/webp", bt_testdir ? bt_testdir : ".");
        for (int i = 0; files[i]; i++) {
            char nm[64];
            size_t n;
            snprintf(nm, sizeof nm, "%s.webp", files[i]);
            uint8_t *b = slurp(dir, nm, &n);
            if (b) { add_item(t, b, n); free(b); }
        }
    }
    if (t->run == t_gif) {                                         /* two frames with disposal 2 and 3, a local-less palette, an interlaced second frame */
        static const uint8_t ag[] = { 0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x02, 0x00, 0x02, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x21, 0xFF, 0x0B, 0x4E, 0x45, 0x54, 0x53, 0x43, 0x41, 0x50, 0x45, 0x32, 0x2E, 0x30, 0x03, 0x01, 0x01, 0x00, 0x00, 0x21, 0xF9, 0x04, 0x08, 0x0A, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00, 0x02, 0x03, 0x4C, 0x98, 0x14, 0x00, 0x21, 0xF9, 0x04, 0x0D, 0x1E, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x40, 0x02, 0x03, 0x94, 0x28, 0x15, 0x00, 0x3B };
        add_item(t, ag, sizeof ag);
    }
    if (t->run == t_body && bt_fixdir) {
        static const char *const files[] = { "hello.l6.gz", "hello.l6.zz", "hello.l6.df", "hello.l0.gz", "hello.l9.zz", "rand.l1.df", "hello.full.gz" };
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) { size_t n; uint8_t *b = slurp(bt_fixdir, files[i], &n); if (b) { add_item(t, b, n); free(b); } }
        static const char *const big[] = { "text.l6.gz" };                 /* a bigger one, truncated to keep an input cheap */
        for (size_t i = 0; i < 1; i++) { size_t n; uint8_t *b = slurp(bt_fixdir, big[i], &n); if (b) { add_item(t, b, n > 3000 ? 3000 : n); free(b); } }
    }
    if (!t->ncorp) add_item(t, "x", 1);
}

/* the file corpus: browser/test/fuzzcorpus/<target>.<name> are replayed as they are and also feed the mutator */
static int replay_dir(struct target *only, int verbose)
{
    char dir[512];
    int n = 0;
    snprintf(dir, sizeof dir, "%s/fuzzcorpus", bt_testdir ? bt_testdir : ".");
    char names[256][96];
    int nn = 0;
#ifdef _WIN32
    char pat[560];
    snprintf(pat, sizeof pat, "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && nn < 256) snprintf(names[nn++], sizeof names[0], "%s", fd.cFileName); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR *dd = opendir(dir);
    struct dirent *de;
    while (dd && (de = readdir(dd))) if (de->d_name[0] != '.' && nn < 256) snprintf(names[nn++], sizeof names[0], "%s", de->d_name);
    if (dd) closedir(dd);
#endif
    for (int i = 0; i < nn; i++) {                                   /* a stable order */
        for (int j = i + 1; j < nn; j++) if (strcmp(names[j], names[i]) < 0) { char tmp[96]; memcpy(tmp, names[i], 96); memcpy(names[i], names[j], 96); memcpy(names[j], tmp, 96); }
    }
    for (int i = 0; i < nn; i++) {
        const char *dot = strchr(names[i], '.');
        if (!dot) continue;
        for (int k = 0; k < NT; k++) {
            if (strlen(targets[k].name) != (size_t)(dot - names[i]) || strncmp(targets[k].name, names[i], (size_t)(dot - names[i]))) continue;
            if (only && only != &targets[k]) continue;
            size_t len;
            uint8_t *b = slurp(dir, names[i], &len);
            if (!b) continue;
            if (verbose) printf("  replay %s\n", names[i]);
            load_corpus(&targets[k]);
            run_input(&targets[k], b, len, names[i]);
            add_item(&targets[k], b, len);
            free(b);
            n++;
        }
    }
    return n;
}

static void gen_input(struct target *t, uint64_t seed, unsigned long i, uint8_t *buf, size_t *n)
{
    struct rng r;
    rseed(&r, seed, i + 1);
    const struct item *it = &t->corp[rn(&r, (uint32_t)t->ncorp)];
    memcpy(buf, it->d, it->n);
    size_t len = it->n;
    if (rn(&r, 10) == 0 && t->ncorp > 1) {                           /* cross two corpus items */
        const struct item *o = &t->corp[rn(&r, (uint32_t)t->ncorp)];
        size_t at = rn(&r, (uint32_t)len + 1), from = rn(&r, (uint32_t)o->n + 1), l = o->n - from;
        if (l > 400) l = 400;
        if (at + l + (len - at) <= t->maxlen) { memmove(buf + at + l, buf + at, len - at); memcpy(buf + at, o->d + from, l); len += l; }
    }
    *n = mutate(&r, t, buf, len, t->maxlen);
}

/* The normal run: replay the regression corpus, then a short smoke run. */
int bt_fuzz_run(unsigned long per_target, const char *only, unsigned long from, int one_t, uint64_t one_seed, unsigned long one_i)
{
    static uint8_t buf[70000];
    static int inited;
    if (!inited) {
        inited = 1;
#ifdef FZ_ASAN
        __sanitizer_set_death_callback(on_death);
#endif
#ifdef _WIN32
        if (per_target > 3000) CreateThread(0, 0, watchdog, 0, 0, 0);
#endif
        if (bt_fixdir) { char *p = malloc(strlen(bt_fixdir) + 8); snprintf(p, strlen(bt_fixdir) + 8, "%s/..", bt_fixdir); fz_outdir = p; }
    }
    fz_fail = 0;
    struct target *sel = 0;
    for (int k = 0; k < NT; k++) { if (only && !strcmp(only, targets[k].name)) sel = &targets[k]; load_corpus(&targets[k]); }
    if (only && !sel) { printf("no fuzz target '%s'\n", only); return 1; }
    if (one_t >= 0) {
        size_t n;
        gen_input(&targets[one_t], one_seed, one_i, buf, &n);
        FILE *f = fopen("fuzz_one.bin", "wb");
        if (f) { fwrite(buf, 1, n, f); fclose(f); }
        run_input(&targets[one_t], buf, n, "one");
        printf("ran %zu bytes, fail=%d\n", n, fz_fail);
        return fz_fail;
    }
    int replayed = replay_dir(sel, bt_verbose);
    unsigned long total = 0;
    for (int k = 0; k < NT; k++) {
        struct target *t = &targets[k];
        if (sel && sel != t) continue;
        unsigned long runs0 = t->runs;
        unsigned long each = per_target / NSEED;
        for (int s = 0; s < NSEED; s++) {
            for (unsigned long i = from < each ? from : each; i < each; i++) {
                size_t n;
                gen_input(t, fz_seeds[s], i, buf, &n);
                if (from) { printf("%s seed %d input %lu\n", t->name, s, i); fflush(stdout); }
                char what[64];
                snprintf(what, sizeof what, "seed %d input %lu", s, i);
                run_input(t, buf, n, what);
            }
        }
        total += t->runs - runs0;
        if (per_target > 3000 || bt_verbose) printf("  fuzz %-9s %6lu inputs, %zu corpus, peak %5zu KB, slowest %4.0f ms\n", t->name, t->runs - runs0, (size_t)t->ncorp, t->peak / 1024, t->maxms);
    }
    CHECK(fz_fail == 0);
    printf("fuzz: %d regression files + %lu mutated inputs over %d seeds, %d failures\n", replayed, total, NSEED, fz_fail);
    return fz_fail;
}

int bt_fuzz_target(const char *name)
{
    for (int k = 0; k < NT; k++) if (!strcmp(name, targets[k].name)) return k;
    return -1;
}


/* ---- a large page: 2 MB of HTML with 20000 elements must lay out and paint within the memory budget and in bounded time -------- */
static size_t big_len;
static char *big_page(int shape, int nelem)
{
    size_t cap = 2u << 20;
    char *b = malloc(cap + 256);
    size_t o = 0;
    o += (size_t)snprintf(b + o, 256, "<html><head><style>p{margin:2px}.r{padding:1px;border:1px solid #ccc}td{padding:1px}</style></head><body>");
    static const char filler[] = "lorem ipsum dolor sit amet consectetur adipiscing elit sed do eiusmod tempor incididunt ut labore et dolore magna aliqua";
    int per = (int)((cap - 600) / (size_t)nelem);                    /* bytes per element: the page ends up about 2 MB */
    if (shape == 3) o += (size_t)snprintf(b + o, 64, "<p>");
    if (shape == 2 || shape == 4) o += (size_t)snprintf(b + o, 64, "<table>");
    for (int i = 0; i < nelem && o + (size_t)per + 64 < cap; i++) {
        switch (shape) {
        case 0: o += (size_t)snprintf(b + o, 200, "<p class=r id=i%d>", i); break;
        case 1: o += (size_t)snprintf(b + o, 64, "<div>"); break;
        case 2: case 4: {
            o += (size_t)snprintf(b + o, 64, "%s<td class=c id=c%d", i % 8 ? "" : "<tr>", i);
            if (shape == 2) { o += (size_t)snprintf(b + o, 16, " x=\""); for (int k = 0; k < per - 90; k++) b[o++] = 'x'; b[o++] = '"'; }
            b[o++] = '>';
            break;
        }
        default: o += (size_t)snprintf(b + o, 64, "<span>"); break;
        }
        int want = per - (shape == 0 ? 20 : 8) - (shape == 1 ? 6 : 7);
        if (shape == 1) want = 20;
        if (shape == 2) want = 30;                                   /* a realistic cell: a few words; the rest of the 100 bytes is markup */                                   /* nested: every element holds a little text */
        for (int k = 0; k < want; k += (int)sizeof filler - 1) { size_t l = sizeof filler - 1; if ((int)l > want - k) l = (size_t)(want - k); memcpy(b + o, filler, l); o += l; }
        if (shape == 0) o += (size_t)snprintf(b + o, 16, "</p>");
        else if (shape == 2 || shape == 4) o += (size_t)snprintf(b + o, 16, "</td>");
        else if (shape == 3) o += (size_t)snprintf(b + o, 16, "</span> ");
    }
    if (shape == 1) for (int i = 0; i < nelem; i++) { memcpy(b + o, "</div>", 6); o += 6; }
    o += (size_t)snprintf(b + o, 64, "</body></html>");
    b[o] = 0;
    big_len = o;
    return b;
}

static double msnow(void) { return (double)now_ms(); }
void test_largepage(void)
{
    static const char *const names[] = { "flat <p>", "nested <div>", "table cells", "inline <span>", "table, heavy" };
    for (int shape = 0; shape < 5; shape++) {
        char *page = big_page(shape, 20000);
        size_t live0 = fm.live;
        fm.peak = fm.live; fm.calls = 0; fm.fail_at = 0; fm.capped = 0;
        double t0 = msnow();
        struct b_doc *doc = b_html_parse(&fzmem, (const uint8_t *)page, big_len, "utf-8", 16u << 20);
        double t1 = msnow();
        CHECK(doc != 0);
        if (!doc) { free(page); continue; }
        int nel = 0;
        for (const struct b_node *n = doc->root; n;) {              /* count the elements */
            nel += n->type == B_NODE_ELEMENT;
            if (n->first) { n = n->first; continue; }
            while (n && !n->next) n = n->parent;
            if (n) n = n->next;
        }
        struct b_styles st;
        struct b_layout lay;
        memset(&st, 0, sizeof st);
        memset(&lay, 0, sizeof lay);
        b_style_document(&st, doc, 1024, 768, 0, 0, 0);
        double t2 = msnow();
        struct b_layout_env lenv = { f_img_cb, 0 };
        rseed(&xr, 5, 5);
        int rc = b_layout_document(&lay, &fzmem, &st, 1024, 768, &lenv, 24u << 20);        /* the same budget as page.c */
        double t3 = msnow();
        int docs_h = lay.height;
        if (lay.root) {
            struct b_view v;
            memset(&v, 0, sizeof v);
            v.theme = &ntos_theme_light;
            struct b_paint_env pe = { f_pix_cb, 0, f_svg_cb, 0 };
            struct ntos_gc gc;
            ntos_gc_init(&gc, &fsurf);
            b_paint(&gc, &lay, &v, &pe);
            v.y = -(docs_h / 2);
            b_paint(&gc, &lay, &v, &pe);
        }
        double t4 = msnow();
        size_t peak = fm.peak - live0;
        int cut = lay.cut, domoom = doc->arena.oom;
        b_layout_free(&lay);
        b_doc_free(doc);
        free(page);
        CHECK(fm.live == live0);
        printf("  large page %-14s %4.2f MB, %5d elements: parse %4.0f ms, style %4.0f ms, layout %4.0f ms%s, paint x2 %4.0f ms, peak %5zu KB, height %d px\n",
               names[shape], (double)big_len / 1048576.0, nel, t1 - t0, t2 - t1, t3 - t2, rc ? " (cut at the memory limit)" : "", t4 - t3, peak / 1024, docs_h);
        if (shape == 4) { CHECK(cut); }                          /* 80-char cells in narrow columns: 13 boxes per cell, over the layout budget: shown in part, no crash */
        else { CHECK(!cut); CHECK(!domoom); }            /* everything else fits: every element styled and laid out */
        CHECK(peak < 90u << 20);                                     /* the memory budget: HTML 4 MB + layout 24 MB + styles, well under the 96 MB cap */
        CHECK(t4 - t0 < 60000.0);                                    /* bounded time, even under ASan */
    }
}

void test_fuzz(void)
{
    bt_fuzz_run(2000, 0, 0, -1, 0, 0);
    test_largepage();
}
