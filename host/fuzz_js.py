#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Mutation fuzzing of the JavaScript add-on's script process (QuickJS + dom.js), built for Windows with -DJS_HOST under ASan/UBSan.

Each input is a whole session in the add-on protocol (docs/design/js-addon.md): `u` the address, the document as `e`/`t` lines, one to three
`x` scripts, `L`, then browser events (c i g K k p s f v b o Y answers...). Scripts come from a small corpus of DOM-heavy snippets and are mutated;
protocol lines are mutated after escaping too, so broken %xx escapes, wrong token counts and unknown ids reach the add-on. Input i of seed s
is always the same bytes (random.Random(seed * 1000003 + i)).

Pass = the process exits 0 (or 3: it gave up after three interrupted runs, as designed), prints nothing on stderr (a sanitizer report), finishes
within the time limit, and every line it printed is a well-formed qjs -> browser line (known type, right token count, numeric ids, valid %xx
escapes) - that is what browser/jsbridge.c's b_js_line expects. The clock is real here (the shipped host build only has a virtual one, which would
make `while(1){}` a true hang instead of the 1.5 s interrupt it is on the OS); the script is compiled from a patched copy of main.c, nothing is edited.

    python host/fuzz_js.py                 smoke: the regression corpus + 120 inputs
    python host/fuzz_js.py --fuzz [N]      N inputs (default 2000) over the fixed seed list
    python host/fuzz_js.py --one SEED I    write input I of SEED to build/host/jsfuzz_one.txt and run it
