// terminal.js: 终端报文视图 (ARCHITECTURE.md #ui 终端与分析). A ring keeps the newest
// 2000 rows (data, peer and line events, notices) and the DOM renders only the visible
// virtual viewport window (keeping DOM nodes tiny even under 8 MB of 4 KiB binary bursts).
// Pausing, clearing and filtering change only the view: capture continues and no device
// data is cleared. Stream channels (serial, tcpClient, tcpServer, jlinkRtt) share
// per-(channel, direction, peer) streaming UTF-8 decoding, automatic boundary wrapping,
// multi-slice rendering for large bursts, and optional short-gap coalescing (<= 15 ms,
// <= 4096 B). UDP datagrams are never coalesced and decode independently per datagram.
import { $, el, svgEl, big, fmtCount, fmtTime, toHex, textView, eventBytes, onFrame, toast, downloadTextFile } from './util.js';
import { S, on, select, channels, channelById, runtime } from './state.js';
import { channelName, hostPort, LINE_ERROR_TEXT, UI_ICON_SHAPES } from './labels.js';

const VIEW_ROWS = 2000;          // limits.viewRows
const MAX_ROW_BYTES = 4096;      // bytes rendered per row; stream bursts > 4096 B split cleanly across rows
const MAX_EVENT_SLICES = 32;     // max rows emitted from a single giant stream event (128 KiB)
const COALESCE_GAP_US = 15000n;  // 15 ms idle window for coalescing adjacent stream chunks
const VIRTUAL_MIN_ROWS = 40;     // virtualize once rows > 40 or total payload > 16 KiB
const VIRTUAL_MIN_BYTES = 16384;
const VIRTUAL_MAX_OVERSCAN_ROWS = 20;
const VIRTUAL_MAX_RENDER_ROWS = 48; // hard cap on mounted DOM rows in virtual mode
const VIRTUAL_MAX_CHARS = 12000;    // hard char budget in virtual mode (12K chars already fills >3x viewport height)
const VIRTUAL_MIN_ROW_H = 27;
const LIVE_RENDER_THROTTLE_MS = 100; // ~10 Hz cap for continuous high-rate bursts; interactive/idle is 0 ms instant
const STREAM_TYPES = new Set(['serial', 'tcpClient', 'tcpServer', 'jlinkRtt']);
const CTRL_RE = /[\u0000-\u0008\u000b\u000c\u000e-\u001f\u007f]/;
const CTRL_RE_G = /[\u0000-\u0008\u000b\u000c\u000e-\u001f\u007f]/g;
const GAP_REASON = {
  history_evicted: '历史已淘汰', client_too_slow: '页面接收过慢', instance_changed: '后端已重启',
  invalid_cursor: '续接游标无效', sequence_gap: '事件序号不连续', resync_required: '需要重新同步',
};

let ring = [];          // oldest first (up to VIEW_ROWS)
let ringHead = 0;       // avoids O(N) Array.shift() on bursts
let filtered = [];      // visible rows snapshot (frozen while paused)
let filteredHead = 0;   // O(1) head pointer for filtered eviction
let filteredBytes = 0;  // total byteCount across active filtered rows (triggers virtualization on giant blobs)
let mountedRows = [];   // rows currently attached in #msglist DOM
let dirtyRows = new Set(); // already-mounted entries updated by coalescing or EOF flush
let viewDirty = true;   // true when DOM needs sync (deferred while terminal tab is hidden)
let fullSyncNeeded = true;
let evicted = 0;        // data/event rows pushed out of the ring since the last clear
let pausedAdded = 0;
let paused = false;
let coalesce = true;    // stream short-gap coalescing (never affects UDP or raw bytes)
let wrapLines = true;   // automatic boundary line wrapping (default ON: zero horizontal scroll)
let follow = true;      // keep the newest row in view; cleared when the user scrolls up, set again at the bottom
let view = 'auto';      // RTT log text and other channels' Hex can share the same timeline
let filter = { channelId: '', direction: '', query: '' };
let allChannelsMode = false;
let pendingChannelFilter = null; // channelId selected before SSE project.updated arrives
let list = null;
let cachedListW = 0;
let cachedListH = 0;
let lastMeasuredWidth = 0;
let suppressScrollUntil = 0;
let lastKnownScrollTop = 0;
let lastLiveRenderMs = 0;
let liveRenderTimer = 0;
let virtualActive = false;
let lastVTop = '';
let lastVBot = '';
let offsetsBuf = new Float64Array(VIEW_ROWS + 1);
// channelId -> Map<`${direction}\0${peerId}`, { carry: Uint8Array|null, lastRow: object|null }>
const channelStreams = new Map();

