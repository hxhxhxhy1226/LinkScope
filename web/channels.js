// channels.js: channel picker column, Hero status bar, terminal stat strip & footer bar
// (ARCHITECTURE.md #ui 页面层级/可操作状态, docs/API.md §4–§6, §13).
// Opening and closing are explicit user actions; results are shown only once terminal.
import { $, el, svgEl, option, big, fmtCount, onFrame, toast } from './util.js';
import { api, seg, errorText } from './api.js';
import { S, on, emit, channels, channelById, runtime, select, sendLock, isLocked, channelErrors, channelFrameRate } from './state.js';
import { TYPE_TEXT, TYPE_ICON_SHAPES, NEXT_STEP, channelName, channelSummary, channelChips, stateView, hostPort } from './labels.js';
import { track } from './ops.js';
import { confirmDialog } from './dialogs.js';
import { openChannelDialog } from './channel-dialog.js';

const PRIMARY = {
  stopped: ['建立连接', 'open'],
  opening: ['取消连接', 'close'],
  running: ['断开连接', 'close'],
  error: ['关闭清理', 'close'],
  closing: ['正在断开…', null],
};
const items = new Map();    // channelId -> list item nodes
const notes = new Map();    // channelId -> last action result
const peerSel = new Map();  // channelId -> peerId chosen by the user (never automatic)
const posting = new Set();

const setText = (node, t) => { if (node && node.textContent !== t) node.textContent = t; };
const setClass = (node, c) => { if (node && node.className !== c) node.className = c; };
const COUNTER_THROTTLE_MS = 100;
let lastCounterPaintMs = 0;
let counterTimer = 0;

function flushCountersOnly() {
  const all = channels();
  for (let i = 0; i < all.length; i++) {
    const ch = all[i];
    const it = items.get(ch.id);
    if (!it) continue;
    const c = S.counters.get(ch.id) || {};
    setText(it.framesVal, fmtCount(big(c.rxEvents) + big(c.txEvents)));
  }
  const ch = channelById(S.selectedChannelId);
  const counterNode = $('st-counters');
  if (counterNode && ch) {
    const c = S.counters.get(ch.id);
    if ($('st-rx') && $('st-tx')) {
      setText($('st-rx'), fmtCount(c && c.rxBytes));
      setText($('st-tx'), fmtCount(c && c.txBytes));
    } else {
      setText(counterNode, `RX ${fmtCount(c && c.rxBytes)} B · TX ${fmtCount(c && c.txBytes)} B`);
    }
  }
  renderStatStripAndFooter();
}

const renderCountersFrame = onFrame(() => {
  const now = typeof performance !== 'undefined' ? performance.now() : Date.now();
  if (lastCounterPaintMs === 0 || now - lastCounterPaintMs >= COUNTER_THROTTLE_MS) {
    lastCounterPaintMs = now;
    if (counterTimer) { clearTimeout(counterTimer); counterTimer = 0; }
    flushCountersOnly();
  } else if (!counterTimer) {
    counterTimer = setTimeout(() => {
      counterTimer = 0;
      lastCounterPaintMs = typeof performance !== 'undefined' ? performance.now() : Date.now();
      flushCountersOnly();
    }, COUNTER_THROTTLE_MS);
    if (counterTimer && typeof counterTimer.unref === 'function') counterTimer.unref();
  }
});

const render = onFrame(() => {
  lastCounterPaintMs = typeof performance !== 'undefined' ? performance.now() : Date.now();
  if (counterTimer) { clearTimeout(counterTimer); counterTimer = 0; }
  renderList();
  renderStatus();
  renderStatStripAndFooter();
  refocusAfterDelete();
});

function renderTypeIcon(box, chType) {
  box.replaceChildren(svgEl('0 0 24 24', TYPE_ICON_SHAPES[chType] || TYPE_ICON_SHAPES.serial));
}

function splitBytes(v) {
  const n = big(v);
  if (n >= 1048576n) return [(Number(n) / 1048576).toFixed(2), 'MB'];
  if (n >= 1024n) return [(Number(n) / 1024).toFixed(1), 'KB'];
  return [n.toLocaleString('zh-CN'), 'B'];
}

