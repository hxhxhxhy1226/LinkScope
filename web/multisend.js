// multisend.js: 图 2 风格双列 0–9 分页多条发送面板 + 数字快捷键 + 工程防抖同步 + JSON 导入导出。
import { $, el, big, intField, toHex, utf8, jsonBytes, onFrame, toast, downloadTextFile } from './util.js';
import { errorText } from './api.js';
import { S, on, emit, isLocked } from './state.js';
import { putSettings } from './ops.js';
import { confirmDialog } from './dialogs.js';
import { buildFramePayload } from './checksum.js';
import {
  currentFrameOptions,
  captureSendTarget,
  evaluateTargetBytes,
  sendRawBytes,
  createSendTask,
} from './sendbar.js';

export const SLOTS_PER_PAGE = 10;
export const MAX_PAGES = 20;
const SYNC_DEBOUNCE_MS = 400;

const emptySlot = () => ({ enabled: false, name: '', data: '' });
const emptyPage = () => Array.from({ length: SLOTS_PER_PAGE }, emptySlot);
export function defaultMultiSend() {
  return {
    hexMode: true,
    appendNewline: false,
    appendChecksum: false,
    numpadShortcut: false,
    periodMs: 1000,
    activePage: 0,
    pages: [emptyPage()],
  };
}

// Import accepts the exported v1 wrapper or a direct configuration with pages.
// Project normalization is deliberately separate: large existing files remain visible
// and exportable, even when a future full-settings PUT would exceed the 1 MiB limit.
const owns = (obj, key) => Object.prototype.hasOwnProperty.call(obj, key);
function validUnicode(text) {
  for (let i = 0; i < text.length; i++) {
    const c = text.charCodeAt(i);
    if (c >= 0xD800 && c <= 0xDBFF) {
      const next = text.charCodeAt(++i);
      if (!(next >= 0xDC00 && next <= 0xDFFF)) return false;
    } else if (c >= 0xDC00 && c <= 0xDFFF) return false;
  }
  return true;
}
export function multiSendRequestBytes(config) {
  return jsonBytes({ expectedRevision: '18446744073709551615', multiSend: serializeMultiSend(config) });
}
function sizeError(config) {
  return multiSendRequestBytes(config) > Math.min(1048576, S.limits.maxJsonBodyBytes || 1048576)
    ? '全部条目的 JSON 设置请求超过 1 MiB（含转义字符），请减少数据；草稿未同步' : null;
}
export function normalizeMultiSend(input, { forProject = false } = {}) {
  if (!input || typeof input !== 'object' || Array.isArray(input)) return { error: '文件内容应为 JSON 对象' };
  let root = input;
  if (owns(input, 'multiSend') || owns(input, 'schema')) {
    for (const key of Object.keys(input)) if (key !== 'schema' && key !== 'multiSend') return { error: `未知字段：${key}` };
    if (input.schema !== 'edt.multiSend.v1') return { error: 'schema 必须为 edt.multiSend.v1' };
    if (!input.multiSend || typeof input.multiSend !== 'object' || Array.isArray(input.multiSend)) return { error: 'multiSend 应为配置对象' };
    root = input.multiSend;
  }
  const allowed = new Set(['hexMode', 'appendNewline', 'appendChecksum', 'numpadShortcut', 'periodMs', 'activePage', 'pages']);
  for (const key of Object.keys(root)) if (!allowed.has(key)) return { error: `multiSend.${key}：未知字段` };
  if (!forProject && !owns(root, 'pages')) return { error: '缺少 pages 数组' };
  const out = defaultMultiSend();
  for (const key of ['hexMode', 'appendNewline', 'appendChecksum', 'numpadShortcut']) {
    if (!owns(root, key)) continue;
    if (typeof root[key] !== 'boolean') return { error: `${key} 应为布尔值（不能为 null）` };
    out[key] = root[key];
  }
  if (owns(root, 'periodMs')) {
    if (!Number.isInteger(root.periodMs) || root.periodMs < 10 || root.periodMs > 3600000)
      return { error: 'periodMs 应为 10–3600000 之间的整数' };
    out.periodMs = root.periodMs;
  }
  if (owns(root, 'activePage')) {
    if (!Number.isInteger(root.activePage) || root.activePage < 0 || root.activePage >= MAX_PAGES)
      return { error: 'activePage 应为 0–19 之间的整数' };
    out.activePage = root.activePage;
  }
  if (owns(root, 'pages')) {
    if (!Array.isArray(root.pages)) return { error: 'pages 应为数组（不能为 null）' };
    if (root.pages.length > MAX_PAGES) return { error: `页数不能超过 ${MAX_PAGES} 页` };
    if (root.pages.length) {
      const pages = [];
      for (let pi = 0; pi < root.pages.length; pi++) {
        const pg = root.pages[pi];
        if (!Array.isArray(pg) || pg.length < 1 || pg.length > SLOTS_PER_PAGE)
          return { error: `第 ${pi + 1} 页应包含 1–${SLOTS_PER_PAGE} 个槽位` };
        const slots = emptyPage();
        for (let si = 0; si < pg.length; si++) {
          const item = pg[si], at = `第 ${pi + 1} 页槽位 ${si}`;
          if (!item || typeof item !== 'object' || Array.isArray(item)) return { error: `${at} 应为对象` };
          for (const key of Object.keys(item)) if (!['enabled', 'name', 'data'].includes(key)) return { error: `${at} 含未知字段 ${key}` };
          if (owns(item, 'enabled') && typeof item.enabled !== 'boolean') return { error: `${at} enabled 应为布尔值` };
          const name = owns(item, 'name') ? item.name : '', data = owns(item, 'data') ? item.data : '';
          if (typeof name !== 'string' || typeof data !== 'string') return { error: `${at} name/data 应为字符串（不能为 null）` };
          if (!validUnicode(name) || !validUnicode(data)) return { error: `${at} 含无效的 Unicode 字符` };
          if ([...name].length > 100) return { error: `${at} 备注超过 100 个字符` };
          if (utf8(data).length > 65536) return { error: `${at} 数据超过 65536 字节` };
          slots[si] = { enabled: item.enabled ?? false, name, data };
        }
        pages.push(slots);
      }
      out.pages = pages;
    }
  }
  if (!owns(root, 'pages') || root.pages.length === 0) {
    if (!out.hexMode || out.appendNewline || out.appendChecksum || out.numpadShortcut || out.periodMs !== 1000 || out.activePage !== 0)
      return { error: '非默认设置或非零页码必须包含至少一页' };
  }
  if (out.activePage >= out.pages.length) return { error: `activePage 超出页数范围（0–${out.pages.length - 1}）` };
  const error = forProject ? null : sizeError(out);
  return error ? { error } : { value: out };
}

