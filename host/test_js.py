#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Hosted tests of the JavaScript add-on's script process: builds addons/javascript/main.c for Windows (-DJS_HOST: stdio, a virtual
clock, timers drained at end of input), feeds it protocol lines (docs/design/js-addon.md) and checks the lines it answers with.

    python host/test_js.py
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

OUT = ROOT / "build" / "host"
EXE = OUT / "qjs_host.exe"
DOMJS = ROOT / "addons" / "javascript" / "files" / "dom.js"
Q = ROOT / "third_party" / "quickjs-ng"
checks = fails = 0


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    srcs = [ROOT / "addons" / "javascript" / "main.c"] + [Q / f for f in ("quickjs.c", "libregexp.c", "libunicode.c", "dtoa.c")]
    newest = max(p.stat().st_mtime for p in srcs)
    if EXE.exists() and EXE.stat().st_mtime > newest:
        return
    r = subprocess.run([toolchain.tool("clang"), "-O1", "-w", "-DJS_HOST", "-I", str(Q), *map(str, srcs), "-o", str(EXE)], capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[-2000:])
        sys.exit(1)


def esc(s):
    return "".join("%%%02x" % ord(c) if c in "% \x7f" or ord(c) < 32 else c for c in s)


DOC = ["e 1 0 html", "e 2 1 head", "e 3 1 body", "e 4 3 div id box class a%20b", "t 5 4 hello%20world",
       "e 6 3 ul id list", "e 7 6 li class it", "t 8 7 one", "e 9 6 li class it%20sel", "t 10 9 two", "e 11 3 a id lnk href /x", "t 12 11 go"]


def run(script, events=(), doc=DOC):
    lines = list(doc) + ["x 99 " + esc(script), "L"] + list(events)
    r = subprocess.run([str(EXE), str(DOMJS)], input="\n".join(lines) + "\n", capture_output=True, text=True, encoding="utf-8", timeout=60)
    return r.stdout.splitlines(), r.returncode


def check(name, cond, detail=""):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
        print(f"FAIL {name} {detail}")


def logs(out):
    return [l[2:].replace("%20", " ") for l in out if l.startswith("l ")]


