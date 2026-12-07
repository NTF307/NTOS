// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 NTF307 and NTOS contributors
// The page's DOM as the script process sees it: a mirror of the browser's tree (sent as "e"/"t" lines), the classic
// globals (window, document, console, timers) and the events the browser forwards (DOMContentLoaded, click).
// Changes to attributes, classes, style and text go back to the browser as lines; see docs/design/js-addon.md.
(function (g) {
'use strict';
const esc = s => String(s).replace(/[%\x00-\x20\x7f]/g, c => '%' + ('0' + c.charCodeAt(0).toString(16)).slice(-2));
let out = [], flags = 0, hsent = 0;
const emit = (...a) => { out.push(a.map(esc).join(' ')); };
const flush = () => { out.push('. ' + flags); flags = 0; __send(out.join('\n') + '\n'); out = []; };
const errStr = e => (e && e.name ? e.name + ': ' + e.message : String(e)) + (e && e.stack ? '\n' + e.stack : '');
const warned = {};
const unsupported = what => { if (!warned[what]) { warned[what] = 1; emit('l', 'not supported yet: ' + what); } };

// ---- events ------------------------------------------------------------------------------------------------------
class Event {
  constructor(type, init) { this.type = type; this.bubbles = !!(init && init.bubbles); this.cancelable = true; this.defaultPrevented = false;
    this.target = null; this.currentTarget = null; this.timeStamp = __now(); this._stop = false; this._stopNow = false; }
  preventDefault() { this.defaultPrevented = true; }
  stopPropagation() { this._stop = true; }
  stopImmediatePropagation() { this._stop = true; this._stopNow = true; }
}
const HBIT = { click: 1, input: 2, change: 2, keydown: 4 | 128, keypress: 4 | 128, beforeinput: 4 | 128, keyup: 4, submit: 8, popstate: 16, hashchange: 32, scroll: 64, resize: 64 };   // what the browser has to forward: bits of "h <mask>" (64 = view and layout, 128 = it may wait for keys to be cancelled)
const need = type => { const b = HBIT[type]; if (b && (hsent & b) !== b) { hsent |= b; emit('h', hsent); } };
class EventTarget {
  addEventListener(type, fn, opt) {
    if (typeof fn !== 'function' && !(fn && typeof fn.handleEvent === 'function')) return;
    const l = this._ls || (this._ls = {});
    const a = l[type] || (l[type] = []);
    const once = !!(opt && typeof opt === 'object' && opt.once);
    if (!a.some(x => x.fn === fn)) a.push({ fn, once });
    need(type);
  }
  removeEventListener(type, fn) { const a = this._ls && this._ls[type]; if (a) this._ls[type] = a.filter(x => x.fn !== fn); }
  _fire(ev) {
    ev.currentTarget = this;
    const a = (this._ls && this._ls[ev.type]) || [];
    for (const x of a.slice()) {
      if (x.once) this.removeEventListener(ev.type, x.fn);
      try { typeof x.fn === 'function' ? x.fn.call(this, ev) : x.fn.handleEvent(ev); } catch (e) { emit('E', errStr(e)); }
      if (ev._stopNow) break;
    }
    const h = this['on' + ev.type];
    if (typeof h === 'function' && !ev._stopNow) { try { h.call(this, ev); } catch (e) { emit('E', errStr(e)); } }
  }
  dispatchEvent(ev) {
    ev.target = this;
    for (let n = this; n && !ev._stop; n = n._up()) n._fire(ev);
    return !ev.defaultPrevented;
  }
  _up() { return null; }
}

// ---- tree --------------------------------------------------------------------------------------------------------
const byId = new Map();
let jid = 1 << 24;                                // ids for the nodes scripts create (the browser's own are below this)
const conn = n => { for (; n; n = n.parentNode) if (n === document.documentElement) return true; return false; };
const VOID = /^(area|base|br|col|embed|hr|img|input|link|meta|param|source|track|wbr)$/;
const escText = s => s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
const escAttr = s => s.replace(/&/g, '&amp;').replace(/"/g, '&quot;');
const ser = n => n instanceof Text ? escText(n.data) : '<' + n.localName + [...n._attrs].map(([k, v]) => ' ' + k + '="' + escAttr(v) + '"').join('') + '>' + (VOID.test(n.localName) ? '' : n.childNodes.map(ser).join('') + '</' + n.localName + '>');
class Node extends EventTarget {
  constructor(id, parent) { super(); this._id = id; this.parentNode = parent || null; this.childNodes = []; if (parent) parent.childNodes.push(this); byId.set(id, this); }
  get firstChild() { return this.childNodes[0] || null; }
  get lastChild() { return this.childNodes[this.childNodes.length - 1] || null; }
  get nextSibling() { const p = this.parentNode; if (!p) return null; return p.childNodes[p.childNodes.indexOf(this) + 1] || null; }
  get previousSibling() { const p = this.parentNode; if (!p) return null; return p.childNodes[p.childNodes.indexOf(this) - 1] || null; }
  get parentElement() { const p = this.parentNode; return p instanceof Element ? p : null; }
  contains(n) { for (; n; n = n.parentNode) if (n === this) return true; return false; }
  get textContent() { return this.childNodes.map(c => c.textContent).join(''); }
  _up() { return this.parentNode || (this._doc ? document : null); }
  hasChildNodes() { return this.childNodes.length > 0; }
  _announce(c, before) {                          // tell the browser about a node that was just put under a connected parent
    const bid = before ? before._id : 0;
    if (c instanceof Text) emit('S', this._id, bid, c._id, c.data);
    else {
      emit('A', this._id, bid, c._id, c.localName, ...[...c._attrs].flat());
      if (c._html !== undefined) { emit('H', c._id, c._html); c._html = undefined; }
      else for (const k of c.childNodes) c._announce(k, null);
    }
  }
  insertBefore(c, ref) {
    if (c instanceof DocumentFragment) { for (const k of c.childNodes.slice()) this.insertBefore(k, ref); return c; }
    if (!(c instanceof Node) || c.contains(this)) throw new Error('HierarchyRequestError');
    if (ref && ref.parentNode !== this) throw new Error('NotFoundError');
    if (c === ref) return c;
    if (c.parentNode) c.parentNode.removeChild(c);
    const i = ref ? this.childNodes.indexOf(ref) : this.childNodes.length;
    this.childNodes.splice(i, 0, c); c.parentNode = this;
    const reg = n => { byId.set(n._id, n); if (n.childNodes) n.childNodes.forEach(reg); }; reg(c);
    if (conn(this)) this._announce(c, ref || null);
    return c;
  }
  appendChild(c) { return this.insertBefore(c, null); }
  removeChild(c) {
    const i = this.childNodes.indexOf(c);
    if (i < 0) throw new Error('NotFoundError');
    if (conn(this)) emit('D', c._id);
    this.childNodes.splice(i, 1); c.parentNode = null;
    return c;
  }
  replaceChild(n, old) { this.insertBefore(n, old); this.removeChild(old); return old; }
  remove() { if (this.parentNode) this.parentNode.removeChild(this); }
  append(...a) { for (const x of a) this.appendChild(x instanceof Node ? x : new Text(++jid, null, String(x))); }
  prepend(...a) { const f = this.firstChild; for (const x of a) this.insertBefore(x instanceof Node ? x : new Text(++jid, null, String(x)), f); }
  before(...a) { const p = this.parentNode; if (p) for (const x of a) p.insertBefore(x instanceof Node ? x : new Text(++jid, null, String(x)), this); }
  after(...a) { const p = this.parentNode, n = this.nextSibling; if (p) for (const x of a) p.insertBefore(x instanceof Node ? x : new Text(++jid, null, String(x)), n); }
  replaceWith(...a) { const p = this.parentNode; if (!p) return; const n = this.nextSibling; p.removeChild(this); for (const x of a) p.insertBefore(x instanceof Node ? x : new Text(++jid, null, String(x)), n); }
  cloneNode(deep) {
    const c = this instanceof Text ? new Text(++jid, null, this.data) : new Element(++jid, null, this.localName);
    if (this instanceof Element) { for (const [k, v] of this._attrs) c._attrs.set(k, v); if (deep) for (const k of this.childNodes) c.appendChild(k.cloneNode(true)); }
    return c;
  }
}
class DocumentFragment extends Node { constructor() { super(++jid, null); this.nodeType = 11; this.nodeName = '#document-fragment'; } }
for (const t of Object.keys(HBIT)) Object.defineProperty(EventTarget.prototype, 'on' + t, {
  get() { return this['_on' + t] || null; }, set(fn) { this['_on' + t] = fn; if (typeof fn === 'function') need(t); }, configurable: true });
class Text extends Node {
  constructor(id, parent, text) { super(id, parent); this._d = text; this.nodeType = 3; this.nodeName = '#text'; }
  get data() { return this._d; } set data(v) { this._d = String(v); if (conn(this)) emit('T', this._id, this._d); }
  get nodeValue() { return this._d; } set nodeValue(v) { this.data = v; }
  get textContent() { return this._d; } set textContent(v) { this.data = v; }
}

// ---- selectors: tag, #id, .class, [attr], [attr=v], :first-child, combinators ' ' '>' '+' and commas ----------------
function parseCompound(s) {
  const c = { tag: null, id: null, cls: [], attrs: [], first: false };
  const re = /^(?:([a-zA-Z][\w-]*|\*)|#([\w-]+)|\.([\w-]+)|\[([\w-]+)(?:([~|^$*]?=)["']?([^\]"']*)["']?)?\]|:(first-child|last-child))/;
  while (s) {
    const m = re.exec(s);
    if (!m) return null;
    if (m[1]) c.tag = m[1].toLowerCase(); else if (m[2]) c.id = m[2]; else if (m[3]) c.cls.push(m[3]);
    else if (m[4]) c.attrs.push([m[4], m[5], m[6]]); else if (m[7] === 'first-child') c.first = true; else c.last = true;
    s = s.slice(m[0].length);
  }
  return c;
}
function parseSel(sel) {
  return sel.split(',').map(part => {
    const toks = part.trim().replace(/\s*([>+])\s*/g, ' $1 ').split(/\s+/).filter(Boolean), chain = [];
    let comb = ' ';
    for (const t of toks) { if (t === '>' || t === '+') { comb = t; continue; } const c = parseCompound(t); if (!c) return null; c.comb = comb; chain.push(c); comb = ' '; }
    return chain.length ? chain : null;
  }).filter(Boolean);
}
function matchCompound(el, c) {
  if (!(el instanceof Element)) return false;
  if (c.tag && c.tag !== '*' && el.localName !== c.tag) return false;
  if (c.id && el.id !== c.id) return false;
  for (const k of c.cls) if (!el.classList.contains(k)) return false;
  for (const [n, op, v] of c.attrs) {
    const a = el.getAttribute(n);
    if (a === null) return false;
    if (op === '=' && a !== v) return false;
    if (op === '~=' && !a.split(/\s+/).includes(v)) return false;
    if (op === '^=' && !a.startsWith(v)) return false;
    if (op === '$=' && !a.endsWith(v)) return false;
    if (op === '*=' && !a.includes(v)) return false;
  }
  if (c.first && el.previousElementSibling) return false;
  if (c.last && el.nextElementSibling) return false;
  return true;
}
function matchChain(el, chain, i) {
  const c = chain[i];
  if (!matchCompound(el, c)) return false;
  if (i === 0) return true;
  if (c.comb === '>') { const p = el.parentElement; return !!p && matchChain(p, chain, i - 1); }
  if (c.comb === '+') { const p = el.previousElementSibling; return !!p && matchChain(p, chain, i - 1); }
  for (let p = el.parentElement; p; p = p.parentElement) if (matchChain(p, chain, i - 1)) return true;
  return false;
}
const matches = (el, sel) => parseSel(sel).some(ch => matchChain(el, ch, ch.length - 1));
function queryAll(root, sel, one) {
  const chains = parseSel(sel), res = [];
  const walk = n => { for (const c of n.childNodes) { if (c instanceof Element) { if (chains.some(ch => matchChain(c, ch, ch.length - 1))) { res.push(c); if (one) return true; } if (walk(c)) return true; } } return false; };
  walk(root);
  return res;
}

// ---- elements ----------------------------------------------------------------------------------------------------
function cssMap(text) { const m = new Map(); for (const d of String(text || '').split(';')) { const i = d.indexOf(':'); if (i > 0) m.set(d.slice(0, i).trim().toLowerCase(), d.slice(i + 1).trim()); } return m; }
const dash = s => s.replace(/[A-Z]/g, c => '-' + c.toLowerCase());
class Element extends Node {
  constructor(id, parent, tag) {
    super(id, parent); this.localName = tag.toLowerCase(); this.tagName = tag.toUpperCase(); this.nodeName = this.tagName; this.nodeType = 1;
    this._attrs = new Map(); this._sm = null;
    const el = this;
    this.classList = { add(...c) { el._cls(l => c.forEach(x => l.includes(x) || l.push(x))); }, remove(...c) { el._cls(l => c.forEach(x => { const i = l.indexOf(x); if (i >= 0) l.splice(i, 1); })); },
      toggle(x, f) { const has = this.contains(x), want = f === undefined ? !has : !!f; if (want !== has) want ? this.add(x) : this.remove(x); return want; },
      contains(x) { return el._classes().includes(x); }, item(i) { return el._classes()[i] || null; }, get length() { return el._classes().length; },
      replace(a, b) { if (!this.contains(a)) return false; el._cls(l => { l[l.indexOf(a)] = b; }); return true; }, toString() { return el.className; } };
    this.style = new Proxy({}, { get: (_, k) => k === 'cssText' ? el.getAttribute('style') || '' : k === 'setProperty' ? (n, v) => el._setStyle(n, v) : k === 'getPropertyValue' ? n => el._style().get(n) || '' : k === 'removeProperty' ? n => { const v = el._style().get(n) || ''; el._setStyle(n, ''); return v; } : typeof k === 'string' ? (el._style().get(dash(k)) || '') : undefined,
      set: (_, k, v) => { if (k === 'cssText') el.setAttribute('style', v); else el._setStyle(dash(String(k)), v); return true; } });
    this.dataset = new Proxy({}, { get: (_, k) => { const v = el.getAttribute('data-' + dash(String(k))); return v === null ? undefined : v; }, set: (_, k, v) => { el.setAttribute('data-' + dash(String(k)), v); return true; } });
  }
  _classes() { return (this._attrs.get('class') || '').split(/\s+/).filter(Boolean); }
  _cls(fn) { const l = this._classes(); fn(l); this.setAttribute('class', l.join(' ')); }
  _style() { return this._sm || (this._sm = cssMap(this._attrs.get('style'))); }
  _setStyle(n, v) { const m = this._style(); v === '' || v == null ? m.delete(n) : m.set(n, String(v)); this.setAttribute('style', [...m].map(([k, x]) => k + ':' + x).join(';'), true); }
  _isFile() { return this.localName === 'input' && (this._attrs.get('type') || '').toLowerCase() === 'file'; }
  get files() { if (!this._isFile()) return undefined; const m = /[^\\]*$/.exec(this._val || ''); return m && m[0] ? [{ name: m[0] }] : []; }          // only what the user picked (the browser tells us the name)
  get value() {
    if (this._isFile()) return this._val || '';                  // a file input shows what the user picked, never an attribute a script wrote
    if (this._val !== undefined) return this._val;
    const t = this.localName;
    if (t === 'textarea') return this.textContent;
    if (t === 'select') { const o = queryAll(this, 'option'); const s = o.find(x => x.hasAttribute('selected')) || o[0]; return s ? s.value : ''; }
    if (t === 'option') { const v = this._attrs.get('value'); return v !== undefined ? v : this.textContent.trim(); }
    const v = this._attrs.get('value');
    return v !== undefined ? v : (t === 'input' && /^(checkbox|radio)$/i.test(this._attrs.get('type') || '') ? 'on' : '');
  }
  set value(v) {
    v = String(v);
    if (this._isFile()) {                                        // a script may clear the choice, never set one (it cannot name a file to read)
      if (v !== '') throw new Error('InvalidStateError: this input element accepts a filename, which may only be programmatically set to the empty string');
      this._val = ''; if (conn(this)) emit('V', this._id, ''); return;
    }
    if (/^(input|textarea|select)$/.test(this.localName)) { this._val = v; if (conn(this)) emit('V', this._id, v.length > 65536 ? v.slice(0, 65536) : v); }
    else this.setAttribute('value', v);
  }
  get name() { return this._attrs.get('name') || ''; } set name(v) { this.setAttribute('name', v); }
  // reflected attributes: src and href read back as absolute addresses (against the document's), the rest as the attribute text
  get src() { const v = this._attrs.get('src'); return v == null ? '' : (resolveURL(v, baseURL) || v); } set src(v) { this.setAttribute('src', v); }
  get href() { const v = this._attrs.get('href'); return v == null ? '' : (resolveURL(v, baseURL) || v); } set href(v) { this.setAttribute('href', v); }
  get alt() { return this._attrs.get('alt') || ''; } set alt(v) { this.setAttribute('alt', v); }
  get rel() { return this._attrs.get('rel') || ''; } set rel(v) { this.setAttribute('rel', v); }
  get target() { return this._attrs.get('target') || ''; } set target(v) { this.setAttribute('target', v); }
  get width() { const v = parseInt(this._attrs.get('width'), 10); return v === v ? v : 0; } set width(v) { this.setAttribute('width', v); }
  get height() { const v = parseInt(this._attrs.get('height'), 10); return v === v ? v : 0; } set height(v) { this.setAttribute('height', v); }
  get type() { const t = this.localName, a = (this._attrs.get('type') || '').toLowerCase(); return t === 'input' ? (a || 'text') : t === 'select' ? 'select-one' : t === 'textarea' ? 'textarea' : t === 'button' ? (a || 'submit') : a; }
  set type(v) { this.setAttribute('type', v); }
  get form() { for (let p = this.parentElement; p; p = p.parentElement) if (p.localName === 'form') return p; return null; }
  get elements() {                                // the form's controls in document order (also by name or id)
    const a = queryAll(this, 'input,select,textarea,button');
    return new Proxy(a, { get: (t, k) => { if (typeof k === 'string' && !(k in t)) return t.find(e => e.id === k || e.getAttribute('name') === k) || undefined; return t[k]; } });
  }
  get length() { return this.localName === 'form' ? this.elements.length : this.localName === 'select' ? this.options.length : undefined; }
  submit() { if (this.localName === 'form' && conn(this)) emit('W', this._id); }
  requestSubmit(sub) {
    if (this.localName !== 'form') return;
    const ev = new Event('submit', { bubbles: true }); ev.submitter = sub || null;
    this.dispatchEvent(ev);
    if (!ev.defaultPrevented) this.submit();
  }
  reset() { if (this.localName !== 'form') return; for (const e of queryAll(this, 'input,select,textarea')) { e._val = undefined; e._chk = undefined; } }
  get options() { return this.localName === 'select' ? queryAll(this, 'option') : undefined; }
  get selectedIndex() {
    if (this.localName !== 'select') return undefined;
    const o = this.options; if (!o.length) return -1;
    if (this._val !== undefined) return o.findIndex(x => x.value === this._val);
    const i = o.findIndex(x => x.hasAttribute('selected')); return i < 0 ? 0 : i;
  }
  set selectedIndex(i) { if (this.localName !== 'select') return; const o = this.options[i]; if (o) this.value = o.value; }
  get selectedOptions() { const o = this.options; return o && o[this.selectedIndex] ? [o[this.selectedIndex]] : []; }
  get selected() { if (this.localName !== 'option') return undefined; const s = this.closest('select'); return s ? s.options[s.selectedIndex] === this : this.hasAttribute('selected'); }
  set selected(v) { if (this.localName !== 'option') return; const s = this.closest('select'); if (s && v) s.value = this.value; else if (!s) this.toggleAttribute('selected', !!v); }
  get text() { return this.localName === 'option' ? this.textContent : undefined; }
  get checked() { return this._chk !== undefined ? this._chk : this.hasAttribute('checked'); }
  set checked(v) { this._chk = !!v; if (this._chk) this._ungroup(); if (conn(this)) emit('C', this._id, v ? 1 : 0); }
  _ungroup() {                                    // a radio button turned on turns the rest of its group off (same form, same name)
    if (this.localName !== 'input' || (this._attrs.get('type') || '').toLowerCase() !== 'radio') return;
    const nm = this._attrs.get('name'), fm = this.form;
    if (!nm || !document.documentElement) return;
    for (const o of queryAll(document.documentElement, 'input')) if (o !== this && (o._attrs.get('type') || '').toLowerCase() === 'radio' && o._attrs.get('name') === nm && o.form === fm) o._chk = false;
  }
  get disabled() { return this.hasAttribute('disabled'); } set disabled(v) { this.toggleAttribute('disabled', !!v); }
  get id() { return this._attrs.get('id') || ''; } set id(v) { this.setAttribute('id', v); }
  get className() { return this._attrs.get('class') || ''; } set className(v) { this.setAttribute('class', v); }
  getAttribute(n) { const v = this._attrs.get(String(n).toLowerCase()); return v === undefined ? null : v; }
  hasAttribute(n) { return this._attrs.has(String(n).toLowerCase()); }
  setAttribute(n, v, fromStyle) {
    n = String(n).toLowerCase(); v = String(v); this._attrs.set(n, v);
    if (n === 'style' && !fromStyle) this._sm = null;
    if (conn(this)) emit('a', this._id, n, v);
  }
  removeAttribute(n) { n = String(n).toLowerCase(); if (!this._attrs.delete(n)) return; if (n === 'style') this._sm = null; if (conn(this)) emit('r', this._id, n); }
  toggleAttribute(n, f) { const has = this.hasAttribute(n), want = f === undefined ? !has : !!f; if (want && !has) this.setAttribute(n, ''); else if (!want && has) this.removeAttribute(n); return want; }
  get textContent() { return this.childNodes.map(c => c.textContent).join(''); }
  set textContent(v) {
    v = String(v);
    for (const c of this.childNodes) { c.parentNode = null; byId.delete(c._id); }
    this.childNodes = []; this._html = undefined;
    const t = new Text(++jid, this, v);
    if (conn(this)) emit('T', this._id, v, t._id);
  }
  get innerText() { return this.textContent; } set innerText(v) { this.textContent = v; }
  get innerHTML() { return this.childNodes.map(ser).join(''); }
  get outerHTML() { return ser(this); }
  set innerHTML(v) {                              // the browser parses it and sends the new children back; they appear after this run
    for (const c of this.childNodes) { c.parentNode = null; byId.delete(c._id); }
    this.childNodes = []; v = String(v);
    if (conn(this)) emit('H', this._id, v); else this._html = v;
  }
  get children() { return this.childNodes.filter(c => c instanceof Element); }
  get childElementCount() { return this.children.length; }
  get firstElementChild() { return this.children[0] || null; } get lastElementChild() { const c = this.children; return c[c.length - 1] || null; }
  get nextElementSibling() { const p = this.parentNode; if (!p) return null; const c = p.children; return c[c.indexOf(this) + 1] || null; }
  get previousElementSibling() { const p = this.parentNode; if (!p) return null; const c = p.children; return c[c.indexOf(this) - 1] || null; }
  matches(s) { return matches(this, s); }
  closest(s) { for (let e = this; e; e = e.parentElement) if (matches(e, s)) return e; return null; }
  querySelector(s) { return queryAll(this, s, true)[0] || null; }
  querySelectorAll(s) { return queryAll(this, s, false); }
  getElementsByClassName(c) { return queryAll(this, '.' + c); } getElementsByTagName(t) { return queryAll(this, t); }
  click() { this.dispatchEvent(new Event('click', { bubbles: true })); }
  focus() {} blur() {} scrollIntoView() {}
  // layout reads answer from the latest box the browser sent (see the layout section below)
  getBoundingClientRect() { const b = boxOf(this); return mkRect(b[0] - sx, b[1] - sy, b[2], b[3]); }
  getClientRects() { const b = boxOf(this); return b[2] || b[3] ? [mkRect(b[0] - sx, b[1] - sy, b[2], b[3])] : []; }
  get offsetWidth() { return boxOf(this)[2]; } get offsetHeight() { return boxOf(this)[3]; }
  get offsetLeft() { return boxOf(this)[0]; } get offsetTop() { return boxOf(this)[1]; } get offsetParent() { return this === document.body || this === document.documentElement ? null : document.body; }
  get clientWidth() { return isRoot(this) ? (hl(), vw) : boxOf(this)[2]; } get clientHeight() { return isRoot(this) ? (hl(), vh) : boxOf(this)[3]; }
  get clientLeft() { return 0; } get clientTop() { return 0; }
  get scrollWidth() { return isRoot(this) ? (hl(), Math.max(vw, dw)) : boxOf(this)[2]; } get scrollHeight() { return isRoot(this) ? (hl(), Math.max(vh, dh)) : boxOf(this)[3]; }
  get scrollTop() { return isRoot(this) ? (hl(), sy) : 0; } set scrollTop(v) {} get scrollLeft() { return isRoot(this) ? (hl(), sx) : 0; } set scrollLeft(v) {}
  get ownerDocument() { return document; }
}

// ---- document, window, timers --------------------------------------------------------------------------------------
class Document extends EventTarget {
  constructor() { super(); this._doc = true; this.nodeType = 9; this.readyState = 'loading'; this.documentElement = null; }
  _up() { return g; }
  get body() { return this.documentElement && this.documentElement.children.find(c => c.localName === 'body') || null; }
  get head() { return this.documentElement && this.documentElement.children.find(c => c.localName === 'head') || null; }
  get title() { const t = this.querySelector('title'); return t ? t.textContent : ''; }
  getElementById(id) { return queryAll(this.documentElement || { childNodes: [] }, '#' + id, true)[0] || null; }
  querySelector(s) { return this.documentElement ? (matches(this.documentElement, s) ? this.documentElement : queryAll(this.documentElement, s, true)[0] || null) : null; }
  querySelectorAll(s) { return this.documentElement ? queryAll({ childNodes: [this.documentElement] }, s, false) : []; }
  getElementsByClassName(c) { return this.querySelectorAll('.' + c); } getElementsByTagName(t) { return this.querySelectorAll(t); }
  createElement(t) { return new Element(++jid, null, String(t)); }
  createTextNode(t) { return new Text(++jid, null, String(t)); }
  createDocumentFragment() { return new DocumentFragment(); }
  get URL() { return g.location.href; } get documentURI() { return g.location.href; } get baseURI() { return g.location.href; }
  get location() { return g.location; } set location(v) { g.location.href = v; }
  get cookie() { return ckStr(); } set cookie(v) { v = String(v); if (v.length > 4096) return; ckSet(v); emit('O', v); }
}
const document = new Document();
// ---- layout reads: the browser keeps the boxes of the elements the script asked about ("Y id" watches one) and sends them after each
// layout ("b id x y w h", page coordinates) with the view ("v w h scrollX scrollY docWidth docHeight"). Reads answer from the latest one: nothing
// stalls, but a value can be one layout old, and the very first read of an element gives 0 until its box has arrived.
const boxes = new Map(); let vw = 0, vh = 0, sx = 0, sy = 0, dw = 0, dh = 0;
const hl = () => { if (!(hsent & 64)) { hsent |= 64; emit('h', hsent); } };
const NOBOX = [0, 0, 0, 0];
const boxOf = el => { hl(); const b = boxes.get(el._id); if (b) return b; boxes.set(el._id, NOBOX); emit('Y', el._id); return NOBOX; };
const isRoot = el => el === document.documentElement || el === document.body;
const mkRect = (x, y, w, h) => ({ x, y, width: w, height: h, top: y, left: x, right: x + w, bottom: y + h, toJSON() { return this; } });
for (const [k, f] of Object.entries({ innerWidth: () => vw, innerHeight: () => vh, outerWidth: () => vw, outerHeight: () => vh, scrollX: () => sx, scrollY: () => sy, pageXOffset: () => sx, pageYOffset: () => sy }))
  Object.defineProperty(g, k, { get() { hl(); return f(); }, configurable: true, enumerable: true });
g.devicePixelRatio = 1;
g.screen = { get width() { hl(); return vw; }, get height() { hl(); return vh; }, get availWidth() { return vw; }, get availHeight() { return vh; }, colorDepth: 24, pixelDepth: 24 };
g.scrollTo = g.scroll = g.scrollBy = () => unsupported('window.scrollTo / scrollBy (the page cannot be scrolled by scripts yet)');
// ---- cookies: the browser sends the ones this page may see ("o a=b; c=d", HttpOnly ones left out); a write goes to the jar ("O set-cookie string")
// and is mirrored here at once, then the browser's answer replaces the mirror
let ckList = [];
const ckStr = () => ckList.map(c => c[0] + '=' + c[1]).join('; ');
const ckSet = v => {
  const parts = String(v).split(';'), kv = parts[0], i = kv.indexOf('=');
  if (i < 0) return;
  const name = kv.slice(0, i).trim(), val = kv.slice(i + 1).trim();
  if (!name) return;
  let gone = false;
  for (const a of parts.slice(1)) {
    const j = a.indexOf('='), k = (j < 0 ? a : a.slice(0, j)).trim().toLowerCase(), x = j < 0 ? '' : a.slice(j + 1).trim();
    if (k === 'httponly') return;
    if (k === 'max-age' && Number(x) <= 0) gone = true;
    if (k === 'expires') { const t = Date.parse(x); if (t === t && t <= Date.now()) gone = true; }
  }
  ckList = ckList.filter(c => c[0] !== name);
  if (!gone) ckList.push([name, val]);
};
const timers = []; let tseq = 0, vnow = 0;
function addTimer(fn, ms, args, repeat) {
  if (typeof fn !== 'function') return 0;
  ms = Math.max(Number(ms) || 0, 0); const t = { id: ++tseq, at: __now() + ms, fn, args, ms: Math.max(ms, 1), repeat };
  timers.push(t); return t.id;
}
g.setTimeout = (fn, ms, ...a) => addTimer(fn, ms, a, false); g.setInterval = (fn, ms, ...a) => addTimer(fn, ms, a, true);
g.clearTimeout = g.clearInterval = id => { const i = timers.findIndex(t => t.id === id); if (i >= 0) timers.splice(i, 1); };
g.requestAnimationFrame = fn => addTimer(() => fn(__now()), 16, [], false); g.cancelAnimationFrame = g.clearTimeout;
g.queueMicrotask = fn => Promise.resolve().then(fn);
g.__next = () => { if (!timers.length) return -1; let m = Infinity; for (const t of timers) m = Math.min(m, t.at); return Math.max(0, m - __now()); };
g.__run = () => {
  const now = __now(); timers.sort((a, b) => a.at - b.at || a.id - b.id);
  const due = timers.filter(t => t.at <= now);
  for (const t of due) {
    if (!timers.includes(t)) continue;
    if (t.repeat) t.at = now + t.ms; else timers.splice(timers.indexOf(t), 1);
    try { t.fn(...t.args); } catch (e) { emit('E', errStr(e)); }
  }
  if (due.length) flush();
};
const fmt = a => a.map(x => { try { return typeof x === 'string' ? x : typeof x === 'object' && x !== null ? JSON.stringify(x) : String(x); } catch (e) { return String(x); } }).join(' ');
g.console = { log: (...a) => emit('l', fmt(a)), info: (...a) => emit('l', fmt(a)), debug: (...a) => emit('l', fmt(a)), warn: (...a) => emit('l', 'warn: ' + fmt(a)), error: (...a) => emit('l', 'error: ' + fmt(a)), assert: (c, ...a) => { if (!c) emit('l', 'assert: ' + fmt(a)); } };
g.window = g.self = g.globalThis = g; g.document = document; g.Event = Event; g.EventTarget = EventTarget; g.Node = Node; g.Text = Text; g.DocumentFragment = DocumentFragment; g.Element = Element; g.HTMLElement = Element;

// ---- location and history: navigation and pushState go through the browser, which keeps them on the page's own site -------
const parseURL = u => {
  const m = /^([a-zA-Z][a-zA-Z0-9+.-]*:)\/\/([^\/?#]*)([^?#]*)(\?[^#]*)?(#.*)?$/.exec(u); if (!m) return null;
  const h = /^(.*?)(?::(\d+))?$/.exec(m[2]);
  return { protocol: m[1].toLowerCase(), host: m[2], hostname: h[1], port: h[2] || '', pathname: m[3] || '/', search: m[4] && m[4] !== '?' ? m[4] : '', hash: m[5] && m[5] !== '#' ? m[5] : '' };
};
const resolveURL = (rel, base) => {
  rel = String(rel).trim();
  const b = parseURL(base); if (!b) return null;
  if (/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(rel)) return parseURL(rel) ? rel : null;
  let h = '', q = '', hasq = false;
  const hi = rel.indexOf('#'); if (hi >= 0) { h = rel.slice(hi); rel = rel.slice(0, hi); }
  const qi = rel.indexOf('?'); if (qi >= 0) { q = rel.slice(qi); rel = rel.slice(0, qi); hasq = true; }
  if (rel.startsWith('//')) return b.protocol + rel + q + h;
  let path;
  if (rel === '') { path = b.pathname; if (!hasq) q = b.search; }
  else path = rel[0] === '/' ? rel : b.pathname.replace(/[^\/]*$/, '') + rel;
  const out = [];
  for (const seg of path.split('/').slice(1)) { if (seg === '..') out.pop(); else if (seg !== '.') out.push(seg); }
  if (/\/\.\.?$/.test(path)) out.push('');
  return b.protocol + '//' + b.host + '/' + out.join('/') + q + h;
};
let curURL = '', baseURL = '', hlen = 1, sseq = 0, hstate = null;     // baseURL: the address the browser last told us (hashchange compares with it)
const states = new Map();
const sameSite = (a, b) => { const x = parseURL(a), y = parseURL(b); return !!x && !!y && x.protocol === y.protocol && x.host === y.host; };
const navTo = (u, mode) => {
  const r = resolveURL(u, curURL);
  if (!r || /^javascript:/i.test(String(u).trim())) { emit('l', 'navigation to a bad address ignored'); return; }
  emit('N', mode, r);
  if (r.split('#')[0] === curURL.split('#')[0] && r.includes('#')) curURL = r;     // the browser just scrolls: same document
};
// window.open: the browser opens a tab only right after a click or key press (popup blocker), never for non-http(s); always null here
g.open = (u) => { const r = resolveURL(String(u == null ? '' : u), curURL); if (!r || !/^https?:/i.test(r)) { emit('l', 'window.open to a bad address ignored'); return null; } emit('N', 4, r); return null; };
const lget = k => () => { const p = parseURL(curURL); return p ? p[k] : ''; };
const loc = { get href() { return curURL; }, set href(v) { navTo(v, 0); },
  get origin() { const p = parseURL(curURL); return p ? p.protocol + '//' + p.host : ''; },
  get protocol() { return lget('protocol')(); }, get host() { return lget('host')(); }, get hostname() { return lget('hostname')(); }, get port() { return lget('port')(); },
  get pathname() { return lget('pathname')(); }, get search() { return lget('search')(); }, get hash() { return lget('hash')(); },
  set hash(v) { navTo('#' + String(v).replace(/^#/, ''), 0); }, set search(v) { navTo('?' + String(v).replace(/^\?/, ''), 0); }, set pathname(v) { navTo(String(v), 0); },
  reload() { emit('N', 2, ''); }, assign(u) { navTo(u, 0); }, replace(u) { navTo(u, 1); }, toString() { return curURL; } };
Object.defineProperty(g, 'location', { get: () => loc, set: v => navTo(v, 0), configurable: true });
const pushRep = (mode, state, title, url) => {
  let r = curURL;
  if (url !== undefined && url !== null && url !== '') {
    r = resolveURL(url, curURL);
    if (!r || !sameSite(r, curURL)) throw new Error('SecurityError: history.pushState cannot change the site');
  }
  const seq = ++sseq; states.set(seq, state);
  if (states.size > 256) states.delete(states.keys().next().value);
  curURL = baseURL = r; hstate = state; if (mode === 0) hlen++;
  emit('P', mode, r, seq);
};
g.history = { get length() { return hlen; }, get state() { return hstate; }, scrollRestoration: 'auto',
  pushState(st, t, u) { pushRep(0, st, t, u); }, replaceState(st, t, u) { pushRep(1, st, t, u); },
  back() { emit('N', 3, -1); }, forward() { emit('N', 3, 1); }, go(n) { emit('N', 3, Math.trunc(Number(n)) || 0); } };
g.navigator = { userAgent: 'NTOS-Browser/1.0', language: 'en', languages: ['en'], platform: 'NTOS', onLine: true };
g.performance = { now: () => __now(), timeOrigin: 0 };
g.getComputedStyle = el => el.style;
g.matchMedia = q => ({ matches: false, media: q, addListener() {}, removeListener() {}, addEventListener() {}, removeEventListener() {} });
g.localStorage = g.sessionStorage = (() => { const m = new Map(); return { getItem: k => m.has(k) ? m.get(k) : null, setItem: (k, v) => { m.set(String(k), String(v)); }, removeItem: k => { m.delete(k); }, clear: () => m.clear(), get length() { return m.size; }, key: i => [...m.keys()][i] || null }; })();
Object.setPrototypeOf(g, EventTarget.prototype);
g.addEventListener = EventTarget.prototype.addEventListener; g.removeEventListener = EventTarget.prototype.removeEventListener; g._fire = EventTarget.prototype._fire; g._up = () => null; g.dispatchEvent = EventTarget.prototype.dispatchEvent;

// ---- URLSearchParams, FormData, Headers ----------------------------------------------------------------------------------
const formEnc = s => encodeURIComponent(String(s)).replace(/%20/g, '+').replace(/[!'()~]/g, c => '%' + c.charCodeAt(0).toString(16).toUpperCase());
const formDec = s => { s = s.replace(/\+/g, ' '); try { return decodeURIComponent(s); } catch (e) { return s; } };
class URLSearchParams {
  constructor(init) {
    this._l = [];
    if (init == null) return;
    if (init instanceof URLSearchParams || init instanceof FormData) for (const [k, v] of init) this._l.push([k, String(v)]);
    else if (typeof init === 'object') { if (typeof init[Symbol.iterator] === 'function') for (const p of init) this._l.push([String(p[0]), String(p[1])]); else for (const k of Object.keys(init)) this._l.push([k, String(init[k])]); }
    else { init = String(init).replace(/^\?/, ''); if (init) for (const part of init.split('&')) { if (!part) continue; const i = part.indexOf('='); this._l.push(i < 0 ? [formDec(part), ''] : [formDec(part.slice(0, i)), formDec(part.slice(i + 1))]); } }
  }
  append(k, v) { this._l.push([String(k), String(v)]); }
  delete(k) { k = String(k); this._l = this._l.filter(p => p[0] !== k); }
  get(k) { const p = this._l.find(x => x[0] === String(k)); return p ? p[1] : null; }
  getAll(k) { return this._l.filter(x => x[0] === String(k)).map(x => x[1]); }
  has(k) { return this._l.some(x => x[0] === String(k)); }
  set(k, v) { k = String(k); const i = this._l.findIndex(x => x[0] === k); if (i < 0) { this._l.push([k, String(v)]); return; } this._l[i][1] = String(v); this._l = this._l.filter((x, j) => j <= i || x[0] !== k); }
  sort() { this._l.sort((a, b) => a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0); }
  forEach(fn, t) { for (const [k, v] of this._l.slice()) fn.call(t, v, k, this); }
  get size() { return this._l.length; }
  *entries() { yield* this._l.map(p => [p[0], p[1]]); } *keys() { for (const p of this._l) yield p[0]; } *values() { for (const p of this._l) yield p[1]; }
  [Symbol.iterator]() { return this.entries(); }
  toString() { return this._l.map(p => formEnc(p[0]) + '=' + formEnc(p[1])).join('&'); }
}
const SKIP_TYPES = /^(submit|button|reset|image|file)$/i;
class FormData {
  constructor(form, submitter) {
    this._l = [];
    if (form == null) return;
    if (!(form instanceof Element) || form.localName !== 'form') throw new TypeError('FormData needs a form element');
    for (const e of queryAll(form, 'input,select,textarea,button')) {
      const n = e.getAttribute('name'); if (!n || e.hasAttribute('disabled')) continue;
      const t = e.localName;
      if (t === 'button') { if (e === submitter) this._l.push([n, e.value]); continue; }
      if (t === 'input') {
        const ty = (e.getAttribute('type') || 'text').toLowerCase();
        if (SKIP_TYPES.test(ty)) { if (e === submitter && ty !== 'file') this._l.push([n, e.value]); continue; }
        if ((ty === 'checkbox' || ty === 'radio') && !e.checked) continue;
      }
      if (t === 'select') { const o = e.options[e.selectedIndex]; if (o) this._l.push([n, o.value]); continue; }
      this._l.push([n, e.value]);
    }
  }
  append(k, v) { this._l.push([String(k), String(v)]); }
  delete(k) { k = String(k); this._l = this._l.filter(p => p[0] !== k); }
  get(k) { const p = this._l.find(x => x[0] === String(k)); return p ? p[1] : null; }
  getAll(k) { return this._l.filter(x => x[0] === String(k)).map(x => x[1]); }
  has(k) { return this._l.some(x => x[0] === String(k)); }
  set(k, v) { k = String(k); const i = this._l.findIndex(x => x[0] === k); if (i < 0) { this._l.push([k, String(v)]); return; } this._l[i][1] = String(v); this._l = this._l.filter((x, j) => j <= i || x[0] !== k); }
  forEach(fn, t) { for (const [k, v] of this._l.slice()) fn.call(t, v, k, this); }
  *entries() { yield* this._l.map(p => [p[0], p[1]]); } *keys() { for (const p of this._l) yield p[0]; } *values() { for (const p of this._l) yield p[1]; }
  [Symbol.iterator]() { return this.entries(); }
}
class Headers {
  constructor(init) {
    this._m = new Map();
    if (init == null) return;
    if (init instanceof Headers) for (const [k, v] of init) this.append(k, v);
    else if (Array.isArray(init)) for (const p of init) this.append(p[0], p[1]);
    else for (const k of Object.keys(init)) this.append(k, init[k]);
  }
  append(k, v) { k = String(k).toLowerCase(); v = String(v).trim(); this._m.set(k, this._m.has(k) ? this._m.get(k) + ', ' + v : v); }
  set(k, v) { this._m.set(String(k).toLowerCase(), String(v).trim()); }
  get(k) { const v = this._m.get(String(k).toLowerCase()); return v === undefined ? null : v; }
  has(k) { return this._m.has(String(k).toLowerCase()); }
  delete(k) { this._m.delete(String(k).toLowerCase()); }
  forEach(fn, t) { for (const [k, v] of this._m) fn.call(t, v, k, this); }
  *entries() { yield* [...this._m].sort((a, b) => a[0] < b[0] ? -1 : 1); } *keys() { for (const p of this.entries()) yield p[0]; } *values() { for (const p of this.entries()) yield p[1]; }
  [Symbol.iterator]() { return this.entries(); }
}
g.URLSearchParams = URLSearchParams; g.FormData = FormData; g.Headers = Headers;
// A request body: FormData and URLSearchParams go out urlencoded (no multipart); returns [content type, text].
const bodyOf = (b, ct) => {
  if (b == null) return [ct, ''];
  if (b instanceof FormData) return [ct || 'application/x-www-form-urlencoded;charset=UTF-8', new URLSearchParams(b).toString()];
  if (b instanceof URLSearchParams) return [ct || 'application/x-www-form-urlencoded;charset=UTF-8', b.toString()];
  return [ct, String(b)];
};

// ---- fetch and XMLHttpRequest: the browser does the request (same origin only, with the page's cookies) -----------------
const pending = new Map(); let fseq = 0;
function netReq(method, url, ctype, body, cb) {
  const id = ++fseq; pending.set(id, cb);
  emit('F', id, String(method).toUpperCase(), String(url), ctype || '', body == null ? '' : String(body));
  return id;
}
const hdrOf = (h, name) => {
  if (!h) return '';
  if (typeof h.get === 'function') return h.get(name) || '';
  if (Array.isArray(h)) { const f = h.find(p => String(p[0]).toLowerCase() === name); return f ? String(f[1]) : ''; }
  for (const k of Object.keys(h)) if (k.toLowerCase() === name) return String(h[k]);
  return '';
};
class Response {
  constructor(status, ctype, body, url) {
    this.status = status; this.ok = status >= 200 && status < 300; this.statusText = ''; this.url = url; this._b = body; this.type = 'basic';
    this.headers = new Headers(ctype ? { 'content-type': ctype } : null);
  }
  text() { return Promise.resolve(this._b); }
  json() { return new Promise((res, rej) => { try { res(JSON.parse(this._b)); } catch (e) { rej(e); } }); }
}
g.fetch = (input, init) => new Promise((res, rej) => {
  init = init || {};
  const url = typeof input === 'string' ? input : String((input && input.url) || input);
  const [ct0, bd] = bodyOf(init.body, hdrOf(init.headers, 'content-type'));
  netReq(init.method || (input && input.method) || 'GET', url, ct0, bd, (st, ct, body) => {
    if (st === 0) rej(new TypeError('Failed to fetch: ' + body)); else res(new Response(st, ct, body, url));
  });
});
class XMLHttpRequest extends EventTarget {
  constructor() { super(); this.readyState = 0; this.status = 0; this.statusText = ''; this.responseText = ''; this.response = ''; this.responseType = ''; this._h = {}; this._ct = ''; }
  _ev(t) { this.dispatchEvent(new Event(t)); }
  open(m, u, async) { if (async === false) unsupported('synchronous XMLHttpRequest (done asynchronously)'); this._m = m; this._u = u; this._dead = false; this.readyState = 1; this._ev('readystatechange'); }
  setRequestHeader(k, v) { this._h[String(k).toLowerCase()] = String(v); }
  getResponseHeader(n) { return String(n).toLowerCase() === 'content-type' && this._ct ? this._ct : null; }
  getAllResponseHeaders() { return this._ct ? 'content-type: ' + this._ct + '\r\n' : ''; }
  abort() { this._dead = true; this.readyState = 0; }
  send(body) {
    const [ct0, bd] = bodyOf(body, this._h['content-type']);
    netReq(this._m || 'GET', this._u, ct0, bd, (st, ct, text) => {
      if (this._dead) return;
      this.readyState = 4;
      if (st === 0) { this._ev('readystatechange'); this._ev('error'); this._ev('loadend'); return; }
      this.status = st; this._ct = ct; this.responseText = text;
      if (this.responseType === 'json') { try { this.response = JSON.parse(text); } catch (e) { this.response = null; } } else this.response = text;
      this._ev('readystatechange'); this._ev('load'); this._ev('loadend');
    });
  }
}
g.Response = Response; g.XMLHttpRequest = XMLHttpRequest;

// key -> code ("KeyA") and keyCode (65), US layout
const KNAMED = { Enter: ['Enter', 13], Escape: ['Escape', 27], Backspace: ['Backspace', 8], Tab: ['Tab', 9], Delete: ['Delete', 46], Home: ['Home', 36], End: ['End', 35],
  PageUp: ['PageUp', 33], PageDown: ['PageDown', 34], ArrowLeft: ['ArrowLeft', 37], ArrowUp: ['ArrowUp', 38], ArrowRight: ['ArrowRight', 39], ArrowDown: ['ArrowDown', 40], ' ': ['Space', 32] };
const KPUNCT = { ';': ['Semicolon', 186], '=': ['Equal', 187], ',': ['Comma', 188], '-': ['Minus', 189], '.': ['Period', 190], '/': ['Slash', 191], '`': ['Backquote', 192],
  '[': ['BracketLeft', 219], '\\': ['Backslash', 220], ']': ['BracketRight', 221], "'": ['Quote', 222] };
const KSHIFT = { '!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8', '(': '9', ')': '0', '_': '-', '+': '=', ':': ';', '<': ',', '>': '.', '?': '/', '~': '`', '{': '[', '|': '\\', '}': ']', '"': "'" };
function keyInfo(k) {
  let c = KNAMED[k];
  if (!c && k.length === 1) {
    const u = k.toUpperCase();
    if (u >= 'A' && u <= 'Z') c = ['Key' + u, u.charCodeAt(0)];
    else if (k >= '0' && k <= '9') c = ['Digit' + k, k.charCodeAt(0)];
    else { const m = KSHIFT[k] || k; c = m >= '0' && m <= '9' ? ['Digit' + m, m.charCodeAt(0)] : KPUNCT[m]; }
  }
  return c ? { code: c[0], keyCode: c[1], which: c[1] } : { code: '', keyCode: 0, which: 0 };
}

// ---- lines from the browser ------------------------------------------------------------------------------------------
g.__recv = t => {
  switch (t[0]) {
    case 'e': {                                   // e id parent tag [name value]...
      const id = +t[1], par = +t[2] ? byId.get(+t[2]) : null;
      const el = new Element(id, par, t[3]);
      for (let i = 4; i + 1 < t.length; i += 2) el._attrs.set(t[i].toLowerCase(), t[i + 1]);
      if (!par && !document.documentElement) { document.documentElement = el; el._doc = true; }
      break;
    }
    case 't': new Text(+t[1], +t[2] ? byId.get(+t[2]) : null, t[3] || ''); break;
    case 'f': {                                   // f id status content-type body: the answer to a fetch
      const cb = pending.get(+t[1]); pending.delete(+t[1]);
      if (cb) { try { cb(+t[2], t[3] || '', t[4] || ''); } catch (e) { emit('E', errStr(e)); } }
      return true;
    }
    case 'i': case 'g': {                         // i/g id value: the user typed in / changed a control
      const el = byId.get(+t[1]);
      if (el) {
        if (t[0] === 'g' && /^(checkbox|radio)$/i.test(el._attrs.get('type') || '')) { el._chk = t[2] === '1'; if (el._chk) el._ungroup(); } else el._val = t[2] || '';
        el.dispatchEvent(new Event(t[0] === 'i' ? 'input' : 'change', { bubbles: true }));
      }
      return true;
    }
    case 'o': ckList = []; for (const p of (t[1] || '').split('; ')) { const i = p.indexOf('='); if (i > 0) ckList.push([p.slice(0, i), p.slice(i + 1)]); } break;   // o cookies: what the jar says document.cookie is
    case 'b': boxes.set(+t[1], [+t[2] || 0, +t[3] || 0, +t[4] || 0, +t[5] || 0]); break;                                              // b id x y w h: a watched element's box
    case 'v': {                                     // v w h scrollX scrollY docW docH: the view
      const ow = vw, oh = vh, ox = sx, oy = sy;
      vw = +t[1] || 0; vh = +t[2] || 0; sx = +t[3] || 0; sy = +t[4] || 0; dw = +t[5] || 0; dh = +t[6] || 0;
      if (ow && (vw !== ow || vh !== oh)) g._fire(new Event('resize'));
      if (ow && (sx !== ox || sy !== oy)) g._fire(new Event('scroll'));
      return true;
    }
    case 'u': curURL = baseURL = t[1] || ''; break;          // u url: the page's address
    case 'p': {                                    // p seq url: back/forward to an entry of this document
      const old = baseURL, nu = t[2] || curURL;
      curURL = baseURL = nu; hstate = states.has(+t[1]) ? states.get(+t[1]) : null;
      const ev = new Event('popstate', { bubbles: false }); ev.state = hstate; g._fire(ev);
      if (old.split('#')[0] === nu.split('#')[0] && old !== nu) { const h = new Event('hashchange', { bubbles: false }); h.oldURL = old; h.newURL = nu; g._fire(h); }
      return true;
    }
    case 'K': case 'k': {                         // K/k id key mods: key down / up (id 0 = nothing focused; mods: 1 shift, 2 ctrl, 4 alt, 8 meta)
      const el = (+t[1] && byId.get(+t[1])) || document.body || document.documentElement;
      const down = t[0] === 'K', md = +t[3] || 0, key = t[2] || '';
      const mk = type => { const ev = new Event(type, { bubbles: true }); ev.key = key; Object.assign(ev, keyInfo(key)); ev.shiftKey = !!(md & 1); ev.ctrlKey = !!(md & 2); ev.altKey = !!(md & 4); ev.metaKey = !!(md & 8); ev.repeat = false; return ev; };
      let stop = false;
      if (el) {
        const ev = mk(down ? 'keydown' : 'keyup'); el.dispatchEvent(ev);
        stop = ev.defaultPrevented;
        if (down && !stop && !(md & 14)) {                   // keypress (typing keys) and beforeinput (into a field), both cancelable: they stop the key's own effect
          const typing = key.length === 1 || [...key].length === 1, enter = key === 'Enter', ed = /^(input|textarea)$/.test(el.localName);
          if (typing || enter) { const kp = mk('keypress'); kp.charCode = enter ? 13 : key.codePointAt(0); kp.keyCode = kp.which = kp.charCode; el.dispatchEvent(kp); stop = kp.defaultPrevented; }
          if (!stop && ed && (typing || key === 'Backspace' || key === 'Delete' || (enter && el.localName === 'textarea'))) {
            const bi = new Event('beforeinput', { bubbles: true });
            bi.inputType = typing ? 'insertText' : enter ? 'insertLineBreak' : key === 'Backspace' ? 'deleteContentBackward' : 'deleteContentForward'; bi.data = typing ? key : null;
            el.dispatchEvent(bi); stop = bi.defaultPrevented;
          }
        }
      }
      if (down) emit('Z', stop ? 1 : 0);                    // Z 1: the browser must not do what the key does
      return true;
    }
    case 's': {                                   // s id: a form is about to be submitted; preventDefault vetoes it
      const el = byId.get(+t[1]);
      if (el) { const ev = new Event('submit', { bubbles: true }); el.dispatchEvent(ev); if (ev.defaultPrevented) flags |= 1; }
      return true;
    }
    case 'L':
      document.readyState = 'interactive';
      document.dispatchEvent(Object.assign(new Event('DOMContentLoaded', { bubbles: true }), {}));
      document.readyState = 'complete';
      g._fire(new Event('load'));
      return true;
    case 'c': {
      const el = byId.get(+t[1]);
      if (el) { const ev = new Event('click', { bubbles: true }); el.dispatchEvent(ev); if (ev.defaultPrevented) flags |= 1; }
      return true;
    }
  }
  return false;
};
g.__done = () => flush();
g.__err = m => { emit('E', m); };
})(globalThis);
