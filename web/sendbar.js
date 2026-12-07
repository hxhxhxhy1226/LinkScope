// One byte pipeline and transmitter for all send surfaces. Never retries a write.
import { $, option, bytesToB64, toHex, jsonBytes, intField, onFrame, toast } from './util.js';
import { api, seg, errorText } from './api.js';
import { S, on, emit, select, sendLock, channelById, runtime, isLocked } from './state.js';
import { DISABLED, channelName, hostPort } from './labels.js';
import { track, isWaiting, reconcile, writtenText } from './ops.js';
import { selectedPeer } from './channels.js';
import { buildFramePayload, CHECKSUM_LABEL } from './checksum.js';

const FOLD_KEY = 'edt.composerFolded';
const results = new Map(), history = [];
let historyIndex = -1, draft = null, activeSubmission = null, submissionSeq = 0, loopTask = null, currentMode = 'single';
let automationTask = null, resultEpoch = S.projectEpoch, composerFolded = false;
const submissionLive = (sub) => !!sub && S.projectEpoch === sub.epoch && S.instanceId === sub.instanceId;
const isPosting = () => submissionLive(activeSubmission);
const busyChanged = () => emit('sendBusy', isPosting() || !!automationTask?.active);
function dropStaleSubmission() {
  if (activeSubmission && !submissionLive(activeSubmission)) {
    activeSubmission = null;
    busyChanged();
  }
}
on('project', dropStaleSubmission);
const encoding = () => document.querySelector('input[name="send-enc"]:checked')?.value || 'hex';
const presets = () => S.project?.presets || [];
const setText = (n, t) => { if (n && n.textContent !== t) n.textContent = t; };
export function currentFrameOptions() {
  return { newline: $('send-newline')?.value || '', checksum: $('send-checksum')?.value || '',
    checksumSkip: Number($('send-cs-skip')?.value || 0) };
}
export const captureSendTarget = () => ({ channelId: S.selectedChannelId, peerId: selectedPeer(S.selectedChannelId) });
export function evaluateTargetBytes(n, { target = captureSendTarget(), ignorePosting = false, task = null } = {}) {
  const ch = channelById(target.channelId), no = (reason) => ({ ch, reason });
  if (sendLock()) return no(sendLock());
  if (automationTask?.active && automationTask !== task) return no('自动发送任务进行中，请先停止');
  if (task && (task !== automationTask || !task.active)) return no('发送任务已停止');
  if (!ch) return no(DISABLED.noChannel);
  if (!S.capabilities.rawSend?.[ch.type]) return no(ch.type === 'canFd' ? 'CAN 通道请在左侧“CAN”工作台收发帧' : DISABLED.unsupported);
  const rt = runtime(ch.id);
  if (!rt || rt.state !== 'running') return no(DISABLED.notRunning);
  if (ch.type === 'tcpServer' && (!target.peerId || !rt.peers.some(p => p.peerId === target.peerId))) return no(DISABLED.needPeer);
  if (ch.type === 'udp' && !ch.settings.remoteAddress) return no(DISABLED.noRemote);
  if (rt.modbusBusy) return no(DISABLED.modbusBusy);
  if (activeSubmission && !submissionLive(activeSubmission)) dropStaleSubmission();
  if (isPosting() && !ignorePosting) return no('上一笔发送尚未结束');
  if (!n && ch.type !== 'udp') return no('数据为空');
  const max = ch.type === 'udp' ? S.limits.maxUdpDatagramBytes : S.limits.maxSendBytes;
  if (max && n > max) return no(`超过单次上限 ${max} 字节`);
  const shell = { encoding: 'base64', data: '', ...(ch.type === 'tcpServer' ? { peerId: target.peerId } : {}) };
  if (jsonBytes(shell) + 4 * Math.ceil(n / 3) > (S.limits.maxJsonBodyBytes || 1048576)) return no('编码后请求体超过 1 MiB，请分包发送');
  return { ch, shell, reason: null };
}
function decode() { return buildFramePayload($('send-data').value, { encoding: encoding(), ...currentFrameOptions() }); }
function evaluate() {
  const input = decode(), st = evaluateTargetBytes(input.bytes.length);
  return { input, ...st, reason: input.error && (!st.reason || st.reason === '数据为空') ? '输入有误' : st.reason };
}
const refresh = onFrame(() => {
  if (!$('send-data')) return;
  const st = evaluate(), b = st.input.bytes;
  $('send-data').placeholder = { hex: 'Hex 字节，例如 AA 55 C9 01 01', text: 'UTF-8 文本，例如 help', base64: '标准 Base64，例如 AQMA' }[encoding()];
  const tags = [st.input.checksumBytes?.length ? `校验 ${toHex(st.input.checksumBytes)}` : '',
    st.input.newlineBytes?.length ? `帧尾 ${toHex(st.input.newlineBytes)}` : ''].filter(Boolean);
  const previewText = st.input.error ? `✕ ${st.input.error}，不会发送任何字节` :
    `最终 ${b.length} 字节${tags.length ? `（${tags.join(' + ')}）` : ''}：${b.length ? toHex(b, 64) + (b.length > 64 ? ' …' : '') : '（空）'}`;
  $('send-preview').classList.toggle('bad', !!st.input.error);
  setText($('send-preview'), previewText);
  $('send-preview').title = previewText;
  setText($('send-byte-info'), st.input.error ? '格式错误' : `${b.length} 字节`);
  $('send-btn').setAttribute('aria-disabled', String(!!st.reason));
  $('send-preview').hidden = currentMode !== 'single';
  $('send-reason').hidden = !st.reason || currentMode !== 'single';
  setText($('send-reason'), st.reason ? `⊘ 不可发送：${st.reason}` : '');
  $('send-newline').disabled = isLocked();
  if ($('send-checksum')) $('send-checksum').disabled = isLocked();
  if ($('send-cs-skip-wrap')) $('send-cs-skip-wrap').hidden = !$('send-checksum')?.value;
  if ($('send-cs-skip')) $('send-cs-skip').disabled = isLocked();
  if ($('send-loop-chk')) { $('send-loop-chk').checked = !!loopTask?.active; $('send-loop-chk').disabled = isLocked(); }
  setText($('send-result'), results.get(S.selectedChannelId) || '');
});
export function setSendResult(id, text) { results.set(id, text); refresh(); }
function resultText(op) {
  if (!op) return '结果未知（未自动重发）';
  const r = op.result || {}, to = r.peerId ? ` → ${r.peerId}` : r.remoteAddress ? ` → ${hostPort(r.remoteAddress, r.remotePort)}` : '';
  if (op.state === 'succeeded') return `✓ ${writtenText(op)}${to}`;
  return `${op.state === 'cancelled' ? '已取消' : `✕ ${op.error?.message || '发送失败'}`}（${writtenText(op)}，未自动重发）`;
}
// wait=false lets a manual button return on acceptance; the shared gate remains held
// until the terminal operation arrives. Automated sequences always await completion.
export async function sendRawBytes(bytes, { target = captureSendTarget(), wait = true, task = null } = {}) {
  if (!(bytes instanceof Uint8Array)) return { ok: false, reason: '无效的字节缓冲', notSubmitted: true, unknown: false };
  const st = evaluateTargetBytes(bytes.length, { target, task });
  if (st.reason) return { ok: false, reason: st.reason, notSubmitted: true, unknown: false };
  const id = st.ch.id, epoch = S.projectEpoch, instanceId = S.instanceId, snapSerial = S.snapshotSerial;
  const token = { id: ++submissionSeq, epoch, instanceId };
  activeSubmission = token;
  const live = () => S.projectEpoch === epoch && S.instanceId === instanceId;
  const releaseGate = () => {
    if (activeSubmission === token) {
      activeSubmission = null;
      busyChanged();
    }
  };
  busyChanged(); refresh();
  setSendResult(id, '正在提交…');
  try {
    const { status, data } = await api('POST', `/channels/${seg(id)}/send`, { ...st.shell, data: bytesToB64(bytes) });
    if (!live()) {
      releaseGate();
      return { ok: false, op: null, reason: '结果未知（工程或会话已切换）', accepted: true, notSubmitted: false, unknown: true };
    }
    const queuedOp = data?.operation;
    if (status === 202) setSendResult(id, '已排队');
    let resolve;
    const finished = new Promise(r => { resolve = r; });
    track(queuedOp, op => {
      releaseGate();
      if (!live()) {
        resolve({ ok: false, op: null, reason: '结果未知（工程或会话已切换）', accepted: true, notSubmitted: false, unknown: true });
        return;
      }
      setSendResult(id, resultText(op));
      const value = op?.bytesWritten;
      const validType = typeof value === 'number' ? Number.isSafeInteger(value) : typeof value === 'string' && /^\d+$/.test(value);
      const count = validType ? Number(value) : null;
      const known = count !== null && Number.isSafeInteger(count) && count >= 0 && count <= bytes.length;
      const ok = op?.state === 'succeeded' && known && count === bytes.length;
      const reason = op?.error?.message || (!op ? '结果未知' : !known ? '写出字节数未知'
        : !ok ? `发送未完成（本地已确认 ${count} / ${bytes.length} 字节）` : null);
      resolve({ ok, op, reason, accepted: true, notSubmitted: false, unknown: !op || !known });
    });
    // Same-epoch resync during POST can miss the terminal SSE event before 202 installs
    // the waiter; reconcile(false) recovers retained status via read-only GET only.
    if (queuedOp?.id && isWaiting(queuedOp.id) && S.snapshotSerial !== snapSerial) {
      reconcile(false);
    }
    return wait ? await finished : { accepted: true };
  } catch (e) {
    releaseGate();
    const unknown = e.status === 0 || e.status >= 500;
    if (live()) setSendResult(id, `${unknown ? '结果未知' : '未发送'}：${errorText(e)}（未自动重发）`);
    return { ok: false, reason: errorText(e), notSubmitted: !unknown, unknown };
  } finally { refresh(); }
}
// An automation owns the sender during both native I/O and inter-command delay.
// Manual sends cannot slip into a frozen sequence. Stop only cancels future work;
// the separate posting gate stays held until an accepted write reaches a terminal result.
export function createSendTask(source) {
  const target = captureSendTarget(), epoch = S.projectEpoch, instanceId = S.instanceId;
  const precheck = evaluateTargetBytes(1, { target });
  let active = !precheck.reason, reason = precheck.reason, timer = 0, wake = null;
  const task = { target, source, get active() { return active; }, get reason() { return reason; },
    stop(why = '') {
      const wasActive = active;
      active = false; if (why) reason = why;
      clearTimeout(timer); wake?.(); wake = null;
      if (automationTask === task) automationTask = null;
      if (wasActive) busyChanged();
    },
    valid() {
      if (!active) return false;
      const current = captureSendTarget();
      const invalid = S.projectEpoch !== epoch || S.instanceId !== instanceId
        || current.channelId !== target.channelId || current.peerId !== target.peerId;
      const st = invalid ? { reason: '发送目标或工程已改变' }
        : evaluateTargetBytes(1, { target, ignorePosting: true, task });
      if (st.reason) task.stop(st.reason);
      return active;
    },
    delay(ms) { return new Promise(resolve => {
      if (!active || !ms) { resolve(); return; }
      wake = resolve; timer = setTimeout(() => { wake = null; resolve(); }, ms);
    }); },
  };
  if (active) { automationTask = task; emit('exclusiveSendStart', source); busyChanged(); }
  return task;
}
export function stopSingleLoop(message = '') {
  if (!loopTask) return;
  const task = loopTask; loopTask = null;
  if (message) toast(message);
  task.stop(); refresh();
}
async function startLoop() {
  const st = evaluate(), p = intField($('send-loop-ms').value, 10, 3600000, '循环间隔');
  if (st.reason || p.error) { toast(st.reason || p.error); refresh(); return; }
  const task = createSendTask('single');
  if (!task.active) { toast(task.reason); refresh(); return; }
  loopTask = task; refresh();
  // Freeze bytes at start, so editing never changes an already running sequence.
  const bytes = st.input.bytes;
  try {
    while (task.valid()) {
      const r = await sendRawBytes(bytes, { target: task.target, task });
      if (!r.ok) { if (loopTask === task) toast(`单条循环停止：${r.reason || '发送未完成'}`); break; }
      await task.delay(p.value);
    }
  } finally { if (loopTask === task) loopTask = null; task.stop(); refresh(); }
}
async function send() {
  const st = evaluate(); if (st.reason) return;
  const entry = { encoding: encoding(), ...currentFrameOptions(), data: $('send-data').value };
  if (JSON.stringify(history.at(-1)) !== JSON.stringify(entry)) { history.push(entry); if (history.length > 30) history.shift(); }
  historyIndex = -1; draft = null;
  await sendRawBytes(st.input.bytes, { wait: false });
}
function applyEntry(e) {
  stopSingleLoop('发送内容已改变，循环停止');
  document.querySelector(`input[name="send-enc"][value="${e.encoding}"]`).checked = true;
  $('send-data').value = e.data;
  $('send-newline').value = e.newline || '';
  if ($('send-checksum')) $('send-checksum').value = e.checksum || '';
  if ($('send-cs-skip')) $('send-cs-skip').value = String(e.checksumSkip || 0);
  refresh();
}
function stepHistory(delta) {
  if (!history.length) return;
  if (historyIndex < 0) {
    if (delta > 0) return;
    draft = { encoding: encoding(), ...currentFrameOptions(), data: $('send-data').value };
    historyIndex = history.length - 1;
  } else historyIndex = Math.max(0, historyIndex + delta);
  if (historyIndex >= history.length) { historyIndex = -1; applyEntry(draft); draft = null; }
  else applyEntry(history[historyIndex]);
}
function renderPresets() {
  $('send-preset').replaceChildren(option('', presets().length ? '填入预设…' : '（无预设）'),
    ...presets().map(p => option(p.id, p.channelId && channelById(p.channelId) ? `${p.name} · ${channelName(channelById(p.channelId))}` : p.name)));
  $('send-preset').disabled = !presets().length || isLocked();
}
export async function dispatchRawSend(channelId, bytes, { peerId = null, wait = true } = {}) {
  return sendRawBytes(bytes, { target: { channelId, peerId }, wait });
}