"""
import os
import random
import re
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import toolchain  # noqa: E402
import build_net as bn  # noqa: E402

OUT = ROOT / "build" / "host"
EXE = OUT / "qjs_fuzz.exe"
DOMJS = ROOT / "addons" / "javascript" / "files" / "dom.js"
Q = ROOT / "third_party" / "quickjs-ng"
CORPUS = Path(__file__).resolve().parent / "jsfuzz_corpus"
SEEDS = [1, 0x9E3779B9, 0xC0FFEE, 0xBADC0DE]
LIMIT_S = 40

DOC = ["e 1 0 html", "e 2 1 head", "e 3 1 body", "e 4 3 div id box class a%20b style color:red", "t 5 4 hello%20world", "e 6 3 ul id list",
       "e 7 6 li class it", "t 8 7 one", "e 9 6 li class it%20sel", "t 10 9 two", "e 11 3 a id lnk href /x", "t 12 11 go",
       "e 13 3 form id f action /go", "e 14 13 input id inp type text name q value v", "e 15 13 input id ck type checkbox name c",
       "e 16 13 select id sel name s", "e 17 16 option value 1", "t 18 17 one", "e 19 3 textarea id ta", "t 20 19 text", "e 21 3 button id btn", "t 22 21 ok",
       "e 23 3 table id t", "e 24 23 tr", "e 25 24 td", "t 26 25 cell", "e 27 3 img id im src a.png alt x"]

SCRIPTS = [
    "console.log(document.title, document.body.children.length, document.getElementById('box').className);",
    "var b=document.getElementById('box'); b.classList.add('x','y'); b.classList.toggle('a'); b.className+=' z'; b.style.display='none'; b.style.cssText='a:b;c:d'; console.log(b.outerHTML);",
    "var e=document.createElement('div'); e.id='n'; e.innerHTML='<p>a<b>b</b></p><!--c--><script>1</script>'; document.body.appendChild(e); console.log(e.children.length, e.firstChild.nodeName);",
    "var l=document.getElementById('list'); for (var i=0;i<30;i++){ var li=document.createElement('li'); li.textContent=i; l.insertBefore(li, l.firstChild); } l.removeChild(l.lastChild); l.replaceChild(document.createTextNode('t'), l.children[2]);",
    "document.querySelectorAll('li.it, #box > *, ul li:first-child, a[href^=\"/\"], div+ul, [id], *').forEach(function(n){ console.log(n.tagName); });",
    "var s=0; document.addEventListener('click', function(e){ s++; e.stopPropagation(); e.preventDefault(); console.log('c', e.target.id); }); window.addEventListener('keydown', function(e){ console.log(e.key, e.keyCode, e.ctrlKey); });",
    "var t=0; var id=setInterval(function(){ t++; console.log('tick', t); if (t>3) clearInterval(id); }, 10); setTimeout(function(){ document.title='x'; }, 5); requestAnimationFrame(function(){ console.log('raf'); });",
    "fetch('/api?x=1',{method:'POST',body:'a=b',headers:{'Content-Type':'application/x-www-form-urlencoded'}}).then(function(r){ return r.text(); }).then(function(t){ console.log(t); }).catch(function(e){ console.log('err', e); });",
    "var x=new XMLHttpRequest(); x.open('GET','/d'); x.onload=function(){ console.log(x.status, x.responseText); }; x.onerror=function(){ console.log('xe'); }; x.send();",
    "history.pushState({a:1},'','/p/1'); history.replaceState(null,'','/p/2?q#h'); window.addEventListener('popstate', function(e){ console.log(location.pathname, JSON.stringify(e.state)); }); console.log(location.href, location.hash, location.search);",
    "location.hash='#a'; location.assign('/x'); location.replace('/y'); location.reload(); history.go(-1); history.back(); history.forward();",
    "var i=document.getElementById('inp'); i.value='abc'; i.addEventListener('input', function(){ console.log(i.value); }); i.addEventListener('change', function(){ console.log('chg'); }); document.getElementById('ck').checked=true; document.getElementById('sel').value='1';",
    "var f=document.getElementById('f'); f.addEventListener('submit', function(e){ e.preventDefault(); console.log('sub'); }); f.submit(); f.requestSubmit && f.requestSubmit();",
    "document.cookie='a=1; Path=/; Max-Age=5'; document.cookie='b=2'; console.log(document.cookie); localStorage.setItem('k','v'); console.log(localStorage.getItem('k'), localStorage.length); sessionStorage.x=1;",
    "var r=document.getElementById('box').getBoundingClientRect(); console.log(r.width, r.top, window.innerWidth, scrollY, document.documentElement.clientHeight, getComputedStyle(document.body).color);",
    "console.log(JSON.stringify({a:[1,2,{b:null}],c:'x'}), JSON.parse('{\"q\":[1,2]}').q.length, [3,1,2].sort().join(), 'abc'.replace(/b/g,'X'), new Date(0).toISOString(), Math.max(1,2), parseInt('12px'), (1e21).toString());",
    "var p=new Promise(function(res,rej){ setTimeout(res, 1, 5); }); p.then(function(v){ console.log('p', v); throw new Error('x'); }).catch(function(e){ console.log(e.message); }).finally(function(){ console.log('f'); }); (async function(){ await null; console.log('a'); })();",
    "try { null.x } catch(e) { console.log(e.name) } try { undefinedFn() } catch(e) { console.log(String(e)) } try { new Array(-1) } catch(e) { console.log(e.name) } throw new Error('boom');",
    "var o=document.getElementById('box').cloneNode(true); o.id='c'; document.body.append(o, 'text', document.createElement('hr')); document.body.prepend(document.createDocumentFragment()); o.before('b'); o.after('a'); o.replaceWith('r'); o.remove && o.remove();",
    "var a=[]; for (var i=0;i<2000;i++) a.push(document.createElement('span')); a.forEach(function(s){ document.body.appendChild(s); s.textContent=String(Math.random()); }); document.body.innerHTML=''; console.log(document.body.children.length);",
    "var s='x'; for (var i=0;i<18;i++) s+=s; document.getElementById('box').setAttribute('data-big', s); document.getElementById('box').textContent=s; document.body.innerHTML=s; console.log(s.length);",
    "var d=document.getElementById('box'); d.dataset.fooBar='1'; d.setAttribute('onclick','x'); d.addEventListener('click', function f(){ d.removeEventListener('click', f); d.click(); }); d.click(); d.dispatchEvent(new Event('x')); d.dispatchEvent(new CustomEvent('y',{detail:1}));",
    "while(true){}",
    "function f(n){ return f(n+1); } f(0);",
    "var a=[]; while(true){ a.push(new Array(100000).fill(1)); }",
    "Object.defineProperty(document,'title',{get:function(){ throw 1 }}); document.title; Object.prototype.toString=null; Array.prototype.push=function(){}; JSON.stringify=null; document.createElement=null;",
    "var n=document.getElementById('t'); n.rows && n.rows.length; n.insertRow && n.insertRow(); document.getElementById('sel').options && document.getElementById('sel').options.length; document.forms && document.forms.length; document.images && document.images[0];",
    "eval('1+'); new Function('return this')(); (0,eval)('var q=1'); Function.prototype.call.call(function(){}); Reflect.ownKeys(window).length; Object.keys(document).length; new Proxy({}, {get(){ throw 2 }}).x;",
    "window.addEventListener('scroll', function(){ console.log(scrollY); }); window.addEventListener('resize', function(){ console.log(innerWidth); }); var e=document.getElementById('box'); e.getBoundingClientRect(); e.offsetWidth; e.scrollIntoView && e.scrollIntoView(); scrollTo(0,10);",
]

EVENTS = ["c 4", "c 11", "c 14", "c 3", "c 99999", "c 0", "i 14 hello", "i 19 x%0ay", "g 15 1", "g 15 0", "g 16 1", "K 14 a 0", "K 14 Enter 0", "K 0 x 7", "K 14 Backspace 3", "k 14 a 0",
          "u http://h.test/a/b?q=1#f", "p 1 http://h.test/a/c", "p 0 http://h.test/a/b#z", "s 13", "f 1 200 text/plain body", "f 2 0 text/plain fail", "f 3 200 application/json %7b%22a%22:1%7d",
          "v 800 600 0 0 800 2000", "v 700 500 0 50 800 2000", "b 4 10 300 200 40", "b 11 0 0 0 0", "o a=1;%20b=2", "o", "Y 4", "z unknown"]

DICT = ["document", "window", "this", "function", "() =>", "{", "}", "(", ")", "[", "]", ";", ",", ".", "=", "==", "'", "\"", "`", "${", "\\", "/*", "*/", "//", "null", "undefined", "NaN", "Infinity", "-1",
        "0", "1e9", "2147483647", "4294967296", "innerHTML", "textContent", "appendChild", "insertBefore", "removeChild", "querySelector", "addEventListener", "dispatchEvent", "setTimeout", "setInterval",
        "fetch", "XMLHttpRequest", "history", "location", "cookie", "classList", "style", "dataset", "children", "parentNode", "nextSibling", "firstChild", "cloneNode", "createElement", "Symbol", "BigInt",
        "new ", "typeof ", "delete ", "void ", "in ", "instanceof ", "async ", "await ", "yield ", "class ", "extends ", "super", "with(", "try{", "}catch(e){", "finally{", "throw ", "return ",
        "%", "%zz", "%0", "%00", "%25", "\x00", "\x7f", "\xff", "\xc3\x28", "\xf0\x9f\x98\x80", "\r", "\t"]


def esc(s):
    return "".join("%%%02x" % ord(c) if c in "% \x7f" or ord(c) < 32 else c for c in s)


def mutate_bytes(rnd, b, maxlen=20000):
    b = bytearray(b)
    for _ in range(1 + rnd.randrange(6)):
        op = rnd.randrange(8)
        if not b:
            op = 2
        if op == 0:
            b[rnd.randrange(len(b))] ^= 1 << rnd.randrange(8)
        elif op == 1:
            b[rnd.randrange(len(b))] = rnd.randrange(256)
        elif op == 2:
            at = rnd.randrange(len(b) + 1)
            b[at:at] = bytes(rnd.randrange(256) for _ in range(1 + rnd.randrange(4)))
        elif op == 3:
            at = rnd.randrange(len(b))
            del b[at:at + 1 + rnd.randrange(12)]
        elif op == 4:
            at = rnd.randrange(len(b))
            n = 1 + rnd.randrange(min(40, len(b) - at))
            chunk = bytes(b[at:at + n])
            b[at:at] = chunk * (1 if rnd.randrange(5) else 2 + rnd.randrange(40))
        elif op in (5, 6):
            tok = rnd.choice(DICT).encode("latin-1")
            at = rnd.randrange(len(b) + 1)
            b[at:at] = tok
        else:
            if len(b) > 1:
                del b[1 + rnd.randrange(len(b) - 1):]
        if len(b) > maxlen:
            del b[maxlen:]
    return bytes(b)


def gen(seed, i):
    """The session for input i of seed, as bytes."""
    rnd = random.Random(seed * 1000003 + i)
    lines = []
    if rnd.randrange(3):
        lines.append(("u " + esc(rnd.choice(["http://h.test/a/b?q=1#f", "http://h.test/", "https://x.example:8443/p", "http://[::1]/", "file:///C:/x", "about:blank", "javascript:1", ""]))).encode())
    doc = list(DOC)
    for _ in range(rnd.randrange(4)):                                          # drop, duplicate or reparent some document lines
        k = rnd.randrange(len(doc))
        op = rnd.randrange(3)
        if op == 0:
            del doc[k]
        elif op == 1:
            doc.insert(k, doc[k])
        else:
            doc[k] = doc[k].replace(" 3 ", " %d " % rnd.choice([0, 1, 4, 99, 16777217, 4294967295]), 1)
        if not doc:
            break
    for d in doc:
        b = d.encode()
        if rnd.randrange(12) == 0:
            b = mutate_bytes(rnd, b, 400)
        lines.append(b)
    for k in range(1 + rnd.randrange(3)):
        src = rnd.choice(SCRIPTS)
        s = src.encode("utf-8")
        if rnd.randrange(3):
            s = mutate_bytes(rnd, s)
        e = esc(s.decode("latin-1")).encode("latin-1")
        lines.append(b"x " + str(90 + k).encode() + b" " + e)
    lines.append(b"L")
    for _ in range(rnd.randrange(13)):
        ev = rnd.choice(EVENTS)
        b = ev.encode()
        if rnd.randrange(4) == 0:
            b = mutate_bytes(rnd, b, 300)
        lines.append(b)
    if rnd.randrange(6) == 0:                                                  # lines out of order, doubled, or with the document sent again
        rnd.shuffle(lines)
    return b"\n".join(lines) + b"\n"


# ---- what the add-on may print ---------------------------------------------------------------------------------------------
TOK = re.compile(rb"^(?:[^\x00-\x20%\x7f]|%[0-9a-f]{2})*$")
ID = re.compile(rb"^[0-9]{1,10}$")
KIND = {  # type: (min tokens, max tokens, tokens that must be ids)
    b"R": (1, 1, ()), b".": (2, 2, (1,)), b"a": (4, 4, (1,)), b"r": (3, 3, (1,)), b"T": (3, 4, (1,)), b"A": (5, 99999, (1, 2, 3)), b"S": (5, 5, (1, 2, 3)),
    b"D": (2, 2, (1,)), b"H": (3, 3, (1,)), b"F": (6, 6, (1,)), b"N": (3, 3, (1,)), b"P": (4, 4, (1,)), b"W": (2, 2, (1,)), b"Y": (2, 2, (1,)),
    b"O": (2, 2, ()), b"Z": (2, 2, (1,)), b"V": (3, 3, (1,)), b"C": (3, 3, (1, 2)), b"l": (2, 2, ()), b"E": (2, 2, ()), b"h": (1, 2, ()),
}


def bad_line(l):
    t = l.split(b" ")
    k = KIND.get(t[0])
    if not k:
        return "unknown line type"
    if not k[0] <= len(t) <= k[1]:
        return "%d tokens" % len(t)
    if t[0] == b"A" and (len(t) - 5) % 2:
        return "A with an odd attribute list"
    for x in t:
        if not TOK.match(x):
            return "bad escape or raw control byte in a token"
    for j in k[2]:
        if not ID.match(t[j]):
            return "token %d is not an id" % j
    return None


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    main_c = (ROOT / "addons" / "javascript" / "main.c").read_text(encoding="utf-8")
    old = "static uint64_t now_ms(void) { return vclock; }"
    assert old in main_c
    patched = OUT / "main_fuzz.c"
    patched.write_text("#include <time.h>\n" + main_c.replace(old, "static uint64_t now_ms(void) { return vclock + (uint64_t)clock() * 1000 / CLOCKS_PER_SEC; }"), encoding="utf-8")
    srcs = [patched] + [Q / f for f in ("quickjs.c", "libregexp.c", "libunicode.c", "dtoa.c")]
    stamp = max([p.stat().st_mtime for p in srcs] + [(ROOT / "addons" / "javascript" / "main.c").stat().st_mtime])
    if EXE.exists() and EXE.stat().st_mtime > stamp:
        return
    san = bn.pick_sanitizers()
    inc = ["-I", str(Q), "-I", str(ROOT / "addons" / "javascript")]
    r = subprocess.run([toolchain.tool("clang"), "-O1", "-g", "-w", "-DJS_HOST", *san, *inc, *map(str, srcs), "-o", str(EXE)], capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[-3000:])
        sys.exit(1)


def run_one(data, env):
    t0 = time.time()
    try:
        r = subprocess.run([str(EXE), str(DOMJS)], input=data, capture_output=True, env=env, timeout=LIMIT_S)
    except subprocess.TimeoutExpired:
        return "HANG (> %d s)" % LIMIT_S, time.time() - t0
    dt = time.time() - t0
    if r.returncode not in (0, 3):
        return "exit code %d" % r.returncode + (": " + r.stderr.decode("latin-1")[:600] if r.stderr else ""), dt
    if r.stderr.strip():
        return "stderr: " + r.stderr.decode("latin-1")[:800], dt
    out = r.stdout.replace(b"\r\n", b"\n")    # the Windows C runtime writes text-mode newlines; a CR inside a line would be escaped (%0d)
    lines = out.split(b"\n")
    if lines and lines[-1] == b"":
        lines.pop()
    if out and not out.endswith(b"\n"):
        return "output does not end in a newline", dt
    if not lines or lines[0] != b"R":
        return "first line is not R: %r" % (lines[:1],), dt
    for l in lines:
        why = bad_line(l)
        if why:
            return "%s: %r" % (why, l[:200]), dt
    return None, dt


def injection_check(env):
    """An error message with newlines in it must stay one E line: the script must not be able to forge protocol lines (N, Z, ". 0") with it."""
    js = "throw new Error('a'+String.fromCharCode(10)+'N 0 http://evil.example/'+String.fromCharCode(10)+'. 0'+String.fromCharCode(13)+'Z 1');"
    data = ("e 1 0 html" + chr(10) + "e 2 1 body" + chr(10) + "x 9 " + esc(js) + chr(10) + "L" + chr(10)).encode()
    r = subprocess.run([str(EXE), str(DOMJS)], input=data, capture_output=True, env=env, timeout=LIMIT_S)
    lines = r.stdout.replace(b"\r\n", b"\n").split(b"\n")
    errs = [l for l in lines if l.startswith(b"E ")]
    forged = [l for l in lines if l.startswith((b"N ", b"Z "))]
    if len(errs) != 1 or forged:
        print("FAIL error text forged protocol lines: %r" % lines)
        return 1
    return 0


def main():
    args = sys.argv[1:]
    build()
    env = bn.asan_env() or dict(os.environ)
    env = dict(env)
    env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
    if args[:1] == ["--one"]:
        seed, i = int(args[1], 0), int(args[2])
        data = gen(seed, i)
        (OUT / "jsfuzz_one.txt").write_bytes(data)
        why, dt = run_one(data, env)
        print("input saved to build/host/jsfuzz_one.txt;", why or "ok", "%.1fs" % dt)
        return 1 if why else 0
    if injection_check(env):
        return 1
    full = args[:1] == ["--fuzz"]
    n = int(args[1]) if full and len(args) > 1 else (2000 if full else 120)
    jobs = []
    for f in sorted(CORPUS.glob("*.txt")):
        jobs.append((f.name, f.read_bytes()))
    per = max(1, n // len(SEEDS))
    for s in SEEDS:
        for i in range(per):
            jobs.append(("seed %#x input %d" % (s, i), (s, i)))
    fails = 0
    slow = 0.0

    def work(job):
        name, d = job
        data = d if isinstance(d, bytes) else gen(*d)
        why, dt = run_one(data, env)
        return name, data, why, dt

    with ThreadPoolExecutor(max_workers=max(2, (os.cpu_count() or 4) - 1)) as ex:
        for name, data, why, dt in ex.map(work, jobs):
            slow = max(slow, dt)
            if why:
                fails += 1
                p = OUT / ("jsfuzz_fail_%d.txt" % fails)
                p.write_bytes(data)
                print("FAIL %s: %s\n     input saved to %s" % (name, why, p))
    print("js fuzz: %d regression files + %d generated inputs, %d failures, slowest %.1f s" % (len(list(CORPUS.glob("*.txt"))), per * len(SEEDS), fails, slow))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
