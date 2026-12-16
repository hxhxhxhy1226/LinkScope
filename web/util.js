// util.js: helpers shared by the page modules. Device data, device names and server
// messages are only ever placed with textContent (docs/API.md §12).

const encoder = new TextEncoder();
const decoder = new TextDecoder('utf-8', { fatal: false });

export const $ = (id) => document.getElementById(id);

// ---- 64-bit decimal strings (API.md §1): compared and summed as BigInt only ----
export function big(v) {
  if (typeof v === 'bigint') return v;
  if (typeof v === 'number' && Number.isSafeInteger(v) && v >= 0) return BigInt(v);
  return typeof v === 'string' && /^\d+$/.test(v) ? BigInt(v) : 0n;
}
const ZH_NUM = typeof Intl !== 'undefined' && typeof Intl.NumberFormat === 'function'
  ? new Intl.NumberFormat('zh-CN')
  : null;
export const fmtCount = (v) => {
  const n = big(v);
  return ZH_NUM ? ZH_NUM.format(n) : n.toLocaleString('zh-CN');
};
export function fmtBytes(v) {
  const n = big(v);
  if (n >= 1048576n) return `${(Number(n) / 1048576).toFixed(2)} MB`;
  if (n >= 1024n) return `${(Number(n) / 1024).toFixed(1)} KB`;
  return `${n.toString()} B`;
}

// ---- time: UTC Unix microseconds -> local wall clock ----
const p2 = (n) => String(n).padStart(2, '0');
const usToDate = (us) => new Date(Number(big(us) / 1000n));
export function fmtTime(us) {
  const d = usToDate(us);
  return `${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}.${String(d.getMilliseconds()).padStart(3, '0')}`;
}
export function fmtDateTime(us) {
  const d = usToDate(us);
  return `${d.getFullYear()}-${p2(d.getMonth() + 1)}-${p2(d.getDate())} ${p2(d.getHours())}:${p2(d.getMinutes())}:${p2(d.getSeconds())}`;
}
export function fmtElapsed(us) {
  const v = big(us);
  return `${v / 1000n}.${(v % 1000n) / 100n} ms`;
}

// ---- bytes ----
const HEX = Array.from({ length: 256 }, (_, i) => i.toString(16).toUpperCase().padStart(2, '0'));
export function toHex(bytes, max = bytes.length) {
  const n = Math.min(bytes.length, max);
  const out = new Array(n);
  for (let i = 0; i < n; i++) out[i] = HEX[bytes[i]];
  return out.join(' ');
}
export const hex2 = (n) => HEX[n & 0xff];
export const hex4 = (n) => HEX[(n >> 8) & 0xff] + HEX[n & 0xff];

// Hex input: whitespace only between bytes, two digits per byte. Anything else is an
// error and nothing is sent (ARCHITECTURE.md 传输与字节规则).
export function parseHex(text) {
  const t = text.trim();
  const tokens = t === '' ? [] : t.split(/\s+/);
  let total = 0;
  for (const tok of tokens) {
    if (!/^[0-9A-Fa-f]+$/.test(tok)) return { error: `含非 Hex 字符：“${tok.slice(0, 12)}”` };
    if (tok.length % 2) return { error: `“${tok.slice(0, 12)}”是奇数位，每个字节须两位 Hex` };
    total += tok.length / 2;
  }
  const out = new Uint8Array(total);
  let k = 0;
  for (const tok of tokens) for (let i = 0; i < tok.length; i += 2) out[k++] = parseInt(tok.slice(i, i + 2), 16);
  return { bytes: out };
}

const B64 = /^(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{2}==|[A-Za-z0-9+/]{3}=)?$/;
export function parseBase64(text) {
  if (!B64.test(text)) return { error: 'Base64 无效：须为标准字母表、带填充、不含空白' };
  const bytes = b64ToBytes(text);
  // atob ignores leftover bits in the last group; the server rejects them (core/bytes.cpp),
  // so only the canonical form counts as valid and nothing else is ever sent.
  if (bytesToB64(bytes) !== text) return { error: 'Base64 无效：末组含非零的多余位' };
  return { bytes };
}
const EMPTY_BYTES = new Uint8Array(0);
const HAS_FROM_BASE64 = typeof Uint8Array.fromBase64 === 'function';

export function b64ToBytes(b64) {
  if (!b64) return EMPTY_BYTES;
  if (HAS_FROM_BASE64) return Uint8Array.fromBase64(b64);
  const bin = atob(b64);
  const n = bin.length;
  const out = new Uint8Array(n);
  let i = 0;
  const n4 = n & ~3;
  for (; i < n4; i += 4) {
    out[i] = bin.charCodeAt(i);
    out[i + 1] = bin.charCodeAt(i + 1);
    out[i + 2] = bin.charCodeAt(i + 2);
    out[i + 3] = bin.charCodeAt(i + 3);
  }
  for (; i < n; i++) out[i] = bin.charCodeAt(i);
  return out;
}