// A deleted channel takes its 删除 button with it, so keyboard focus would fall back to
// <body>. Once the channel has left the list, move focus to the next sensible control.
let deletedId = null;
function refocusAfterDelete() {
  if (!deletedId || channelById(deletedId)) return;
  deletedId = null;
  const a = document.activeElement;
  if (a && a !== document.body && a !== $('btn-delete')) return; // the user has moved on
  const shown = (n) => n && !n.hidden && n.getClientRects().length > 0;
  const target = [$('btn-primary'), $('btn-add-channel'), $('btn-menu')].find(shown);
  if (target) target.focus();
}

// The tcpServer peer the user picked, if it is still connected.
export function selectedPeer(id) {
  const p = peerSel.get(id);
  const rt = runtime(id);
  return p && rt && rt.peers.some((x) => x.peerId === p) ? p : null;
}

function makeItem(id) {
  const typeIco = el('span', { class: 'ch-type-ico', 'aria-hidden': 'true' });
  const dot = el('span', { class: 'st-dot', 'aria-hidden': 'true' });
  const icoWrap = el('span', { class: 'ch-ico-wrap' }, typeIco, dot);
  const nm = el('span', { class: 'nm' });
  const params = el('span', { class: 'ch-pr mono' });
  const info = el('span', { class: 'ch-info' }, nm, params);
  const framesVal = el('b', { text: '0' });
  const rate = el('span', { class: 'ch-rate mono' }, framesVal, '帧');
  const btn = el('button', {
    type: 'button',
    class: 'chan ch-card',
    onclick: () => {
      select(id);
      emit('channelActivate', id);
    },
  }, icoWrap, info, rate);
  return { li: el('li', {}, btn), btn, typeIco, dot, nm, params, framesVal, renderedType: '' };
}

function renderList() {
  const list = $('channel-list');
  const all = channels();
  setText($('ch-count'), String(all.length));
  for (const [id, it] of items) if (!channelById(id)) { it.li.remove(); items.delete(id); }
  all.forEach((ch, i) => {
    let it = items.get(ch.id);
    if (!it) { it = makeItem(ch.id); items.set(ch.id, it); }
    if (list.children[i] !== it.li) list.insertBefore(it.li, list.children[i] || null);
    if (it.renderedType !== ch.type) {
      it.renderedType = ch.type;
      it.typeIco.className = `ch-type-ico ico-${ch.type}`;
      renderTypeIcon(it.typeIco, ch.type);
    }
    const sv = stateView(ch, runtime(ch.id));
    const c = S.counters.get(ch.id) || {};
    const totalFrames = big(c.rxEvents) + big(c.txEvents);
    setClass(it.btn, `chan ch-card card-${sv.state}`);
    const title = `${channelName(ch)} · ${TYPE_TEXT[ch.type] || ch.type} · ${sv.text}`;
    if (it.btn.title !== title) it.btn.title = title;
    setClass(it.dot, `st-dot dot-${sv.state}`);
    setText(it.nm, channelName(ch));
    setText(it.params, channelSummary(ch) || TYPE_TEXT[ch.type] || ch.type);
    setText(it.framesVal, fmtCount(totalFrames));
    if (ch.id === S.selectedChannelId) {
      if (it.btn.getAttribute('aria-current') !== 'true') it.btn.setAttribute('aria-current', 'true');
    } else if (it.btn.getAttribute('aria-current') !== null) {
      it.btn.removeAttribute('aria-current');
    }
  });
  $('channel-empty').hidden = all.length > 0;
}

function renderPeers(ch, rt) {
  const wrap = $('peer-wrap');
  wrap.hidden = !ch || ch.type !== 'tcpServer';
  if (wrap.hidden) return;
  const peers = (rt && rt.state === 'running' && rt.peers) || [];
  const sel = $('peer-select');
  const cur = selectedPeer(ch.id);
  if (!cur) peerSel.delete(ch.id);
  const key = `${ch.id}|${peers.map((p) => p.peerId).join(',')}`;
  if (sel.dataset.key !== key) {
    sel.replaceChildren(option('', peers.length ? '请选择对端' : '无客户端'),
      ...peers.map((p) => option(p.peerId, `${p.peerId} · ${hostPort(p.remoteAddress, p.remotePort)}`)));
    sel.dataset.key = key;
  }
  sel.value = cur || '';
  sel.disabled = !peers.length || isLocked();
}

