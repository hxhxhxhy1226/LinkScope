// modbus-frames.js: Modbus 帧记录 (docs/API.md §10 modbus.frame). 一次读取不等于一帧：
// 帧边界只来自后端的 modbus.frame 事件。坏帧保留原始字节和原因；角色未判定时如实显示。
import { $, el, svgEl, fmtTime, onFrame, toast, downloadTextFile } from './util.js';
import { S, on } from './state.js';
import { FRAME_STATUS, ROLE_TEXT, UI_ICON_SHAPES, fcHex } from './labels.js';

const KEEP = 2000; // frames kept in memory for all channels
const SHOW = 500;  // rows shown for the selected channel
let ring = [];
let pending = [];
const total = new Map(); // channelId -> frames received (for the 移出视图 notice)

const visible = (f) => f.channelId === S.selectedChannelId || f.channelId === '*';
const nowUs = () => BigInt(Date.now()) * 1000n;
let viewDirty = true;

function isModbusVisible() {
  if (typeof document === 'undefined' || document.hidden) return false;
  const v = $('view-modbus');
  return !v || !v.hidden;
}

function node(f) {
  const t = el('span', { class: 't mono', text: fmtTime(f.timestampUs) });
  if (f.notice) return el('li', { class: 'frame notice gap' }, t, el('span', { class: 'msg', text: f.notice }));
  const [text, icon, tone] = FRAME_STATUS[f.status] || [String(f.status), '?', 'plain'];
  const meta = [ROLE_TEXT[f.role] || f.role, f.transactionId != null ? `TID ${f.transactionId}` : null, f.peerId].filter(Boolean).join(' · ');
  const summary = f.summary || (f.functionCode != null ? `单元 ${f.unitId} · ${fcHex(f.functionCode)}` : '');
  const isRx = f.direction === 'rx';
  return el('li', { class: `frame fr ${tone}` },
    el('div', { class: 'frame-head' }, t,
      el('span', { class: `dir ${isRx ? 'rx' : 'tx'}` },
        svgEl('0 0 24 24', isRx ? UI_ICON_SHAPES.arrowDown : UI_ICON_SHAPES.arrowUp, 'svg-ico dir-ico'),
        isRx ? 'RX' : 'TX'),
      el('span', { class: `status ${tone}` }, el('span', { class: 'ico', 'aria-hidden': 'true', text: icon }), text),
      el('span', { class: 'meta', text: meta }),
      el('span', { class: 'summary', text: summary })),
    el('div', { class: 'bytes mono', text: f.bytes || '' }),
    f.reason ? el('div', { class: 'reason', text: `原因：${f.reason}` }) : null);
}

function note() {
  const ol = $('mb-frames');
  const n = total.get(S.selectedChannelId) || 0;
  const shown = ol.getElementsByClassName('fr').length;
  const box = $('mb-frames-note');
  box.textContent = n === 0 ? '暂无帧记录：发起请求，或在“数据分析”中为通道绑定 Modbus 解析后显示'
    : n > shown ? `较早的 ${(n - shown).toLocaleString('zh-CN')} 帧已移出视图（显示最近 ${shown} 帧）` : `共 ${n} 帧`;
}

const flush = onFrame(() => {
  if (!isModbusVisible()) { viewDirty = true; return; }
  viewDirty = false;
  const ol = $('mb-frames');
  if (!ol) return;
  if (!pending.length) { note(); return; }
  const atBottom = ol.scrollHeight - ol.scrollTop - ol.clientHeight < 8;
  const frag = document.createDocumentFragment();
  for (const f of pending) if (visible(f)) frag.append(node(f));
  pending = [];
  ol.append(frag);
  while (ol.childElementCount > SHOW) ol.firstElementChild.remove();
  if (atBottom) ol.scrollTop = ol.scrollHeight;
  note();
});

function push(f) {
  ring.push(f);
  if (ring.length > KEEP * 1.25) ring = ring.slice(-KEEP);
  pending.push(f);
  if (pending.length > SHOW * 2) pending = pending.slice(-SHOW * 2);
  if (isModbusVisible()) flush();
  else viewDirty = true;
}

function rebuild() {
  $('mb-frames').replaceChildren();
  pending = ring.filter(visible).slice(-SHOW);
  if (isModbusVisible()) flush();
  else viewDirty = true;
}

export function initModbusFrames() {
  on('frame', (ev) => {
    total.set(ev.channelId, (total.get(ev.channelId) || 0) + 1);
    push(ev);
  });
  on('gap', () => push({ channelId: '*', timestampUs: nowUs(), notice: '事件缺口：期间的帧记录未补回' }));
  on('selection', rebuild);
  on('viewChanged', (v) => { if (v === 'modbus' && viewDirty) flush(); });
  const expBtn = $('btn-export-frames');
  if (expBtn) {
    expBtn.addEventListener('click', () => {
      const rows = ring.filter(visible);
      if (!rows.length) { toast('当前通道暂无 Modbus 帧记录'); return; }
      const lines = rows.map((f) => {
        if (f.notice) return `[${fmtTime(f.timestampUs)}] [NOTICE] ${f.notice}`;
        const [text] = FRAME_STATUS[f.status] || [String(f.status)];
        return `[${fmtTime(f.timestampUs)}] ${(f.direction || '').toUpperCase()} [${text}] ${f.summary || ''} | ${f.bytes || ''}${f.reason ? ` (${f.reason})` : ''}`;
      });
      const stamp = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
      if (downloadTextFile(`linkscope-modbus-${stamp}.log`, lines.join('\r\n') + '\r\n')) {
        toast(`已导出 ${lines.length} 条 Modbus 帧记录`);
      }
    });
  }
  rebuild();
}