function isDefaultEmpty(c) {
  return c.hexMode === true && !c.appendNewline && !c.appendChecksum && !c.numpadShortcut
    && c.periodMs === 1000 && c.activePage === 0 && c.pages.length === 1
    && c.pages[0].every((s) => !s.enabled && s.name === '' && s.data === '');
}

export function serializeMultiSend(c) {
  return {
    hexMode: c.hexMode, appendNewline: c.appendNewline, appendChecksum: c.appendChecksum,
    numpadShortcut: c.numpadShortcut, periodMs: c.periodMs, activePage: c.activePage,
    pages: c.pages.map(pg => pg.map(s => ({ enabled: s.enabled, name: s.name, data: s.data }))),
  };
}

let cfg = defaultMultiSend();
const slotNodes = [];
let multiTask = null;
let activeHighlight = null; // { page, slot }
let localEditSeq = 0;
let syncedSeq = 0;
let syncTimer = 0;
let syncPromise = null;
let draftGeneration = 0, importGeneration = 0;
let loadedEpoch = -1, loadedInstance = null;
const configKey = c => JSON.stringify(serializeMultiSend(c));
let baselineKey = configKey(cfg), latestProjectKey = baselineKey, confirmedRevision = '0';
let syncBlocked = '', pendingSync = null, lastQuickKey = null, confirmingSync = false;
const canEdit = () => !isLocked() && !multiTask?.active;

const setNote = (text) => {
  const n = $('ms-note');
  if (n) n.textContent = text || '';
};

export function buildMultiSlotPayload(slot, state = cfg) {
  if (typeof slot.data !== 'string' || !validUnicode(slot.data) || utf8(slot.data).length > 65536)
    return { bytes: new Uint8Array(0), error: '条目数据必须为有效 Unicode 且不超过 65536 UTF-8 字节' };
  const fOpts = currentFrameOptions();
  const encoding = state.hexMode ? 'hex' : 'text';
  const newline = state.appendNewline ? fOpts.newline : '';
  const checksum = state.appendChecksum ? fOpts.checksum : '';
  return buildFramePayload(slot.data, {
    encoding,
    newline,
    checksum,
    checksumSkip: fOpts.checksumSkip,
  });
}

function slotHasInput(slot, hexMode) {
  return hexMode ? slot.data.trim().length > 0 : slot.data.length > 0;
}

export function getActiveMultiSendQuickSlots() {
  const pg = cfg.pages[cfg.activePage] || [];
  const list = [];
  for (let i = 0; i < pg.length; i++) {
    if (slotHasInput(pg[i], cfg.hexMode)) {
      list.push({ slot: i, page: cfg.activePage, name: pg[i].name, data: pg[i].data });
    }
  }
  return list;
}