function renderStatus() {
  const all = channels();
  const ch = channelById(S.selectedChannelId);
  const rt = ch ? runtime(ch.id) : null;
  const sv = stateView(ch, rt);

  const curCard = $('cur-card');
  if (curCard) curCard.hidden = !all.length;

  setText($('st-name'), channelName(ch));
  const summaryNode = $('st-summary');
  if (summaryNode) {
    setText(summaryNode, ch ? `${TYPE_TEXT[ch.type] || ch.type} · ${channelSummary(ch)}` : '在左侧通道栏选择或添加通道');
  }

  // Update terminal toolbar compact channel identity (.term-id)
  const termId = $('term-id');
  if (termId) {
    termId.hidden = !ch;
    if (ch) {
      const termDot = $('term-id-dot');
      if (termDot) termDot.className = `dot dot-${sv.state}`;
      const s = ch.settings || {};
      const shortName = ch.type === 'serial' && s.portName
        ? s.portName
        : channelName(ch);
      setText($('term-id-name'), shortName);
      termId.title = `${channelName(ch)} · ${channelSummary(ch)}`;
      const pill = $('term-id-pill');
      if (pill) {
        const chipText = channelChips(ch)[0] || channelSummary(ch);
        const dup = !chipText || shortName.includes(chipText);
        pill.hidden = dup;
        setText(pill, dup ? '' : chipText);
      }
    }
  }

  $('st-state').hidden = !ch;
  $('st-state').className = `st-state state-${sv.state}`;
  const stDot = $('st-dot');
  if (stDot) stDot.className = `dot dot-${sv.state}`;
  $('st-icon').className = `ico sr-only st-${sv.state}`;
  setText($('st-icon'), sv.icon);
  setText($('st-text'), sv.text);

  const reason = rt && rt.stateReason;
  let rText = '';
  if (ch && reason && sv.state === 'error') rText = `原因：${reason.message || reason.code}。${NEXT_STEP[reason.code] || ''}关闭后可重试。`;
  else if (ch && reason && sv.state === 'stopped') rText = `上次停止：${reason.message || reason.code}`;
  $('st-reason').hidden = !rText;
  setText($('st-reason'), rText);

  const ep = rt && rt.endpoint;
  const epText = ep ? `本地 ${hostPort(ep.localAddress, ep.localPort)}${ep.remoteAddress ? ` · 远端 ${hostPort(ep.remoteAddress, ep.remotePort)}` : ''}` : '';
  $('st-endpoint').hidden = !epText;
  setText($('st-endpoint'), epText);

  const counterNode = $('st-counters');
  if (counterNode) {
    const c = ch ? S.counters.get(ch.id) : null;
    counterNode.hidden = !ch;
    if (ch) {
      if ($('st-rx') && $('st-tx')) {
        setText($('st-rx'), fmtCount(c && c.rxBytes));
        setText($('st-tx'), fmtCount(c && c.txBytes));
      } else {
        setText(counterNode, `RX ${fmtCount(c && c.rxBytes)} B · TX ${fmtCount(c && c.txBytes)} B`);
      }
    }
  }

  const linesWrap = $('modem-lines');
  if (linesWrap) {
    linesWrap.hidden = ch?.type !== 'serial';
    for (const line of ['dtr', 'rts']) {
      const btn = $(`btn-${line}`), lines = rt?.modemLines;
      const managedRts = line === 'rts' && lines && !lines.rtsControllable;
      const known = typeof lines?.[line] === 'boolean';
      const blocked = sendLock() || rt?.state !== 'running' || !lines || !known || posting.has(ch?.id) || managedRts;
      btn.disabled = !!blocked;
      if (known) btn.setAttribute('aria-pressed', String(lines[line])); else btn.removeAttribute('aria-pressed');
      btn.textContent = `${line.toUpperCase()} ${!lines ? '—' : managedRts ? '流控' : !known ? '未知' : lines[line] ? 'ON' : 'OFF'}`;
      btn.title = managedRts ? 'RTS/CTS 硬件流控接管此引脚' : lines && !known
        ? '引脚电平尚未确认或结果未知；请等待操作结果，必要时关闭并重开串口'
        : '切换引脚可能复位或改变设备运行状态';
    }
  }
  renderPeers(ch, rt);
  const [label, action] = PRIMARY[sv.state] || PRIMARY.stopped;
  const lock = sendLock();
  const isStop = sv.state === 'running' || sv.state === 'error' || sv.state === 'opening';
  const disabledStr = String(!action || !!lock || (ch && posting.has(ch.id)));

  const btn = $('btn-primary');
  btn.hidden = !ch;
  if ($('btn-primary-text')) setText($('btn-primary-text'), label);
  else setText(btn, label);
  btn.classList.toggle('on', isStop);
  btn.classList.toggle('off', !isStop);
  btn.classList.toggle('stop-btn', isStop);
  btn.classList.toggle('btn-red', isStop);
  btn.classList.toggle('btn-green', !isStop);
  btn.setAttribute('aria-disabled', disabledStr);

  const mobBtn = $('btn-mob-conn');
  if (mobBtn) {
    mobBtn.hidden = !ch;
    setText(mobBtn, label);
    mobBtn.classList.toggle('btn-red', isStop);
    mobBtn.classList.toggle('btn-green', !isStop);
    mobBtn.setAttribute('aria-disabled', disabledStr);
  }

  $('primary-reason').hidden = !(ch && lock);
  setText($('primary-reason'), lock ? `⊘ ${lock}` : '');
  $('btn-edit').hidden = $('btn-delete').hidden = !(ch && sv.state === 'stopped');
  setText($('action-note'), (ch && notes.get(ch.id)) || '');
}

