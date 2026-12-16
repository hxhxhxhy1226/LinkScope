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
  BUS_STATE_META, CAN_LOAD_COLORS,
  defaultCanSubChannel, defaultCanGroupItem, defaultCanGroupSend, normalizeCanGroupSend,
  findCanDeviceType, fmtBaudShort, fmtBaudLabel, fmtCanId, parseCanHexId, prepareCanData,
  incrementCanId, incrementCanDataLe, canMergeKey, canProtoLabel,
  formatCanCsv, formatCanTxt, formatCanErrorCsv,
} from './can-common.js';

const MAX_CAN_ROWS = 5000;
const MAX_LOAD_POINTS = 120;
const MAX_ERROR_LOG = 10000;
const FOLD_KEY = 'edt.canComposerFolded';

const canStore = new Map(); // channelId -> per-channel runtime/UI store
const filter = { sub: '', id: '', dir: '', type: '', fmt: '', proto: '' };

let mergeMode = false;
let autoScroll = true;
let paused = false;
let pausedSkipped = 0;
let posting = false;
let loadPanelOpen = false;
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
let activeErrorsChannelId = null;
let activeDetectChannelId = null;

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

function cloneGroupSend(ch) {
  const s = (ch && ch.settings) || {};
  const spec = findCanDeviceType(s.deviceType);
  const supportsCanFd = spec ? spec.supportsCanFd : true;
  const count = Number(s.channelCount || 1);
  if (s.groupSend && typeof s.groupSend === 'object') {
    return normalizeCanGroupSend(s.groupSend, count, supportsCanFd);
  }
  return defaultCanGroupSend(supportsCanFd);
}