const render = onFrame(() => {
  if (!$('ms-slots') || !slotNodes.length) return;
  const locked = isLocked(), running = !!multiTask?.active, disabled = locked || running;
  const pageCount = cfg.pages.length;
  const page = running && activeHighlight ? activeHighlight.page : cfg.activePage;
  const pg = cfg.pages[page] || emptyPage();
  for (const [id, key] of [['ms-hex', 'hexMode'], ['ms-newline', 'appendNewline'], ['ms-checksum', 'appendChecksum'], ['ms-keys', 'numpadShortcut']]) {
    if ($(id)) { $(id).checked = cfg[key]; $(id).disabled = disabled; }
  }
  if ($('ms-period') && document.activeElement !== $('ms-period')) $('ms-period').value = String(cfg.periodMs);
  for (const id of ['ms-period', 'ms-scope']) if ($(id)) $(id).disabled = disabled;
  const base = evaluateTargetBytes(1);
  for (const id of ['ms-once', 'ms-loop']) if ($(id)) $(id).disabled = disabled || !!base.reason;
  if ($('ms-stop')) $('ms-stop').disabled = !running;
  if ($('ms-page')) $('ms-page').textContent = `第 ${page + 1} / ${pageCount} 页`;
  for (const id of ['ms-first', 'ms-prev']) if ($(id)) $(id).disabled = disabled || cfg.activePage === 0;
  for (const id of ['ms-next', 'ms-last']) if ($(id)) $(id).disabled = disabled || cfg.activePage === pageCount - 1;
  if ($('ms-add')) $('ms-add').disabled = disabled || pageCount >= MAX_PAGES;
  if ($('ms-remove')) $('ms-remove').disabled = disabled;
  if ($('ms-jump') && document.activeElement !== $('ms-jump')) { $('ms-jump').value = String(page + 1); $('ms-jump').max = String(pageCount); }
  for (const id of ['ms-jump', 'ms-go']) if ($(id)) $(id).disabled = disabled;
  if ($('ms-import-btn')) $('ms-import-btn').disabled = disabled || !!syncPromise || confirmingSync;
  if ($('ms-export')) $('ms-export').disabled = locked;
  if ($('ms-sync')) $('ms-sync').disabled = disabled || !!syncPromise || confirmingSync;
  if ($('ms-use-project')) { $('ms-use-project').hidden = !syncBlocked; $('ms-use-project').disabled = disabled || !!syncPromise || confirmingSync; }
  for (let i = 0; i < SLOTS_PER_PAGE; i++) {
    const slot = pg[i] || emptySlot(), ui = slotNodes[i], hasInput = slotHasInput(slot, cfg.hexMode);
    const built = hasInput ? buildMultiSlotPayload(slot) : { bytes: new Uint8Array(0), error: null };
    const st = hasInput && !built.error ? evaluateTargetBytes(built.bytes.length) : null;
    ui.row.classList.toggle('sending', !!(activeHighlight && activeHighlight.page === page && activeHighlight.slot === i));
    ui.chk.checked = slot.enabled; ui.chk.disabled = disabled;
    if ((running || document.activeElement !== ui.nameInput) && ui.nameInput.value !== slot.name) ui.nameInput.value = slot.name;
    ui.nameInput.disabled = disabled;
    if ([...slot.name].length > 100 || !validUnicode(slot.name)) ui.nameInput.setAttribute('aria-invalid', 'true');
    else ui.nameInput.removeAttribute('aria-invalid');
    if ((running || document.activeElement !== ui.dataInput) && ui.dataInput.value !== slot.data) ui.dataInput.value = slot.data;
    ui.dataInput.placeholder = cfg.hexMode ? `槽位 ${i} Hex，如 AA 55` : `槽位 ${i} 文本`;
    ui.dataInput.disabled = disabled;
    if (built.error) { ui.dataInput.setAttribute('aria-invalid', 'true'); ui.dataInput.title = built.error; }
    else { ui.dataInput.removeAttribute('aria-invalid'); ui.dataInput.title = hasInput ? `最终 ${built.bytes.length} B：${toHex(built.bytes, 24)}` : ''; }
    const label = slot.name.trim() ? `${i} · ${slot.name.trim()}` : `发送 ${i}`;
    if (ui.sendBtn.textContent !== label) ui.sendBtn.textContent = label;
    ui.sendBtn.disabled = disabled || !hasInput || !!built.error || !!st?.reason;
    ui.sendBtn.title = built.error ? `格式错误：${built.error}` : st?.reason ? `不可发送：${st.reason}` : `发送槽位 ${i}（${built.bytes.length} 字节）`;
  }
  const slots = getActiveMultiSendQuickSlots();
  const key = JSON.stringify({ slots, hex: cfg.hexMode, newline: cfg.appendNewline, checksum: cfg.appendChecksum, frame: currentFrameOptions() });
  if (key !== lastQuickKey) { lastQuickKey = key; emit('multiSendSlots', slots); }
});