function renderStatStripAndFooter() {
  const all = channels();
  let totRx = 0n;
  let totTx = 0n;
  let online = 0;
  for (const ch of all) {
    const c = S.counters.get(ch.id);
    if (c) { totRx += big(c.rxBytes); totTx += big(c.txBytes); }
    const rt = runtime(ch.id);
    if (rt && rt.state === 'running') online++;
  }
  const footDot = $('foot-dot');
  if (footDot) setClass(footDot, `dot ${online ? 'dot-running' : ''}`);
  setText($('foot-online'), `${online} 个通道在线`);
  setText($('foot-rx'), fmtCount(totRx));
  setText($('foot-tx'), fmtCount(totTx));

  const ch = channelById(S.selectedChannelId);
  const c = ch ? S.counters.get(ch.id) : null;
  const [rxVal, rxUnit] = splitBytes(ch ? (c && c.rxBytes) : totRx);
  const [txVal, txUnit] = splitBytes(ch ? (c && c.txBytes) : totTx);
  setText($('stat-rx-val'), rxVal);
  setText($('stat-rx-unit'), rxUnit);
  setText($('stat-tx-val'), txVal);
  setText($('stat-tx-unit'), txUnit);
  const rate = ch ? channelFrameRate(ch.id) : all.reduce((s, x) => s + channelFrameRate(x.id), 0);
  const err = ch ? channelErrors(ch.id) : all.reduce((s, x) => s + channelErrors(x.id), 0);
  setText($('stat-rate-val'), fmtCount(rate));
  const errNode = $('stat-err-val');
  if (errNode) {
    setText(errNode, fmtCount(err));
    errNode.classList.toggle('has-err', err > 0);
  }
}

function note(id, text) { notes.set(id, text); render(); }

function opText(action, op) {
  const verb = action === 'open' ? '打开' : '关闭';
  if (!op) return '结果未知（未自动重试）';
  if (op.state === 'succeeded') return action === 'close' && op.result && op.result.alreadyStopped ? '通道本已停止' : `✓ 已${verb}`;
  if (op.state === 'cancelled') return `已取消${verb}`;
  return `✕ ${verb}失败：${(op.error && op.error.message) || '未知错误'}`;
}

async function primary() {
  const ch = channelById(S.selectedChannelId);
  if (!ch || posting.has(ch.id) || sendLock()) return;
  const action = (PRIMARY[(runtime(ch.id) || {}).state || 'stopped'] || [])[1];
  if (!action) return;
  posting.add(ch.id);
  note(ch.id, action === 'open' ? '正在提交连接…' : '正在提交断开…');
  try {
    const { status, data } = await api('POST', `/channels/${seg(ch.id)}/${action}`);
    if (status === 202) note(ch.id, '已排队');
    track(data.operation, (op) => {
      const txt = opText(action, op);
      note(ch.id, txt);
      if (op && op.state === 'succeeded') toast(action === 'open' ? `${channelName(ch)} 已连接` : `${channelName(ch)} 已断开`);
    });
  } catch (e) {
    note(ch.id, `✕ ${action === 'open' ? '打开' : '关闭'}失败：${errorText(e)}`);
  } finally {
    posting.delete(ch.id);
    render();
  }
}