function getStore(ch) {
  if (!ch) return null;
  let st = canStore.get(ch.id);
  const sig = JSON.stringify((ch.settings && ch.settings.channels) || []);
  const grpSig = JSON.stringify((ch.settings && ch.settings.groupSend) || null);
  if (!st) {
    st = {
      rows: [],
      head: 0,
      seq: 0,
      sentCount: 0,
      subConfigs: cloneSubConfigs(ch),
      settingsSig: sig,
      groupSend: cloneGroupSend(ch),
      groupSig: grpSig,
      groupDirty: false,
      composerTab: 'single',
      loadHistory: [[], [], [], []],
      errorLog: [],
      errorSeq: 0,
      errorBadge: 0,
      errorStats: [
        { count: 0, peakTec: 0, peakRec: 0 },
        { count: 0, peakTec: 0, peakRec: 0 },
        { count: 0, peakTec: 0, peakRec: 0 },
        { count: 0, peakTec: 0, peakRec: 0 },
      ],
    };
    canStore.set(ch.id, st);
  } else {
    if (st.settingsSig !== sig) {
      st.subConfigs = cloneSubConfigs(ch);
      st.settingsSig = sig;
    }
    if (st.groupSig !== grpSig && !st.groupDirty) {
      st.groupSend = cloneGroupSend(ch);
      st.groupSig = grpSig;
    }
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

  for (const id of ['can-btn-start-all', 'can-btn-stop-all', 'can-btn-reset', 'can-btn-detect']) {
    if ($(id)) $(id).disabled = !running || !!lock || posting;
  }

  const capBtn = $('can-btn-capture');
  const capActive = !!(running && canRt && canRt.capture && canRt.capture.active);
  if (capBtn) {
    capBtn.disabled = !running || !!lock;
    capBtn.setAttribute('aria-pressed', String(capActive));
    setText(capBtn, capActive ? `存盘中 (${canRt.capture.savedFrames || 0})` : '实时存盘');
  }

  const repSel = $('can-repeater');
  const count = Number(s.channelCount || 1);
  if (repSel) {
    const canRepeat = running && count >= 2 && !lock && !posting;
    repSel.disabled = !canRepeat;
    repSel.value = (canRt && canRt.repeaterMode) || 'disabled';
    repSel.title = count < 2 ? '当前为单通道设备，双通道及以上支持中继转发' : '双通道中继转发模式';
  }

  const badge = $('can-err-badge');
  if (badge) {
    const errTotal = st ? Number(st.errorBadge || 0) : 0;
    badge.hidden = errTotal <= 0;
    setText(badge, errTotal > 999 ? '999+' : String(errTotal));
  }

  const loadPanel = $('can-load-panel');
  if (loadPanel) loadPanel.hidden = !loadPanelOpen;
  if ($('can-btn-load')) $('can-btn-load').setAttribute('aria-pressed', String(loadPanelOpen));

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

const CAN_VIRTUAL_ROW_H = 28;
const CAN_VIRTUAL_MIN_ROWS = 80;
let canVirtualStart = -1;
let canVirtualEnd = -1;
let canViewDirty = true;
let canSuppressScrollUntil = 0;
let canLastVTop = '';
let canLastVBot = '';

function setCanVirtualPad(list, topPx, botPx) {
  if (!list || !list.style) return;
  const topStr = topPx > 0 ? `${Math.round(topPx)}px` : '0px';
  const botStr = botPx > 0 ? `${Math.round(botPx)}px` : '0px';
  if (canLastVTop !== topStr) {
    canLastVTop = topStr;
    if (typeof list.style.setProperty === 'function') list.style.setProperty('--v-top', topStr);
    else list.style['--v-top'] = topStr;
  }
  if (canLastVBot !== botStr) {
    canLastVBot = botStr;
    if (typeof list.style.setProperty === 'function') list.style.setProperty('--v-bot', botStr);
    else list.style['--v-bot'] = botStr;
  }
}

function isCanVisible() {
  if (typeof document === 'undefined' || document.hidden) return false;
  const v = $('view-can');
  return !v || !v.hidden;
}

function renderVirtualCanRows(list) {
  const n = visibleCache.length;
  const vh = list.clientHeight || 400;
  const totalH = n * CAN_VIRTUAL_ROW_H;
  const overscan = 16;
  let winStart, winEnd;
  if (autoScroll && followScroll && !paused) {
    const visibleCount = Math.ceil(vh / CAN_VIRTUAL_ROW_H) + overscan;
    winEnd = n - 1;
    winStart = Math.max(0, n - visibleCount);
  } else {
    const st = Math.max(0, list.scrollTop);
    winStart = Math.max(0, Math.floor(st / CAN_VIRTUAL_ROW_H) - overscan);
    winEnd = Math.min(n - 1, Math.ceil((st + vh) / CAN_VIRTUAL_ROW_H) + overscan);
  }
  const frag = document.createDocumentFragment();
  for (let i = winStart; i <= winEnd; i++) frag.append(makeCanRowNode(visibleCache[i], mergeMode));
  list.replaceChildren(frag);
  const topPad = winStart * CAN_VIRTUAL_ROW_H;
  const botPad = Math.max(0, totalH - (winEnd + 1) * CAN_VIRTUAL_ROW_H);
  setCanVirtualPad(list, topPad, botPad);
  canVirtualStart = winStart;
  canVirtualEnd = winEnd;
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
    for (let i = renderedRowsCount; i < raw.length; i++) {
      const r = raw[i];
      if (matchesCanFilter(r, filter)) visibleCache.push(r);
    }
  } else {
    visibleCache = computeCanDisplayRows(raw, filter, mergeMode);
    renderedChannelId = ch.id;
    renderedMerge = mergeMode;
    tableNeedsRebuild = false;
  }

  const useVirtual = list.clientHeight > 0 && visibleCache.length > CAN_VIRTUAL_MIN_ROWS;
  if (useVirtual) {
    renderVirtualCanRows(list);
    renderedRowsCount = raw.length;
  } else {
    setCanVirtualPad(list, 0, 0);
    canVirtualStart = -1;
    canVirtualEnd = -1;
    if (canAppendOnly && list.childElementCount === visibleCache.length - (raw.length - renderedRowsCount)) {
      const frag = document.createDocumentFragment();
      let added = 0;
      for (let i = renderedRowsCount; i < raw.length; i++) {
        const r = raw[i];
        if (matchesCanFilter(r, filter)) {
          frag.append(makeCanRowNode(r, false));
          added++;
        }
      }
      if (added > 0) list.append(frag);
      renderedRowsCount = raw.length;
    } else {
      const frag = document.createDocumentFragment();
      for (const r of visibleCache) frag.append(makeCanRowNode(r, mergeMode));
      list.replaceChildren(frag);
      renderedRowsCount = raw.length;
    }
  }

  setText($('can-table-stats'), mergeMode
    ? `合并 ${visibleCache.length} 项（共 ${raw.length} 帧）`
    : (visibleCache.length === raw.length ? `${raw.length} 帧` : `显示 ${visibleCache.length} / ${raw.length} 帧`));

  if (autoScroll && followScroll && !paused) {
    canSuppressScrollUntil = (typeof performance !== 'undefined' ? performance.now() : Date.now()) + 120;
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

  const periodR = intField($('can-tx-period')?.value ?? '100', 0, 3600000, '发送周期');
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

function syncComposerTabs(ch, rt, st) {
  const singlePane = $('can-single-pane');
  const grpPane = $('can-grp-pane');
  const tabSingle = $('can-tab-single');
  const tabGroup = $('can-tab-group');
  const isGroup = st && st.composerTab === 'group';
  if (tabSingle) tabSingle.checked = !isGroup;
  if (tabGroup) tabGroup.checked = !!isGroup;
  if (singlePane) singlePane.hidden = !!isGroup;
  if (grpPane) grpPane.hidden = !isGroup;
}

function drawLoadChart(ch, st) {
  const legend = $('can-load-legend');
  const canvas = $('can-load-canvas');
  if (!loadPanelOpen || !ch) return;
  const count = Number((ch.settings && ch.settings.channelCount) || 1);
  if (legend) {
    legend.replaceChildren(...Array.from({ length: count }, (_, i) => {
      const hist = st.loadHistory[i] || [];
      const last = hist.length ? `${hist[hist.length - 1].pct.toFixed(1)}%` : '0.0%';
      return el('span', { class: 'can-load-lg-item mono' },
        el('span', { class: `can-load-dot can-load-dot-${i}`, 'aria-hidden': 'true' }),
        `CAN${i} ${last}`);
    }));
  }
  if (!canvas || typeof canvas.getContext !== 'function') return;
  const rect = canvas.getBoundingClientRect ? canvas.getBoundingClientRect() : { width: 640, height: 118 };
  const w = Math.max(240, Math.round(rect.width || 640));
  const h = Math.max(80, Math.round(rect.height || 118));
  const dpr = typeof window !== 'undefined' && window.devicePixelRatio ? Math.min(window.devicePixelRatio, 2) : 1;
  if (canvas.width !== w * dpr || canvas.height !== h * dpr) {
    canvas.width = w * dpr;
    canvas.height = h * dpr;
  }
  const ctx = canvas.getContext('2d');
  if (!ctx) return;
  ctx.save();
  ctx.scale(dpr, dpr);
  ctx.clearRect(0, 0, w, h);

  const padL = 34;
  const padR = 10;
  const padT = 8;
  const padB = 14;
  const gw = Math.max(40, w - padL - padR);
  const gh = Math.max(30, h - padT - padB);
  const cs = typeof getComputedStyle === 'function' ? getComputedStyle(document.documentElement) : null;
  const gridCol = (cs && cs.getPropertyValue('--line').trim()) || 'rgba(128,128,128,0.22)';
  const txtCol = (cs && cs.getPropertyValue('--text-3').trim()) || '#777';

  ctx.font = '10px ui-monospace, monospace';
  ctx.fillStyle = txtCol;
  ctx.strokeStyle = gridCol;
  ctx.lineWidth = 1;
  for (const pct of [0, 25, 50, 75, 100]) {
    const y = padT + gh * (1 - pct / 100);
    ctx.beginPath();
    ctx.moveTo(padL, Math.round(y) + 0.5);
    ctx.lineTo(padL + gw, Math.round(y) + 0.5);
    ctx.stroke();
    ctx.fillText(`${pct}%`, 2, y + 3);
  }

  for (let i = 0; i < count; i++) {
    const hist = st.loadHistory[i] || [];
    if (hist.length < 2) continue;
    ctx.strokeStyle = CAN_LOAD_COLORS[i % CAN_LOAD_COLORS.length];
    ctx.lineWidth = 1.8;
    ctx.beginPath();
    const startIdx = Math.max(0, hist.length - MAX_LOAD_POINTS);
    const len = hist.length - startIdx;
    for (let k = 0; k < len; k++) {
      const pt = hist[startIdx + k];
      const x = padL + (gw * k) / Math.max(1, MAX_LOAD_POINTS - 1);
      const y = padT + gh * (1 - Math.max(0, Math.min(100, pt.pct)) / 100);
      if (k === 0) ctx.moveTo(x, y);
      else ctx.lineTo(x, y);
    }
    ctx.stroke();
  }
  ctx.restore();
}

function renderGroupSummaryAndControls(ch, rt, st) {
  const gs = st.groupSend;
  const activeEl = typeof document !== 'undefined' ? document.activeElement : null;
  if ($('can-grp-mode') && activeEl !== $('can-grp-mode') && $('can-grp-mode').value !== String(gs.txMode)) $('can-grp-mode').value = String(gs.txMode);
  if ($('can-grp-period') && activeEl !== $('can-grp-period') && $('can-grp-period').value !== String(gs.periodMs)) $('can-grp-period').value = String(gs.periodMs);
  if ($('can-grp-repeat') && activeEl !== $('can-grp-repeat') && $('can-grp-repeat').value !== String(gs.repeatCount)) $('can-grp-repeat').value = String(gs.repeatCount);
  const running = !!(rt && rt.state === 'running');
  const backendTask = rt && rt.can && rt.can.txTask;
  const taskRunning = !!(txTask || (backendTask && backendTask.running));
  const enabledCount = gs.items.filter((x) => x.enabled).length;
  if ($('can-grp-start')) $('can-grp-start').disabled = !running || taskRunning || !!sendLock() || enabledCount === 0;
  if ($('can-grp-stop')) $('can-grp-stop').hidden = !taskRunning;
  if ($('can-grp-save')) $('can-grp-save').disabled = !ch || !!sendLock();
}

function renderGroupTable(ch, st) {
  const tbody = $('can-grp-rows');
  if (!tbody || !ch || !st) return;
  const gs = st.groupSend;
  const count = Number((ch.settings && ch.settings.channelCount) || 1);
  const spec = findCanDeviceType(ch.settings && ch.settings.deviceType);
  const fdOk = spec ? spec.supportsCanFd : true;
  const txModeOpts = [['0', '正常'], ['1', '单次'], ['2', '自发自收'], ['3', '单次自收']];
  if ($('can-grp-mode') && $('can-grp-mode').children.length === 4) {
    txModeOpts.forEach(([v, lbl], i) => {
      if ($('can-grp-mode').children[i]) $('can-grp-mode').children[i].value = v;
    });
  }

  const rows = gs.items.map((item, idx) => {
    const enChk = el('input', {
      type: 'checkbox',
      onchange: () => { item.enabled = !!enChk.checked; st.groupDirty = true; renderGroupSummaryAndControls(ch, runtime(ch.id), st); },
    });
    enChk.checked = !!item.enabled;

    const subSel = el('select', {
      class: 'compact-sel mono',
      value: String(item.channelIndex),
      onchange: () => { item.channelIndex = Number(subSel.value || 0); st.groupDirty = true; },
    }, ...Array.from({ length: count }, (_, i) => option(String(i), `CAN${i}`, item.channelIndex === i)));

    const fmtSel = el('select', {
      class: 'compact-sel',
      value: item.extended ? 'ext' : 'std',
      onchange: () => { item.extended = fmtSel.value === 'ext'; st.groupDirty = true; },
    }, option('std', '标准帧', !item.extended), option('ext', '扩展帧', !!item.extended));

    const typeSel = el('select', {
      class: 'compact-sel',
      value: item.remote ? 'remote' : 'data',
      onchange: () => { item.remote = typeSel.value === 'remote'; if (item.remote) { item.canfd = false; item.brs = false; } st.groupDirty = true; renderGroupTable(ch, st); },
    }, option('data', '数据帧', !item.remote), option('remote', '远程帧', !!item.remote));
    if (item.canfd && typeSel.children[1]) typeSel.children[1].disabled = true;

    const protoSel = el('select', {
      class: 'compact-sel',
      value: item.canfd ? 'canfd' : 'can',
      onchange: () => {
        item.canfd = protoSel.value === 'canfd';
        if (!item.canfd) { item.brs = false; item.dlc = Math.min(item.dlc, 8); }
        else { item.remote = false; }
        st.groupDirty = true;
        renderGroupTable(ch, st);
      },
    }, option('canfd', 'CANFD', !!item.canfd), option('can', 'CAN', !item.canfd));
    if (!fdOk && protoSel.children[0]) protoSel.children[0].disabled = true;

    const brsChk = el('input', {
      type: 'checkbox',
      disabled: !item.canfd,
      onchange: () => { item.brs = !!brsChk.checked; st.groupDirty = true; },
    });
    brsChk.checked = !!item.brs && !!item.canfd;

    const idIn = el('input', {
      class: 'mono can-grp-id',
      value: fmtCanId(item.id, item.extended),
      maxlength: '10',
      spellcheck: 'false',
      onchange: () => {
        const r = parseCanHexId(idIn.value, item.extended);
        if (!r.error) { item.id = r.value; idIn.value = fmtCanId(r.value, item.extended); st.groupDirty = true; }
      },
    });

    const dlcList = item.canfd ? CANFD_DLC_LIST : CAN_DLC_LIST;
    const clampedDlc = dlcList.includes(item.dlc) ? item.dlc : (item.canfd ? 8 : Math.min(item.dlc, 8));
    item.dlc = clampedDlc;
    const dlcSel = el('select', {
      class: 'compact-sel mono',
      value: String(clampedDlc),
      onchange: () => { item.dlc = Number(dlcSel.value || 0); st.groupDirty = true; },
    }, ...dlcList.map((n) => option(String(n), `${n} B`, n === clampedDlc)));

    const dataIn = el('input', {
      class: 'mono can-grp-data',
      value: item.remote ? '' : (item.dataHex || ''),
      disabled: !!item.remote,
      spellcheck: 'false',
      onchange: () => { item.dataHex = dataIn.value; st.groupDirty = true; },
    });

    const delayIn = el('input', {
      type: 'number',
      min: '0',
      max: '60000',
      value: String(item.delayMs ?? 100),
      class: 'mono can-grp-delay',
      onchange: () => {
        const v = Number(delayIn.value);
        if (Number.isInteger(v) && v >= 0 && v <= 60000) { item.delayMs = v; st.groupDirty = true; }
      },
    });

    const delBtn = el('button', {
      type: 'button',
      class: 'small btn-plain',
      text: '删',
      onclick: () => { gs.items.splice(idx, 1); st.groupDirty = true; renderGroupTable(ch, st); renderGroupSummaryAndControls(ch, runtime(ch.id), st); },
    });

    return el('tr', {},
      el('td', {}, enChk),
      el('td', {}, subSel),
      el('td', {}, fmtSel),
      el('td', {}, typeSel),
      el('td', {}, protoSel),
      el('td', {}, brsChk),
      el('td', {}, idIn),
      el('td', {}, dlcSel),
      el('td', {}, dataIn),
      el('td', {}, delayIn),
      el('td', {}, delBtn));
  });
  tbody.replaceChildren(...rows);
}

function renderComposer(ch, rt, st) {
  syncComposerTabs(ch, rt, st);
  syncTxFormConstraints();
  const backendTask = rt && rt.can && rt.can.txTask;
  const backendRunning = !!(backendTask && backendTask.running);
  const taskBusy = !!(txTask || backendRunning);
  const sentDisplay = backendRunning && backendTask.mode === 'single'
    ? (st.sentCount + Number(backendTask.sentFrames || 0))
    : st.sentCount;
  setText($('can-tx-sent-stat'), `已发送 ${sentDisplay} 帧`);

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
    if (sendBtn) sendBtn.setAttribute('aria-disabled', String(!!built.reason || taskBusy));
  }
  if (sendBtn) sendBtn.disabled = taskBusy;
  if (stopBtn) stopBtn.hidden = !taskBusy;
  renderGroupSummaryAndControls(ch, rt, st);
}

const render = onFrame(() => {
  if (!isCanVisible()) { canViewDirty = true; return; }
  canViewDirty = false;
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
  drawLoadChart(ch, st);
  renderTable(ch, st);
  if (renderedChannelId !== ch.id || !$('can-grp-rows')?.children.length) {
    renderGroupTable(ch, st);
  }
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

// ---- Single / Cyclic / Backend 0ms CAN Frame Sender ----
export async function stopCanTx(reasonText = '') {
  if (txTask) {
    const t = txTask;
    txTask = null;
    t.cancelled = true;
    if (t.wake) { t.wake(); t.wake = null; }
    clearTimeout(t.timer);
  }
  const ch = channelById(S.selectedChannelId);
  const rt = ch && runtime(ch.id);
  if (ch && rt && rt.state === 'running' && rt.can && rt.can.txTask && rt.can.txTask.running) {
    try {
      await api('POST', `/channels/${seg(ch.id)}/can/tx-task/stop`, {});
    } catch { /* ignore stop errors */ }
  }
  if (reasonText) {
    setText($('can-tx-result'), reasonText);
    setText($('can-grp-status'), reasonText);
  }
  render();
}

async function sendCanOnceOrLoop() {
  const ch = channelById(S.selectedChannelId);
  const rt = ch && runtime(ch.id);
  const st = getStore(ch);
  if (txTask || (rt && rt.can && rt.can.txTask && rt.can.txTask.running)) return;
  const built = buildTxPayload(ch, rt);
  if (built.error) { setText($('can-tx-result'), `✕ ${built.error}`); return; }
  if (built.reason) { setText($('can-tx-result'), `⊘ ${built.reason}`); return; }

  // Multi-frame cyclic or 0 ms full-speed runs in native C++ CanTxScheduler
  if (built.count !== 1 || built.periodMs === 0) {
    setText($('can-tx-result'), built.periodMs === 0 ? '正在启动后端全速发送…' : '正在启动周期发送…');
    try {
      const { data } = await api('POST', `/channels/${seg(ch.id)}/can/tx-task/start`, {
        mode: 'single',
        periodMs: built.periodMs,
        repeatCount: built.count,
        idIncrement: built.incId,
        dataIncrement: built.incData,
        frame: built.payload,
      });
      if (rt) rt.can = { ...(rt.can || {}), txTask: data.txTask };
      setText($('can-tx-result'), built.periodMs === 0 ? '后端全速发送任务已启动' : '后端周期发送任务已启动');
      render();
    } catch (e) {
      setText($('can-tx-result'), `✕ 启动失败：${errorText(e)}`);
    }
    return;
  }

  const task = {
    channelId: ch.id,
    epoch: S.projectEpoch,
    instanceId: S.instanceId,
    cancelled: false,
    timer: 0,
    wake: null,
  };
  txTask = task;
  const curPayload = { ...built.payload };
  let curBytes = new Uint8Array(built.bytes);

  setText($('can-tx-result'), '正在发送…');
  render();

  try {
    const { data } = await api('POST', `/channels/${seg(task.channelId)}/can/send`, curPayload);
    const op = await trackOp(data.operation);
    if (!task.cancelled && txTask === task && S.projectEpoch === task.epoch && S.instanceId === task.instanceId) {
      if (!op || op.state !== 'succeeded') {
        setText($('can-tx-result'), `✕ 发送失败：${(op && op.error && op.error.message) || '操作未完成'}`);
      } else {
        st.sentCount++;
        setText($('can-tx-sent-stat'), `已发送 ${st.sentCount} 帧`);
        setText($('can-tx-result'), `✓ 已发送 ${fmtCanId(curPayload.id, curPayload.extended)}`);
        if (built.incId) {
          curPayload.id = incrementCanId(curPayload.id, curPayload.extended);
          if ($('can-tx-id')) $('can-tx-id').value = fmtCanId(curPayload.id, curPayload.extended);
        }
        if (built.incData && !curPayload.remote && curBytes.length > 0) {
          curBytes = incrementCanDataLe(curBytes);
          curPayload.dataHex = toHex(curBytes);
          if ($('can-tx-data')) $('can-tx-data').value = curPayload.dataHex;
        }
      }
    }
  } catch (e) {
    if (!task.cancelled) setText($('can-tx-result'), `✕ 发送失败：${errorText(e)}`);
  } finally {
    if (txTask === task) txTask = null;
    render();
  }
}

// ---- Group Send Actions ----
function readGroupHeaderFromDom(st) {
  if (!st) return;
  const gs = st.groupSend;
  const modeVal = Number($('can-grp-mode')?.value ?? gs.txMode);
  if (Number.isInteger(modeVal) && modeVal >= 0 && modeVal <= 3) gs.txMode = modeVal;
  const perR = intField($('can-grp-period')?.value ?? '1000', 0, 3600000, '轮周期');
  if (!perR.error) gs.periodMs = perR.value;
  const rawRep = String($('can-grp-repeat')?.value ?? '1').trim();
  if (rawRep === '-1') gs.repeatCount = -1;
  else {
    const repR = intField(rawRep, 1, 10000000, '发送轮次');
    if (!repR.error) gs.repeatCount = repR.value;
  }
  st.groupDirty = true;
}

async function startGroupSend() {
  const ch = channelById(S.selectedChannelId);
  const rt = ch && runtime(ch.id);
  const st = getStore(ch);
  if (!ch || !st) return;
  readGroupHeaderFromDom(st);
  const gs = st.groupSend;
  const perR = intField($('can-grp-period')?.value ?? '1000', 0, 3600000, '轮周期');
  if (perR.error) { setText($('can-grp-status'), `✕ ${perR.error}`); return; }
  const rawRep = String($('can-grp-repeat')?.value ?? '1').trim();
  let repeatCount = 1;
  if (rawRep === '-1') repeatCount = -1;
  else {
    const repR = intField(rawRep, 1, 10000000, '发送轮次');
    if (repR.error || repR.value === 0) { setText($('can-grp-status'), `✕ ${repR.error || '轮次须为 -1 或 >=1'}`); return; }
    repeatCount = repR.value;
  }
  const txModeKey = ['normal', 'singleShot', 'selfTest', 'singleSelfTest'][gs.txMode] || 'normal';
  const itemsPayload = [];
  for (let i = 0; i < gs.items.length; i++) {
    const it = gs.items[i];
    const prep = prepareCanData(it.dataHex || '', it.dlc, it.remote);
    if (prep.error) {
      setText($('can-grp-status'), `✕ 第 ${i + 1} 行数据错误：${prep.error}`);
      return;
    }
    itemsPayload.push({
      enabled: !!it.enabled,
      channelIndex: Number(it.channelIndex || 0),
      id: Number(it.id || 0),
      extended: !!it.extended,
      remote: !!it.remote,
      canfd: !!it.canfd,
      brs: !!it.brs,
      txMode: txModeKey,
      dlc: Number(it.dlc || 0),
      dataHex: prep.hex,
      delayMs: Number(it.delayMs || 0),
    });
  }
  if (!itemsPayload.some((x) => x.enabled)) {
    setText($('can-grp-status'), '✕ 请至少勾选 1 条待发送帧');
    return;
  }
  try {
    const { data } = await api('POST', `/channels/${seg(ch.id)}/can/tx-task/start`, {
      mode: 'group',
      periodMs: perR.value,
      repeatCount,
      idIncrement: !!$('can-grp-inc-id')?.checked,
      dataIncrement: !!$('can-grp-inc-data')?.checked,
      items: itemsPayload,
    });
    if (rt) rt.can = { ...(rt.can || {}), txTask: data.txTask };
    setText($('can-grp-status'), '分组发送调度已在后端启动');
    render();
  } catch (e) {
    setText($('can-grp-status'), `✕ 启动分组发送失败：${errorText(e)}`);
  }
}

async function saveGroupToProject() {
  const ch = channelById(S.selectedChannelId);
  const rt = ch && runtime(ch.id);
  const st = getStore(ch);
  if (!ch || !st) return;
  readGroupHeaderFromDom(st);
  if (rt && rt.state !== 'stopped') {
    toast('请先断开设备再写入工程设置（运行中可点击“导出”保存 JSON）');
    setText($('can-grp-status'), '提示：连接运行中不支持修改工程配置，请先关闭设备后再点“保存工程”，或直接导出 JSON。');
    return;
  }
  const spec = findCanDeviceType(ch.settings && ch.settings.deviceType);
  const normalized = normalizeCanGroupSend(st.groupSend, ch.settings.channelCount || 1, spec ? spec.supportsCanFd : true);
  try {
    await api('PUT', `/channels/${seg(ch.id)}`, {
      displayName: ch.displayName,
      type: ch.type,
      settings: { ...ch.settings, groupSend: normalized },
      expectedRevision: S.projectRevision,
    });
    st.groupDirty = false;
    setText($('can-grp-status'), `✓ 已保存 ${normalized.items.length} 条分组项到当前工程`);
    toast('分组发送列表已保存到工程');
  } catch (e) {
    setText($('can-grp-status'), `✕ 保存工程失败：${errorText(e)}`);
  }
}

function exportGroupJson() {
  const ch = channelById(S.selectedChannelId);
  const st = getStore(ch);
  if (!ch || !st) return;
  readGroupHeaderFromDom(st);
  const spec = findCanDeviceType(ch.settings && ch.settings.deviceType);
  const normalized = normalizeCanGroupSend(st.groupSend, ch.settings.channelCount || 1, spec ? spec.supportsCanFd : true);
  const json = `${JSON.stringify({ schema: 'edt.canGroupSend.v1', groupSend: normalized }, null, 2)}\n`;
  downloadTextFile(`${channelName(ch).replace(/[^\w\u4e00-\u9fa5-]+/g, '_')}_can_group.json`, json);
  setText($('can-grp-status'), '✓ 已导出分组发送配置 JSON');
}

async function handleGroupImportFile(file) {
  const ch = channelById(S.selectedChannelId);
  const st = getStore(ch);
  if (!ch || !st || !file) return;
  try {
    const text = file.arrayBuffer
      ? new TextDecoder('utf-8', { fatal: true }).decode(await file.arrayBuffer())
      : await file.text();
    const parsed = JSON.parse(text);
    const raw = (parsed && typeof parsed === 'object' && parsed.groupSend) ? parsed.groupSend : parsed;
    if (!raw || typeof raw !== 'object' || !Array.isArray(raw.items)) {
      throw new Error('JSON 须包含 groupSend.items 或 items 数组');
    }
    const spec = findCanDeviceType(ch.settings && ch.settings.deviceType);
    st.groupSend = normalizeCanGroupSend(raw, ch.settings.channelCount || 1, spec ? spec.supportsCanFd : true);
    st.groupDirty = true;
    renderGroupTable(ch, st);
    renderGroupSummaryAndControls(ch, runtime(ch.id), st);
    setText($('can-grp-status'), `✓ 已导入 ${st.groupSend.items.length} 条分组项`);
    toast(`已导入 ${st.groupSend.items.length} 条分组发送项`);
  } catch (e) {
    setText($('can-grp-status'), `✕ 导入失败：${e.message || e}`);
  }
}

// ---- Real-Time Disk Capture Dialog ----
function openCaptureDialog() {
  const ch = channelById(S.selectedChannelId);
  const rt = ch && runtime(ch.id);
  const cap = rt && rt.can && rt.can.capture;
  const active = !!(rt && rt.state === 'running' && cap && cap.active);
  if ($('can-cap-err')) $('can-cap-err').hidden = true;
  if ($('can-cap-live-box')) $('can-cap-live-box').hidden = !active;
  if (active && $('can-cap-live-info')) {
    setText($('can-cap-live-info'), `${cap.path || ''} · 已写 ${cap.savedFrames || 0} 帧 (${cap.savedBytes || 0} B)`);
  }
  if ($('can-cap-start')) $('can-cap-start').disabled = active || !(rt && rt.state === 'running');
  if ($('can-cap-stop')) $('can-cap-stop').hidden = !active;
  openDialog($('dlg-can-capture'));
}

async function startCaptureSubmit(e) {
  e.preventDefault();
  const ch = channelById(S.selectedChannelId);
  const errBox = $('can-cap-err');
  if (errBox) errBox.hidden = true;
  if (!ch) return;
  const fmt = $('can-cap-fmt')?.value === 'txt' ? 'txt' : 'csv';
  const splitR = intField($('can-cap-split')?.value ?? '0', 0, 1024, '分卷大小');
  if (splitR.error) {
    if (errBox) { errBox.textContent = `✕ ${splitR.error}`; errBox.hidden = false; }
    return;
  }
  if ($('can-cap-start')) $('can-cap-start').disabled = true;
  try {
    const { data } = await api('POST', `/channels/${seg(ch.id)}/can/capture/start`, {
      format: fmt,
      maxFileSizeMb: splitR.value,
    });
    if (data && data.cancelled) {
      toast('已取消选择保存文件');
    } else {
      const rt = runtime(ch.id);
      if (rt) rt.can = { ...(rt.can || {}), capture: data.capture };
      closeDialog($('dlg-can-capture'));
      toast('已开始实时流式存盘');
      render();
    }
  } catch (err) {
    if (errBox) { errBox.textContent = `✕ ${errorText(err)}`; errBox.hidden = false; }
  } finally {
    if ($('can-cap-start')) $('can-cap-start').disabled = false;
  }
}

async function stopCaptureAction() {
  const ch = channelById(S.selectedChannelId);
  if (!ch) return;
  try {
    const { data } = await api('POST', `/channels/${seg(ch.id)}/can/capture/stop`, {});
    const rt = runtime(ch.id);
    if (rt) rt.can = { ...(rt.can || {}), capture: data.capture };
    toast(`已停止实时存盘（共写入 ${(data.capture && data.capture.savedFrames) || 0} 帧）`);
    closeDialog($('dlg-can-capture'));
    render();
  } catch (err) {
    const errBox = $('can-cap-err');
    if (errBox) { errBox.textContent = `✕ ${errorText(err)}`; errBox.hidden = false; }
  }
}

// ---- Bus Error Statistics & 10,000-row Log Dialog ----
function renderErrorsDialog() {
  const dlg = $('dlg-can-errors');
  if (!dlg || !dlg.open) return;
  const ch = channelById(activeErrorsChannelId);
  if (!ch || ch.type !== 'canFd') return;
  const rt = runtime(ch.id);
  const st = getStore(ch);
  const count = Number((ch.settings && ch.settings.channelCount) || 1);
  const canRt = (rt && rt.can) || null;
  const subs = (canRt && Array.isArray(canRt.subChannels)) ? canRt.subChannels : [];

  const cards = [];
  let alarmMsgs = [];
  for (let i = 0; i < count; i++) {
    const live = subs[i] || { open: false, busState: 'normal', txErrorCount: 0, rxErrorCount: 0 };
    const meta = BUS_STATE_META[live.busState || 'normal'] || BUS_STATE_META.normal;
    const est = st.errorStats[i] || { count: 0, peakTec: 0, peakRec: 0 };
    if (rt && rt.state === 'running' && live.busState && live.busState !== 'normal') {
      alarmMsgs.push(`CAN${i} 处于「${meta[0]}」`);
    }
    cards.push(el('div', { class: 'can-err-card' },
      el('div', { class: 'can-err-card-top' },
        el('b', { class: 'mono', text: `CAN${i}` }),
        el('span', { class: `can-bus-badge ${meta[1]}`, text: meta[0] })),
      el('span', { class: 'hint mono', text: `TEC ${live.txErrorCount || 0} (峰值 ${est.peakTec}) · REC ${live.rxErrorCount || 0} (峰值 ${est.peakRec})` }),
      el('span', { class: 'hint mono', text: `异常变化累计 ${est.count} 次` })));
  }
  $('can-err-cards')?.replaceChildren(...cards);

  const alarmBox = $('can-err-alarm');
  if (alarmBox) {
    alarmBox.hidden = alarmMsgs.length === 0;
    if (alarmMsgs.length) setText($('can-err-alarm-msg'), `⚠ 总线告警：${alarmMsgs.join('，')}。请检查 CANH/CANL 接线、终端电阻或对端波特率。`);
  }
  const drvNote = $('can-err-drv-note');
  if (drvNote) {
    const isZlg = ch.settings && ch.settings.driverMode === 'zlgcan';
    drvNote.hidden = !isZlg;
    if (isZlg) setText(drvNote, '注：当前为 zlgcan.dll 模式，厂商 DLL 统一上报总线异常并固定返回 TEC 0 / REC 0；切换为原生串口协议模式可读取精确 TEC / REC。');
  }

  const fltSel = $('can-err-flt-sub');
  if (fltSel && fltSel.dataset.count !== String(count)) {
    fltSel.replaceChildren(option('', '全部'), ...Array.from({ length: count }, (_, i) => option(String(i), `CAN${i}`)));
    fltSel.dataset.count = String(count);
  }
  const subFilter = fltSel ? fltSel.value : '';
  const visible = st.errorLog.filter((r) => subFilter === '' || String(r.subChannel) === subFilter);
  setText($('can-err-count'), `显示 ${visible.length} / ${st.errorLog.length} 条记录`);

  const tbody = $('can-err-rows');
  if (tbody) {
    tbody.replaceChildren(...visible.slice(-500).reverse().map((r) => {
      const meta = BUS_STATE_META[r.busState] || BUS_STATE_META.normal;
      return el('tr', {},
        el('td', { class: 'mono', text: String(r.seq) }),
        el('td', { class: 'mono', text: r.timeText }),
        el('td', { class: 'mono', text: `CAN${r.subChannel}` }),
        el('td', {}, el('span', { class: `can-bus-badge ${meta[1]}`, text: meta[0] })),
        el('td', { class: 'mono', text: String(r.txErrorCount) }),
        el('td', { class: 'mono', text: String(r.rxErrorCount) }),
        el('td', { text: r.detail }));
    }));
  }
}

function openErrorsDialog() {
  const ch = channelById(S.selectedChannelId);
  if (!ch || ch.type !== 'canFd') return;
  activeErrorsChannelId = ch.id;
  const st = getStore(ch);
  if (st) st.errorBadge = 0;
  openDialog($('dlg-can-errors'));
  renderErrorsDialog();
  render();
}

// ---- Baudrate Auto-Detection Wizard ----
function syncDetectForm() {
  const full = $('can-det-mode')?.value === 'full';
  if ($('can-det-full-box')) $('can-det-full-box').hidden = !full;
}

function renderDetectState(ev) {
  const dlg = $('dlg-can-detect');
  if (!dlg || !dlg.open) return;
  const ch = channelById(activeDetectChannelId);
  if (!ch) return;
  const rt = runtime(ch.id);
  const det = ev || (rt && rt.can && rt.can.detect) || null;
  const running = !!(det && det.running);
  if ($('can-det-start')) $('can-det-start').disabled = running || !(rt && rt.state === 'running');
  if ($('can-det-stop')) $('can-det-stop').hidden = !running;
  const prog = $('can-det-prog');
  if (prog) {
    const total = Number((det && det.totalSteps) || 0);
    const cur = Number((det && det.currentIndex) || 0);
    prog.max = Math.max(1, total);
    prog.value = running ? cur : (det && det.done ? Math.max(1, total) : 0);
  }
  const statusEl = $('can-det-status');
  if (statusEl && det) {
    if (det.error) setText(statusEl, `✕ 识别出错：${det.error}`);
    else if (det.running) setText(statusEl, `正在探测 [${det.phase === 'data' ? '数据域' : '仲裁域'}] ${det.currentIndex}/${det.totalSteps}：${det.currentLabel || ''}`);
    else if (det.cancelled) setText(statusEl, '已停止波特率识别，原通道参数已恢复');
    else if (det.done) setText(statusEl, det.matched ? `✓ 识别成功（共 ${det.matches.length} 组匹配），可点击下方“一键应用”` : '识别完成：未检测到有效 CAN 报文，请确认对方节点正在连续发送');
  }
  const tbody = $('can-det-results');
  if (tbody && det && Array.isArray(det.matches)) {
    tbody.replaceChildren(...det.matches.map((m) => el('tr', {},
      el('td', { class: 'mono', text: m.label || '' }),
      el('td', { class: 'mono', text: m.protocol === 'canfd' ? 'CANFD' : 'CAN' }),
      el('td', { class: 'mono', text: m.customBaud && m.arbTiming ? `${Math.round(m.arbBaud)} (BRP ${m.arbTiming.brp})` : fmtBaudLabel(m.arbBaud) }),
      el('td', { class: 'mono', text: m.protocol === 'canfd' ? (m.customBaud && m.dataTiming ? `${Math.round(m.dataBaud)} (BRP ${m.dataTiming.brp})` : fmtBaudLabel(m.dataBaud)) : '—' }),
      el('td', {}, el('button', {
        type: 'button',
        class: 'small btn-green',
        text: '一键应用',
        onclick: async () => {
          const st = getStore(ch);
          const subIdx = Number($('can-det-sub')?.value || 0);
          const base = (st && st.subConfigs[subIdx]) || defaultCanSubChannel(true);
          try {
            const { data } = await api('POST', `/channels/${seg(ch.id)}/can/subchannel`, {
              ...base,
              channelIndex: subIdx,
              enabled: true,
              protocol: m.protocol === 'canfd' ? 'canfd' : 'can',
              arbBaud: Number(m.arbBaud || 500000),
              dataBaud: Number(m.dataBaud || 2000000),
              customBaud: !!m.customBaud,
              arbTiming: m.arbTiming || base.arbTiming,
              dataTiming: m.dataTiming || base.dataTiming,
              saveToFlash: false,
            });
            const op = await trackOp(data.operation);
            if (op && op.state === 'succeeded') {
              if (st && st.subConfigs[subIdx]) {
                Object.assign(st.subConfigs[subIdx], {
                  enabled: true,
                  protocol: m.protocol === 'canfd' ? 'canfd' : 'can',
                  arbBaud: Number(m.arbBaud || 500000),
                  dataBaud: Number(m.dataBaud || 2000000),
                  customBaud: !!m.customBaud,
                  ...(m.arbTiming ? { arbTiming: m.arbTiming } : {}),
                  ...(m.dataTiming ? { dataTiming: m.dataTiming } : {}),
                });
              }
              closeDialog($('dlg-can-detect'));
              render();
              toast(`CAN${subIdx} 已应用识别到的波特率 ${m.label || ''}`);
            } else {
              toast(`✕ 应用失败：${(op && op.error && op.error.message) || '未知错误'}`);
            }
          } catch (err) {
            toast(`✕ 应用失败：${errorText(err)}`);
          }
        },
      })))));
  }
}

function openDetectDialog() {
  const ch = channelById(S.selectedChannelId);
  if (!ch || ch.type !== 'canFd') return;
  activeDetectChannelId = ch.id;
  const count = Number((ch.settings && ch.settings.channelCount) || 1);
  const subSel = $('can-det-sub');
  if (subSel) {
    subSel.replaceChildren(...Array.from({ length: count }, (_, i) => option(String(i), `CAN${i}`)));
    subSel.value = '0';
  }
  const spec = findCanDeviceType(ch.settings && ch.settings.deviceType);
  const fdSel = $('can-det-fd');
  if (fdSel && spec && !spec.supportsCanFd) fdSel.value = 'can';
  if ($('can-det-err')) $('can-det-err').hidden = true;
  syncDetectForm();
  openDialog($('dlg-can-detect'));
  renderDetectState(null);
}

async function startDetectSubmit(e) {
  e.preventDefault();
  const ch = channelById(activeDetectChannelId);
  const errBox = $('can-det-err');
  if (errBox) errBox.hidden = true;
  if (!ch) return;
  const subChannel = Number($('can-det-sub')?.value || 0);
  const mode = $('can-det-mode')?.value === 'full' ? 'full' : 'quick';
  const detectCanFd = $('can-det-fd')?.value === 'canfd';
  const dwellR = intField($('can-det-dwell')?.value ?? '350', 100, 2000, '侦听时长');
  if (dwellR.error) { if (errBox) { errBox.textContent = `✕ ${dwellR.error}`; errBox.hidden = false; } return; }
  const body = { subChannel, mode, detectCanFd, dwellMs: dwellR.value };
  if (mode === 'full') {
    const bMin = intField($('can-det-brp-min')?.value ?? '1', 1, 1024, '起始 BRP');
    const bMax = intField($('can-det-brp-max')?.value ?? '64', 1, 1024, '结束 BRP');
    const sjwR = intField($('can-det-sjw')?.value ?? '1', 1, 4, 'SJW');
    const sp = Number($('can-det-sp')?.value ?? 75);
    for (const r of [bMin, bMax, sjwR]) {
      if (r.error) { if (errBox) { errBox.textContent = `✕ ${r.error}`; errBox.hidden = false; } return; }
    }
    if (bMin.value > bMax.value) { if (errBox) { errBox.textContent = '✕ 起始 BRP 不能大于结束 BRP'; errBox.hidden = false; } return; }
    if (!Number.isFinite(sp) || sp < 50 || sp > 90) { if (errBox) { errBox.textContent = '✕ 采样点应在 50% 到 90% 之间'; errBox.hidden = false; } return; }
    body.brpMin = bMin.value;
    body.brpMax = bMax.value;
    body.samplePointPct = sp;
    body.sjw = sjwR.value;
  }
  try {
    const { data } = await api('POST', `/channels/${seg(ch.id)}/can/detect-baud/start`, body);
    const rt = runtime(ch.id);
    if (rt) rt.can = { ...(rt.can || {}), detect: data.detect };
    renderDetectState(data.detect);
  } catch (err) {
    if (errBox) { errBox.textContent = `✕ ${errorText(err)}`; errBox.hidden = false; }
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
  for (const o of stdSel.children) if (o.value === 'nonIso') o.disabled = false;
  for (const o of workSel.children) if (o.value === 'listenOnly') o.disabled = isNative;
  if (isNative) {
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
  $('can-btn-detect')?.addEventListener('click', openDetectDialog);
  $('can-btn-load')?.addEventListener('click', () => {
    loadPanelOpen = !loadPanelOpen;
    render();
  });
  $('can-load-clear')?.addEventListener('click', () => {
    const st = getStore(channelById(S.selectedChannelId));
    if (st) { st.loadHistory = [[], [], [], []]; render(); }
  });
  $('can-btn-errors')?.addEventListener('click', openErrorsDialog);
  $('can-btn-capture')?.addEventListener('click', openCaptureDialog);
  $('can-repeater')?.addEventListener('change', async (e) => {
    const ch = channelById(S.selectedChannelId);
    const rt = ch && runtime(ch.id);
    if (!ch || !rt || rt.state !== 'running') return;
    const mode = e.target.value || 'disabled';
    try {
      const { data } = await api('POST', `/channels/${seg(ch.id)}/can/repeater`, { mode });
      const op = await trackOp(data.operation);
      if (op && op.state === 'succeeded') {
        if (rt.can) rt.can.repeaterMode = mode;
        toast(`中继模式已切换为：${e.target.selectedOptions?.[0]?.textContent || mode}`);
      } else {
        toast(`✕ 中继设置失败：${(op && op.error && op.error.message) || '未知错误'}`);
      }
    } catch (err) {
      toast(`✕ 中继设置失败：${errorText(err)}`);
    } finally {
      render();
    }
  });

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
  const onCanScroll = onFrame(() => {
    const list = $('can-frame-list');
    if (!list || !isCanVisible()) return;
    if (list.clientHeight > 0 && visibleCache.length > CAN_VIRTUAL_MIN_ROWS) {
      renderVirtualCanRows(list);
    }
  });
  $('can-frame-list')?.addEventListener('scroll', () => {
    const list = $('can-frame-list');
    if (!list) return;
    const now = typeof performance !== 'undefined' ? performance.now() : Date.now();
    const atBottom = list.scrollHeight - list.scrollTop - list.clientHeight < 24;
    if (now < canSuppressScrollUntil && !atBottom) return;
    followScroll = atBottom;
    if (list.clientHeight > 0 && visibleCache.length > CAN_VIRTUAL_MIN_ROWS) onCanScroll();
  }, { passive: true });

  // Bottom composer controls (Single + Group)
  $('can-btn-fold')?.addEventListener('click', () => toggleFold(!folded, true));
  $('can-tab-single')?.addEventListener('change', () => {
    const st = getStore(channelById(S.selectedChannelId));
    if (st) { st.composerTab = 'single'; render(); }
  });
  $('can-tab-group')?.addEventListener('change', () => {
    const ch = channelById(S.selectedChannelId);
    const st = getStore(ch);
    if (ch && st) { st.composerTab = 'group'; renderGroupTable(ch, st); render(); }
  });
  $('can-tx-reset-cnt')?.addEventListener('click', () => {
    const st = getStore(channelById(S.selectedChannelId));
    if (st) { st.sentCount = 0; st.lastTaskSent = 0; render(); }
  });
  for (const id of ['can-tx-sub', 'can-tx-mode', 'can-tx-proto', 'can-tx-brs', 'can-tx-fmt', 'can-tx-type', 'can-tx-dlc', 'can-tx-id', 'can-tx-data', 'can-tx-count', 'can-tx-period', 'can-tx-inc-id', 'can-tx-inc-data']) {
    $(id)?.addEventListener('input', () => render());
    $(id)?.addEventListener('change', () => render());
  }
  $('can-tx-send')?.addEventListener('click', sendCanOnceOrLoop);
  $('can-tx-stop')?.addEventListener('click', () => stopCanTx('已停止周期发送'));

  // Group send controls
  $('can-grp-add')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    const st = getStore(ch);
    if (!ch || !st) return;
    if (st.groupSend.items.length >= 200) { toast('分组条目最多 200 条'); return; }
    const spec = findCanDeviceType(ch.settings && ch.settings.deviceType);
    const item = defaultCanGroupItem(0, spec ? spec.supportsCanFd : true);
    item.id = (0x100 + st.groupSend.items.length) & 0x7FF;
    st.groupSend.items.push(item);
    st.groupDirty = true;
    renderGroupTable(ch, st);
    render();
  });
  $('can-grp-all')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    const st = getStore(ch);
    if (!ch || !st) return;
    for (const it of st.groupSend.items) it.enabled = true;
    st.groupDirty = true;
    renderGroupTable(ch, st);
    render();
  });
  $('can-grp-none')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    const st = getStore(ch);
    if (!ch || !st) return;
    for (const it of st.groupSend.items) it.enabled = false;
    st.groupDirty = true;
    renderGroupTable(ch, st);
    render();
  });
  $('can-grp-clear')?.addEventListener('click', () => {
    const ch = channelById(S.selectedChannelId);
    const st = getStore(ch);
    if (!ch || !st) return;
    st.groupSend.items = [];
    st.groupDirty = true;
    renderGroupTable(ch, st);
    render();
  });
  for (const id of ['can-grp-mode', 'can-grp-period', 'can-grp-repeat']) {
    $(id)?.addEventListener('change', () => {
      const st = getStore(channelById(S.selectedChannelId));
      if (st) readGroupHeaderFromDom(st);
    });
  }
  $('can-grp-import')?.addEventListener('click', () => $('can-grp-file')?.click());
  $('can-grp-file')?.addEventListener('change', async (e) => {
    const file = e.target.files?.[0];
    e.target.value = '';
    if (file) await handleGroupImportFile(file);
  });
  $('can-grp-export')?.addEventListener('click', exportGroupJson);
  $('can-grp-save')?.addEventListener('click', saveGroupToProject);
  $('can-grp-start')?.addEventListener('click', startGroupSend);
  $('can-grp-stop')?.addEventListener('click', () => stopCanTx('已停止分组发送'));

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

  // Real-time Capture, Bus Error Statistics & Baudrate Auto-Detection dialogs
  $('form-can-capture')?.addEventListener('submit', startCaptureSubmit);
  $('can-cap-stop')?.addEventListener('click', stopCaptureAction);
  $('can-cap-cancel')?.addEventListener('click', () => closeDialog($('dlg-can-capture')));

  $('can-err-flt-sub')?.addEventListener('change', renderErrorsDialog);
  $('can-err-reset-bus')?.addEventListener('click', () => {
    if (activeErrorsChannelId) controlSubChannel(activeErrorsChannelId, 'reset', 0);
  });
  $('can-err-exp')?.addEventListener('click', () => {
    const ch = channelById(activeErrorsChannelId);
    const st = getStore(ch);
    if (!ch || !st || !st.errorLog.length) { toast('暂无可导出的错误记录'); return; }
    downloadTextFile(`${channelName(ch).replace(/[^\w\u4e00-\u9fa5-]+/g, '_')}_can_errors.csv`, formatCanErrorCsv(st.errorLog));
  });
  $('can-err-clear')?.addEventListener('click', () => {
    const ch = channelById(activeErrorsChannelId);
    const st = getStore(ch);
    if (!st) return;
    st.errorLog = [];
    st.errorBadge = 0;
    for (const e of st.errorStats) { e.count = 0; e.peakTec = 0; e.peakRec = 0; }
    renderErrorsDialog();
    render();
  });
  $('can-err-close')?.addEventListener('click', () => closeDialog($('dlg-can-errors')));

  $('form-can-detect')?.addEventListener('submit', startDetectSubmit);
  $('can-det-mode')?.addEventListener('change', syncDetectForm);
  $('can-det-stop')?.addEventListener('click', async () => {
    const ch = channelById(activeDetectChannelId);
    if (!ch) return;
    try {
      const { data } = await api('POST', `/channels/${seg(ch.id)}/can/detect-baud/stop`, {});
      const rt = runtime(ch.id);
      if (rt) rt.can = { ...(rt.can || {}), detect: data.detect };
      renderDetectState(data.detect);
    } catch (err) {
      toast(`✕ 停止识别失败：${errorText(err)}`);
    }
  });
  $('can-det-close')?.addEventListener('click', () => closeDialog($('dlg-can-detect')));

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
    const ch = channelById(ev.channelId);
    const st = getStore(ch);
    if (st && Array.isArray(ev.subChannels)) {
      const ts = Date.now();
      for (const sc of ev.subChannels) {
        const idx = Number(sc.index || 0);
        if (idx >= 0 && idx < 4) {
          const hist = st.loadHistory[idx];
          hist.push({ t: ts, pct: Number(sc.busLoadPct || 0) });
          if (hist.length > MAX_LOAD_POINTS) hist.shift();
        }
      }
    }
    if (ev.channelId === S.selectedChannelId) {
      render();
      if ($('dlg-can-errors')?.open) renderErrorsDialog();
    }
  });
  on('canError', (ev) => {
    const ch = channelById(ev.channelId);
    const st = getStore(ch);
    const subIdx = Number(ev.subChannel || 0);
    const tec = Number(ev.txErrorCount || 0);
    const rec = Number(ev.rxErrorCount || 0);
    const isZlg = ch && ch.settings && ch.settings.driverMode === 'zlgcan';
    if (st) {
      const detail = isZlg && tec === 0 && rec === 0
        ? '硬件上报总线错误 / Bus-Off（zlgcan.dll 固定返回 TEC/REC=0）'
        : `状态变更：${(BUS_STATE_META[ev.busState] && BUS_STATE_META[ev.busState][0]) || ev.busState}`;
      st.errorLog.push({
        seq: ++st.errorSeq,
        timeText: fmtTime(BigInt(Date.now()) * 1000n),
        subChannel: subIdx,
        busState: ev.busState || 'normal',
        txErrorCount: tec,
        rxErrorCount: rec,
        detail,
      });
      if (st.errorLog.length > MAX_ERROR_LOG) st.errorLog.shift();
      if (subIdx >= 0 && subIdx < 4) {
        st.errorStats[subIdx].count++;
        st.errorStats[subIdx].peakTec = Math.max(st.errorStats[subIdx].peakTec, tec);
        st.errorStats[subIdx].peakRec = Math.max(st.errorStats[subIdx].peakRec, rec);
      }
      if (!$('dlg-can-errors')?.open) st.errorBadge = (st.errorBadge || 0) + 1;
    }
    if (ev.channelId === S.selectedChannelId) {
      render();
      if ($('dlg-can-errors')?.open) renderErrorsDialog();
    }
    if (ev.busState === 'busOff') {
      toast(isZlg && tec === 0 && rec === 0
        ? `CAN${subIdx} 检测到总线关闭/无应答（zlgcan.dll 统一上报 Bus-Off）`
        : `CAN${subIdx} 进入 Bus-Off 状态（TEC ${tec} / REC ${rec}）`);
    }
  });
  on('canTxTask', (ev) => {
    const ch = channelById(ev.channelId);
    const st = getStore(ch);
    if (st) {
      const cur = Number(ev.sentFrames || 0);
      const prev = Number(st.lastTaskSent || 0);
      if (cur > prev) st.sentCount += (cur - prev);
      st.lastTaskSent = ev.running ? cur : 0;
    }
    if (ev.channelId === S.selectedChannelId) {
      const msg = ev.lastError
        ? `✕ 发送中断：${ev.lastError}`
        : ev.running
          ? `后端正在发送：已发 ${ev.sentFrames || 0} 帧（完成 ${ev.roundsCompleted || 0} 轮）`
          : `✓ 发送完成：共发出 ${ev.sentFrames || 0} 帧（${ev.roundsCompleted || 0} 轮）`;
      setText(ev.mode === 'group' ? $('can-grp-status') : $('can-tx-result'), msg);
      render();
    }
  });
  on('canCapture', (ev) => {
    if (ev.channelId === S.selectedChannelId) render();
  });
  on('canDetect', (ev) => {
    if (ev.channelId === activeDetectChannelId) renderDetectState(ev);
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
  on('viewChanged', (v) => { if (v === 'can') render(); });

  render();
}