// Decodes an SSE data event's Base64 payload once and caches the Uint8Array across subscribers
// (e.g. terminal.js and waveform.js share one decode instead of decoding twice).
export function eventBytes(ev) {
  if (!ev || !ev.data) return EMPTY_BYTES;
  if (ev._bytes instanceof Uint8Array) return ev._bytes;
  const bytes = b64ToBytes(ev.data);
  ev._bytes = bytes;
  return bytes;
}
export function bytesToB64(bytes) {
  let s = '';
  for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
  return btoa(s);
}
export const utf8 = (text) => encoder.encode(text);
export const jsonBytes = (obj) => encoder.encode(JSON.stringify(obj)).length;

// Text view only: invalid UTF-8 shows as U+FFFD and control characters as visible
// pictures. The stored bytes never change.
export function textView(bytes) {
  return decoder.decode(bytes).replace(/[\u0000-\u001f\u007f]/g,
    (c) => (c === '\u007f' ? '␡' : String.fromCharCode(0x2400 + c.charCodeAt(0))));
}

// Decimal integer (optionally 0x hex) inside [min, max] -> {value} or {error}.
export function intField(text, min, max, label, { hex = false } = {}) {
  const t = String(text).trim();
  let v = NaN;
  if (/^\d{1,10}$/.test(t)) v = Number(t);
  else if (hex && /^0[xX][0-9A-Fa-f]{1,8}$/.test(t)) v = parseInt(t.slice(2), 16);
  if (!Number.isInteger(v)) return { error: `${label}须为整数` };
  if (v < min || v > max) return { error: `${label}范围为 ${min}–${max}` };
  return { value: v };
}

// Element builder. Strings become text nodes; `text` sets textContent; `on…` keys add
// listeners (never inline handler attributes); `value` is applied after the children.
export function el(tag, props, ...children) {
  const node = document.createElement(tag);
  let value;
  for (const [k, v] of Object.entries(props || {})) {
    if (v == null || v === false) continue;
    if (k === 'class') node.className = v;
    else if (k === 'text') node.textContent = v;
    else if (k === 'value') value = v;
    else if (k === 'dataset') Object.assign(node.dataset, v);
    else if (k.startsWith('on') && typeof v === 'function') node.addEventListener(k.slice(2), v);
    else node.setAttribute(k, v === true ? '' : String(v));
  }
  for (const c of children.flat(Infinity)) {
    if (c != null && c !== false) node.append(c instanceof Node ? c : String(c));
  }
  if (value !== undefined) node.value = value;
  return node;
}
export const option = (value, label, selected = false) => el('option', { value, selected }, label);

const SVG_NS = 'http://www.w3.org/2000/svg';
// Creates an inline SVG via DOM APIs (never innerHTML) so CSP and XSS rules stay strict.
export function svgEl(viewBox, shapes, cls = 'svg-ico') {
  const create = typeof document.createElementNS === 'function'
    ? (tag) => document.createElementNS(SVG_NS, tag)
    : (tag) => document.createElement(tag);
  const svg = create('svg');
  svg.setAttribute('viewBox', viewBox);
  svg.setAttribute('aria-hidden', 'true');
  if (cls) svg.setAttribute('class', cls);
  for (const [tag, attrs] of shapes) {
    const node = create(tag);
    for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, String(v));
    svg.append(node);
  }
  return svg;
}

// Page-generated IDs for presets, filters and parsers: pre-1, flt-2, ...
export function newId(prefix, list) {
  const used = new Set(list.map((x) => x.id));
  for (let n = 1; ; n++) if (!used.has(`${prefix}-${n}`)) return `${prefix}-${n}`;
}

// Replace a container's children. If focus was inside, the new node with the same
// data-key gets it back (or `fallback` when that item is gone), so keyboard users keep
// their place when a list is rebuilt from an event.
export function replaceKeepFocus(box, nodes, fallback) {
  const a = document.activeElement;
  const had = !!a && a !== box && box.contains(a);
  const key = had ? a.dataset.key : undefined;
  box.replaceChildren(...nodes);
  if (!had) return;
  const same = key === undefined ? null : [...box.querySelectorAll('[data-key]')].find((n) => n.dataset.key === key);
  const target = same || fallback;
  if (target && target.isConnected) target.focus();
}

// Coalesce repeated calls into one per animation frame.
export function onFrame(fn) {
  let queued = false;
  return () => {
    if (queued) return;
    queued = true;
    requestAnimationFrame(() => { queued = false; fn(); });
  };
}

let toastTimer = 0;
export function toast(message) {
  const box = $('toast');
  const msg = $('toast-msg');
  if (!box || !msg || !message) return;
  msg.textContent = String(message);
  box.classList.toggle('on', true);
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => box.classList.toggle('on', false), 2200);
  if (toastTimer && typeof toastTimer.unref === 'function') toastTimer.unref();
}

export function downloadTextFile(filename, content) {
  if (typeof Blob === 'undefined' || typeof URL === 'undefined' || typeof URL.createObjectURL !== 'function') return false;
  const blob = new Blob([content], { type: 'text/plain;charset=utf-8' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = filename;
  document.body.append(a);
  a.click();
  a.remove();
  const timer = setTimeout(() => URL.revokeObjectURL(url), 1000);
  if (timer && typeof timer.unref === 'function') timer.unref();
  return true;
}
