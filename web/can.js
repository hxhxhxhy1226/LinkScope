// can.js: CAN / CANFD workbench controller — live subchannel cards, 10-column frame
// table with 6 filters & direction-isolated ID merge, cyclic/increment TX sender,
// 14-group hardware filter dialog, live subchannel config, device info & 60 MHz baud calculator.
import { $, el, option, toHex, fmtTime, intField, onFrame, toast, downloadTextFile } from './util.js';
import { api, seg, errorText } from './api.js';
import { S, on, channels, channelById, runtime, select, sendLock, isLocked } from './state.js';
import { track } from './ops.js';
import { openDialog, closeDialog } from './dialogs.js';
import { channelName } from './labels.js';
import {
  CAN_ARB_BAUDS, CAN_DATA_BAUDS, CAN_DLC_LIST, CANFD_DLC_LIST,
  BUS_STATE_META, defaultCanSubChannel, findCanDeviceType,
  fmtBaudShort, fmtBaudLabel, fmtCanId, parseCanHexId, prepareCanData,
  incrementCanId, incrementCanDataLe, canMergeKey, canProtoLabel,
  formatCanCsv, formatCanTxt,
} from './can-common.js';

const MAX_CAN_ROWS = 5000;
const FOLD_KEY = 'edt.canComposerFolded';

const canStore = new Map(); // channelId -> { rows, head, seq, sentCount, subConfigs, settingsSig }
const filter = { sub: '', id: '', dir: '', type: '', fmt: '', proto: '' };

let mergeMode = false;
let autoScroll = true;
let paused = false;
let pausedSkipped = 0;
let posting = false;
let txTask = null;
let folded = false;
let followScroll = true;

let renderedChannelId = null;
let renderedMerge = false;
let renderedRowsCount = 0;
let tableNeedsRebuild = true;
let visibleCache = [];

// Modal state
let activeFilterChannelId = null;
let activeFilterSub = 0;
let filterDraftOpts = null;
let activeSubcfgChannelId = null;
let activeSubcfgIdx = 0;
let calcApplyCallback = null;
let calcSelectedArb = null;
let calcSelectedData = null;

const setText = (n, t) => { if (n && n.textContent !== t) n.textContent = t; };

function trackOp(op) {
  return new Promise((resolve) => {
    track(op, (terminal) => resolve(terminal));
  });
}

function cloneSubConfigs(ch) {
  const s = (ch && ch.settings) || {};
  const count = [1, 2, 4].includes(Number(s.channelCount)) ? Number(s.channelCount) : 1;
  const spec = findCanDeviceType(s.deviceType);
  const out = [];
  for (let i = 0; i < count; i++) {
    const src = Array.isArray(s.channels) ? s.channels[i] : null;
    const def = defaultCanSubChannel(spec ? spec.supportsCanFd : true);
    out.push({
      ...def,
      ...(src || {}),
      arbTiming: { ...def.arbTiming, ...((src && src.arbTiming) || {}) },
      dataTiming: { ...def.dataTiming, ...((src && src.dataTiming) || {}) },
      filters: Array.isArray(src && src.filters) ? src.filters.map((r) => ({ ...r })) : [],
    });
  }
  return out;
}

function getStore(ch) {
  if (!ch) return null;
  let st = canStore.get(ch.id);
  const sig = JSON.stringify((ch.settings && ch.settings.channels) || []);
  if (!st) {
    st = {
      rows: [],
      head: 0,
      seq: 0,
      sentCount: 0,
      subConfigs: cloneSubConfigs(ch),
      settingsSig: sig,
    };
    canStore.set(ch.id, st);
  } else if (st.settingsSig !== sig) {
    st.subConfigs = cloneSubConfigs(ch);
    st.settingsSig = sig;
  }
  return st;
}

function activeRowsOf(st) {
  if (!st) return [];
  return st.head > 0 ? st.rows.slice(st.head) : st.rows;
}

function pushCanRow(st, ev) {
  const rawTime = ev.eventTimeUs || ev.wallUs || (BigInt(Date.now()) * 1000n);
  const format = ev.format === 'extended' ? 'extended' : 'standard';
  const row = {
    seq: ++st.seq,
    timeText: fmtTime(rawTime),
    direction: ev.direction === 'tx' ? 'tx' : 'rx',
    subChannel: Number(ev.subChannel || 0),
    id: Number(ev.id || 0),
    idHex: ev.idHex || fmtCanId(ev.id || 0, format === 'extended'),
    frameType: ev.frameType === 'remote' ? 'remote' : 'data',
    format,
    protocol: ev.protocol === 'canfd' ? 'canfd' : 'can',
    brs: !!ev.brs,
    esi: !!ev.esi,
    dlc: Number(ev.dlc || 0),
    dataHex: String(ev.dataHex || ''),
  };
  st.rows.push(row);
  if (st.rows.length - st.head > MAX_CAN_ROWS) {
    st.head++;
    if (st.head >= MAX_CAN_ROWS) {
      st.rows = st.rows.slice(st.head);
      st.head = 0;
    }
    return { row, evicted: true };
  }
  return { row, evicted: false };
}

export function matchesCanFilter(row, f = filter) {
  if (f.sub !== '' && String(row.subChannel) !== String(f.sub)) return false;
  if (f.dir && row.direction !== f.dir) return false;
  if (f.type && row.frameType !== f.type) return false;
  if (f.fmt && row.format !== f.fmt) return false;
  if (f.proto) {
    const key = row.protocol === 'canfd' ? (row.brs ? 'canfd_brs' : 'canfd') : 'can';
    if (key !== f.proto) return false;
  }
  const q = String(f.id || '').trim().toLowerCase().replace(/^0x/, '');
  if (q) {
    const idNorm = row.idHex.toLowerCase().replace(/^0x/, '');
    const padded = (row.id >>> 0).toString(16).toLowerCase().padStart(row.format === 'extended' ? 8 : 3, '0');
    if (!idNorm.includes(q) && !padded.includes(q)) return false;
  }
  return true;
}

export function computeCanDisplayRows(rawRows, f = filter, merged = mergeMode) {
  const filtered = rawRows.filter((r) => matchesCanFilter(r, f));
  if (!merged) return filtered;
  const byKey = new Map();
  for (const r of filtered) {
    const k = canMergeKey(r);
    const prev = byKey.get(k);
    byKey.set(k, { ...r, count: prev ? prev.count + 1 : 1 });
  }
  return [...byKey.values()];
}

function makeCanRowNode(r, merged) {
  const dirLabel = r.direction === 'tx' ? 'TX' : 'RX';
  const protoText = canProtoLabel(r);
  return el('div', { class: `can-row ${r.direction}` },
    el('span', { class: 'num mono col-seq', text: String(merged ? r.count : r.seq) }),
    el('span', { class: 'mono col-time', text: r.timeText }),
    el('span', { class: `col-dir ${r.direction}`, text: dirLabel }),
    el('span', { class: 'mono col-sub', text: `CAN${r.subChannel}` }),
    el('span', { class: 'mono col-id', text: r.idHex }),
    el('span', { class: 'col-type', text: r.frameType === 'remote' ? '远程帧' : '数据帧' }),
    el('span', { class: 'col-fmt', text: r.format === 'extended' ? '扩展帧' : '标准帧' }),
    el('span', { class: 'col-proto', text: protoText }),
    el('span', { class: 'num mono col-dlc', text: String(r.dlc) }),
    el('span', { class: 'mono col-data', text: r.frameType === 'remote' ? '—' : (r.dataHex || '') }));
}