function markDirtyAndScheduleSync() {
  localEditSeq++;
  clearTimeout(syncTimer);
  syncTimer = 0;
  if (syncBlocked) {
    setNote('本地草稿已修改，但工程条目已被其他更改更新；请手动点击“同步条目”确认替换或“使用工程条目”');
    render();
    return;
  }
  setNote('条目有未同步更改（400 ms 防抖；保存前会校验并同步）');
  syncTimer = setTimeout(() => { flushMultiSendSync(); }, SYNC_DEBOUNCE_MS);
  if (syncTimer && typeof syncTimer.unref === 'function') syncTimer.unref();
  render();
}

export async function flushMultiSendSync(explicit = false) {
  clearTimeout(syncTimer); syncTimer = 0;
  const generation = draftGeneration;
  if (isLocked() || S.sync !== 'ready') {
    if (explicit) setNote('✕ 服务尚未就绪，草稿未同步');
    return false;
  }
  if (syncPromise) {
    const ok = await syncPromise;
    const synced = ok && generation === draftGeneration && !syncBlocked && latestProjectKey === configKey(cfg);
    if (synced && explicit) setNote('✓ 已同步多条发送条目至当前工程（点击“保存”落盘）');
    return synced;
  }
  if (syncBlocked) {
    if (!explicit || confirmingSync) return false;
    const targetServerKey = latestProjectKey;
    if (targetServerKey !== baselineKey && targetServerKey !== configKey(cfg)) {
      confirmingSync = true; render();
      const ok = await confirmDialog({ title: '同步多条发送条目',
        message: '工程内的条目已由其他更改更新。同步会用当前本地草稿替换它们；也可以取消后点击“使用工程条目”放弃草稿。',
        confirmText: '用当前草稿替换', rows: [['工程修订', S.projectRevision]] });
      confirmingSync = false; render();
      if (!ok || generation !== draftGeneration || isLocked() || S.sync !== 'ready') return false;
      if (latestProjectKey !== targetServerKey) {
        if (latestProjectKey === configKey(cfg)) {
          baselineKey = latestProjectKey; syncedSeq = localEditSeq; syncBlocked = '';
          setNote('✓ 已同步多条发送条目至当前工程（点击“保存”落盘）');
          render(); return true;
        }
        setNote('✕ 确认期间工程条目再次改变；本地草稿已保留，请重新确认同步');
        render(); return false;
      }
      baselineKey = targetServerKey;
    }
    syncBlocked = '';
    if (localEditSeq === syncedSeq && latestProjectKey !== configKey(cfg)) localEditSeq++;
  }
  if (localEditSeq === syncedSeq && latestProjectKey === configKey(cfg)) {
    if (explicit) setNote('✓ 已同步多条发送条目至当前工程（点击“保存”落盘）');
    return true;
  }
  if (localEditSeq === syncedSeq) localEditSeq++;
  const promise = (async () => {
    while (generation === draftGeneration && localEditSeq !== syncedSeq) {
      if (isLocked() || S.sync !== 'ready' || syncBlocked) return false;
      const parsed = normalizeMultiSend(cfg, { forProject: true });
      const error = parsed.error || sizeError(cfg);
      if (error) { setNote(`✕ 同步条目失败：${error}`); return false; }
      const targetSeq = localEditSeq, payload = isDefaultEmpty(cfg) ? null : serializeMultiSend(cfg);
      const key = configKey(cfg), pending = { generation, seq: targetSeq, key };
      pendingSync = pending;
      try {
        const revision = await putSettings({ multiSend: payload }, { guard: () => generation === draftGeneration
          && !syncBlocked && (latestProjectKey === baselineKey || latestProjectKey === key) });
        if (generation !== draftGeneration) return false;
        if (syncBlocked || (latestProjectKey !== key && latestProjectKey !== baselineKey)) return false;
        if (/^\d+$/.test(String(revision)) && big(revision) < big(confirmedRevision) && latestProjectKey !== key) return false;
        syncedSeq = Math.max(syncedSeq, targetSeq);
        baselineKey = key;
        latestProjectKey = key;
        if (/^\d+$/.test(String(revision)) && big(revision) > big(confirmedRevision)) confirmedRevision = String(revision);
      } catch (e) {
        if (generation !== draftGeneration) return false;
        if (syncBlocked) return false;
        if (syncedSeq >= targetSeq && latestProjectKey === key) continue; // a fresh snapshot already confirmed this exact payload with no later conflict
        if (e.code !== 'not_ready') syncBlocked = errorText(e);
        const revision = e.detail?.projectRevision;
        setNote(`✕ 同步条目失败：${errorText(e)}${revision ? `（服务修订 ${revision}）` : ''}；草稿已保留，请检查工程条目后手动同步`);
        return false;
      } finally { if (pendingSync === pending) pendingSync = null; }
    }
    return generation === draftGeneration && localEditSeq === syncedSeq && !syncBlocked && latestProjectKey === configKey(cfg);
  })();
  syncPromise = promise; render();
  try {
    const ok = await promise;
    const synced = ok && generation === draftGeneration && !syncBlocked && latestProjectKey === configKey(cfg);
    if (synced) setNote('✓ 已同步多条发送条目至当前工程（点击“保存”落盘）');
    return synced;
  } finally { if (syncPromise === promise) syncPromise = null; render(); }
}