const RTT_LEVEL_RE = /^(?:[ \t\r]|\u241b\[[0-9;?]*[A-Za-z])*(?:\[[0-9:. -]+\]\s*)?\[?([IDWE])\//;
const RTT_LEVEL_CLASS = {
  I: 'rtt-info',
  D: 'rtt-debug',
  W: 'rtt-warn',
  E: 'rtt-error',
};
const RTT_CLASSES = ['rtt-info', 'rtt-debug', 'rtt-warn', 'rtt-error', 'rtt-other'];

export function classifyRttLogLine(line) {
  const m = RTT_LEVEL_RE.exec(line);
  return (m && RTT_LEVEL_CLASS[m[1]]) || 'rtt-other';
}

const nowUs = () => BigInt(Date.now()) * 1000n;
const reasonText = (r) => (r && typeof r === 'object' ? r.message || r.code : r) || '';

function isTerminalVisible() {
  if (typeof document === 'undefined' || document.hidden) return false;
  const v = $('view-terminal');
  return !v || !v.hidden;
}

const flush = onFrame(() => {
  if (!isTerminalVisible()) { viewDirty = true; return; }
  const now = typeof performance !== 'undefined' ? performance.now() : Date.now();
  // Keep low-rate / interactive / first renders 0ms instant; throttle sustained high-speed bursts to ~12.5 Hz
  // so the main thread stays completely free for clicks, tab switches, and smooth scrolling.
  if (shouldVirtualize(filteredCount()) && lastLiveRenderMs > 0 && (now - lastLiveRenderMs < LIVE_RENDER_THROTTLE_MS)) {
    if (!liveRenderTimer) {
      liveRenderTimer = setTimeout(() => {
        liveRenderTimer = 0;
        if (isTerminalVisible() && viewDirty) flush();
      }, LIVE_RENDER_THROTTLE_MS - (now - lastLiveRenderMs));
      if (liveRenderTimer && typeof liveRenderTimer.unref === 'function') liveRenderTimer.unref();
    }
    return;
  }
  lastLiveRenderMs = now;
  if (liveRenderTimer) { clearTimeout(liveRenderTimer); liveRenderTimer = 0; }
  render(false);
});
const noteFlush = onFrame(() => {
  if (!isTerminalVisible()) { viewDirty = true; return; }
  notes();
});

function formatStreamText(text) {
  if (!text || !CTRL_RE.test(text)) return text;
  return text.replace(CTRL_RE_G,
    (c) => (c === '\u007f' ? '␡' : String.fromCharCode(0x2400 + c.charCodeAt(0))));
}

function appendRowBytes(row, extra) {
  const curLen = row.bytes.length;
  const nextLen = curLen + extra.length;
  if (!row._buf || row._buf.length < nextLen) {
    const cap = Math.max(MAX_ROW_BYTES, nextLen);
    const nextBuf = new Uint8Array(cap);
    nextBuf.set(row.bytes, 0);
    row._buf = nextBuf;
  }
  row._buf.set(extra, curLen);
  row.bytes = row._buf.subarray(0, nextLen);
}

function lastEntry() {
  return ring.length > ringHead ? ring[ring.length - 1] : null;
}

function sealTail() {
  const tail = lastEntry();
  if (tail) tail.sealed = true;
}

// Fast O(1) detector for raw binary telemetry (e.g. JustFloat/CustomFrame) arriving on
// an RTT stream in `auto` mode. Real UTF-8 text logs (including Chinese & ANSI escapes)
// return false and keep text/level-highlighted rendering; raw binary rows display as
// clean readable Hex instead of triggering 100x slower DirectWrite fallback on mojibake.
function isLikelyBinaryRow(row) {
  if (row._isBin !== undefined) return row._isBin;
  const b = row.bytes;
  if (!b || b.length < 16) { row._isBin = false; return false; }
  const lim = b.length < 128 ? b.length : 128;
  let nul = 0;
  let ctrl = 0;
  let badUtf8 = 0;
  let i = 0;
  // Skip valid leading continuation bytes completing an incomplete UTF-8 char from the prior row.
  const pc = row._prevCarry;
  if (pc && pc.length > 0) {
    const b0 = pc[0];
    const need = (b0 >= 0xc2 && b0 <= 0xdf) ? 2 : (b0 >= 0xe0 && b0 <= 0xef) ? 3 : (b0 >= 0xf0 && b0 <= 0xf4) ? 4 : 0;
    const rem = need - pc.length;
    if (rem > 0 && rem <= lim) {
      let ok = true;
      for (let k = 0; k < rem; k++) {
        const cb = b[k];
        if ((cb & 0xc0) !== 0x80) { ok = false; break; }
        if (pc.length === 1 && k === 0 &&
            ((b0 === 0xe0 && cb < 0xa0) || (b0 === 0xed && cb > 0x9f) ||
             (b0 === 0xf0 && cb < 0x90) || (b0 === 0xf4 && cb > 0x8f))) {
          ok = false; break;
        }
      }
      if (ok) i = rem;
    }
  }
  while (i < lim) {
    const c = b[i];
    if (c < 0x80) {
      if (c === 0) nul++;
      else if (c < 0x20 && c !== 9 && c !== 10 && c !== 13 && c !== 27) ctrl++;
      i++;
    } else if (c >= 0xc2 && c <= 0xdf) {
      if (i + 1 >= lim) break;
      if ((b[i + 1] & 0xc0) === 0x80) i += 2;
      else { badUtf8++; i++; }
    } else if (c >= 0xe0 && c <= 0xef) {
      if (i + 2 >= lim) break;
      const b1 = b[i + 1], b2 = b[i + 2];
      if ((b1 & 0xc0) === 0x80 && (b2 & 0xc0) === 0x80 && !(c === 0xe0 && b1 < 0xa0) && !(c === 0xed && b1 > 0x9f)) i += 3;
      else { badUtf8++; i++; }
    } else if (c >= 0xf0 && c <= 0xf4) {
      if (i + 3 >= lim) break;
      const b1 = b[i + 1], b2 = b[i + 2], b3 = b[i + 3];
      if ((b1 & 0xc0) === 0x80 && (b2 & 0xc0) === 0x80 && (b3 & 0xc0) === 0x80 && !(c === 0xf0 && b1 < 0x90) && !(c === 0xf4 && b1 > 0x8f)) i += 4;
      else { badUtf8++; i++; }
    } else {
      badUtf8++;
      i++;
    }
  }
  const res = (nul > 0 && (nul + ctrl + badUtf8) * 4 >= lim) || ((ctrl + badUtf8) * 3 >= lim);
  row._isBin = res;
  return res;
}

function isTextShown(row) {
  if (view === 'hex') return false;
  if (view === 'text') return true;
  return row.channelType === 'jlinkRtt' && !isLikelyBinaryRow(row);
}

const scratchDecoder = new TextDecoder('utf-8', { ignoreBOM: true });

// Computes the exact trailing incomplete UTF-8 byte sequence (0–3 bytes) resulting from
// feeding (prevCarry, bytes) to a UTF-8 stream decoder, in O(1) inspecting only the tail!
function nextUtf8Carry(prevCarry, bytes) {
  const bLen = bytes ? bytes.length : 0;
  const pLen = prevCarry ? prevCarry.length : 0;
  const total = pLen + bLen;
  if (total === 0) return null;
  const byteAt = (idx) => (idx < pLen ? prevCarry[idx] : bytes[idx - pLen]);
  const last = byteAt(total - 1);
  if (last < 0x80) return null; // ends in ASCII: guaranteed complete
  const minIdx = Math.max(0, total - 3);
  for (let i = total - 1; i >= minIdx; i--) {
    const b = byteAt(i);
    if ((b & 0xc0) === 0x80) continue; // continuation byte 10xxxxxx
    // Check valid UTF-8 lead byte ranges (0xC2..0xF4); invalid leads (0xC0, 0xC1, >=0xF5) cannot start a multi-byte sequence
    let need = 0;
    if (b >= 0xc2 && b <= 0xdf) need = 2;
    else if (b >= 0xe0 && b <= 0xef) need = 3;
    else if (b >= 0xf0 && b <= 0xf4) need = 4;
    else return null;
    const have = total - i;
    if (have >= need) return null;
    // Validate 2nd byte range for 3/4-byte sequences so invalid prefixes don't falsely carry
    if (have >= 2) {
      const b1 = byteAt(i + 1);
      if ((b === 0xe0 && b1 < 0xa0) || (b === 0xed && b1 > 0x9f) || (b === 0xf0 && b1 < 0x90) || (b === 0xf4 && b1 > 0x8f)) {
        return null;
      }
    }
    const carry = new Uint8Array(have);
    for (let k = 0; k < have; k++) carry[k] = byteAt(i + k);
    return carry;
  }
  return null;
}

function decodeRowUtf8(prevCarry, bytes) {
  // Always reset scratchDecoder cleanly (previous decode ended with stream: false or empty flush)
  if (prevCarry && prevCarry.length) scratchDecoder.decode(prevCarry, { stream: true });
  const text = scratchDecoder.decode(bytes, { stream: true });
  scratchDecoder.decode(); // reset internal state for next independent call
  return text;
}

function getRawStreamText(row) {
  if (row._lazyStream) {
    row.rawStreamText = decodeRowUtf8(row._prevCarry, row.bytes) + (row._eofSuffix || '');
    row._lazyStream = false;
  }
  if (row._textParts) {
    row.rawStreamText = (row.rawStreamText || '') + row._textParts.join('');
    row._textParts = null;
  }
  return row.rawStreamText;
}

function displayBytes(row) {
  if (isTextShown(row)) {
    const raw = getRawStreamText(row);
    if (raw !== undefined) {
      if (row._fmtText === undefined) row._fmtText = formatStreamText(raw);
      return row._fmtText;
    }
    if (row._textView === undefined) row._textView = textView(row.bytes);
    return row._textView;
  }
  if (row._hexText === undefined) row._hexText = toHex(row.bytes);
  return row._hexText;
}

function rowFlagsText(e) {
  const flags = [];
  if (e.byteCount === 0) flags.push('（空数据报）');
  if (e.truncated) flags.push('（已截断）');
  if (e.byteCount > e.bytes.length) flags.push(`（仅显示前 ${e.bytes.length} 字节，共 ${e.byteCount} 字节）`);
  return flags.join('');
}

function filteredCount() {
  return filtered.length - filteredHead;
}

function compactFiltered() {
  if (filteredHead > 0) {
    filtered = filtered.slice(filteredHead);
    filteredHead = 0;
  }
}

function push(entry) {
  ring.push(entry);
  if (ring.length - ringHead > VIEW_ROWS) {
    const old = ring[ringHead++];
    old.gone = true;
    dirtyRows.delete(old);
    if (old.kind !== 'notice') evicted++;
    if (!paused && old.inFiltered) {
      old.inFiltered = false;
      filteredBytes = Math.max(0, filteredBytes - (old.bytes ? old.bytes.length : 0));
      while (filteredHead < filtered.length && filtered[filteredHead].gone) filteredHead++;
      if (filteredHead >= VIEW_ROWS) compactFiltered();
    }
    if (ringHead >= VIEW_ROWS) {
      ring = ring.slice(ringHead);
      ringHead = 0;
    }
  }
  if (paused) {
    if (entry.kind !== 'notice') pausedAdded++;
  } else {
    if (visible(entry)) {
      entry.inFiltered = true;
      filtered.push(entry);
      filteredBytes += entry.bytes ? entry.bytes.length : 0;
      while (filteredCount() > VIEW_ROWS) {
        const drop = filtered[filteredHead++];
        drop.inFiltered = false;
        filteredBytes = Math.max(0, filteredBytes - (drop.bytes ? drop.bytes.length : 0));
      }
      if (filteredHead >= VIEW_ROWS) compactFiltered();
      viewDirty = true;
      if (isTerminalVisible()) flush();
      else fullSyncNeeded = true;
    }
  }
  if (isTerminalVisible()) noteFlush();
  else viewDirty = true;
}

const notice = (text, tone) => {
  sealTail();
  push({ kind: 'notice', ts: nowUs(), text, tone, sealed: true });
};

function where(ev) {
  const ch = channelById(ev.channelId);
  const name = ch ? channelName(ch) : String(ev.channelId || '');
  const addr = ev.remoteAddress != null ? hostPort(ev.remoteAddress, ev.remotePort) : '';
  return [name, ev.peerId, addr].filter(Boolean).join(' · ');
}

function visible(e) {
  if (e.kind === 'notice') return true;
  if (filter.channelId && e.channelId !== filter.channelId) return false;
  if (filter.direction && e.direction !== filter.direction) return false; // events have no direction
  if (!filter.query) return true;
  const haystack = e.kind === 'event' ? `${e.where} ${e.text}` : `${e.where} ${displayBytes(e)}`;
  return haystack.toLowerCase().includes(filter.query);
}

// Stream channels (serial, tcpClient, tcpServer, jlinkRtt) may split multi-byte UTF-8
// code points across OS reads. Track the exact 0–3 byte incomplete UTF-8 carry per
// (channelId, direction, peerId) in O(1) and decode full row text lazily on display.
function getStream(channelId, direction, peerId) {
  let streams = channelStreams.get(channelId);
  if (!streams) { streams = new Map(); channelStreams.set(channelId, streams); }
  const key = `${direction}\0${peerId}`;
  let stream = streams.get(key);
  if (!stream) { stream = { carry: null, lastRow: null }; streams.set(key, stream); }
  return stream;
}

function flushStreamEntry(stream) {
  const row = stream.lastRow;
  if (row) row.sealed = true;
  const hasIncomplete = !!(stream.carry && stream.carry.length);
  stream.carry = null;
  if (hasIncomplete && row && !row.gone && row.byteCount === row.bytes.length) {
    if (row._lazyStream) {
      row._eofSuffix = (row._eofSuffix || '') + '\uFFFD';
    } else if (row._textParts) {
      row._textParts.push('\uFFFD');
    } else {
      row.rawStreamText = (row.rawStreamText || '') + '\uFFFD';
    }
    row._fmtText = undefined;
    row._measuredH = 0;
    if (!paused && row.node && isTextShown(row)) {
      dirtyRows.add(row);
      viewDirty = true;
      if (isTerminalVisible()) flush();
    }
  }
}

function endChannelStreams(channelId, onlyPeerId = null) {
  const streams = channelStreams.get(channelId);
  if (!streams) return;
  if (onlyPeerId != null) {
    const suffix = `\0${onlyPeerId}`;
    for (const [key, stream] of [...streams.entries()]) {
      if (key.endsWith(suffix)) {
        flushStreamEntry(stream);
        streams.delete(key);
      }
    }
    if (!streams.size) channelStreams.delete(channelId);
    return;
  }
  for (const stream of streams.values()) flushStreamEntry(stream);
  channelStreams.delete(channelId);
}

function endAllStreams() {
  for (const id of [...channelStreams.keys()]) endChannelStreams(id);
  sealTail();
}

function serialWireTimingUs(ch, byteCount) {
  if (!ch || ch.type !== 'serial' || byteCount <= 0) return { wireUs: 0n, tailAllowanceUs: 0n };
  const s = ch.settings || {};
  const baud = Number(s.baudRate) || 0;
  if (baud <= 0) return { wireUs: 0n, tailAllowanceUs: 0n };
  const stop = Number(s.stopBits) === 2 ? 2 : Number(s.stopBits) === 1.5 ? 1.5 : 1;
  const parity = s.parity && s.parity !== 'none' ? 1 : 0;
  const bitsPerChar = 1 + (Number(s.dataBits) || 8) + parity + stop;
  const wireUs = BigInt(Math.ceil((byteCount * bitsPerChar * 1_000_000) / baud));
  const intervalMs = Math.min(20, Math.max(4, Math.ceil((bitsPerChar * 1000 * 3.5) / baud)));
  const tailAllowanceUs = BigInt(Math.max(0, intervalMs - 4) * 1000);
  return { wireUs, tailAllowanceUs };
}

function canCoalesce(prev, ch, ev, channelType, tsBig, all, incomingCount, peerId, operationId) {
  if (!coalesce || !prev || prev.gone || prev.sealed) return false;
  if (prev.kind !== 'data' || !STREAM_TYPES.has(channelType)) return false; // UDP is strictly never coalesced
  if (paused && prev.inFiltered) return false; // never mutate a frozen row while scroll is paused
  if (prev.channelId !== ev.channelId || prev.direction !== ev.direction) return false;
  if (prev.channelType !== channelType) return false;
  if (prev.peerId !== peerId || prev.operationId !== operationId) return false;
  if (prev.truncated || ev.truncated) return false;
  if (all.length === 0 || incomingCount !== all.length || prev.byteCount !== prev.bytes.length) return false;
  if (prev.byteCount + all.length > MAX_ROW_BYTES) return false;
  // On RTT log streams, keep complete newline-terminated lines as distinct timestamped rows.
  if (channelType === 'jlinkRtt' && prev.bytes.length > 0 && prev.bytes[prev.bytes.length - 1] === 0x0a) return false;
  const delta = tsBig - prev.lastTs;
  if (delta < 0n) return false;
  // Timestamp is recorded when OS ReadFile completes (after incomingCount bytes clocked in);
  // subtracting nominal serial wire time recovers the true inter-chunk silence on the line.
  const { wireUs, tailAllowanceUs } = serialWireTimingUs(ch, incomingCount);
  const idleUs = delta > wireUs ? delta - wireUs : 0n;
  return idleUs <= COALESCE_GAP_US + tailAllowanceUs;
}

function dirBadge(direction) {
  if (direction === 'event') {
    return el('span', { class: 'dir' }, svgEl('0 0 24 24', UI_ICON_SHAPES.diamond, 'svg-ico dir-ico'), '事件');
  }
  const isRx = direction === 'rx';
  return el('span', { class: 'dir' },
    svgEl('0 0 24 24', isRx ? UI_ICON_SHAPES.arrowDown : UI_ICON_SHAPES.arrowUp, 'svg-ico dir-ico'),
    isRx ? 'RX' : 'TX');
}

function applyBytesContent(bytesEl, e) {
  const text = displayBytes(e);
  bytesEl.classList.remove(...RTT_CLASSES);
  if (e.channelType !== 'jlinkRtt' || e.direction !== 'rx' || !isTextShown(e)) {
    if (bytesEl.childElementCount) bytesEl.replaceChildren();
    bytesEl.textContent = text;
    return;
  }
  const lines = text.match(/[^\n]*\n|[^\n]+/g);
  if (!lines || lines.length <= 1) {
    if (bytesEl.childElementCount) bytesEl.replaceChildren();
    bytesEl.textContent = text;
    bytesEl.classList.add(classifyRttLogLine(text));
    return;
  }
  const runs = [];
  for (const line of lines) {
    const cls = classifyRttLogLine(line);
    const prev = runs[runs.length - 1];
    if (prev && prev.cls === cls) prev.text += line;
    else runs.push({ cls, text: line });
  }
  if (runs.length === 1) {
    if (bytesEl.childElementCount) bytesEl.replaceChildren();
    bytesEl.textContent = text;
    bytesEl.classList.add(runs[0].cls);
    return;
  }
  bytesEl.textContent = '';
  bytesEl.replaceChildren(...runs.map((r) => el('span', { class: r.cls, text: r.text })));
}

function rowNode(e) {
  const t = el('span', { class: 't', text: fmtTime(e.ts) });
  if (e.kind === 'notice') return el('div', { class: `row notice ${e.tone}` }, t, el('span', { class: 'msg', text: e.text }));
  const ch = el('span', { class: 'ch', text: e.where, title: e.where });
  if (e.kind === 'event') {
    return el('div', { class: 'row event' }, t, ch, dirBadge('event'),
      el('span', { class: 'len' }), el('span', { class: 'msg', text: e.text }));
  }
  const flagText = rowFlagsText(e);
  const bytesNode = el('span', { class: 'bytes' });
  applyBytesContent(bytesNode, e);
  const rowCls = e.channelType === 'jlinkRtt' && e.direction === 'rx' ? `row ${e.direction} rtt-rx` : `row ${e.direction}`;
  return el('div', { class: rowCls }, t, ch,
    dirBadge(e.direction),
    el('span', { class: 'len', text: `${e.byteCount} B` }),
    bytesNode,
    flagText ? el('span', { class: 'flag', text: flagText }) : null);
}

function updateRowNode(e) {
  if (!e.node || e.kind !== 'data') return;
  const lenNode = e.node.querySelector('.len');
  if (lenNode) lenNode.textContent = `${e.byteCount} B`;
  const bytesNode = e.node.querySelector('.bytes');
  if (bytesNode) applyBytesContent(bytesNode, e);
  const flagText = rowFlagsText(e);
  const flagNode = e.node.querySelector('.flag');
  if (flagNode) flagNode.textContent = flagText;
  else if (flagText) e.node.append(el('span', { class: 'flag', text: flagText }));
}

function estimateRowHeight(row, listWidth) {
  if (row._measuredH > 0 && row._measuredW === listWidth && row._measuredWrap === wrapLines && row._measuredView === view) {
    return row._measuredH;
  }
  if (row.kind !== 'data') return VIRTUAL_MIN_ROW_H;
  const byteLen = row.bytes ? row.bytes.length : 0;
  if (!wrapLines) {
    if (isTextShown(row) && byteLen > 0) {
      if (row._nlCount === undefined) {
        let nl = 1;
        const b = row.bytes;
        for (let i = 0; i < b.length; i++) if (b[i] === 0x0a) nl++;
        row._nlCount = nl;
      }
      if (row._nlCount > 1) return Math.max(VIRTUAL_MIN_ROW_H, row._nlCount * 19 + 8);
    }
    return VIRTUAL_MIN_ROW_H;
  }
  const availW = Math.max(160, listWidth - 360);
  const charsPerLine = Math.max(18, Math.floor(availW / 7.2));
  const charCount = isTextShown(row)
    ? (row.rawStreamText !== undefined && !row._textParts ? row.rawStreamText.length : byteLen)
    : (byteLen * 3);
  const estLines = Math.max(1, Math.min(400, Math.ceil(charCount / charsPerLine)));
  return Math.max(VIRTUAL_MIN_ROW_H, estLines * 19 + 8);
}

function clearMounted() {
  for (const r of mountedRows) r.node = null;
  mountedRows = [];
}

function setVirtualPad(topPx, botPx) {
  if (!list || !list.style) return;
  const topStr = topPx > 0 ? `${Math.round(topPx)}px` : '0px';
  const botStr = botPx > 0 ? `${Math.round(botPx)}px` : '0px';
  if (lastVTop !== topStr) {
    lastVTop = topStr;
    if (typeof list.style.setProperty === 'function') list.style.setProperty('--v-top', topStr);
    else list.style['--v-top'] = topStr;
  }
  if (lastVBot !== botStr) {
    lastVBot = botStr;
    if (typeof list.style.setProperty === 'function') list.style.setProperty('--v-bot', botStr);
    else list.style['--v-bot'] = botStr;
  }
}

function shouldVirtualize(n) {
  if (!list) return false;
  const h = cachedListH > 0 ? cachedListH : list.clientHeight;
  if (!(h > 0)) return false;
  return n > VIRTUAL_MIN_ROWS || filteredBytes > VIRTUAL_MIN_BYTES;
}

function renderDirect(n) {
  virtualActive = false;
  setVirtualPad(0, 0);

  if (fullSyncNeeded) {
    fullSyncNeeded = false;
    clearMounted();
    dirtyRows.clear();
    const frag = document.createDocumentFragment();
    for (let i = filteredHead; i < filtered.length; i++) {
      const e = filtered[i];
      e.node = rowNode(e);
      mountedRows.push(e);
      frag.append(e.node);
    }
    list.replaceChildren();
    list.append(frag);
  } else {
    // Evict mounted rows that left the head of filtered
    let removeCount = 0;
    while (removeCount < mountedRows.length && !mountedRows[removeCount].inFiltered) {
      const r = mountedRows[removeCount++];
      if (r.node && typeof r.node.remove === 'function') r.node.remove();
      r.node = null;
    }
    if (removeCount > 0) mountedRows.splice(0, removeCount);

    if (dirtyRows.size) {
      for (const row of dirtyRows) if (!row.gone && row.node) updateRowNode(row);
      dirtyRows.clear();
    }

    const startIdx = filteredHead + mountedRows.length;
    if (startIdx < filtered.length) {
      const frag = document.createDocumentFragment();
      for (let i = startIdx; i < filtered.length; i++) {
        const e = filtered[i];
        if (!e.node) {
          e.node = rowNode(e);
          mountedRows.push(e);
          frag.append(e.node);
        }
      }
      list.append(frag);
    }
    while (list.childElementCount > VIEW_ROWS) list.firstElementChild.remove();
  }
  if (follow && !paused) list.scrollTop = list.scrollHeight;
  list.dataset.totalRows = String(n);
}

function renderVirtual(n) {
  virtualActive = true;
  fullSyncNeeded = false;
  const vh = cachedListH > 0 ? cachedListH : (list.clientHeight || 500);
  const vw = cachedListW > 0 ? cachedListW : (list.clientWidth || 800);
  if (lastMeasuredWidth !== vw) lastMeasuredWidth = vw;

  if (offsetsBuf.length <= n) offsetsBuf = new Float64Array(Math.max(VIEW_ROWS + 1, n + 1));
  let totalH = 0;
  for (let i = 0; i < n; i++) {
    offsetsBuf[i] = totalH;
    totalH += estimateRowHeight(filtered[filteredHead + i], vw);
  }
  offsetsBuf[n] = totalH;

  const overscanPx = Math.max(220, Math.min(480, vh * 0.6));
  const rowCharEst = (r) => {
    const bl = r.bytes ? r.bytes.length : 0;
    return isTextShown(r) ? bl : bl * 3;
  };
  let winStart = 0;
  let winEnd = n - 1;

  if (n === 0) {
    winStart = 0;
    winEnd = -1;
  } else if (follow) {
    // Pin to bottom: include rows filling viewport + overscan budget from the tail,
    // bounded by BOTH row count and character budget so 4 KiB binary bursts stay < 2 ms!
    const targetH = vh + overscanPx;
    let accumH = 0;
    let accumChars = 0;
    let count = 0;
    winEnd = n - 1;
    winStart = n - 1;
    while (winStart >= 0) {
      const r = filtered[filteredHead + winStart];
      const rh = offsetsBuf[winStart + 1] - offsetsBuf[winStart];
      const rc = rowCharEst(r);
      if ((count >= 1 && accumH >= targetH) || (count >= 2 && (
        (accumH >= vh && accumChars + rc > VIRTUAL_MAX_CHARS)
        || accumChars + rc > VIRTUAL_MAX_CHARS * 4
        || count >= VIRTUAL_MAX_RENDER_ROWS
      ))) {
        winStart++;
        break;
      }
      accumH += rh;
      accumChars += rc;
      count++;
      if (winStart === 0) break;
      winStart--;
    }
  } else {
    const scrollTop = Math.max(0, list.scrollTop);
    const minTop = Math.max(0, scrollTop - overscanPx);
    const maxBot = scrollTop + vh + overscanPx;
    // Binary search first index whose bottom >= minTop
    let lo = 0, hi = n - 1;
    while (lo < hi) {
      const mid = (lo + hi) >> 1;
      if (offsetsBuf[mid + 1] < minTop) lo = mid + 1;
      else hi = mid;
    }
    winStart = lo;
    // Walk forward respecting BOTH viewport height and char/row budget
    let accumChars = 0;
    let count = 0;
    winEnd = winStart;
    while (winEnd < n) {
      const r = filtered[filteredHead + winEnd];
      const rc = rowCharEst(r);
      const reachedViewport = offsetsBuf[winEnd] >= scrollTop + vh;
      if (count >= 2 && (
        offsetsBuf[winEnd] > maxBot
        || (reachedViewport && accumChars + rc > VIRTUAL_MAX_CHARS)
        || accumChars + rc > VIRTUAL_MAX_CHARS * 4
        || count >= VIRTUAL_MAX_RENDER_ROWS
      )) {
        winEnd--;
        break;
      }
      accumChars += rc;
      count++;
      if (winEnd === n - 1) break;
      winEnd++;
    }
  }

  const desired = [];
  const desiredSet = new Set();
  for (let i = winStart; i <= winEnd; i++) {
    const r = filtered[filteredHead + i];
    desired.push(r);
    desiredSet.add(r);
  }

  // Update dirty mounted rows that stay in view
  if (dirtyRows.size) {
    for (const row of dirtyRows) {
      if (!row.gone && row.node && desiredSet.has(row)) updateRowNode(row);
    }
    dirtyRows.clear();
  }

  // Fast check: mountedRows already identical to desired slice
  let sameWindow = mountedRows.length === desired.length;
  if (sameWindow) {
    for (let i = 0; i < desired.length; i++) {
      if (mountedRows[i] !== desired[i]) { sameWindow = false; break; }
    }
  }

  if (!sameWindow) {
    // Incremental in-place DOM reconciliation: keep overlapping rows attached in DOM so Blink
    // reuses their shaped glyph & layout cache instead of tearing down and re-shaping everything!
    let overlap = false;
    if (mountedRows.length > 0 && desired.length > 0) {
      const firstNew = desired[0];
      const keepIdx = mountedRows.indexOf(firstNew);
      if (keepIdx >= 0) {
        // Common live-tail scroll forward: remove old prefix, append new suffix in place!
        let matches = true;
        const sharedLen = mountedRows.length - keepIdx;
        if (sharedLen <= desired.length) {
          for (let i = 0; i < sharedLen; i++) {
            if (mountedRows[keepIdx + i] !== desired[i]) { matches = false; break; }
          }
          if (matches) {
            for (let i = 0; i < keepIdx; i++) {
              const r = mountedRows[i];
              if (r.node && typeof r.node.remove === 'function') r.node.remove();
              r.node = null;
            }
            if (sharedLen < desired.length) {
              const frag = document.createDocumentFragment();
              for (let i = sharedLen; i < desired.length; i++) {
                const r = desired[i];
                if (!r.node) r.node = rowNode(r);
                frag.append(r.node);
              }
              list.append(frag);
            }
            overlap = true;
          }
        }
      }
    }
    if (!overlap) {
      for (const r of mountedRows) {
        if (!desiredSet.has(r)) {
          if (r.node && typeof r.node.remove === 'function') r.node.remove();
          r.node = null;
        }
      }
      const frag = document.createDocumentFragment();
      for (let i = 0; i < desired.length; i++) {
        const r = desired[i];
        if (!r.node) r.node = rowNode(r);
        frag.append(r.node);
      }
      list.replaceChildren();
      list.append(frag);
    }
    mountedRows = desired;
  }

  const topPad = n > 0 && winStart <= winEnd ? offsetsBuf[winStart] : 0;
  const botPad = n > 0 && winStart <= winEnd ? Math.max(0, totalH - offsetsBuf[winEnd + 1]) : 0;
  setVirtualPad(topPad, botPad);

  // Batched post-mount measurement ONLY when scrolled up in history (!follow) so live streaming
  // and follow-mode tab switches never pay a double forced synchronous layout!
  if (!follow) {
    const hasUnmeasured = mountedRows.some((r) => !(r._measuredH > 0 && r._measuredW === vw && r._measuredWrap === wrapLines && r._measuredView === view));
    if (hasUnmeasured && mountedRows.length > 0 && typeof mountedRows[0].node?.offsetHeight === 'number') {
      let scrollDelta = 0;
      const scrollTopNow = list.scrollTop;
      for (let i = 0; i < mountedRows.length; i++) {
        const r = mountedRows[i];
        if (r._measuredH > 0 && r._measuredW === vw && r._measuredWrap === wrapLines && r._measuredView === view) continue;
        const h = r.node.offsetHeight;
        if (h > 0) {
          const idx = winStart + i;
          const oldEst = offsetsBuf[idx + 1] - offsetsBuf[idx];
          if (offsetsBuf[idx] < scrollTopNow && Math.abs(h - oldEst) > 1) {
            scrollDelta += h - oldEst;
          }
          r._measuredH = h;
          r._measuredW = vw;
          r._measuredWrap = wrapLines;
          r._measuredView = view;
        }
      }
      if (scrollDelta !== 0) {
        suppressScrollUntil = (typeof performance !== 'undefined' ? performance.now() : Date.now()) + 120;
        list.scrollTop = Math.max(0, scrollTopNow + scrollDelta);
        lastKnownScrollTop = list.scrollTop;
      }
    }
  }

  if (follow) {
    suppressScrollUntil = (typeof performance !== 'undefined' ? performance.now() : Date.now()) + 120;
    list.scrollTop = list.scrollHeight;
    lastKnownScrollTop = list.scrollTop;
  }
  list.dataset.totalRows = String(n);
}

function render(force) {
  if (!list) return;
  if (!isTerminalVisible()) { viewDirty = true; return; }
  if (paused && !force && !viewDirty) return;
  viewDirty = false;
  const n = filteredCount();
  if (shouldVirtualize(n)) renderVirtual(n);
  else renderDirect(n);
  notes();
}

function rebuild() {
  const active = ringHead ? ring.slice(ringHead) : ring;
  ring = active;
  ringHead = 0;
  dirtyRows.clear();
  clearMounted();
  filtered = [];
  filteredHead = 0;
  filteredBytes = 0;
  for (let i = 0; i < ring.length; i++) {
    const e = ring[i];
    e.node = null;
    e.inFiltered = false;
    if (visible(e)) {
      e.inFiltered = true;
      filtered.push(e);
      filteredBytes += e.bytes ? e.bytes.length : 0;
    }
  }
  pausedAdded = 0;
  follow = true;
  fullSyncNeeded = true;
  viewDirty = true;
  if (list) {
    virtualActive = false;
    setVirtualPad(0, 0);
    list.replaceChildren();
  }
  if (isTerminalVisible()) render(true);
}

function notes() {
  const ev = $('evicted-note');
  if (ev) {
    ev.hidden = evicted === 0;
    if (evicted > 0) {
      const t = `较早的 ${fmtCount(evicted)} 行已移出视图`;
      if (ev.textContent !== t) ev.textContent = t;
    }
  }
  const pn = $('pause-note');
  if (pn) {
    pn.hidden = !paused;
    if (paused) {
      const t = `已暂停滚动 · 新增 ${fmtCount(pausedAdded)} 行（采集继续）`;
      if (pn.textContent !== t) pn.textContent = t;
    }
  }
}

function syncDirectionControls() {
  const sel = $('filter-dir');
  if (sel) sel.value = filter.direction;
  for (const r of document.querySelectorAll('input[name="filter-dir"]')) {
    r.checked = r.value === filter.direction;
  }
}

export function getTerminalFilter() {
  return { ...filter, allChannels: allChannelsMode };
}

function syncChannelFilterControl() {
  const btn = $('btn-all-channels');
  if (!btn) return;
  const multi = channels().length > 1;
  btn.hidden = !multi;
  btn.setAttribute('aria-pressed', String(allChannelsMode && filter.channelId === ''));
}

function selectChannelFilter(id) {
  allChannelsMode = false;
  if (!id) {
    pendingChannelFilter = null;
    if (filter.channelId !== '') { filter.channelId = ''; rebuild(); }
    syncChannelFilterControl();
    return;
  }
  if (!channelById(id)) {
    pendingChannelFilter = id;
    syncChannelFilterControl();
    return;
  }
  pendingChannelFilter = null;
  if (filter.channelId !== id) {
    filter.channelId = id;
    rebuild();
  }
  syncChannelFilterControl();
}

function updateChannelFilter() {
  const multi = channels().length > 1;
  if (!multi) allChannelsMode = false;
  let wanted = '';
  if (allChannelsMode && multi) wanted = '';
  else if (pendingChannelFilter && channelById(pendingChannelFilter)) {
    wanted = pendingChannelFilter;
    pendingChannelFilter = null;
  } else if (filter.channelId && channelById(filter.channelId)) wanted = filter.channelId;
  else if (S.selectedChannelId && channelById(S.selectedChannelId)) wanted = S.selectedChannelId;
  if (wanted !== filter.channelId) { filter.channelId = wanted; rebuild(); }
  syncChannelFilterControl();
}

// Used by 数据分析 to apply a saved filter ({direction: rx|tx|both, channelId?}).
export function applyTerminalFilter(f) {
  pendingChannelFilter = null;
  if (f.channelId && channelById(f.channelId)) {
    allChannelsMode = false;
    filter.channelId = f.channelId;
    select(f.channelId);
  } else {
    allChannelsMode = channels().length > 1;
    filter.channelId = '';
  }
  filter.direction = f.direction === 'rx' || f.direction === 'tx' ? f.direction : '';
  syncDirectionControls();
  syncChannelFilterControl();
  rebuild();
}

export function initTerminal() {
  list = $('msglist');
  list.classList.toggle('nowrap', !wrapLines);
  const onScrollFrame = onFrame(() => {
    if (!isTerminalVisible()) return;
    if (shouldVirtualize(filteredCount())) renderVirtual(filteredCount());
  });
  list.addEventListener('wheel', (e) => {
    if (e.deltaY < 0) follow = false;
  }, { passive: true });
  list.addEventListener('scroll', () => {
    const now = typeof performance !== 'undefined' ? performance.now() : Date.now();
    const curTop = list.scrollTop;
    const atBottom = list.scrollHeight - curTop - list.clientHeight < 16;
    if (now < suppressScrollUntil) {
      // Ignore browser's async scroll event triggered by our own programmatic scrollTop pin,
      // unless the user actively scrolled upward well away from the bottom.
      if (curTop < lastKnownScrollTop - 60 && !atBottom) follow = false;
      else return;
    } else {
      follow = atBottom;
    }
    lastKnownScrollTop = curTop;
    if (shouldVirtualize(filteredCount())) onScrollFrame();
  }, { passive: true });
  // The notes above the list, the drawer and window resizes change the list height without a
  // scroll event; re-pin so that following does not silently stop.
  new ResizeObserver((entries) => {
    const cr = entries && entries[0] && entries[0].contentRect;
    if (cr && cr.width > 0 && cr.height > 0) {
      cachedListW = cr.width;
      cachedListH = cr.height;
    }
    if (!isTerminalVisible()) return;
    if (shouldVirtualize(filteredCount())) {
      onScrollFrame();
    } else if (follow && !paused) {
      list.scrollTop = list.scrollHeight;
    }
  }).observe(list);
  $('btn-all-channels')?.addEventListener('click', () => {
    allChannelsMode = !allChannelsMode;
    pendingChannelFilter = null;
    filter.channelId = allChannelsMode
      ? ''
      : (S.selectedChannelId && channelById(S.selectedChannelId) ? S.selectedChannelId : '');
    syncChannelFilterControl();
    rebuild();
  });
  const dirSel = $('filter-dir');
  if (dirSel) {
    dirSel.addEventListener('change', (e) => {
      filter.direction = e.target.value;
      syncDirectionControls();
      rebuild();
    });
  }
  for (const r of document.querySelectorAll('input[name="filter-dir"]')) {
    r.addEventListener('change', () => {
      if (r.checked) {
        filter.direction = r.value;
        syncDirectionControls();
        rebuild();
      }
    });
  }
  const searchInput = $('filter-search');
  if (searchInput) {
    searchInput.addEventListener('input', (e) => {
      filter.query = e.target.value.trim().toLowerCase();
      rebuild();
    });
  }
  for (const r of document.querySelectorAll('input[name="term-view"]')) {
    r.addEventListener('change', () => { if (r.checked) { view = r.value; rebuild(); } });
  }
  const wrapBtn = $('btn-wrap');
  if (wrapBtn) {
    wrapBtn.setAttribute('aria-pressed', String(wrapLines));
    wrapBtn.addEventListener('click', () => {
      wrapLines = !wrapLines;
      wrapBtn.setAttribute('aria-pressed', String(wrapLines));
      list.classList.toggle('nowrap', !wrapLines);
      if (shouldVirtualize(filteredCount())) renderVirtual(filteredCount());
      else if (follow && !paused) list.scrollTop = list.scrollHeight;
      toast(wrapLines ? '已开启到边界自动换行' : '已切换为单行横向滚动');
    });
  }
  const coalesceBtn = $('btn-coalesce');
  if (coalesceBtn) {
    coalesceBtn.setAttribute('aria-pressed', String(coalesce));
    coalesceBtn.addEventListener('click', () => {
      coalesce = !coalesce;
      coalesceBtn.setAttribute('aria-pressed', String(coalesce));
      if (!coalesce) sealTail();
      toast(coalesce ? '已开启智能合包显示' : '已关闭合包（逐块显示）');
    });
  }
  const pause = $('btn-pause');
  pause.addEventListener('click', () => {
    paused = !paused;
    pause.setAttribute('aria-pressed', String(paused));
    pause.title = paused ? '继续滚动' : '暂停滚动';
    pause.setAttribute('aria-label', paused ? '继续滚动' : '暂停滚动');
    pause.replaceChildren(svgEl('0 0 24 24', paused ? UI_ICON_SHAPES.play : UI_ICON_SHAPES.pause, 'svg-ico'));
    if (paused) { sealTail(); pausedAdded = 0; notes(); } else rebuild();
    toast(paused ? '已暂停滚动（后台采集继续）' : '已恢复实时滚动');
  });
  $('btn-clear').addEventListener('click', () => {
    channelStreams.clear();
    dirtyRows.clear();
    clearMounted();
    for (let i = ringHead; i < ring.length; i++) { ring[i].gone = true; ring[i].inFiltered = false; }
    ring.length = 0;
    ringHead = 0;
    filtered = [];
    filteredHead = 0;
    filteredBytes = 0;
    evicted = 0;
    fullSyncNeeded = true;
    if (list) list.replaceChildren();
    notice('已清屏（采集继续）', 'clear');
    rebuild();
    toast('终端日志已清空');
  });
  const exportBtn = $('btn-export-log');
  if (exportBtn) {
    exportBtn.addEventListener('click', () => {
      const lines = [];
      for (let i = ringHead; i < ring.length; i++) {
        const e = ring[i];
        if (!visible(e)) continue;
        if (e.kind === 'notice') lines.push(`[${fmtTime(e.ts)}] [NOTICE] ${e.text}`);
        else if (e.kind === 'event') lines.push(`[${fmtTime(e.ts)}] [${e.where}] [EVENT] ${e.text}`);
        else lines.push(`[${fmtTime(e.ts)}] [${e.where}] ${e.direction.toUpperCase()} (${e.byteCount} B) ${displayBytes(e)}`);
      }
      if (!lines.length) { toast('当前视图暂无可导出的日志'); return; }
      const stamp = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
      if (downloadTextFile(`linkscope-terminal-${stamp}.log`, lines.join('\r\n') + '\r\n')) {
        toast(`已导出 ${lines.length} 行日志为 .log`);
      }
    });
  }
  on('data', (ev) => {
    const ch = channelById(ev.channelId);
    const channelType = ch ? ch.type : '';
    const isStream = STREAM_TYPES.has(channelType);
    const all = eventBytes(ev);
    const incomingCount = ev.byteCount != null ? Number(ev.byteCount) : all.length;
    const peerId = ev.peerId || '';
    const operationId = ev.operationId || '';
    const tsBig = big(ev.timestampUs);
    const prev = lastEntry();

    if (canCoalesce(prev, ch, ev, channelType, tsBig, all, incomingCount, peerId, operationId)) {
      const stream = getStream(ev.channelId, ev.direction, peerId);
      stream.carry = nextUtf8Carry(stream.carry, all);
      appendRowBytes(prev, all);
      prev.byteCount += incomingCount;
      if (prev.inFiltered) filteredBytes += all.length;
      prev._lazyStream = true;
      prev.rawStreamText = undefined;
      prev._textParts = null;
      prev._fmtText = undefined;
      prev._hexText = undefined;
      prev._textView = undefined;
      prev._isBin = undefined;
      prev._nlCount = undefined;
      prev._measuredH = 0;
      prev.lastTs = tsBig;
      if (prev.byteCount >= MAX_ROW_BYTES || (channelType === 'jlinkRtt' && all.length > 0 && all[all.length - 1] === 0x0a)) {
        prev.sealed = true;
      }
      stream.lastRow = prev;
      if (!paused) {
        if (prev.inFiltered) {
          if (prev.node) dirtyRows.add(prev);
          viewDirty = true;
          if (isTerminalVisible()) flush();
          else fullSyncNeeded = true;
        } else if (visible(prev)) {
          prev.inFiltered = true;
          filtered.push(prev);
          filteredBytes += prev.bytes.length;
          while (filteredCount() > VIEW_ROWS) {
            const drop = filtered[filteredHead++];
            drop.inFiltered = false;
            filteredBytes = Math.max(0, filteredBytes - (drop.bytes ? drop.bytes.length : 0));
          }
          if (filteredHead >= VIEW_ROWS) compactFiltered();
          viewDirty = true;
          if (isTerminalVisible()) flush();
          else fullSyncNeeded = true;
        }
      }
      return;
    }

    // Large stream bursts (> 4096 B, e.g. 64 KiB serial TX or RTT dump) split cleanly across
    // consecutive 4096 B rows so all bytes remain readable without horizontal scrolling.
    if (isStream && !ev.truncated && incomingCount === all.length && all.length > MAX_ROW_BYTES) {
      const stream = getStream(ev.channelId, ev.direction, peerId);
      const totalSlices = Math.ceil(all.length / MAX_ROW_BYTES);
      const shownSlices = Math.min(totalSlices, MAX_EVENT_SLICES);
      const whereText = where(ev);
      for (let s = 0; s < shownSlices; s++) {
        const start = s * MAX_ROW_BYTES;
        const isLastShown = s === shownSlices - 1;
        const shownSlice = all.subarray(start, Math.min(start + MAX_ROW_BYTES, all.length));
        const fullTail = isLastShown ? all.subarray(start) : shownSlice;
        const row = {
          kind: 'data', ts: ev.timestampUs, lastTs: tsBig, channelId: ev.channelId, channelType,
          direction: ev.direction, peerId, operationId, where: whereText,
          byteCount: fullTail.length, truncated: false, bytes: shownSlice,
          sealed: !isLastShown || fullTail.length >= MAX_ROW_BYTES,
          inFiltered: false,
          _lazyStream: true,
          _prevCarry: stream.carry,
        };
        stream.carry = nextUtf8Carry(stream.carry, fullTail);
        stream.lastRow = row;
        push(row);
      }
      return;
    }

    const shownBytes = all.length > MAX_ROW_BYTES ? all.slice(0, MAX_ROW_BYTES) : all;
    const row = {
      kind: 'data', ts: ev.timestampUs, lastTs: tsBig, channelId: ev.channelId, channelType,
      direction: ev.direction, peerId, operationId, where: where(ev),
      byteCount: incomingCount, truncated: !!ev.truncated, bytes: shownBytes,
      sealed: !isStream || !!ev.truncated || incomingCount !== shownBytes.length || shownBytes.length >= MAX_ROW_BYTES,
      inFiltered: false,
    };
    if (isStream) {
      const stream = getStream(ev.channelId, ev.direction, peerId);
      row._lazyStream = true;
      row._prevCarry = stream.carry;
      stream.carry = nextUtf8Carry(stream.carry, all);
      stream.lastRow = row;
    }
    push(row);
  });
  on('peer', (ev) => {
    sealTail();
    if (ev.type === 'peer.disconnected') endChannelStreams(ev.channelId, ev.peerId || '');
    let text;
    if (ev.type === 'peer.connected') text = `对端已连接：${ev.peer.peerId} ${hostPort(ev.peer.remoteAddress, ev.peer.remotePort)}`;
    else if (ev.type === 'peer.disconnected') text = `对端已断开：${ev.peerId}${reasonText(ev.reason) ? `（${reasonText(ev.reason)}）` : ''}`;
    else text = `已拒绝 ${hostPort(ev.remoteAddress, ev.remotePort)} 的连接：${reasonText(ev.reason) || '对端数已满'}`;
    push({ kind: 'event', ts: ev.timestampUs, channelId: ev.channelId, where: where({ channelId: ev.channelId }), text, sealed: true });
  });
  on('lineError', (ev) => {
    sealTail();
    push({
      kind: 'event', ts: ev.timestampUs, channelId: ev.channelId, where: where({ channelId: ev.channelId }),
      text: `线路错误：${(ev.errors || []).map((x) => LINE_ERROR_TEXT[x] || x).join('、')}`, sealed: true,
    });
  });
  on('runtime', (id) => {
    const tail = lastEntry();
    if (tail && tail.channelId === id) tail.sealed = true;
    if (runtime(id)?.state !== 'running') endChannelStreams(id);
  });
  on('sync', (state) => {
    if (['shutdown', 'expired', 'nosession'].includes(state)) endAllStreams();
  });
  on('gap', (reason) => {
    endAllStreams();
    notice(`事件缺口：期间数据未补回（${GAP_REASON[reason] || reason}）`, 'gap');
  });
  on('selection', selectChannelFilter);
  on('channelActivate', selectChannelFilter);
  on('viewChanged', (v) => {
    if (v === 'terminal') {
      lastLiveRenderMs = 0; // instant 0ms render on tab switch!
      if (liveRenderTimer) { clearTimeout(liveRenderTimer); liveRenderTimer = 0; }
      if (viewDirty) flush();
      else if (follow && !paused && list && typeof requestAnimationFrame === 'function') {
        requestAnimationFrame(() => {
          if (follow && !paused && isTerminalVisible() && list) {
            suppressScrollUntil = (typeof performance !== 'undefined' ? performance.now() : Date.now()) + 120;
            list.scrollTop = list.scrollHeight;
            lastKnownScrollTop = list.scrollTop;
          }
        });
      }
    } else {
      if (liveRenderTimer) { clearTimeout(liveRenderTimer); liveRenderTimer = 0; }
      if (list && virtualActive && mountedRows.length > 0) {
        clearMounted();
        virtualActive = false;
        setVirtualPad(0, 0);
        list.replaceChildren();
        viewDirty = true;
      }
    }
  });
  if (typeof document !== 'undefined' && typeof document.addEventListener === 'function') {
    document.addEventListener('visibilitychange', () => {
      if (!document.hidden && isTerminalVisible() && viewDirty) flush();
    });
  }
  on('project', (ev) => {
    if (ev.cause === 'load' || ev.instanceChanged || ev.projectChanged) {
      pendingChannelFilter = null;
      allChannelsMode = false;
    }
    if (ev.cause === 'load') sealTail();
    for (const id of [...channelStreams.keys()]) {
      const ch = channelById(id);
      if (ev.cause === 'load' || !ch || !STREAM_TYPES.has(ch.type) || runtime(id)?.state !== 'running') {
        endChannelStreams(id);
      }
    }
    updateChannelFilter();
  });
  updateChannelFilter();
  if (S.selectedChannelId) selectChannelFilter(S.selectedChannelId);
}