function renderEmptyState(selected) {
  const canChannels = channels().filter((c) => c.type === 'canFd');
  setText($('can-empty-title'), selected && selected.type !== 'canFd'
    ? `当前选中通道“${channelName(selected)}”不是 CAN / CANFD 通道`
    : '当前未选择 CAN / CANFD 通道');
  setText($('can-empty-desc'), canChannels.length
    ? '请在下方快速切换到已有 CAN 通道，或添加新的 ZQWL USB-CANFD 设备。'
    : '添加 ZQWL USB-CANFD 设备后，即可在此进行 CAN / CANFD 帧监控、发送、滤波与波特率计算。');
  const qList = $('can-quick-list');
  if (qList) {
    qList.hidden = !canChannels.length;
    qList.replaceChildren(...canChannels.map((c) => el('button', {
      type: 'button',
      class: 'small btn-plain',
      text: `切换到 ${channelName(c)}`,
      onclick: () => select(c.id),
    })));
  }
}

function renderHeaderAndCards(ch, rt, st) {
  const s = ch.settings || {};
  const canRt = (rt && rt.can) || null;
  const hw = (canRt && canRt.deviceInfo) || null;
  const running = !!(rt && rt.state === 'running');
  const lock = sendLock();

  const dot = $('can-id-dot');
  if (dot) dot.className = `dot dot-${(rt && rt.state) || 'stopped'}`;
  setText($('can-id-name'), channelName(ch));
  const spec = findCanDeviceType(s.deviceType);
  setText($('can-id-pill'), `${s.driverMode === 'zlgcan' ? `zlgcan #${s.deviceIndex ?? 0}` : (s.portName || 'CDC')} · ${spec ? spec.code : `${s.channelCount}ch`}`);
  const hwBadge = $('can-hw-badge');
  if (hwBadge) {
    const hasHw = !!(running && hw && (hw.model || hw.firmwareVersion));
    hwBadge.hidden = !hasHw;
    if (hasHw) setText(hwBadge, `${hw.model || ''} ${hw.firmwareVersion || ''}`.trim());
  }

  for (const id of ['can-btn-start-all', 'can-btn-stop-all', 'can-btn-reset']) {
    if ($(id)) $(id).disabled = !running || !!lock || posting;
  }

  const state = (rt && rt.state) || 'stopped';
  const connBtn = $('can-btn-conn');
  if (connBtn) {
    const connMeta = {
      stopped: ['打开设备', true, false],
      opening: ['取消连接', false, false],
      running: ['关闭设备', false, false],
      error: ['关闭清理', false, false],
      closing: ['正在断开…', false, true],
    }[state] || ['打开设备', true, false];
    setText(connBtn, connMeta[0]);
    connBtn.classList.toggle('btn-green', connMeta[1]);
    connBtn.classList.toggle('btn-red', !connMeta[1]);
    connBtn.disabled = !!lock || posting || connMeta[2];
  }
  const editBtn = $('can-btn-edit');
  if (editBtn) editBtn.disabled = state !== 'stopped' || !!lock || posting;

  const count = Number(s.channelCount || 1);
  const isValidSub = (v) => v !== '' && /^\d+$/.test(v) && Number(v) < count;
  const subSel = $('can-flt-sub');
  if (subSel && subSel.dataset.count !== String(count)) {
    const prev = subSel.value;
    subSel.replaceChildren(
      option('', '全部'),
      ...Array.from({ length: count }, (_, i) => option(String(i), `CAN${i}`)),
    );
    subSel.dataset.count = String(count);
    subSel.value = isValidSub(prev) ? prev : '';
    filter.sub = subSel.value;
  }

  const txSub = $('can-tx-sub');
  if (txSub && txSub.dataset.count !== String(count)) {
    const prev = txSub.value;
    txSub.replaceChildren(...Array.from({ length: count }, (_, i) => option(String(i), `CAN${i}`)));
    txSub.dataset.count = String(count);
    txSub.value = isValidSub(prev) ? prev : '0';
  }

  const cards = $('can-sub-cards');
  if (!cards) return;
  cards.dataset.count = String(count);
  const nodes = [];
  for (let i = 0; i < count; i++) {
    const cfg = (st.subConfigs && st.subConfigs[i]) || defaultCanSubChannel(true);
    const live = canRt && Array.isArray(canRt.subChannels) ? canRt.subChannels[i] : null;
    const isOpen = !!(running && live && live.open);
    const busMeta = BUS_STATE_META[(live && live.busState) || 'normal'] || BUS_STATE_META.normal;
    const baudStr = cfg.protocol === 'canfd'
      ? `CANFD ${fmtBaudShort(cfg.arbBaud)}/${fmtBaudShort(cfg.dataBaud)}`
      : `CAN ${fmtBaudShort(cfg.arbBaud)}`;

    const toggleBtn = el('button', {
      type: 'button',
      class: `small ${isOpen ? 'btn-red' : 'btn-green'}`,
      text: isOpen ? '停止' : '启动',
      disabled: !running || !!lock || posting,
      onclick: () => controlSubChannel(ch.id, isOpen ? 'stop' : 'start', i),
    });
    const cfgBtn = el('button', {
      type: 'button',
      class: 'small btn-plain',
      text: '参数',
      disabled: !running || !!lock || posting,
      onclick: () => openSubcfgDialog(ch.id, i),
    });

    nodes.push(el('div', { class: `can-sub-card ${isOpen ? 'open' : 'stopped'}` },
      el('div', { class: 'can-sub-top' },
        el('b', { class: 'mono', text: `CAN${i}` }),
        el('span', { class: 'pill mono', text: cfg.customBaud ? `${baudStr} 自定义` : baudStr }),
        el('span', { class: `can-bus-badge ${running ? (isOpen ? busMeta[1] : 'plain') : 'plain'}`, text: !running ? '离线' : isOpen ? busMeta[0] : '未启动' }),
        el('span', { class: 'spacer' }),
        toggleBtn,
        cfgBtn),
      el('div', { class: 'can-sub-metrics mono' },
        el('span', { text: `TX ${live ? live.txRateFps : 0} / RX ${live ? live.rxRateFps : 0} fps` }),
        el('span', { text: `负载 ${live ? Number(live.busLoadPct || 0).toFixed(1) : '0.0'}%` }),
        el('span', { text: `TEC ${live ? live.txErrorCount : 0} / REC ${live ? live.rxErrorCount : 0}` }))));
  }
  cards.replaceChildren(...nodes);
}

function renderTable(ch, st) {
  const list = $('can-frame-list');
  if (!list) return;
  const raw = activeRowsOf(st);
  setText($('can-col-seq'), mergeMode ? '次数' : '序号');

  const pauseNote = $('can-pause-note');
  if (pauseNote) {
    pauseNote.hidden = !paused;
    if (paused) {
      setText(pauseNote, pausedSkipped
        ? `列表刷新已暂停（后台已继续接收 ${pausedSkipped} 帧）`
        : '列表刷新已暂停，后台仍继续接收与统计');
    }
  }

  const sameChannel = renderedChannelId === ch.id;
  const canAppendOnly = !tableNeedsRebuild && !mergeMode && sameChannel && renderedMerge === mergeMode && raw.length >= renderedRowsCount;

  if (canAppendOnly) {
    const frag = document.createDocumentFragment();
    let added = 0;
    for (let i = renderedRowsCount; i < raw.length; i++) {
      const r = raw[i];
      if (matchesCanFilter(r, filter)) {
        visibleCache.push(r);
        frag.append(makeCanRowNode(r, false));
        added++;
      }
    }
    if (added > 0) list.append(frag);
    renderedRowsCount = raw.length;
  } else {
    visibleCache = computeCanDisplayRows(raw, filter, mergeMode);
    const frag = document.createDocumentFragment();
    for (const r of visibleCache) frag.append(makeCanRowNode(r, mergeMode));
    list.replaceChildren(frag);
    renderedChannelId = ch.id;
    renderedMerge = mergeMode;
    renderedRowsCount = raw.length;
    tableNeedsRebuild = false;
  }

  setText($('can-table-stats'), mergeMode
    ? `合并 ${visibleCache.length} 项（共 ${raw.length} 帧）`
    : (visibleCache.length === raw.length ? `${raw.length} 帧` : `显示 ${visibleCache.length} / ${raw.length} 帧`));

  if (autoScroll && followScroll && !paused) {
    list.scrollTop = list.scrollHeight;
  }
}

function syncTxDlcOptions() {
  const proto = $('can-tx-proto')?.value || 'canfd';
  const sel = $('can-tx-dlc');
  if (!sel) return;
  const list = proto === 'canfd' ? CANFD_DLC_LIST : CAN_DLC_LIST;
  const key = list.join(',');
  if (sel.dataset.key === key) return;
  const prev = Number(sel.value || 8);
  const clamped = proto === 'canfd'
    ? (list.includes(prev) ? prev : 8)
    : Math.min(prev, 8);
  sel.replaceChildren(...list.map((n) => option(String(n), `${n} B`, n === clamped)));
  sel.dataset.key = key;
  sel.value = String(clamped);
}

function syncTxFormConstraints() {
  const protoSel = $('can-tx-proto');
  const brsChk = $('can-tx-brs');
  const typeSel = $('can-tx-type');
  const dataIn = $('can-tx-data');
  if (!protoSel || !brsChk || !typeSel || !dataIn) return;
  const isFd = protoSel.value === 'canfd';
  for (const o of typeSel.children) {
    if (o.value === 'remote') o.disabled = isFd;
  }
  if (isFd && typeSel.value === 'remote') typeSel.value = 'data';
  brsChk.disabled = !isFd;
  if (!isFd) brsChk.checked = false;
  syncTxDlcOptions();
  dataIn.disabled = typeSel.value === 'remote';
}

function buildTxPayload(ch, rt) {
  const subIdx = Number($('can-tx-sub')?.value || 0);
  const txMode = $('can-tx-mode')?.value || 'normal';
  const proto = $('can-tx-proto')?.value === 'canfd' ? 'canfd' : 'can';
  const brs = proto === 'canfd' && !!$('can-tx-brs')?.checked;
  const fmt = $('can-tx-fmt')?.value === 'extended' ? 'extended' : 'standard';
  const remote = proto === 'can' && $('can-tx-type')?.value === 'remote';
  const dlc = Number($('can-tx-dlc')?.value || 0);

  const idParsed = parseCanHexId($('can-tx-id')?.value || '', fmt === 'extended');
  if (idParsed.error) return { error: idParsed.error };

  const dataPrep = prepareCanData($('can-tx-data')?.value || '', dlc, remote);
  if (dataPrep.error) return { error: dataPrep.error };

  const countR = intField($('can-tx-count')?.value || '1', -1, 10000000, '发送次数');
  let countErr = null;
  const rawCount = String($('can-tx-count')?.value || '').trim();
  if (rawCount === '-1') countErr = null;
  else if (rawCount === '0') countErr = '发送次数不能为 0（持续发送请填 -1）';
  else if (countR.error) countErr = countR.error;
  const count = rawCount === '-1' ? -1 : countR.value;
  if (countErr) return { error: countErr };

  const periodR = intField($('can-tx-period')?.value || '100', 1, 3600000, '发送周期');
  if (periodR.error) return { error: periodR.error };

  const lock = sendLock();
  let reason = lock || (!ch || ch.type !== 'canFd' ? '请选择 CAN / CANFD 通道'
    : !rt || rt.state !== 'running' ? '通道未连接' : null);
  if (!reason && rt && rt.can && Array.isArray(rt.can.subChannels) && rt.can.subChannels[subIdx] && !rt.can.subChannels[subIdx].open) {
    reason = `子通道 CAN${subIdx} 未启动`;
  }

  return {
    reason,
    count,
    periodMs: periodR.value,
    incId: !!$('can-tx-inc-id')?.checked,
    incData: !!$('can-tx-inc-data')?.checked,
    bytes: dataPrep.bytes,
    payload: {
      channelIndex: subIdx,
      id: idParsed.value,
      extended: fmt === 'extended',
      remote,
      canfd: proto === 'canfd',
      brs,
      txMode,
      dlc,
      dataHex: dataPrep.hex,
    },
  };
}

function renderComposer(ch, rt, st) {
  syncTxFormConstraints();
  setText($('can-tx-sent-stat'), `已发送 ${st.sentCount} 帧`);
  const built = buildTxPayload(ch, rt);
  const preview = $('can-tx-preview');
  const reasonEl = $('can-tx-reason');
  const sendBtn = $('can-tx-send');
  const stopBtn = $('can-tx-stop');
  if (built.error) {
    if (preview) {
      preview.classList.add('bad');
      setText(preview, `✕ ${built.error}`);
    }
    if (reasonEl) reasonEl.hidden = true;
    if (sendBtn) sendBtn.setAttribute('aria-disabled', 'true');
  } else {
    const p = built.payload;
    if (preview) {
      preview.classList.remove('bad');
      setText(preview, p.remote
        ? `CAN${p.channelIndex} · ${fmtCanId(p.id, p.extended)} · 远程帧 DLC=${p.dlc}`
        : `CAN${p.channelIndex} · ${fmtCanId(p.id, p.extended)} · ${p.canfd ? (p.brs ? 'CANFD+BRS' : 'CANFD') : 'CAN'} ${p.dlc}B：${p.dataHex || '（空）'}`);
    }
    if (reasonEl) {
      reasonEl.hidden = !built.reason;
      setText(reasonEl, built.reason ? `⊘ ${built.reason}` : '');
    }
    if (sendBtn) sendBtn.setAttribute('aria-disabled', String(!!built.reason || !!txTask));
  }
  if (sendBtn) sendBtn.disabled = !!txTask;
  if (stopBtn) stopBtn.hidden = !txTask;
}

const render = onFrame(() => {
  const ch = channelById(S.selectedChannelId);
  const empty = $('can-empty-state');
  const ws = $('can-workspace');
  if (!ch || ch.type !== 'canFd') {
    if (empty) empty.hidden = false;
    if (ws) ws.hidden = true;
    renderEmptyState(ch);
    return;
  }
  if (empty) empty.hidden = true;
  if (ws) ws.hidden = false;
  const rt = runtime(ch.id);
  const st = getStore(ch);
  renderHeaderAndCards(ch, rt, st);
  renderTable(ch, st);
  renderComposer(ch, rt, st);
});

// ---- Subchannel Control & Reset ----
async function controlSubChannel(channelId, action, channelIndex) {
  if (posting || sendLock()) return;
  const body = (action === 'start' || action === 'stop')
    ? { action, channelIndex }
    : { action };
  posting = true;
  render();
  try {
    const { data } = await api('POST', `/channels/${seg(channelId)}/can/control`, body);
    const op = await trackOp(data.operation);
    if (op && op.state === 'succeeded') {
      const label = { start: `CAN${channelIndex} 已启动`, stop: `CAN${channelIndex} 已停止`, startAll: '全部子通道已启动', stopAll: '全部子通道已停止', reset: 'CAN 设备已复位' }[action];
      toast(label || '操作完成');
    } else {
      toast(`✕ 操作失败：${(op && op.error && op.error.message) || '结果未知'}`);
    }
  } catch (e) {
    toast(`✕ 操作失败：${errorText(e)}`);
  } finally {
    posting = false;
    render();
  }
}

// ---- Single / Cyclic / Increment CAN Frame Sender ----
export function stopCanTx(reasonText = '') {
  if (!txTask) return;
  const t = txTask;
  txTask = null;
  t.cancelled = true;
  if (t.wake) { t.wake(); t.wake = null; }
  clearTimeout(t.timer);
  if (reasonText) setText($('can-tx-result'), reasonText);
  render();
}

async function sendCanOnceOrLoop() {
  if (txTask) return;
  const ch = channelById(S.selectedChannelId);
  const rt = ch && runtime(ch.id);
  const st = getStore(ch);
  const built = buildTxPayload(ch, rt);
  if (built.error) { setText($('can-tx-result'), `✕ ${built.error}`); return; }
  if (built.reason) { setText($('can-tx-result'), `⊘ ${built.reason}`); return; }

  const task = {
    channelId: ch.id,
    epoch: S.projectEpoch,
    instanceId: S.instanceId,
    cancelled: false,
    timer: 0,
    wake: null,
  };
  txTask = task;
  const targetCount = built.count;
  let sentHere = 0;
  let curPayload = { ...built.payload };
  let curBytes = new Uint8Array(built.bytes);
  const incId = built.incId;
  const incData = built.incData;
  const periodMs = built.periodMs;

  setText($('can-tx-result'), targetCount === 1 ? '正在发送…' : '正在周期发送…');
  render();

  const stillValid = () => {
    if (task.cancelled || txTask !== task) return false;
    if (S.projectEpoch !== task.epoch || S.instanceId !== task.instanceId) return false;
    if (S.selectedChannelId !== task.channelId || sendLock()) return false;
    const curRt = runtime(task.channelId);
    if (!curRt || curRt.state !== 'running') return false;
    return true;
  };

  try {
    while (stillValid() && (targetCount === -1 || sentHere < targetCount)) {
      const { data } = await api('POST', `/channels/${seg(task.channelId)}/can/send`, curPayload);
      const op = await trackOp(data.operation);
      if (!stillValid()) break;
      if (!op || op.state !== 'succeeded') {
        setText($('can-tx-result'), `✕ 发送失败：${(op && op.error && op.error.message) || '操作未完成'}`);
        break;
      }
      sentHere++;
      st.sentCount++;
      setText($('can-tx-sent-stat'), `已发送 ${st.sentCount} 帧`);
      setText($('can-tx-result'), targetCount === 1
        ? `✓ 已发送 ${fmtCanId(curPayload.id, curPayload.extended)}`
        : `已发送 ${sentHere}${targetCount > 0 ? ` / ${targetCount}` : ''} 帧`);

      if (incId) {
        curPayload.id = incrementCanId(curPayload.id, curPayload.extended);
        if ($('can-tx-id')) $('can-tx-id').value = fmtCanId(curPayload.id, curPayload.extended);
      }
      if (incData && !curPayload.remote && curBytes.length > 0) {
        curBytes = incrementCanDataLe(curBytes);
        curPayload.dataHex = toHex(curBytes);
        if ($('can-tx-data')) $('can-tx-data').value = curPayload.dataHex;
      }

      if (targetCount > 0 && sentHere >= targetCount) break;
      await new Promise((resolve) => {
        task.wake = resolve;
        task.timer = setTimeout(() => { task.wake = null; resolve(); }, periodMs);
      });
    }
  } catch (e) {
    if (!task.cancelled) setText($('can-tx-result'), `✕ 发送失败：${errorText(e)}`);
  } finally {
    if (txTask === task) txTask = null;
    render();
  }
}

// ---- Modals: Device Info, 14-Group Filters, Live Subchannel Config, 60 MHz Calculator ----
function openInfoDialog() {
  const ch = channelById(S.selectedChannelId);
  if (!ch || ch.type !== 'canFd') return;
  const s = ch.settings || {};
  const rt = runtime(ch.id);
  const hw = (rt && rt.can && rt.can.deviceInfo) || null;
  const spec = findCanDeviceType(s.deviceType);
  const rows = [
    ['通道名称', channelName(ch)],
    ['驱动模式', s.driverMode === 'zlgcan' ? 'zlgcan 64 位 DLL' : '原生 USB-CDC 二进制协议'],
    ['USB-CDC 端口', s.portName || '（自动）'],
    ['配置型号', spec ? `${spec.code} (${s.deviceType})` : String(s.deviceType)],
    ['硬件通道数', `${s.channelCount} 通道`],
    ['连接状态', rt ? rt.state : 'stopped'],
    ['硬件识别型号', (hw && hw.model) || '（连接后读取）'],
    ['固件版本', (hw && hw.firmwareVersion) || '—'],
    ['Boot 版本', (hw && hw.bootVersion) || '—'],
    ['设备序列号', (hw && hw.serialNumber) || '—'],
  ];
  $('can-info-dl').replaceChildren(...rows.map(([k, v]) => el('div', { class: 'kv' },
    el('dt', { text: k }), el('dd', { class: 'mono', text: String(v) }))));
  openDialog($('dlg-can-info'));
}

function renderFilterRows(subCfg) {
  const body = $('can-flt-cfg-rows');
  if (!body) return;
  const rules = Array.isArray(subCfg.filters) ? subCfg.filters : [];
  const rows = [];
  for (let i = 0; i < 14; i++) {
    const r = rules[i] || { enabled: false, extended: false, acceptId: 0, mask: 0x7FF };
    const en = el('input', { type: 'checkbox', dataset: { idx: String(i), role: 'en' } });
    en.checked = !!r.enabled;
    const fmt = el('select', { class: 'compact-sel', dataset: { idx: String(i), role: 'fmt' } },
      option('std', '标准 (11b)', !r.extended),
      option('ext', '扩展 (29b)', !!r.extended));
    const acc = el('input', {
      class: 'mono can-flt-hex',
      value: fmtCanId(r.acceptId || 0, !!r.extended),
      maxlength: '10',
      spellcheck: 'false',
      dataset: { idx: String(i), role: 'acc' },
    });
    const msk = el('input', {
      class: 'mono can-flt-hex',
      value: fmtCanId(r.mask ?? (r.extended ? 0x1FFFFFFF : 0x7FF), !!r.extended),
      maxlength: '10',
      spellcheck: 'false',
      dataset: { idx: String(i), role: 'msk' },
    });
    fmt.addEventListener('change', () => {
      const ext = fmt.value === 'ext';
      if (msk.value.trim().toUpperCase() === '0X7FF' || msk.value.trim().toUpperCase() === '0X000007FF') {
        msk.value = ext ? '0x1FFFFFFF' : '0x7FF';
      } else if (!ext && msk.value.trim().toUpperCase() === '0X1FFFFFFF') {
        msk.value = '0x7FF';
      }
    });
    rows.push(el('tr', {},
      el('td', { class: 'mono', text: String(i) }),
      el('td', {}, en),
      el('td', {}, fmt),
      el('td', {}, acc),
      el('td', {}, msk)));
  }
  body.replaceChildren(...rows);
}

function openFiltersDialog() {
  const ch = channelById(S.selectedChannelId);
  if (!ch || ch.type !== 'canFd') return;
  filterDraftOpts = null;
  activeFilterChannelId = ch.id;
  const st = getStore(ch);
  const count = Number((ch.settings && ch.settings.channelCount) || 1);
  const subSel = $('can-flt-cfg-sub');
  subSel.replaceChildren(...Array.from({ length: count }, (_, i) => option(String(i), `CAN${i}`)));
  subSel.disabled = false;
  activeFilterSub = 0;
  subSel.value = '0';
  if ($('can-flt-cfg-flash-wrap')) $('can-flt-cfg-flash-wrap').hidden = false;
  setText($('can-flt-cfg-apply'), '应用滤波器');

  const loadSub = () => {
    const cfg = st.subConfigs[activeFilterSub] || defaultCanSubChannel(true);
    $('can-flt-cfg-en').checked = !!cfg.filterEnabled;
    $('can-flt-cfg-flash').checked = !!(ch.settings && ch.settings.saveToFlash);
    renderFilterRows(cfg);
    $('can-flt-cfg-err').hidden = true;
    const rt = runtime(ch.id);
    const live = rt && rt.state === 'running' && !sendLock();
    $('can-flt-cfg-apply').disabled = !live;
    setText($('can-flt-cfg-note'), live ? '' : '通道未连接，连接后可将滤波器规则实时下发到设备。');
  };
  loadSub();
  subSel.onchange = () => { activeFilterSub = Number(subSel.value || 0); loadSub(); };
  openDialog($('dlg-can-filters'));
}

function openFiltersDraftDialog(opts) {
  if (!opts) return;
  filterDraftOpts = opts;
  activeFilterChannelId = null;
  activeFilterSub = Number(opts.subIndex || 0);
  const subSel = $('can-flt-cfg-sub');
  subSel.replaceChildren(option(String(activeFilterSub), `CAN${activeFilterSub}`));
  subSel.value = String(activeFilterSub);
  subSel.disabled = true;
  if ($('can-flt-cfg-flash-wrap')) $('can-flt-cfg-flash-wrap').hidden = true;
  $('can-flt-cfg-en').checked = !!opts.filterEnabled;
  renderFilterRows({ filters: Array.isArray(opts.filters) ? opts.filters : [] });
  $('can-flt-cfg-err').hidden = true;
  $('can-flt-cfg-apply').disabled = false;
  setText($('can-flt-cfg-apply'), '保存到配置');
  setText($('can-flt-cfg-note'), '编辑通道初始化滤波器配置，保存通道并连接后将下发到设备。');
  openDialog($('dlg-can-filters'));
}

async function applyFiltersSubmit(e) {
  e.preventDefault();
  const errBox = $('can-flt-cfg-err');
  errBox.hidden = true;
  const rows = [...$('can-flt-cfg-rows').children];
  const parsedEnabled = [];
  for (let i = 0; i < rows.length; i++) {
    const row = rows[i];
    const en = row.querySelector('[data-role="en"]')?.checked;
    if (!en) continue;
    const ext = row.querySelector('[data-role="fmt"]')?.value === 'ext';
    const accIn = row.querySelector('[data-role="acc"]')?.value || '';
    const mskIn = row.querySelector('[data-role="msk"]')?.value || '';
    const accR = parseCanHexId(accIn, ext);
    if (accR.error) { errBox.textContent = `✕ 第 ${i} 组验收 ID：${accR.error}`; errBox.hidden = false; return; }
    const mskR = parseCanHexId(mskIn, ext);
    if (mskR.error) { errBox.textContent = `✕ 第 ${i} 组掩码：${mskR.error}`; errBox.hidden = false; return; }
    parsedEnabled.push({ enabled: true, extended: ext, acceptId: accR.value, mask: mskR.value });
  }
  const filterEnabled = !!$('can-flt-cfg-en').checked;
  if (filterDraftOpts) {
    const cb = filterDraftOpts.onSave;
    filterDraftOpts = null;
    if (typeof cb === 'function') cb(filterEnabled, parsedEnabled);
    closeDialog($('dlg-can-filters'));
    toast(`CAN${activeFilterSub} 滤波配置已保存（${parsedEnabled.length} 组）`);
    return;
  }

  const ch = channelById(activeFilterChannelId);
  const rt = ch && runtime(ch.id);
  if (!ch || !rt || rt.state !== 'running' || sendLock()) {
    errBox.textContent = '✕ 通道未连接，不能下发硬件滤波器';
    errBox.hidden = false;
    return;
  }
  const body = {
    channelIndex: activeFilterSub,
    filterEnabled,
    filters: parsedEnabled,
    saveToFlash: !!$('can-flt-cfg-flash').checked,
  };
  $('can-flt-cfg-apply').disabled = true;
  try {
    const { data } = await api('POST', `/channels/${seg(ch.id)}/can/filters`, body);
    const op = await trackOp(data.operation);
    if (op && op.state === 'succeeded') {
      const st = getStore(ch);
      if (st && st.subConfigs[activeFilterSub]) {
        st.subConfigs[activeFilterSub].filterEnabled = body.filterEnabled;
        st.subConfigs[activeFilterSub].filters = body.filters;
      }
      closeDialog($('dlg-can-filters'));
      toast(`CAN${activeFilterSub} 硬件滤波器已应用（${parsedEnabled.length} 组启用）`);
    } else {
      errBox.textContent = `✕ 下发失败：${(op && op.error && op.error.message) || '未知错误'}`;
      errBox.hidden = false;
    }
  } catch (err) {
    errBox.textContent = `✕ 下发失败：${errorText(err)}`;
    errBox.hidden = false;
  } finally {
    $('can-flt-cfg-apply').disabled = false;
  }
}

function syncSubcfgConstraints(ch, subIdx) {
  const isNative = ch && ch.settings && ch.settings.driverMode === 'native';
  const proto = $('can-sc-proto').value;
  const stdSel = $('can-sc-std');
  const workSel = $('can-sc-work');
  const dataSel = $('can-sc-data');
  const customChk = $('can-sc-custom');
  for (const o of stdSel.children) if (o.value === 'nonIso') o.disabled = isNative;
  for (const o of workSel.children) if (o.value === 'listenOnly') o.disabled = isNative;
  if (isNative) {
    if (stdSel.value === 'nonIso') stdSel.value = 'iso';
    if (workSel.value === 'listenOnly') workSel.value = 'normal';
  }
  const isFd = proto === 'canfd';
  stdSel.disabled = !isFd;
  dataSel.disabled = !isFd;
  if (subIdx === 3) {
    customChk.checked = false;
    customChk.disabled = true;
  } else {
    customChk.disabled = false;
  }
  $('can-sc-timing-box').hidden = !customChk.checked;
}

function openSubcfgDialog(channelId, subIdx) {
  const ch = channelById(channelId);
  if (!ch || ch.type !== 'canFd') return;
  const st = getStore(ch);
  const cfg = st.subConfigs[subIdx] || defaultCanSubChannel(true);
  activeSubcfgChannelId = channelId;
  activeSubcfgIdx = subIdx;

  setText($('can-subcfg-title'), `CAN${subIdx} 参数配置`);
  const arbSel = $('can-sc-arb');
  const dataSel = $('can-sc-data');
  arbSel.replaceChildren(...CAN_ARB_BAUDS.map((b) => option(String(b), fmtBaudLabel(b), Number(cfg.arbBaud) === b)));
  dataSel.replaceChildren(...CAN_DATA_BAUDS.map((b) => option(String(b), fmtBaudLabel(b), Number(cfg.dataBaud) === b)));

  $('can-sc-proto').value = cfg.protocol;
  $('can-sc-std').value = cfg.canfdStandard;
  $('can-sc-work').value = cfg.workMode;
  $('can-sc-res').checked = !!cfg.resistanceEnabled;
  $('can-sc-flash').checked = !!(ch.settings && ch.settings.saveToFlash);
  $('can-sc-custom').checked = !!cfg.customBaud && subIdx !== 3;
  $('can-sc-abr').value = String(cfg.arbTiming.brp);
  $('can-sc-at1').value = String(cfg.arbTiming.tseg1);
  $('can-sc-at2').value = String(cfg.arbTiming.tseg2);
  $('can-sc-asjw').value = String(cfg.arbTiming.sjw);
  $('can-sc-dbr').value = String(cfg.dataTiming.brp);
  $('can-sc-dt1').value = String(cfg.dataTiming.tseg1);
  $('can-sc-dt2').value = String(cfg.dataTiming.tseg2);
  $('can-sc-dsjw').value = String(cfg.dataTiming.sjw);
  $('can-sc-zlgstr').value = cfg.customBaudString || '';
  $('can-subcfg-err').hidden = true;
  syncSubcfgConstraints(ch, subIdx);
  openDialog($('dlg-can-subcfg'));
}

async function applySubcfgSubmit(e) {
  e.preventDefault();
  const ch = channelById(activeSubcfgChannelId);
  const errBox = $('can-subcfg-err');
  errBox.hidden = true;
  if (!ch) return;

  const checkInt = (id, lo, hi, lbl) => {
    const r = intField($(id).value, lo, hi, lbl);
    if (r.error) throw r.error;
    return r.value;
  };

  let body;
  try {
    const arbTiming = {
      brp: checkInt('can-sc-abr', 1, 1024, '仲裁 BRP'),
      tseg1: checkInt('can-sc-at1', 1, 16, '仲裁 TSEG1'),
      tseg2: checkInt('can-sc-at2', 1, 8, '仲裁 TSEG2'),
      sjw: checkInt('can-sc-asjw', 1, 4, '仲裁 SJW'),
    };
    if (arbTiming.tseg2 < arbTiming.sjw) throw '仲裁 TSEG2 不能小于 SJW';
    const dataTiming = {
      brp: checkInt('can-sc-dbr', 1, 1024, '数据 BRP'),
      tseg1: checkInt('can-sc-dt1', 1, 16, '数据 TSEG1'),
      tseg2: checkInt('can-sc-dt2', 1, 8, '数据 TSEG2'),
      sjw: checkInt('can-sc-dsjw', 1, 4, '数据 SJW'),
    };
    if (dataTiming.tseg2 < dataTiming.sjw) throw '数据 TSEG2 不能小于 SJW';
    body = {
      channelIndex: activeSubcfgIdx,
      enabled: true,
      protocol: $('can-sc-proto').value === 'can' ? 'can' : 'canfd',
      canfdStandard: $('can-sc-std').value === 'nonIso' ? 'nonIso' : 'iso',
      workMode: $('can-sc-work').value === 'listenOnly' ? 'listenOnly' : 'normal',
      arbBaud: Number($('can-sc-arb').value) || 500000,
      dataBaud: Number($('can-sc-data').value) || 2000000,
      customBaud: !!$('can-sc-custom').checked,
      arbTiming,
      dataTiming,
      customBaudString: $('can-sc-zlgstr').value.trim(),
      resistanceEnabled: !!$('can-sc-res').checked,
      saveToFlash: !!$('can-sc-flash').checked,
    };
  } catch (msg) {
    errBox.textContent = `✕ ${msg}`;
    errBox.hidden = false;
    return;
  }

  $('can-subcfg-apply').disabled = true;
  try {
    const { data } = await api('POST', `/channels/${seg(ch.id)}/can/subchannel`, body);
    const op = await trackOp(data.operation);
    if (op && op.state === 'succeeded') {
      const st = getStore(ch);
      if (st && st.subConfigs[activeSubcfgIdx]) {
        Object.assign(st.subConfigs[activeSubcfgIdx], {
          enabled: body.enabled,
          protocol: body.protocol,
          canfdStandard: body.canfdStandard,
          workMode: body.workMode,
          arbBaud: body.arbBaud,
          dataBaud: body.dataBaud,
          customBaud: body.customBaud,
          arbTiming: body.arbTiming,
          dataTiming: body.dataTiming,
          customBaudString: body.customBaudString,
          resistanceEnabled: body.resistanceEnabled,
        });
      }
      closeDialog($('dlg-can-subcfg'));
      render();
      toast(`CAN${activeSubcfgIdx} 参数已应用`);
    } else {
      errBox.textContent = `✕ 配置失败：${(op && op.error && op.error.message) || '未知错误'}`;
      errBox.hidden = false;
    }
  } catch (err) {
    errBox.textContent = `✕ 配置失败：${errorText(err)}`;
    errBox.hidden = false;
  } finally {
    $('can-subcfg-apply').disabled = false;
  }
}

// 60 MHz Calculator
function encodeZlgWordHex(t) {
  const w = (((t.brp & 0xFF) << 24) | 0x00800000 | (((t.sjw - 1) & 3) << 16) | ((t.tseg1 & 0xFF) << 8) | (t.tseg2 & 0xFF)) >>> 0;
  return w.toString(16).toUpperCase().padStart(8, '0');
}

function updateCalcString() {
  if (!calcSelectedArb || !calcSelectedData) return;
  $('can-calc-str').value = `(60,${encodeZlgWordHex(calcSelectedArb)},${encodeZlgWordHex(calcSelectedData)})`;
}

function renderCalcRows(tbodyId, candidates, kind) {
  const tbody = $(tbodyId);
  if (!tbody) return;
  const selected = kind === 'arb' ? calcSelectedArb : calcSelectedData;
  tbody.replaceChildren(...candidates.map((c, idx) => {
    const isSel = selected
      ? (selected.brp === c.brp && selected.tseg1 === c.tseg1 && selected.tseg2 === c.tseg2 && selected.sjw === c.sjw)
      : idx === 0;
    const tr = el('tr', {
      class: isSel ? 'sel' : '',
      onclick: () => {
        if (kind === 'arb') calcSelectedArb = c;
        else calcSelectedData = c;
        renderCalcRows(tbodyId, candidates, kind);
        updateCalcString();
      },
    },
    el('td', { class: 'mono', text: c.zlgValue || encodeZlgWordHex(c) }),
    el('td', { class: 'mono', text: String(c.brp) }),
    el('td', { class: 'mono', text: String(c.tseg1) }),
    el('td', { class: 'mono', text: String(c.tseg2) }),
    el('td', { class: 'mono', text: String(c.sjw) }),
    el('td', { class: 'mono', text: `${Number(c.samplePointPct).toFixed(1)}%` }),
    el('td', { class: 'mono', text: String(Math.round(c.actualBaud)) }),
    el('td', { class: 'mono', text: `${Number(c.diffPct).toFixed(2)}%` }));
    return tr;
  }));
}

async function runBaudCalc(e) {
  if (e) e.preventDefault();
  const errBox = $('can-calc-err');
  errBox.hidden = true;
  const arbR = intField($('can-calc-arb').value, 1000, 10000000, '目标仲裁波特率');
  if (arbR.error) { errBox.textContent = `✕ ${arbR.error}`; errBox.hidden = false; return; }
  const dataR = intField($('can-calc-data').value, 1000, 10000000, '目标数据波特率');
  if (dataR.error) { errBox.textContent = `✕ ${dataR.error}`; errBox.hidden = false; return; }
  const arbSjw = intField($('can-calc-arb-sjw').value, 1, 4, '仲裁 SJW');
  if (arbSjw.error) { errBox.textContent = `✕ ${arbSjw.error}`; errBox.hidden = false; return; }
  const dataSjw = intField($('can-calc-data-sjw').value, 1, 4, '数据 SJW');
  if (dataSjw.error) { errBox.textContent = `✕ ${dataSjw.error}`; errBox.hidden = false; return; }
  const maxDiff = Number($('can-calc-diff').value);
  if (!Number.isFinite(maxDiff) || maxDiff < 0 || maxDiff > 10) {
    errBox.textContent = '✕ 最大允许误差应在 0 到 10 之间';
    errBox.hidden = false;
    return;
  }

  try {
    const { data } = await api('POST', '/can/calc-baud', {
      arbBaud: arbR.value,
      dataBaud: dataR.value,
      arbSjw: arbSjw.value,
      dataSjw: dataSjw.value,
      requireTseg2GeSjw: !!$('can-calc-ge').checked,
      maxDiffPct: maxDiff,
    });
    const arbList = data.arbCandidates || [];
    const dataList = data.dataCandidates || [];
    calcSelectedArb = arbList[0] || null;
    calcSelectedData = dataList[0] || null;
    renderCalcRows('can-calc-arb-rows', arbList, 'arb');
    renderCalcRows('can-calc-data-rows', dataList, 'data');
    if (data.defaultCustomBaudString) $('can-calc-str').value = data.defaultCustomBaudString;
    else updateCalcString();
  } catch (err) {
    errBox.textContent = `✕ 计算失败：${errorText(err)}`;
    errBox.hidden = false;
  }
}

async function parseBaudCalcString() {
  const errBox = $('can-calc-err');
  errBox.hidden = true;
  const raw = $('can-calc-str').value.trim();
  if (!raw) { errBox.textContent = '✕ 请输入自定义波特率字符串'; errBox.hidden = false; return; }
  try {
    const { data } = await api('POST', '/can/calc-baud', { customBaudString: raw });
    calcSelectedArb = { ...data.arbTiming, diffPct: 0 };
    calcSelectedData = { ...data.dataTiming, diffPct: 0 };
    renderCalcRows('can-calc-arb-rows', [calcSelectedArb], 'arb');
    renderCalcRows('can-calc-data-rows', [calcSelectedData], 'data');
    $('can-calc-str').value = data.customBaudString || raw;
    toast('已反解 ZLG 自定义波特率参数');
  } catch (err) {
    errBox.textContent = `✕ 反解失败：${errorText(err)}`;
    errBox.hidden = false;
  }
}

export function openCanCalculator(opts = {}) {
  calcApplyCallback = typeof opts.onApply === 'function' ? opts.onApply : null;
  if (opts.arbBaud) $('can-calc-arb').value = String(opts.arbBaud);
  else if (!$('can-calc-arb').value) $('can-calc-arb').value = '500000';
  if (opts.dataBaud) $('can-calc-data').value = String(opts.dataBaud);
  else if (!$('can-calc-data').value) $('can-calc-data').value = '2000000';
  if (!$('can-calc-arb-sjw').value) $('can-calc-arb-sjw').value = '1';
  if (!$('can-calc-data-sjw').value) $('can-calc-data-sjw').value = '1';
  if (!$('can-calc-diff').value) $('can-calc-diff').value = '0.5';
  $('can-calc-use').hidden = !calcApplyCallback;
  $('can-calc-err').hidden = true;
  openDialog($('dlg-can-calc'));
  runBaudCalc();
}

function toggleFold(next, persist = true) {
  folded = !!next;
  const cmp = $('can-composer');
  if (cmp) cmp.classList.toggle('folded', folded);
  const btn = $('can-btn-fold');
  if (btn) btn.setAttribute('aria-expanded', String(!folded));
  setText($('can-btn-fold-text'), folded ? '展开' : '收起');
  if (persist) {
    try {
      if (folded) localStorage.setItem(FOLD_KEY, '1');
      else localStorage.removeItem(FOLD_KEY);
    } catch { /* ignore storage errors */ }
  }
}

function readFolded() {
  try { return localStorage.getItem(FOLD_KEY) === '1'; } catch { return false; }
}

export function initCan() {
  toggleFold(readFolded(), false);

  $('can-btn-add')?.addEventListener('click', async () => {
    const mod = await import('./channel-dialog.js');
    mod.openChannelDialog({ type: 'canFd' });
  });
  $('can-btn-conn')?.addEventListener('click', async () => {
    const ch = channelById(S.selectedChannelId);
    if (!ch || ch.type !== 'canFd' || posting || sendLock()) return;
    const state = (runtime(ch.id) || {}).state || 'stopped';
    if (state === 'closing') return;
    const action = state === 'stopped' ? 'open' : 'close';
    posting = true;
    render();
    try {
      const { data } = await api('POST', `/channels/${seg(ch.id)}/${action}`);
      const op = await trackOp(data.operation);
      if (op && op.state === 'succeeded') toast(action === 'open' ? `${channelName(ch)} 已连接` : `${channelName(ch)} 已断开`);
      else toast(`✕ 操作失败：${(op && op.error && op.error.message) || '结果未知'}`);
    } catch (err) {
      toast(`✕ 操作失败：${errorText(err)}`);
    } finally {
      posting = false;
      render();
    }
  });
  $('can-btn-edit')?.addEventListener('click', async () => {
    const ch = channelById(S.selectedChannelId);
    const state = (runtime(ch?.id) || {}).state || 'stopped';
    if (!ch || ch.type !== 'canFd' || state !== 'stopped') return;
    const mod = await import('./channel-dialog.js');
    mod.openChannelDialog({ channel: ch });
  });
  $('can-btn-info')?.addEventListener('click', openInfoDialog);
  $('can-info-close')?.addEventListener('click', () => closeDialog($('dlg-can-info')));
  $('can-btn-start-all')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    if (ch && ch.type === 'canFd') controlSubChannel(ch.id, 'startAll', 0);
  });
  $('can-btn-stop-all')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    if (ch && ch.type === 'canFd') controlSubChannel(ch.id, 'stopAll', 0);
  });
  $('can-btn-reset')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    if (ch && ch.type === 'canFd') controlSubChannel(ch.id, 'reset', 0);
  });
  $('can-btn-filters')?.addEventListener('click', openFiltersDialog);
  $('can-btn-calc')?.addEventListener('click', () => openCanCalculator({}));

  // 6 frame table filters & controls
  const bindFilter = (id, key) => {
    $(id)?.addEventListener('input', (e) => { filter[key] = e.target.value; tableNeedsRebuild = true; render(); });
    $(id)?.addEventListener('change', (e) => { filter[key] = e.target.value; tableNeedsRebuild = true; render(); });
  };
  bindFilter('can-flt-sub', 'sub');
  bindFilter('can-flt-id', 'id');
  bindFilter('can-flt-dir', 'dir');
  bindFilter('can-flt-type', 'type');
  bindFilter('can-flt-fmt', 'fmt');
  bindFilter('can-flt-proto', 'proto');

  $('can-btn-merge')?.addEventListener('click', () => {
    mergeMode = !mergeMode;
    $('can-btn-merge').setAttribute('aria-pressed', String(mergeMode));
    tableNeedsRebuild = true;
    render();
  });
  $('can-btn-autoscroll')?.addEventListener('click', () => {
    autoScroll = !autoScroll;
    if (autoScroll) followScroll = true;
    $('can-btn-autoscroll').setAttribute('aria-pressed', String(autoScroll));
    render();
  });
  $('can-btn-pause')?.addEventListener('click', () => {
    paused = !paused;
    $('can-btn-pause').setAttribute('aria-pressed', String(paused));
    if (!paused) { pausedSkipped = 0; tableNeedsRebuild = true; }
    render();
  });
  $('can-btn-clear')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    const st = getStore(ch);
    if (!st) return;
    st.rows = [];
    st.head = 0;
    pausedSkipped = 0;
    tableNeedsRebuild = true;
    render();
  });
  $('can-btn-exp-csv')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    if (!ch || !visibleCache.length) { toast('暂无可导出的 CAN 帧数据'); return; }
    downloadTextFile(`${channelName(ch).replace(/[^\w\u4e00-\u9fa5-]+/g, '_')}_can_frames.csv`, formatCanCsv(visibleCache, mergeMode));
  });
  $('can-btn-exp-txt')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    if (!ch || !visibleCache.length) { toast('暂无可导出的 CAN 帧数据'); return; }
    downloadTextFile(`${channelName(ch).replace(/[^\w\u4e00-\u9fa5-]+/g, '_')}_can_frames.txt`, formatCanTxt(visibleCache, mergeMode));
  });
  $('can-frame-list')?.addEventListener('scroll', () => {
    const list = $('can-frame-list');
    if (!list) return;
    followScroll = list.scrollHeight - list.scrollTop - list.clientHeight < 24;
  });

  // Bottom composer controls
  $('can-btn-fold')?.addEventListener('click', () => toggleFold(!folded, true));
  $('can-tx-reset-cnt')?.addEventListener('click', () => {
    const st = getStore(channelById(S.selectedChannelId));
    if (st) { st.sentCount = 0; render(); }
  });
  for (const id of ['can-tx-sub', 'can-tx-mode', 'can-tx-proto', 'can-tx-brs', 'can-tx-fmt', 'can-tx-type', 'can-tx-dlc', 'can-tx-id', 'can-tx-data', 'can-tx-count', 'can-tx-period', 'can-tx-inc-id', 'can-tx-inc-data']) {
    $(id)?.addEventListener('input', () => render());
    $(id)?.addEventListener('change', () => render());
  }
  $('can-tx-send')?.addEventListener('click', sendCanOnceOrLoop);
  $('can-tx-stop')?.addEventListener('click', () => stopCanTx('已停止周期发送'));

  // Filter dialog controls
  $('form-can-filters')?.addEventListener('submit', applyFiltersSubmit);
  $('can-flt-cfg-cancel')?.addEventListener('click', () => { filterDraftOpts = null; closeDialog($('dlg-can-filters')); });
  $('dlg-can-filters')?.addEventListener('close', () => { filterDraftOpts = null; });
  $('can-flt-cfg-clear')?.addEventListener('click', () => {
    for (const row of $('can-flt-cfg-rows').children) {
      const en = row.querySelector('[data-role="en"]');
      const acc = row.querySelector('[data-role="acc"]');
      const msk = row.querySelector('[data-role="msk"]');
      const fmt = row.querySelector('[data-role="fmt"]');
      if (en) en.checked = false;
      if (fmt) fmt.value = 'std';
      if (acc) acc.value = '0x000';
      if (msk) msk.value = '0x7FF';
    }
  });
  $('can-flt-cfg-exact')?.addEventListener('click', () => {
    for (const row of $('can-flt-cfg-rows').children) {
      const ext = row.querySelector('[data-role="fmt"]')?.value === 'ext';
      const msk = row.querySelector('[data-role="msk"]');
      if (msk) msk.value = ext ? '0x1FFFFFFF' : '0x7FF';
    }
  });

  // Live subchannel config dialog controls
  $('form-can-subcfg')?.addEventListener('submit', applySubcfgSubmit);
  $('can-subcfg-cancel')?.addEventListener('click', () => closeDialog($('dlg-can-subcfg')));
  for (const id of ['can-sc-proto', 'can-sc-std', 'can-sc-work', 'can-sc-custom']) {
    $(id)?.addEventListener('change', () => {
      syncSubcfgConstraints(channelById(activeSubcfgChannelId), activeSubcfgIdx);
    });
  }
  $('can-subcfg-calc')?.addEventListener('click', () => {
    openCanCalculator({
      arbBaud: Number($('can-sc-arb').value) || 500000,
      dataBaud: Number($('can-sc-data').value) || 2000000,
      onApply: (arb, data, str) => {
        if (activeSubcfgIdx !== 3) $('can-sc-custom').checked = true;
        if (arb) {
          $('can-sc-abr').value = String(arb.brp);
          $('can-sc-at1').value = String(arb.tseg1);
          $('can-sc-at2').value = String(arb.tseg2);
          $('can-sc-asjw').value = String(arb.sjw);
        }
        if (data) {
          $('can-sc-dbr').value = String(data.brp);
          $('can-sc-dt1').value = String(data.tseg1);
          $('can-sc-dt2').value = String(data.tseg2);
          $('can-sc-dsjw').value = String(data.sjw);
        }
        if (str) $('can-sc-zlgstr').value = str;
        syncSubcfgConstraints(channelById(activeSubcfgChannelId), activeSubcfgIdx);
      },
    });
  });
  $('can-sc-parse')?.addEventListener('click', async () => {
    const errBox = $('can-subcfg-err');
    if (errBox) errBox.hidden = true;
    const raw = ($('can-sc-zlgstr')?.value || '').trim();
    if (!raw) {
      if (errBox) { errBox.textContent = '✕ 请先输入 ZLG 自定义波特率字符串'; errBox.hidden = false; }
      return;
    }
    try {
      const { data } = await api('POST', '/can/calc-baud', { customBaudString: raw });
      if (activeSubcfgIdx !== 3) $('can-sc-custom').checked = true;
      if (data.arbTiming) {
        $('can-sc-abr').value = String(data.arbTiming.brp);
        $('can-sc-at1').value = String(data.arbTiming.tseg1);
        $('can-sc-at2').value = String(data.arbTiming.tseg2);
        $('can-sc-asjw').value = String(data.arbTiming.sjw);
      }
      if (data.dataTiming) {
        $('can-sc-dbr').value = String(data.dataTiming.brp);
        $('can-sc-dt1').value = String(data.dataTiming.tseg1);
        $('can-sc-dt2').value = String(data.dataTiming.tseg2);
        $('can-sc-dsjw').value = String(data.dataTiming.sjw);
      }
      if (data.customBaudString) $('can-sc-zlgstr').value = data.customBaudString;
      syncSubcfgConstraints(channelById(activeSubcfgChannelId), activeSubcfgIdx);
      toast('已反解并填入位定时参数');
    } catch (err) {
      if (errBox) { errBox.textContent = `✕ 反解失败：${errorText(err)}`; errBox.hidden = false; }
    }
  });

  // Baudrate calculator dialog controls
  $('form-can-calc')?.addEventListener('submit', runBaudCalc);
  $('can-calc-parse')?.addEventListener('click', parseBaudCalcString);
  $('can-calc-copy')?.addEventListener('click', async () => {
    const val = $('can-calc-str').value.trim();
    if (!val) return;
    try {
      if (navigator.clipboard && navigator.clipboard.writeText) {
        await navigator.clipboard.writeText(val);
        toast('已复制 ZLG 自定义波特率字符串');
      } else {
        toast('请手动选中输入框文本复制');
      }
    } catch {
      toast('请手动选中输入框文本复制');
    }
  });
  $('can-calc-use')?.addEventListener('click', () => {
    if (calcApplyCallback) calcApplyCallback(calcSelectedArb, calcSelectedData, $('can-calc-str').value.trim());
    closeDialog($('dlg-can-calc'));
  });
  $('can-calc-close')?.addEventListener('click', () => closeDialog($('dlg-can-calc')));

  // Subscriptions
  on('canFrame', (ev) => {
    const ch = channelById(ev.channelId);
    const st = getStore(ch);
    if (!st) return;
    const { evicted } = pushCanRow(st, ev);
    if (ev.channelId === S.selectedChannelId) {
      if (paused) {
        pausedSkipped++;
        render();
      } else {
        if (evicted) tableNeedsRebuild = true;
        render();
      }
    }
  });
  on('canStatus', (ev) => {
    if (ev.channelId === S.selectedChannelId) render();
  });
  on('canError', (ev) => {
    if (ev.channelId === S.selectedChannelId) render();
    if (ev.busState === 'busOff') toast(`CAN${ev.subChannel} 进入 Bus-Off 状态（TEC ${ev.txErrorCount} / REC ${ev.rxErrorCount}）`);
  });
  on('openCanCalculator', openCanCalculator);
  on('openCanFiltersDraft', openFiltersDraftDialog);
  on('project', (ev) => {
    if (ev && (ev.cause === 'load' || ev.instanceChanged || ev.projectChanged)) {
      canStore.clear();
      stopCanTx();
    }
    tableNeedsRebuild = true;
    render();
  });
  on('selection', () => {
    if (txTask && txTask.channelId !== S.selectedChannelId) stopCanTx('已切换通道，发送停止');
    tableNeedsRebuild = true;
    render();
  });
  on('runtime', (chId) => {
    if (txTask && txTask.channelId === chId) {
      const rt = runtime(chId);
      if (!rt || rt.state !== 'running') stopCanTx('通道已停止');
    }
    if (chId === S.selectedChannelId) render();
  });
  on('sync', () => {
    if (txTask && sendLock()) stopCanTx(sendLock());
    render();
  });
  on('viewChanged', () => render());

  render();
}