export function stopMultiSend(message = '') {
  if (!multiTask) return;
  const task = multiTask; multiTask = null; activeHighlight = null;
  if (message) { setNote(message); toast(message); }
  task.stop(); render();
}

export async function sendMultiSlot(slotIndex, pageIndex = cfg.activePage, overrideTarget = null) {
  if (multiTask?.active) return { ok: false, reason: '多条任务进行中，请先停止' };
  const slot = cfg.pages[pageIndex]?.[slotIndex];
  if (!slot || !slotHasInput(slot, cfg.hexMode)) { setNote(`槽位 ${slotIndex} 为空，未发送`); return { ok: false, reason: '数据为空' }; }
  const built = buildMultiSlotPayload(slot), target = overrideTarget || captureSendTarget();
  const reason = built.error || evaluateTargetBytes(built.bytes.length, { target }).reason;
  if (reason) { setNote(`⊘ 槽位 ${slotIndex} 不可发送：${reason}`); return { ok: false, reason, notSubmitted: true }; }
  const highlight = { page: pageIndex, slot: slotIndex }, generation = draftGeneration;
  const epoch = S.projectEpoch, instanceId = S.instanceId;
  const title = slot.name.trim() ? `${slotIndex}(${slot.name.trim()})` : `槽位 ${slotIndex}`;
  activeHighlight = highlight; render();
  try {
    const result = await sendRawBytes(built.bytes, { target, wait: true });
    const current = captureSendTarget();
    const stillMatches = overrideTarget || (current.channelId === target.channelId && current.peerId === target.peerId);
    if (generation === draftGeneration && epoch === S.projectEpoch && instanceId === S.instanceId && stillMatches)
      setNote(result.ok ? `✓ 已发 ${title}：${built.bytes.length} B（${toHex(built.bytes, 32)}${built.bytes.length > 32 ? ' …' : ''}）`
        : `✕ ${title} 未完成：${result.reason || '发送失败'}`);
    return result;
  } finally { if (activeHighlight === highlight) activeHighlight = null; render(); }
}

async function runCheckedSequence(loop) {
  if (!canEdit()) return;
  const p = intField($('ms-period').value, 10, 3600000, '轮询周期');
  if (p.error) { setNote(`✕ ${p.error}`); toast(p.error); return; }
  if (cfg.periodMs !== p.value) { cfg.periodMs = p.value; markDirtyAndScheduleSync(); }
  const target = captureSendTarget(), scope = $('ms-scope')?.value === 'all' ? 'all' : 'page';
  const pages = scope === 'all' ? cfg.pages.map((_, i) => i) : [cfg.activePage];
  const queue = [];
  for (const pi of pages) {
    for (let si = 0; si < cfg.pages[pi].length; si++) {
      const slot = cfg.pages[pi][si];
      if (!slot.enabled || !slotHasInput(slot, cfg.hexMode)) continue;
      const built = buildMultiSlotPayload(slot);
      const error = built.error || evaluateTargetBytes(built.bytes.length, { target }).reason;
      if (error) {
        if (cfg.activePage !== pi) { cfg.activePage = pi; markDirtyAndScheduleSync(); }
        render(); slotNodes[si]?.dataInput.focus();
        const message = `第 ${pi + 1} 页槽位 ${si} 不可发送：${error}`;
        setNote(`✕ ${message}`); toast(message); return;
      }
      queue.push({ page: pi, slot: si, name: slot.name.trim(), bytes: built.bytes });
    }
  }
  if (!queue.length) { setNote('⊘ 请先勾选至少一条非空指令'); return; }
  const task = createSendTask('multi');
  if (!task.active) { setNote(`⊘ ${task.reason}`); render(); return; }
  multiTask = task; render();
  let rounds = 0, sentCount = 0;
  try {
    do {
      rounds++;
      for (let idx = 0; idx < queue.length; idx++) {
        if (!task.valid()) break;
        const item = queue[idx];
        activeHighlight = { page: item.page, slot: item.slot }; render();
        setNote(`${loop ? `循环第 ${rounds} 轮` : '批量发送'} · 正在发 P${item.page + 1}#${item.slot}${item.name ? `(${item.name})` : ''}…`);
        const r = await sendRawBytes(item.bytes, { target: task.target, wait: true, task });
        if (!task.active || multiTask !== task) return; // a stopped old result cannot overwrite a newer task
        if (!r.ok) {
          const message = `多条发送停止：${r.reason || '写入失败'}（已完整写出 ${sentCount} 条，未自动重发）`;
          setNote(`✕ ${message}`); toast(message); return;
        }
        sentCount++;
        if ((loop || idx < queue.length - 1) && task.valid()) await task.delay(p.value);
      }
    } while (loop && task.valid());
    if (!loop && task.active && multiTask === task) setNote(`✓ 已按序发完 ${sentCount} 条勾选指令`);
  } finally {
    if (multiTask === task) { multiTask = null; activeHighlight = null; }
    task.stop(); render();
  }
}