function setComposerFolded(folded, persist = false) {
  composerFolded = !!folded;
  const cmp = $('composer');
  if (cmp) cmp.classList.toggle('folded', composerFolded);
  const btn = $('btn-cmp-fold');
  if (btn) {
    btn.setAttribute('aria-expanded', String(!composerFolded));
    btn.title = composerFolded ? '展开发送区' : '收起发送区以增大数据显示空间';
  }
  setText($('btn-cmp-fold-text'), composerFolded ? '展开' : '收起');
  if (persist) {
    try {
      if (composerFolded) localStorage.setItem(FOLD_KEY, '1');
      else localStorage.removeItem(FOLD_KEY);
    } catch { /* storage disabled */ }
  }
}

export function switchSendMode(mode) {
  currentMode = mode;
  if (composerFolded) setComposerFolded(false, true);
  for (const r of document.querySelectorAll('input[name="send-mode"]')) r.checked = r.value === mode;
  for (const k of ['single', 'multi', 'file']) if ($(`cmp-pane-${k}`)) $(`cmp-pane-${k}`).hidden = k !== mode;
  if ($('cmp-single-tools')) $('cmp-single-tools').hidden = mode === 'file';
  for (const id of ['send-enc-seg', 'send-preset-wrap', 'send-loop-wrap', 'send-byte-info']) {
    if ($(id)) $(id).hidden = mode !== 'single';
  }
  stopSingleLoop(); emit('sendMode', mode); refresh();
}
export function fillSendbar(p) {
  switchSendMode('single');
  if (p.channelId && channelById(p.channelId)) select(p.channelId);
  const radio = document.querySelector(`input[name="send-enc"][value="${p.encoding}"]`);
  if (radio) radio.checked = true;
  $('send-data').value = p.data; refresh(); $('send-data').focus();
}
export function initSendbar() {
  let storedFold = false;
  try { storedFold = localStorage.getItem(FOLD_KEY) === '1'; } catch { /* storage disabled */ }
  setComposerFolded(storedFold, false);
  $('btn-cmp-fold')?.addEventListener('click', () => setComposerFolded(!composerFolded, true));
  for (const [id, key, allowed] of [['send-newline', 'edt.sendNewline', ['', 'crlf', 'lf', 'cr']],
    ['send-checksum', 'edt.sendChecksum', Object.keys(CHECKSUM_LABEL)], ['send-cs-skip', 'edt.sendCsSkip', ['0', '1', '2', '3', '4']]]) {
    const node = $(id); if (!node) continue;
    try { const v = localStorage.getItem(key); if (allowed.includes(v)) node.value = v; } catch { /* storage disabled */ }
    node.addEventListener('change', () => {
      stopSingleLoop('发送选项已改变，循环停止');
      try { localStorage.setItem(key, node.value); } catch { /* storage disabled */ }
      emit('frameOpts', currentFrameOptions()); refresh();
    });
  }
  for (const r of document.querySelectorAll('input[name="send-mode"]')) r.addEventListener('change', () => { if (r.checked) switchSendMode(r.value); });
  for (const r of document.querySelectorAll('input[name="send-enc"]')) r.addEventListener('change', () => { stopSingleLoop(); refresh(); });
  $('send-data').addEventListener('input', () => { stopSingleLoop(); historyIndex = -1; draft = null; refresh(); });
  $('send-data').addEventListener('keydown', e => {
    if (e.defaultPrevented || e.repeat || e.isComposing) return;
    if (e.key === 'Enter' && (e.ctrlKey || e.metaKey)) { e.preventDefault(); send(); }
    else if (e.altKey && e.key === 'ArrowUp') { e.preventDefault(); stepHistory(-1); }
    else if (e.altKey && e.key === 'ArrowDown') { e.preventDefault(); stepHistory(1); }
  });
  $('send-btn').addEventListener('click', send);
  $('send-loop-chk')?.addEventListener('change', () => { if ($('send-loop-chk').checked) startLoop(); else stopSingleLoop(); });
  $('send-loop-ms')?.addEventListener('input', () => { stopSingleLoop('循环间隔已改变，循环停止'); refresh(); });
  $('send-preset').addEventListener('change', e => { const p = presets().find(p => p.id === e.target.value); e.target.value = ''; if (p) fillSendbar(p); });
  on('sendBusy', refresh);
  on('exclusiveSendStart', src => { if (src !== 'single') stopSingleLoop(); });
  for (const t of ['selection', 'peerSelect', 'gap']) on(t, () => { stopSingleLoop('目标或事件流改变，循环停止'); refresh(); });
  on('runtime', () => { if (loopTask && !loopTask.valid()) stopSingleLoop('通道不可发送，循环停止'); refresh(); });
  on('sync', () => { if (S.sync !== 'ready') stopSingleLoop(); refresh(); });
  on('project', e => {
    if (e.cause === 'load' || resultEpoch !== S.projectEpoch) { resultEpoch = S.projectEpoch; results.clear(); stopSingleLoop(); }
    renderPresets(); refresh();
  });
  renderPresets(); refresh();
}