async function remove() {
  const ch = channelById(S.selectedChannelId);
  if (!ch) return;
  const ok = await confirmDialog({
    title: '删除通道', message: '通道定义将从当前工程中移除；保存工程后才写入文件。',
    rows: [['通道', channelName(ch)], ['类型', TYPE_TEXT[ch.type] || ch.type], ['参数', channelSummary(ch)]], confirmText: '删除',
  });
  if (!ok) return;
  try {
    await api('DELETE', `/channels/${seg(ch.id)}?expectedRevision=${seg(S.projectRevision)}`);
    deletedId = ch.id;
    toast(`已删除通道 ${channelName(ch)}`);
    render();
  } catch (e) { note(ch.id, `✕ 删除失败：${errorText(e)}`); }
}

async function refreshPorts() {
  setText($('port-note'), '正在刷新…');
  try {
    const { data } = await api('GET', '/serial-ports');
    const ports = data.ports || [];
    $('port-list').replaceChildren(...ports.map((p) => el('li', {}, el('span', { class: 'mono', text: p.portName }),
      el('span', { class: 'sub', text: p.isCanDevice ? `[CANFD · ${p.canModelCode || 'ZQWL'}] ${p.friendlyName || ''}` : (p.friendlyName || '') }),
      p.isCanDevice
        ? el('button', {
          type: 'button',
          class: 'small btn-green',
          onclick: () => openChannelDialog({
            type: 'canFd',
            portName: p.portName,
            deviceType: p.canDeviceType,
            channelCount: p.canChannelCount,
            deviceIndex: p.canDeviceIndex,
          }),
        }, `添加 CAN/CANFD ${p.portName}`)
        : el('button', { type: 'button', class: 'small', onclick: () => openChannelDialog({ type: 'serial', portName: p.portName }) }, `添加 ${p.portName}`))));
    setText($('port-note'), ports.length ? `发现 ${ports.length} 个端口` : '未发现串口：检查连接线和驱动后再刷新');
  } catch (e) { setText($('port-note'), `✕ 刷新失败：${errorText(e)}`); }
}

async function toggleLine(line) {
  const ch = channelById(S.selectedChannelId), rt = ch && runtime(ch.id);
  if (!ch || posting.has(ch.id) || sendLock() || rt?.state !== 'running' || !rt.modemLines
      || typeof rt.modemLines[line] !== 'boolean' || (line === 'rts' && !rt.modemLines.rtsControllable)) return;
  posting.add(ch.id);
  try {
    const { data } = await api('POST', `/channels/${seg(ch.id)}/lines`, { [line]: !rt.modemLines[line] });
    track(data.operation, op => {
      posting.delete(ch.id);
      note(ch.id, op?.state === 'succeeded' ? `${line.toUpperCase()} 已设置` : `引脚设置未完成：${op?.error?.message || '结果未知'}`);
    });
  } catch (e) { posting.delete(ch.id); note(ch.id, errorText(e)); }
  render();
}

export function initChannels() {
  $('btn-dtr')?.addEventListener('click', () => toggleLine('dtr'));
  $('btn-rts')?.addEventListener('click', () => toggleLine('rts'));
  $('btn-primary').addEventListener('click', primary);
  if ($('btn-mob-conn')) $('btn-mob-conn').addEventListener('click', primary);
  $('btn-delete').addEventListener('click', remove);
  $('btn-edit').addEventListener('click', () => { const ch = channelById(S.selectedChannelId); if (ch) openChannelDialog({ channel: ch }); });
  for (const id of ['btn-add-channel', 'btn-add-channel-empty']) $(id).addEventListener('click', () => openChannelDialog({}));
  $('btn-refresh-ports').addEventListener('click', refreshPorts);
  $('peer-select').addEventListener('change', (e) => {
    if (e.target.value) peerSel.set(S.selectedChannelId, e.target.value); else peerSel.delete(S.selectedChannelId);
    emit('peerSelect', S.selectedChannelId);
  });
  for (const t of ['project', 'runtime', 'selection', 'sync', 'metrics']) on(t, render);
  on('counters', renderCountersFrame);
  render();
}