function loadFromProject(ev) {
  if (ev?.type === 'project.saved') { render(); return; }
  const raw = S.project?.multiSend;
  const parsed = raw == null ? { value: defaultMultiSend() } : normalizeMultiSend(raw, { forProject: true });
  if (parsed.error) { setNote(`✕ 工程条目无效：${parsed.error}（未覆盖当前草稿）`); return; }
  const value = parsed.value, key = configKey(value);
  const revision = String(ev?.projectRevision ?? S.projectDocumentRevision ?? S.projectRevision);
  const reset = loadedEpoch !== S.projectEpoch || loadedInstance !== S.instanceId || ev?.cause === 'load' || ev?.cause === 'adopt';
  if (reset) {
    draftGeneration++; importGeneration++;
    loadedEpoch = S.projectEpoch; loadedInstance = S.instanceId;
    cfg = value; localEditSeq = syncedSeq = 0;
    baselineKey = latestProjectKey = key; confirmedRevision = revision;
    syncBlocked = ''; syncPromise = null; pendingSync = null;
    clearTimeout(syncTimer); syncTimer = 0;
    stopMultiSend(); activeHighlight = null;
    if (ev?.cause === 'load') setNote('已载入工程的多条发送条目');
    if (ev?.cause === 'adopt') setNote('已使用工程条目，本地未同步草稿已放弃');
    render(); return;
  }
  if (big(revision) < big(confirmedRevision)) return; // late SSE/snapshot predates an acknowledged PUT
  if (big(revision) > big(confirmedRevision)) confirmedRevision = revision;
  latestProjectKey = key;
  if (localEditSeq !== syncedSeq || syncPromise || syncBlocked) {
    if (!syncBlocked && pendingSync?.generation === draftGeneration && key === pendingSync.key) {
      baselineKey = key;
      syncedSeq = Math.max(syncedSeq, pendingSync.seq);
    } else if (key === configKey(cfg)) {
      const wasBlocked = !!syncBlocked;
      baselineKey = key; syncedSeq = localEditSeq; syncBlocked = '';
      if (wasBlocked) setNote('工程条目已与当前本地草稿一致');
    } else if (key !== baselineKey) {
      syncBlocked = '工程条目已由其他更改更新';
      setNote('✕ 工程条目已改变；本地草稿已保留。请选择“使用工程条目”或手动“同步条目”确认替换。');
    }
    render(); return;
  }
  if (key !== configKey(cfg)) importGeneration++;
  cfg = value; baselineKey = key; syncBlocked = '';
  render();
}