def main():
    build()
    out, rc = run("console.log('hi', 1+2, [1,2], {a:1});")
    check("ready+log", rc == 0 and out[0] == "R" and logs(out) == ['hi 3 [1,2] {"a":1}'], out)
    check("flush after script", ". 0" in out)

    out, _ = run("var b = document.getElementById('box'); console.log(b.className, b.textContent, b.tagName, document.body.id === '', document.title === '');")
    check("lookup", logs(out) == ["a b hello world DIV true true"], out)

    out, _ = run("var b = document.getElementById('box'); b.classList.add('x'); b.classList.remove('a'); b.classList.toggle('t'); b.className += ' z'; console.log(b.className)")
    check("classList", "a 4 class a%20b%20x" in out and "a 4 class b%20x" in out and "a 4 class b%20x%20t" in out and logs(out) == ["b x t z"], out)

    out, _ = run("var b = document.getElementById('box'); b.style.display='none'; b.style.backgroundColor='red'; b.style.setProperty('margin-top','2px'); console.log(b.style.display, b.style.getPropertyValue('margin-top')); b.style.display=''")
    check("style", "a 4 style display:none" in out and "a 4 style display:none;background-color:red" in out and "a 4 style background-color:red;margin-top:2px" in out and logs(out) == ["none 2px"], out)

    out, _ = run("var b = document.getElementById('box'); b.setAttribute('data-n', 5); b.removeAttribute('class'); console.log(b.getAttribute('data-n'), b.getAttribute('class'), b.hasAttribute('id'), b.dataset.n); b.dataset.fooBar = 'q';")
    check("attributes", "a 4 data-n 5" in out and "r 4 class" in out and "a 4 data-foo-bar q" in out and logs(out) == ["5 null true 5"], out)

    out, _ = run("document.getElementById('box').textContent = 'new text'; var s = document.getElementById('box'); console.log(s.textContent, s.childNodes.length)")
    check("textContent", any(l.startswith("T 4 new%20text ") for l in out) and logs(out) == ["new text 1"], out)

    out, _ = run("console.log(document.querySelectorAll('li').length, document.querySelector('li.sel').textContent, document.querySelectorAll('ul > li.it').length, "
                 "document.querySelector('#list li:first-child').textContent, document.querySelector('[href]').id, document.querySelector('div, a').id, "
                 "document.getElementsByClassName('it').length, document.getElementById('nope'), document.querySelector('li').closest('ul').id, document.querySelector('li').matches('ul li'))")
    check("selectors", logs(out) == ["2 two 2 one lnk box 2 null list true"], out)

    out, _ = run("var b=document.getElementById('box'); console.log(b.parentNode.tagName, b.nextElementSibling.id, b.previousElementSibling, document.body.children.length, b.firstChild.nodeType, b.parentElement.localName, b.contains(b.firstChild))")
    check("tree", logs(out) == ["BODY list null 3 3 body true"], out)

    out, _ = run("document.addEventListener('DOMContentLoaded', function(e){ console.log('dcl', document.readyState, e.type); });"
                 "window.addEventListener('load', function(){ console.log('load', document.readyState); }); console.log('before', document.readyState);")
    check("DOMContentLoaded+load", logs(out) == ["before loading", "dcl interactive DOMContentLoaded", "load complete"], out)

    click = ["c 7"]
    out, _ = run("var li=document.querySelectorAll('li')[0], ul=document.getElementById('list');"
                 "li.addEventListener('click', function(e){ console.log('li', e.target.tagName, e.currentTarget.tagName, this === li); });"
                 "ul.addEventListener('click', function(e){ console.log('ul', e.target.tagName); });"
                 "document.addEventListener('click', function(){ console.log('doc'); }); window.addEventListener('click', function(){ console.log('win'); });", click)
    check("click bubbles", logs(out)[-4:] == ["li LI LI true", "ul LI", "doc", "win"] and "h 1" in out, out)
    check("click flag 0", out[-1] == ". 0", out)

    out, _ = run("var l=document.getElementById('lnk'); l.addEventListener('click', function(e){ e.preventDefault(); console.log('prevented'); });", ["c 12"])
    check("preventDefault flag", logs(out)[-1] == "prevented" and out[-1] == ". 1", out)

    out, _ = run("var n=0; document.getElementById('box').addEventListener('click', function(e){ console.log('first'); e.stopImmediatePropagation(); });"
                 "document.getElementById('box').addEventListener('click', function(){ console.log('second'); });"
                 "document.body.addEventListener('click', function(){ console.log('body'); });"
                 "document.getElementById('list').onclick = function(){ console.log('onclick'); };", ["c 4", "c 7"])
    check("stopImmediatePropagation + onclick", logs(out) == ["first", "onclick", "body"], out)

    out, _ = run("var k=0; var b=document.getElementById('box'); b.addEventListener('click', function(){ k++; console.log('once', k); }, {once:true});", ["c 4", "c 4"])
    check("once", logs(out).count("once 1") == 1 and "once 2" not in logs(out), out)

    out, _ = run("setTimeout(function(){ console.log('t100'); }, 100); setTimeout(function(){ console.log('t10'); }, 10);"
                 "var n=0; var iv=setInterval(function(){ n++; console.log('iv'+n); if(n==3) clearInterval(iv); }, 30);"
                 "var c=setTimeout(function(){ console.log('never'); }, 20); clearTimeout(c); setTimeout(function(a,b){ console.log('args', a, b); }, 5, 'x', 'y');")
    check("timers", logs(out) == ["args x y", "t10", "iv1", "iv2", "iv3", "t100"], out)

    out, _ = run("throw new Error('boom');")
    check("script error reported", any(l.startswith("E ") and "boom" in l for l in out) and out[-1] == ". 0", out)
    out, _ = run("setTimeout(function(){ nope(); }, 1); document.addEventListener('DOMContentLoaded', function(){ console.log('still'); });")
    check("handler errors do not stop", "still" in logs(out) and any(l.startswith("E ") and "nope" in l for l in out), out)

    # M2: structure changes go back as A/S/D/H lines with the script's own ids (from 1<<24)
    out, _ = run("var p=document.createElement('p'); p.className='n'; p.textContent='hey'; document.body.appendChild(p);")
    A = [l.split(" ") for l in out if l.startswith("A ")]
    check("createElement+appendChild", len(A) == 1 and A[0][1] == "3" and A[0][2] == "0" and int(A[0][3]) >= 1 << 24 and A[0][4:] == ["p", "class", "n"] and any(l.startswith("S ") and l.endswith(" hey") for l in out), out)
    out, _ = run("var b=document.getElementById('box'), d=document.createElement('i'); document.getElementById('list').insertBefore(d, document.getElementById('list').children[1]);")
    A = [l.split(" ") for l in out if l.startswith("A ")]
    check("insertBefore names the sibling", len(A) == 1 and A[0][1] == "6" and A[0][2] == "9" and A[0][4] == "i", out)
    out, _ = run("var t=document.createTextNode('x'); document.getElementById('box').appendChild(t); t.data='y'; document.getElementById('lnk').remove(); document.getElementById('list').removeChild(document.getElementById('list').firstElementChild);")
    check("text data, remove, removeChild", any(l.startswith("S 4 0 ") and l.endswith(" x") for l in out) and any(l.startswith("T 16") and l.endswith(" y") for l in out) and "D 11" in out and "D 7" in out, out)
    out, _ = run("var d=document.createElement('div'); var s=document.createElement('span'); d.appendChild(s); s.textContent='q'; document.body.appendChild(d); console.log(d.innerHTML)")
    check("detached subtree is announced whole", [l.split(" ")[4] for l in out if l.startswith("A ")] == ["div", "span"] and logs(out) == ["<span>q</span>"], out)
    out, _ = run("var b=document.getElementById('box'); b.innerHTML='<b>x</b> &amp; y'; console.log(b.childNodes.length, b.innerHTML)")
    check("innerHTML set goes to the browser", "H 4 <b>x</b>%20&amp;%20y" in out and logs(out) == ["0 "], out)
    out, _ = run("var d=document.createElement('div'); d.innerHTML='<b>x</b>'; document.body.appendChild(d);")
    check("innerHTML on a detached element is sent when it is attached", [l.split(" ")[0] for l in out if l[:2] in ("A ", "H ")] == ["A", "H"], out)
    out, _ = run("var f=document.createDocumentFragment(); f.append(document.createElement('a'), 'text'); document.body.append(f); var c=document.getElementById('list').cloneNode(true); console.log(c.children.length, c.id, f.childNodes.length)")
    check("fragment, append, cloneNode", logs(out) == ["2 list 0"] and len([l for l in out if l.startswith("A ")]) == 1 and len([l for l in out if l.startswith("S ")]) == 1, out)
    # the reply to an H line: new children arrive as e/t lines and are mirrored (ids below 1<<24)
    out, _ = run("var b=document.getElementById('box'); b.innerHTML='z'; setTimeout(function(){ console.log(b.childNodes.length, b.firstChild && b.firstChild.data, b.firstElementChild && b.firstElementChild.localName); }, 50);",
                 events=["t 500 4 fresh"])
    check("children sent back after innerHTML", logs(out) == ["1 fresh null"], out)

    # M3: fetch / XMLHttpRequest go to the browser as F lines and are answered with f lines
    out, _ = run("fetch('/api?q=1', {method:'POST', headers:{'Content-Type':'application/json'}, body:'{\"a\":1}'}).then(r => r.json()).then(j => console.log('got', j.v));",
                 events=["f 1 200 application/json %7b%22v%22:42%7d"])
    check("fetch POST, json", 'F 1 POST /api?q=1 application/json {"a":1}' in out and logs(out) == ["got 42"], out)
    out, _ = run("fetch('/x').then(r => { console.log(r.status, r.ok, r.headers.get('content-type')); return r.text(); }).then(t => console.log(t));",
                 events=["f 1 404 text/plain not%20found"])
    check("fetch text, status", "F 1 GET /x  " in out and logs(out) == ["404 false text/plain", "not found"], out)
    out, _ = run("fetch('http://other/x').catch(e => console.log('failed', e.name));", events=["f 1 0  blocked:%20not%20the%20page's%20origin"])
    check("fetch failure rejects", logs(out) == ["failed TypeError"], out)
    out, _ = run("var x=new XMLHttpRequest(); var ev=[]; x.onreadystatechange=function(){ev.push(x.readyState);}; x.onload=function(){ console.log('load', x.status, x.responseText, ev.join(), x.getResponseHeader('Content-Type')); };"
                 "x.open('GET','/d'); x.send();", events=["f 1 200 text/plain ok"])
    check("XMLHttpRequest", "F 1 GET /d  " in out and logs(out) == ["load 200 ok 1,4 text/plain"], out)
    out, _ = run("var x=new XMLHttpRequest(); x.responseType='json'; x.addEventListener('load', function(){ console.log(x.response.n); }); x.addEventListener('error', function(){ console.log('err'); });"
                 "x.open('POST','/p'); x.setRequestHeader('Content-Type','text/plain'); x.send('hi there');", events=["f 1 200 application/json %7b%22n%22:7%7d"])
    check("XHR json and POST body", "F 1 POST /p text/plain hi%20there" in out and logs(out) == ["7"], out)
    out, _ = run("var x=new XMLHttpRequest(); x.onerror=function(){ console.log('error', x.readyState); }; x.open('GET','/n'); x.send();", events=["f 1 0  nope"])
    check("XHR network error", logs(out) == ["error 4"], out)

    # M3: form, keyboard and submit events
    FORM = DOC + ["e 20 3 form id f action /go", "e 21 20 input id q type text value init", "e 22 20 input id cb type checkbox", "e 23 20 select id sel", "e 24 23 option value a", "t 25 24 A",
                  "e 26 23 option value b selected ", "t 27 26 B", "e 28 20 textarea id ta", "t 29 28 hello"]
    out, _ = run("var q=document.getElementById('q'); console.log(q.value, document.getElementById('cb').checked, document.getElementById('sel').value, document.getElementById('ta').value, document.getElementById('cb').value);", doc=FORM)
    check("form control values from the document", logs(out) == ["init false b hello on"], out)
    out, _ = run("var q=document.getElementById('q'); q.addEventListener('input', function(e){ console.log('input', e.target.value, q.value); }); q.onchange=function(e){ console.log('change', q.value); };",
                 events=["i 21 ab", "i 21 abc", "g 21 abc"], doc=FORM)
    check("input and change events", "h 2" in out and logs(out) == ["input ab ab", "input abc abc", "change abc"], out)
    out, _ = run("var q=document.getElementById('q'); q.value='set'; var c=document.getElementById('cb'); c.checked=true; var s=document.getElementById('sel'); s.value='a'; console.log(q.value, c.checked, s.value);", doc=FORM)
    check("setting value/checked goes to the browser", "V 21 set" in out and "C 22 1" in out and "V 23 a" in out and logs(out) == ["set true a"], out)
    out, _ = run("var c=document.getElementById('cb'); c.addEventListener('change', function(){ console.log('ticked', c.checked); });", events=["g 22 1", "g 22 0"], doc=FORM)
    check("checkbox change", logs(out) == ["ticked true", "ticked false"], out)
    out, _ = run("document.addEventListener('keydown', function(e){ console.log('down', e.key, e.target.id || e.target.localName); }); window.onkeyup = function(e){ console.log('up', e.key); };",
                 events=["K 0 a", "K 21 Enter", "k 21 Enter"], doc=FORM)
    check("keyboard events", "h 4" in out and logs(out) == ["down a body", "down Enter q", "up Enter"], out)
    out, _ = run("document.getElementById('f').addEventListener('submit', function(e){ console.log('submit'); e.preventDefault(); });", events=["s 20"], doc=FORM)
    check("submit prevented", "h 8" in out and logs(out) == ["submit"] and out[-1] == ". 1", out)
    out, _ = run("document.getElementById('f').addEventListener('submit', function(e){ console.log('submit'); });", events=["s 20"], doc=FORM)
    check("submit goes ahead", out[-1] == ". 0" and logs(out) == ["submit"], out)
    out, _ = run("document.body.onclick = function(){ console.log('onclick'); };", events=["c 3"], doc=FORM)
    check("onclick property is forwarded", "h 1" in out and logs(out) == ["onclick"], out)

    out, _ = run("var s='\\u00e9\\u4e2d %x\\n'; document.getElementById('box').setAttribute('title', s); console.log(s.length)")
    check("escaping and unicode", "a 4 title é中%20%25x%0a" in out, out)

    out, _ = run("console.log(Math.max(1,2), Math.sin(0), Math.sqrt(16), JSON.stringify({a:[1,'b']}), [3,1,2].sort().join(), 'abc'.toUpperCase(), (255).toString(16), parseInt('12px'), new Date(86400000).toISOString(), /a(b+)c/.exec('xabbc')[1], typeof Promise, [1,2,3].map(x=>x*2).join())")
    check("language", logs(out) == ["2 0 4 " + '{"a":[1,"b"]}' + " 1,2,3 ABC ff 12 1970-01-02T00:00:00.000Z bb function 2,4,6"], out)

    out, _ = run("Promise.resolve(1).then(function(v){ console.log('promise', v); }); queueMicrotask(function(){ console.log('micro'); }); console.log('sync');")
    check("promise jobs", logs(out) == ["sync", "promise 1", "micro"], out)

    out, _ = run("console.log(typeof localStorage.getItem, localStorage.getItem('k')); localStorage.setItem('k', 5); console.log(localStorage.getItem('k'), navigator.userAgent, typeof getComputedStyle(document.body))")
    check("window bits", logs(out) == ["function null", "5 NTOS-Browser/1.0 object"], out)

    print(f"js tests: {checks} checks, {fails} failures")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
