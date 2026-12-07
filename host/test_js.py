#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 NTF307 and NTOS contributors
"""Hosted tests of the JavaScript add-on's script process: builds addons/javascript/main.c for Windows (-DJS_HOST: stdio, a virtual
clock, timers drained at end of input), feeds it protocol lines (docs/design/js-addon.md) and checks the lines it answers with.

    python host/test_js.py
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "host"))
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
    return [re.sub(r"%([0-9a-f]{2})", lambda m: chr(int(m.group(1), 16)), l[2:]) for l in out if l.startswith("l ")]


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
    check("keyboard events", "h 132" in out and logs(out) == ["down a body", "down Enter q", "up Enter"], out)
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


    # M4: URLSearchParams, FormData, Headers, form.elements/submit, select, key modifiers, location, history
    out, _ = run("var p=new URLSearchParams('a=1&b=x%20y+z&a=2'); p.append('c','&='); p.set('b','q r'); p.delete('zz');"
                 "console.log(p.get('a'), p.getAll('a').join('|'), p.has('c'), p.toString(), [...p.keys()].join(), p.size, new URLSearchParams({k:'v w', e:'~!'}).toString(), new URLSearchParams([['x','1']]).get('x'))")
    check("URLSearchParams", logs(out) == ["1 1|2 true a=1&b=q+r&a=2&c=%26%3D a,b,a,c 4 k=v+w&e=%7E%21 1"], out)
    FORM2 = DOC + ["e 20 3 form id f action /go method post", "e 21 20 input name q type text value init", "e 22 20 input name cb type checkbox", "e 23 20 input name off type checkbox checked ",
                   "e 24 20 select name sel", "e 25 24 option value a", "t 26 25 A", "e 27 24 option value b selected ", "t 28 27 B", "e 29 20 textarea name ta", "t 30 29 hi",
                   "e 31 20 input name dis value x disabled ", "e 32 20 input type submit name go value Go", "e 33 20 input type radio name r value 1 checked ", "e 34 20 input value noname"]
    out, _ = run("var f=document.getElementById('f'); var d=new FormData(f); f.elements.cb.checked=true;"
                 "console.log(d.get('q'), d.has('cb'), d.get('off'), d.get('sel'), d.get('ta'), d.has('dis'), d.has('go'), d.get('r'), [...d.keys()].join(), new FormData(f).has('cb'), new URLSearchParams(new FormData(f)).toString());", doc=FORM2)
    check("FormData from a form", logs(out) == ["init false on b hi false false 1 q,off,sel,ta,r true q=init&cb=on&off=on&sel=b&ta=hi&r=1"], out)
    out, _ = run("fetch('/api', {method:'POST', body:new URLSearchParams({a:'1 2'})}); var x=new XMLHttpRequest(); x.open('POST','/x'); x.send(new FormData(document.getElementById('f')));"
                 "var h=new Headers({'Content-Type':'text/plain', 'X-A':'b'}); h.append('x-a','c'); console.log(h.get('content-type'), h.get('x-a'), h.has('nope'), [...h.keys()].join());"
                 "fetch('/h', {method:'POST', headers:h, body:'hello'}); fetch('/g', {headers:[['content-type','application/json']], method:'POST', body:'{}'});", doc=FORM2)
    F = [l.split(" ") for l in out if l.startswith("F ")]
    check("fetch/XHR bodies", [f[3:5] for f in F] == [["/api", "application/x-www-form-urlencoded;charset=UTF-8"], ["/x", "application/x-www-form-urlencoded;charset=UTF-8"], ["/h", "text/plain"], ["/g", "application/json"]]
          and F[0][5] == "a=1+2" and F[1][5].startswith("q=init&") and F[2][5] == "hello" and logs(out) == ["text/plain b, c false content-type,x-a"], out)
    out, _ = run("var f=document.getElementById('f'); console.log(f.elements.length, f.elements.q.value, f.elements['sel'].localName, f.elements[0].name, f.length, document.getElementById('q') === null);"
                 "var s=f.elements.sel; console.log(s.selectedIndex, s.options.length, s.options[1].value, s.options[0].selected, s.options[1].selected); s.selectedIndex=0; console.log(s.value, s.selectedIndex, s.options[0].selected);"
                 "s.options[1].selected=true; console.log(s.value); s.value='zzz'; console.log(s.selectedIndex)", doc=FORM2)
    check("form.elements and select", logs(out) == ["9 init select q 9 true", "1 2 b false true", "a 0 true", "b", "-1"], out)
    out, _ = run("var f=document.getElementById('f'); f.addEventListener('submit', function(e){ console.log('sub', e.submitter && e.submitter.name); }); f.requestSubmit(document.querySelector('[type=submit]')); console.log('after');"
                 "f.submit(); var g2=document.createElement('form'); g2.submit();", doc=FORM2)
    check("requestSubmit and submit", logs(out) == ["sub go", "after"] and out.count("W 20") == 2, out)
    out, _ = run("var f=document.getElementById('f'); f.addEventListener('submit', function(e){ e.preventDefault(); }); f.requestSubmit(); f.submit();", doc=FORM2)
    check("requestSubmit prevented, submit() is not", out.count("W 20") == 1, out)
    out, _ = run("var f=document.getElementById('f'); f.elements.q.value='z'; f.elements.cb.checked=true; f.reset(); console.log(f.elements.q.value, f.elements.cb.checked)", doc=FORM2)
    check("reset", logs(out) == ["init false"], out)
    out, _ = run("document.addEventListener('keydown', function(e){ console.log(e.key, e.ctrlKey, e.shiftKey, e.altKey, e.metaKey); });", events=["K 0 a 2", "K 0 b 5", "K 0 c", "K 0 d 8"], doc=FORM)
    check("key modifiers", logs(out) == ["a true false false false", "b false true true false", "c false false false false", "d false false false true"], out)
    U = ["u http://h.test:8080/a/b?x=1#f"]
    out, _ = run("console.log(location.href, location.origin, location.host, location.hostname, location.port, location.pathname, location.search, location.hash, document.URL, String(location));", doc=U + DOC)
    check("location parts", logs(out) == ["http://h.test:8080/a/b?x=1#f http://h.test:8080 h.test:8080 h.test 8080 /a/b ?x=1 #f http://h.test:8080/a/b?x=1#f http://h.test:8080/a/b?x=1#f"], out)
    out, _ = run("location.href='c'; location.assign('/d?q=1'); location.replace('../e#h'); location.reload(); window.location='//o.test/z'; document.location.href='?y'; location.href='#top';"
                 "location.href='javascript:alert(1)'; console.log(location.hash)", doc=U + DOC)
    check("location navigation lines", [l for l in out if l.startswith("N ")] == ["N 0 http://h.test:8080/a/c", "N 0 http://h.test:8080/d?q=1", "N 1 http://h.test:8080/e#h", "N 2 ", "N 0 http://o.test/z",
                                                                                     "N 0 http://h.test:8080/a/b?y", "N 0 http://h.test:8080/a/b?x=1#top"] and logs(out)[-1] == "#top", out)
    out, _ = run("var w = window.open('/n?p=1'); window.open('https://other.test/'); window.open('javascript:alert(1)'); window.open('data:text/html,x'); console.log(w === null)", doc=U + DOC)
    check("window.open: mode 4 for http(s) only, returns null", [l for l in out if l.startswith("N ")] == ["N 4 http://h.test:8080/n?p=1", "N 4 https://other.test/"]
          and logs(out)[-1] == "true" and sum("window.open%20to%20a%20bad%20address" in l for l in out) == 2, out)
    out, _ = run("window.addEventListener('popstate', function(e){ console.log('pop', JSON.stringify(e.state), location.pathname, history.state && history.state.n); });"
                 "history.pushState({n:1}, '', '/a/next?z'); console.log(location.pathname, location.search, history.length, history.state.n);"
                 "history.replaceState({n:2}, '', '#frag'); console.log(location.href, history.length); history.pushState(null, '', '/other');"
                 "try { history.pushState(1, '', 'http://evil.test/x'); } catch (e) { console.log('blocked', e.message.slice(0, 13)); }"
                 "history.back(); history.go(-2); history.forward();", events=["p 1 http://h.test:8080/a/next#frag", "p 0 http://h.test:8080/a/b?x=1#f"], doc=U + DOC)
    P = [l for l in out if l.startswith("P ")]
    check("pushState lines", P == ["P 0 http://h.test:8080/a/next?z 1", "P 1 http://h.test:8080/a/next?z#frag 2", "P 0 http://h.test:8080/other 3"] and "h 16" in out
          and [l for l in out if l.startswith("N ")] == ["N 3 -1", "N 3 -2", "N 3 1"], out)
    check("history state and popstate", logs(out) == ["/a/next ?z 2 1", "http://h.test:8080/a/next?z#frag 2", "blocked SecurityError",
                                                     "pop {\"n\":1} /a/next 1", "pop null /a/b null"], out)


    # M5: radio groups, long values, hashchange, key codes
    RAD = DOC + ["e 20 3 form id f", "e 21 20 input id r1 type radio name g value 1 checked ", "e 22 20 input id r2 type radio name g value 2", "e 23 3 input id r3 type radio name g value 3",
                 "e 24 20 input id c1 type checkbox name g"]
    out, _ = run("var r1=document.getElementById('r1'), r2=document.getElementById('r2'), r3=document.getElementById('r3'), c1=document.getElementById('c1');"
                 "console.log(r1.checked, r2.checked, r3.checked); r2.checked=true; console.log(r1.checked, r2.checked, r3.checked); r3.checked=true; console.log(r1.checked, r2.checked, r3.checked);"
                 "r2.checked=false; c1.checked=true; console.log(r2.checked, c1.checked);", events=["g 21 1", "g 22 1"], doc=RAD)
    check("radio group", logs(out)[:3] == ["true false false", "false true false", "false true true"] and logs(out)[3] == "false true", out)
    out, _ = run("var r1=document.getElementById('r1'), r2=document.getElementById('r2'); r1.addEventListener('change', function(){ console.log('c', r1.checked, r2.checked); });", events=["g 22 1", "g 21 1"], doc=RAD)
    check("radio group follows user clicks", logs(out) == ["c true false"] or logs(out) == ["c true false"], out)
    out, _ = run("var q=document.createElement('input'); document.body.appendChild(q); q.value = 'x'.repeat(70000); console.log(q.value.length)", doc=DOC)
    V = [l for l in out if l.startswith("V ")]
    check("long value is sent capped at 64 KB", len(V) == 1 and len(V[0]) == len("V 16777217 ") + 65536 and logs(out) == ["70000"], [len(l) for l in V])
    U = ["u http://h.test/a/b?x=1#f"]
    out, _ = run("window.addEventListener('hashchange', function(e){ console.log('hc', e.oldURL, e.newURL, location.hash); }); window.onpopstate = function(e){ console.log('pop', e.state); };",
                 events=["p 0 http://h.test/a/b?x=1#g", "p 0 http://h.test/a/b?x=1#g", "p 0 http://h.test/a/c#g", "p 0 http://h.test/a/c"], doc=U + DOC)
    check("hashchange", "h 48" in out or ("h 16" in out and "h 32" in out), out)
    check("hashchange fires for a fragment-only change", [l for l in logs(out) if l.startswith("hc")] == ["hc http://h.test/a/b?x=1#f http://h.test/a/b?x=1#g #g", "hc http://h.test/a/c#g http://h.test/a/c "], logs(out))
    check("popstate on every p", logs(out).count("pop null") == 4, logs(out))
    out, _ = run("window.addEventListener('hashchange', function(e){ console.log('hc', location.hash); }); history.pushState(1, '', '#p'); history.pushState(2, '', '#q');", doc=U + DOC)
    check("pushState does not fire hashchange", logs(out) == [], out)
    out, _ = run("document.addEventListener('keydown', function(e){ console.log(e.key, e.code, e.keyCode, e.which); });", events=["K 0 a 0", "K 0 A 1", "K 0 Enter 0", "K 0 7 0", "K 0 ! 1", "K 0 %20 0", "K 0 ArrowLeft 0", "K 0 ; 0", "K 0 : 1"], doc=FORM)
    check("key code and keyCode", logs(out) == ["a KeyA 65 65", "A KeyA 65 65", "Enter Enter 13 13", "7 Digit7 55 55", "! Digit1 49 49", "  Space 32 32", "ArrowLeft ArrowLeft 37 37", "; Semicolon 186 186", ": Semicolon 186 186"], logs(out))

    # M6: layout reads, cookies, cancelable keys
    BX = DOC + ["e 20 3 input id inp type text"]
    out, _ = run("var d=document.getElementById('box'); var a=[d.offsetWidth, d.offsetHeight, d.getBoundingClientRect().width, window.innerWidth, window.scrollY]; console.log(a.join(','));"
                 "setTimeout(function(){ var r=d.getBoundingClientRect(); console.log([d.offsetWidth, d.offsetHeight, d.offsetTop, d.offsetLeft, d.clientWidth, d.clientHeight, r.top, r.left, r.right, r.bottom].join(',')); console.log(window.innerWidth, window.innerHeight, window.scrollY, document.documentElement.scrollTop, document.body.scrollTop, document.documentElement.clientWidth, document.documentElement.scrollHeight); }, 50);",
                 events=["v 800 600 0 0 800 2000", "b 4 10 300 200 40", "v 800 600 0 120 800 2000"], doc=DOC)
    check("layout read asks the browser (Y) once and h 64", [l for l in out if l.startswith("Y ")] == ["Y 4"] and any(l.startswith("h ") and int(l[2:]) & 64 for l in out), out)
    check("layout reads answer from the latest snapshot", logs(out) == ["0,0,0,0,0", "200,40,300,10,200,40,180,10,210,220", "800 600 120 120 120 800 2000"], logs(out))
    out, _ = run("var s=0; window.addEventListener('scroll', function(){ s++; console.log('scroll', window.scrollY); }); window.addEventListener('resize', function(){ console.log('resize', innerWidth, innerHeight); });",
                 events=["v 800 600 0 0 800 2000", "v 800 600 0 50 800 2000", "v 700 500 0 50 800 2000", "v 700 500 0 50 800 2000"], doc=DOC)
    check("scroll and resize events", logs(out) == ["scroll 50", "resize 700 500"] and any(l.startswith("h ") and int(l[2:]) & 64 for l in out), logs(out))
    out, _ = run("console.log(JSON.stringify(document.cookie)); document.cookie = 'a=1; Path=/'; document.cookie = 'b=2'; console.log(document.cookie); document.cookie = 'a=; Max-Age=0'; console.log(document.cookie);"
                 "document.cookie = 'h=1; HttpOnly'; console.log(document.cookie);", events=["o x=1;%20y=2"], doc=["o k=v"] + DOC)
    check("document.cookie", logs(out) == ['"k=v"', "k=v; a=1; b=2", "k=v; b=2", "k=v; b=2"] and [l for l in out if l.startswith("O ")] == ["O a=1;%20Path=/", "O b=2", "O a=;%20Max-Age=0", "O h=1;%20HttpOnly"], out)
    out, _ = run("setTimeout(function(){ console.log(document.cookie); }, 10);", events=["o x=1;%20y=2"], doc=DOC)
    check("the browser's cookie list replaces the script's", logs(out) == ["x=1; y=2"], out)
    KD = DOC + ["e 20 3 input id inp type text", "e 21 3 textarea id ta"]
    out, _ = run("var i=document.getElementById('inp'); i.addEventListener('keydown', function(e){ if (e.key==='x') e.preventDefault(); console.log('d', e.key); });"
                 "i.addEventListener('keypress', function(e){ console.log('p', e.key, e.charCode); if (e.key==='y') e.preventDefault(); });"
                 "i.addEventListener('beforeinput', function(e){ console.log('b', e.inputType, e.data); if (e.data==='z') e.preventDefault(); });",
                 events=["K 20 a 0", "K 20 x 0", "K 20 y 0", "K 20 z 0", "K 20 Backspace 0", "K 20 Enter 0", "K 20 a 2", "K 20 ArrowLeft 0", "k 20 a 0"], doc=KD)
    Z = [l for l in out if l.startswith("Z ")]
    check("keys cancelable", Z == ["Z 0", "Z 1", "Z 1", "Z 1", "Z 0", "Z 0", "Z 0", "Z 0"], Z)
    check("keypress and beforeinput", logs(out) == ["d a", "p a 97", "b insertText a", "d x", "d y", "p y 121", "d z", "p z 122", "b insertText z", "d Backspace", "b deleteContentBackward undefined".replace("undefined", "null"), "d Enter", "p Enter 13", "d a", "d ArrowLeft"], logs(out))
    check("key hints ask for held keys (h 132)", any(l.startswith("h ") and int(l[2:]) & 128 for l in out), out)

    out, _ = run("history.pushState(null,'','/sub/dir/p');var i=document.createElement('img');i.src='pic.png';i.alt='x';document.body.appendChild(i);console.log(i.src, i.alt, document.getElementById('lnk').href, i.getAttribute('src'));", doc=["u http://h.test/a/b"] + DOC)
    check("src and href reflect, relative to the pushState address", "A 3 0 16777217 img src pic.png alt x" in out and logs(out) == ["http://h.test/sub/dir/pic.png x http://h.test/x pic.png"], out)

    FD = DOC + ["e 20 3 input id up type file name doc", "e 21 3 input id tx type text"]
    BSL = chr(92)
    pick = "C:" + BSL + "fakepath" + BSL + "photo.png"
    out, _ = run("var f=document.getElementById('up'); try { f.value='/etc/passwd'; console.log('set'); } catch (e) { console.log('threw', e.message.indexOf('InvalidState') === 0); }"
                 "f.setAttribute('value', '/etc/passwd'); console.log(JSON.stringify(f.value), f.files.length); f.click(); f.dispatchEvent(new Event('change', { bubbles: true })); console.log(JSON.stringify(f.value));", doc=FD)
    check("a script cannot set a file input's value", logs(out) == ["threw true", '"" 0', '""'] and not [l for l in out if l.startswith("V ")], out)
    check("a script's click() on a file input asks the browser for nothing", all(l[0] in "Rlh.Za" for l in out), out)
    out, _ = run("var f=document.getElementById('up'); f.addEventListener('change', function(){ console.log(f.value, f.files.length, f.files[0].name); }); setTimeout(function(){ f.value = ''; console.log(JSON.stringify(f.value), f.files.length); }, 5);",
                 events=["g 20 " + pick], doc=FD)
    check("the browser's pick reads back as C:" + BSL + "fakepath" + BSL + "name, and a script may clear it", logs(out) == [pick + " 1 photo.png", '"" 0'] and "V 20 " in out, out)
    out, _ = run("var t=document.getElementById('tx'); t.value='abc'; t.setAttribute('type','file'); var f=t; console.log(JSON.stringify(f.value)); try { f.value='zzz'; console.log('set'); } catch (e) { console.log('threw'); }", doc=FD)
    check("a text input turned into a file input cannot be given a value either", logs(out)[-1] == "threw", out)

    print(f"js tests: {checks} checks, {fails} failures")
    import fuzz_js                                   # the seeded fuzz smoke (host/fuzz_js.py): regression corpus + 120 mutated sessions
    sys.argv = sys.argv[:1]
    fz = fuzz_js.main()
    return 1 if fails or fz else 0


if __name__ == "__main__":
    sys.exit(main())