function buildSlotsDom() {
  const box = $('ms-slots');
  if (!box || slotNodes.length) return;
  const nodes = [];
  for (let i = 0; i < SLOTS_PER_PAGE; i++) {
    const chk = el('input', { id: `ms-chk-${i}`, type: 'checkbox', class: 'ms-chk', 'aria-label': `勾选槽位 ${i}`,
      onchange: () => { if (!canEdit()) { render(); return; } cfg.pages[cfg.activePage][i].enabled = chk.checked; markDirtyAndScheduleSync(); } });
    const nameInput = el('input', { id: `ms-name-${i}`, type: 'text', class: 'ms-name', maxlength: '200',
      autocomplete: 'off', placeholder: '备注', 'aria-label': `槽位 ${i} 备注（最多100个字符）`,
      oninput: () => { if (!canEdit()) { render(); return; } cfg.pages[cfg.activePage][i].name = nameInput.value; markDirtyAndScheduleSync(); } });
    const dataInput = el('input', { id: `ms-data-${i}`, type: 'text', class: 'ms-data mono', autocomplete: 'off', spellcheck: 'false',
      placeholder: `槽位 ${i} Hex，如 AA 55`, 'aria-label': `槽位 ${i} 指令内容`,
      oninput: () => { if (!canEdit()) { render(); return; } cfg.pages[cfg.activePage][i].data = dataInput.value; markDirtyAndScheduleSync(); },
      onkeydown: e => { if (!e.defaultPrevented && !e.repeat && !e.isComposing && e.key === 'Enter' && (e.ctrlKey || e.metaKey)) { e.preventDefault(); sendMultiSlot(i); } } });
    const sendBtn = el('button', { id: `ms-send-${i}`, type: 'button', class: 'small ms-send', onclick: () => sendMultiSlot(i) }, `发送 ${i}`);
    const row = el('div', { id: `ms-row-${i}`, class: 'ms-row' }, chk, nameInput, dataInput, sendBtn);
    slotNodes.push({ row, chk, nameInput, dataInput, sendBtn }); nodes.push(row);
  }
  box.replaceChildren(...nodes);
}

async function handleImportFile(file) {
  if (!file || !canEdit() || syncPromise || confirmingSync) return;
  const token = ++importGeneration, generation = draftGeneration, seq = localEditSeq;
  const live = () => token === importGeneration && generation === draftGeneration && seq === localEditSeq;
  if (file.size > 2 * 1024 * 1024) { setNote('✕ 导入失败：JSON 文件超过 2 MiB'); return; }
  try {
    // File.text() replaces invalid UTF-8; a strict import must reject it instead.
    const text = new TextDecoder('utf-8', { fatal: true }).decode(await file.arrayBuffer());
    if (!live() || !canEdit() || syncPromise) return;
    const result = normalizeMultiSend(JSON.parse(text));
    if (result.error) { setNote(`✕ 导入校验未通过：${result.error}`); toast(`导入失败：${result.error}`); return; }
    cfg = result.value; draftGeneration++;
    const importedGeneration = draftGeneration, pages = cfg.pages.length;
    markDirtyAndScheduleSync();
    const synced = await flushMultiSendSync(false);
    if (importedGeneration !== draftGeneration || token !== importGeneration) return;
    if (synced) { setNote(`✓ 已导入并同步 ${pages} 页多条发送配置（保存工程后落盘）`); toast('已导入多条发送条目'); }
    else setNote(`✕ 已读入 ${pages} 页本地草稿，但尚未同步至工程；请检查同步提示后重试或导出保留草稿`);
  } catch (e) {
    if (live()) setNote(`✕ 导入失败：文件不是有效的 UTF-8 JSON（${e.message || '解析错误'}）`);
  }
}

export function importMultiSendObject(obj) {
  if (!canEdit() || syncPromise || confirmingSync) return { error: '请先停止任务或等待当前同步完成' };
  const result = normalizeMultiSend(obj);
  if (result.error) { setNote(`✕ 导入校验未通过：${result.error}`); return result; }
  importGeneration++; draftGeneration++;
  cfg = result.value; markDirtyAndScheduleSync();
  return { ok: true, pages: cfg.pages.length };
}

export function exportMultiSendJson() {
  const content = `${JSON.stringify({ schema: 'edt.multiSend.v1', multiSend: serializeMultiSend(cfg) }, null, 2)}\n`;
  const ok = downloadTextFile('linkscope-multisend.json', content);
  if (ok) setNote('✓ 已导出 linkscope-multisend.json');
  return content;
}

function extractShortcutDigit(e) {
  if (e.keyCode === 229) return -1;
  if (typeof e.key === 'string' && /^[0-9]$/.test(e.key)) return Number(e.key);
  return -1;
}

export function initMultiSend() {
  buildSlotsDom(); loadFromProject({ cause: 'snapshot' });
  function defaultOption(id, value) {
    const node = $(id);
    if (!node || node.value) return;
    node.value = value;
    if (node.dispatchEvent) node.dispatchEvent(new Event('change'));
    else emit('frameOpts', currentFrameOptions());
  }
  for (const [id, key] of [['ms-hex', 'hexMode'], ['ms-newline', 'appendNewline'], ['ms-checksum', 'appendChecksum'], ['ms-keys', 'numpadShortcut']]) {
    $(id)?.addEventListener('change', e => {
      if (!canEdit()) { render(); return; }
      cfg[key] = !!e.target.checked;
      if (key === 'appendNewline' && cfg[key]) defaultOption('send-newline', 'crlf');
      if (key === 'appendChecksum' && cfg[key]) defaultOption('send-checksum', 'sum8');
      markDirtyAndScheduleSync();
    });
  }
  $('ms-period')?.addEventListener('change', () => {
    if (!canEdit()) { render(); return; }
    const value = intField($('ms-period').value, 10, 3600000, '轮询周期');
    if (value.error) { setNote(`✕ ${value.error}`); $('ms-period').value = String(cfg.periodMs); return; }
    cfg.periodMs = value.value; markDirtyAndScheduleSync();
  });
  const click = (id, fn) => $(id)?.addEventListener('click', () => canEdit() ? fn() : undefined);
  click('ms-once', () => runCheckedSequence(false));
  click('ms-loop', () => runCheckedSequence(true));
  $('ms-stop')?.addEventListener('click', () => stopMultiSend('已停止多条发送（当前已提交操作仍可能完成）'));
  const go = page => { if (page !== cfg.activePage) { cfg.activePage = page; markDirtyAndScheduleSync(); } };
  click('ms-first', () => go(0));
  click('ms-prev', () => go(Math.max(0, cfg.activePage - 1)));
  click('ms-next', () => go(Math.min(cfg.pages.length - 1, cfg.activePage + 1)));
  click('ms-last', () => go(cfg.pages.length - 1));
  click('ms-add', () => {
    if (cfg.pages.length >= MAX_PAGES) return;
    cfg.pages.push(emptyPage()); cfg.activePage = cfg.pages.length - 1;
    markDirtyAndScheduleSync(); setNote(`已添加第 ${cfg.pages.length} 页（尚未同步）`);
  });
  click('ms-remove', () => {
    if (cfg.pages.length === 1) { cfg.pages = [emptyPage()]; cfg.activePage = 0; }
    else { cfg.pages.splice(cfg.activePage, 1); cfg.activePage = Math.min(cfg.activePage, cfg.pages.length - 1); }
    markDirtyAndScheduleSync(); setNote('已移除或清空当前页（尚未同步）');
  });
  click('ms-go', () => {
    const page = intField($('ms-jump').value, 1, cfg.pages.length, '页码');
    if (page.error) setNote(`✕ ${page.error}`); else go(page.value - 1);
  });
  click('ms-import-btn', () => { if (!syncPromise && !confirmingSync) $('ms-import')?.click(); });
  $('ms-import')?.addEventListener('change', async e => {
    const file = e.target.files?.[0]; e.target.value = '';
    if (file) await handleImportFile(file);
  });
  $('ms-export')?.addEventListener('click', () => { if (!isLocked()) exportMultiSendJson(); });
  click('ms-sync', () => flushMultiSendSync(true));
  click('ms-use-project', () => { if (!syncPromise && !confirmingSync) loadFromProject({ cause: 'adopt' }); });
  document.addEventListener?.('keydown', e => {
    if (!cfg.numpadShortcut || !canEdit() || e.repeat || e.isComposing || e.defaultPrevented || e.shiftKey || e.ctrlKey || e.metaKey) return;
    if (document.body?.classList.contains('drawer-open')) return;
    for (const dialog of document.querySelectorAll('dialog')) if (dialog.open) return;
    const digit = extractShortcutDigit(e), view = document.body?.dataset?.view || 'terminal';
    if (digit < 0 || !['terminal', 'waveform'].includes(view)) return;
    const active = document.activeElement;
    if (!e.altKey && (view !== 'terminal' || ['INPUT', 'TEXTAREA', 'SELECT'].includes(active?.tagName?.toUpperCase()) || active?.isContentEditable)) return;
    e.preventDefault(); sendMultiSlot(digit);
  });
  on('exclusiveSendStart', src => { if (src !== 'multi') stopMultiSend(); });
  on('sendMode', mode => { if (mode !== 'multi') stopMultiSend(); render(); });
  on('sendBusy', render);
  on('frameOpts', () => { stopMultiSend('发送选项已改变，多条发送已停止'); render(); });
  for (const topic of ['selection', 'peerSelect', 'gap']) on(topic, () => { stopMultiSend('目标或事件流改变，多条发送已停止'); render(); });
  on('runtime', () => { if (multiTask && !multiTask.valid()) stopMultiSend('通道不可发送，多条发送已停止'); render(); });
  on('sync', () => {
    if (S.sync !== 'ready') stopMultiSend();
    else if (localEditSeq !== syncedSeq && !syncBlocked && !syncPromise) {
      clearTimeout(syncTimer); syncTimer = setTimeout(() => flushMultiSendSync(), SYNC_DEBOUNCE_MS);
      syncTimer.unref?.();
    }
    render();
  });
  on('project', loadFromProject);
  render();
}
