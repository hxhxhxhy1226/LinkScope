// state.js: page state built from GET /snapshot plus the numbered events
// (docs/API.md §3, §10). Modules subscribe with on(topic, fn).
import { big } from './util.js';
import { DISABLED } from './labels.js';

const listeners = new Map();
export function on(topic, fn) {
  if (!listeners.has(topic)) listeners.set(topic, new Set());
  listeners.get(topic).add(fn);
}
export function emit(topic, payload) {
  for (const fn of listeners.get(topic) || []) {
    try { fn(payload); } catch (e) { console.error(e); }
  }
}

const SERIES_LEN = 60;
const ERROR_FRAME_STATUS = new Set(['crc_error', 'malformed', 'unparsed', 'stale']);

export const S = {
  instanceId: null,
  lastEventId: 0n,          // last processed numbered event (BigInt)
  project: null,            // project document (file format)
  projectRevision: '0',
  projectDocumentRevision: '0', // includes validated settings acknowledged by HTTP
  projectEpoch: 0,         // increments on load / backend replacement; guards async drafts
  serverProjectGeneration: null,
  snapshotSerial: 0,       // local counter: catches POST replies delayed across a resync
  savedRevision: null,
  dirty: false,
  projectFile: null,
  lastJLinkRtt: null,       // persisted last J-Link RTT channel settings from backend
  runtimes: new Map(),      // channelId -> runtime object
  counters: new Map(),      // channelId -> {rxBytes, txBytes, rxEvents, txEvents} as BigInt
  errors: new Map(),        // channelId -> local observed error frame/line count
  frameStamps: new Map(),   // channelId -> recent event timestamps (ms) for frames/min
  throughput: {             // 60-second real-time throughput history (B/s)
    rx: new Array(SERIES_LEN).fill(0),
    tx: new Array(SERIES_LEN).fill(0),
    curRx: 0,
    curTx: 0,
  },
  channelMap: new Map(),    // channelId -> channel config (O(1) lookup)
  operations: new Map(),    // operationId -> latest operation object
  capabilities: {},
  limits: {},
  server: null,
  sessionExpiresAtUs: null,
  serverTimeUs: null,
  selectedChannelId: null,
  sync: 'starting',         // starting | syncing | ready | expired | shutdown | nosession
};

const TERMINAL = new Set(['succeeded', 'failed', 'cancelled']);
export const isTerminal = (op) => !!op && TERMINAL.has(op.state);
export const channels = () => (S.project ? S.project.channels : []);
export const channelById = (id) => S.channelMap.get(id) || channels().find((c) => c.id === id) || null;
export const runtime = (id) => S.runtimes.get(id) || null;
export const isLocked = () => S.sync === 'expired' || S.sync === 'shutdown' || S.sync === 'nosession';

export function channelErrors(id) {
  return S.errors.get(id) || 0;
}

export function totalErrors() {
  let sum = 0;
  for (const n of S.errors.values()) sum += n;
  return sum;
}

const FRAME_RING_CAP = 5000;

export function channelFrameRate(id) {
  const r = S.frameStamps.get(id);
  if (!r || !r.count) return 0;
  const cutoff = Date.now() - 60000;
  const { buf } = r;
  while (r.count > 0 && buf[r.head] < cutoff) {
    r.head = (r.head + 1) % FRAME_RING_CAP;
    r.count--;
  }
  return r.count;
}

function recordError(channelId) {
  if (!channelId) return;
  S.errors.set(channelId, (S.errors.get(channelId) || 0) + 1);
  emit('metrics', channelId);
}

function recordFrameStamp(channelId) {
  if (!channelId) return;
  let r = S.frameStamps.get(channelId);
  if (!r) {
    r = { buf: new Float64Array(FRAME_RING_CAP), head: 0, count: 0 };
    S.frameStamps.set(channelId, r);
  }
  const idx = (r.head + r.count) % FRAME_RING_CAP;
  r.buf[idx] = Date.now();
  if (r.count < FRAME_RING_CAP) r.count++;
  else r.head = (r.head + 1) % FRAME_RING_CAP;
}

// Called once per second from app.js (never auto-started at import time so Node tests exit cleanly).
export function tickThroughput() {
  S.throughput.rx.push(S.throughput.curRx);
  S.throughput.tx.push(S.throughput.curTx);
  if (S.throughput.rx.length > SERIES_LEN) S.throughput.rx.shift();
  if (S.throughput.tx.length > SERIES_LEN) S.throughput.tx.shift();
  S.throughput.curRx = 0;
  S.throughput.curTx = 0;
  emit('metrics', null);
}

function resetMetrics() {
  S.errors.clear();
  S.frameStamps.clear();
  S.throughput.rx.fill(0);
  S.throughput.tx.fill(0);
  S.throughput.curRx = 0;
  S.throughput.curTx = 0;
}

export function setSync(next) {
  if (isLocked() || S.sync === next) return;
  S.sync = next;
  emit('sync', next);
}

export function select(id) {
  if (S.selectedChannelId === id) return;
  S.selectedChannelId = id;
  emit('selection', id);
}

// Why nothing can be sent right now, before any channel-specific check (API.md §13).
export function sendLock() {
  if (S.sync === 'expired') return DISABLED.expired;
  if (S.sync === 'nosession') return DISABLED.nosession;
  if (S.sync === 'shutdown') return DISABLED.shutdown;
  if (S.sync !== 'ready') return DISABLED.syncing;
  return null;
}

function setRuntimes(list) {
  S.runtimes = new Map();
  S.counters = new Map();
  const validIds = new Set();
  for (const rt of list || []) {
    validIds.add(rt.id);
    S.runtimes.set(rt.id, { ...rt, peers: Array.isArray(rt.peers) ? [...rt.peers] : [] });
    const c = rt.counters || {};
    S.counters.set(rt.id, { rxBytes: big(c.rxBytes), txBytes: big(c.txBytes), rxEvents: big(c.rxEvents), txEvents: big(c.txEvents) });
  }
  for (const id of [...S.errors.keys()]) if (!validIds.has(id)) S.errors.delete(id);
  for (const id of [...S.frameStamps.keys()]) if (!validIds.has(id)) S.frameStamps.delete(id);
}

// A settings response may precede its SSE event. Never send a later edit with an
// older revision merely because that older event was delivered after the response.
export function advanceProjectRevision(revision) {
  if (!/^\d+$/.test(String(revision))) return;
  if (big(revision) > big(S.projectRevision)) {
    S.projectRevision = String(revision);
    S.dirty = true;
  }
}
export function confirmSettings(patch, revision) {
  if (!S.project || !/^\d+$/.test(String(revision))) return;
  if (big(revision) < big(S.projectDocumentRevision)) return;
  S.project = { ...S.project, ...patch };
  if (patch.multiSend === null) delete S.project.multiSend;
  S.projectDocumentRevision = String(revision);
  advanceProjectRevision(revision);
  S.dirty = true;
  emit('project', { cause: 'settingsConfirmed', projectRevision: String(revision) });
}
function setProject(src, preferFileSelection) {
  if (!preferFileSelection && big(src.projectRevision) < big(S.projectDocumentRevision)) return;
  S.project = src.project;
  S.projectDocumentRevision = String(src.projectRevision);
  S.channelMap = new Map((S.project && Array.isArray(S.project.channels) ? S.project.channels : []).map((c) => [c.id, c]));
  if (preferFileSelection) S.projectRevision = String(src.projectRevision);
  else advanceProjectRevision(src.projectRevision);
  S.savedRevision = src.savedRevision ?? null;
  S.dirty = !!src.dirty || big(S.projectRevision) > big(src.projectRevision);
  S.projectFile = src.projectFile ?? null;
  const fileSel = S.project.uiState && S.project.uiState.selectedChannelId;
  if (preferFileSelection && channelById(fileSel)) S.selectedChannelId = fileSel;
  else if (!channelById(S.selectedChannelId)) S.selectedChannelId = channelById(fileSel) ? fileSel : (channels()[0] ? channels()[0].id : null);
}

function storeOperation(op) {
  S.operations.delete(op.id);
  S.operations.set(op.id, op);
  if (S.operations.size > 1000) {
    for (const [id, o] of S.operations) {
      if (S.operations.size <= 800) break;
      if (isTerminal(o)) S.operations.delete(id);
    }
  }
}

function refreshModbusBusy(channelId) {
  const rt = S.runtimes.get(channelId);
  if (!rt) return;
  rt.modbusBusy = [...S.operations.values()].some((o) => o.kind === 'modbus' && o.channelId === channelId && !isTerminal(o));
  emit('runtime', channelId);
}

// Returns true when the snapshot belongs to a different backend instance.
export function applySnapshot(snap) {
  S.snapshotSerial++;
  const instanceChanged = S.instanceId !== null && S.instanceId !== snap.instanceId;
  const generation = snap.projectGeneration == null ? null : String(snap.projectGeneration);
  const projectChanged = generation !== null && S.serverProjectGeneration !== null && generation !== S.serverProjectGeneration;
  const identityChanged = S.project !== null && S.project.projectId !== snap.project?.projectId;
  if (S.instanceId === null || instanceChanged || projectChanged || identityChanged) S.projectEpoch++;
  S.serverProjectGeneration = generation;
  if (instanceChanged) resetMetrics();
  S.instanceId = snap.instanceId;
  S.lastEventId = big(snap.eventId);
  S.capabilities = snap.capabilities || {};
  S.limits = snap.limits || {};
  S.server = snap.server || null;
  S.sessionExpiresAtUs = (snap.session && snap.session.expiresAtUs) || null;
  S.serverTimeUs = snap.serverTimeUs || null;
  if (snap.lastJLinkRtt && typeof snap.lastJLinkRtt === 'object') {
    S.lastJLinkRtt = snap.lastJLinkRtt;
  }
  setProject(snap, S.project === null || instanceChanged || projectChanged || identityChanged);
  setRuntimes(snap.channels);
  S.operations = new Map();
  for (const op of snap.operations || []) storeOperation(op);
  emit('project', { cause: 'snapshot', projectRevision: snap.projectRevision, instanceChanged, projectChanged, projectEpoch: S.projectEpoch });
  emit('selection', S.selectedChannelId);
  return instanceChanged;
}

export function applyEvent(ev) {
  const rt = ev.channelId ? S.runtimes.get(ev.channelId) : null;
  switch (ev.type) {
    case 'data': {
      const c = S.counters.get(ev.channelId);
      const countNum = Number(ev.byteCount || 0);
      if (c) {
        const n = BigInt(ev.byteCount || 0);
        if (ev.direction === 'rx') { c.rxBytes += n; c.rxEvents += 1n; } else { c.txBytes += n; c.txEvents += 1n; }
      }
      if (ev.direction === 'rx') S.throughput.curRx += countNum;
      else S.throughput.curTx += countNum;
      recordFrameStamp(ev.channelId);
      emit('data', ev);
      emit('counters', ev.channelId);
      break;
    }
    case 'channel.state':
      if (!rt) break;
      rt.state = ev.state;
      rt.stateReason = ev.stateReason ?? null;
      rt.endpoint = ev.endpoint ?? null;
      rt.modemLines = ev.modemLines ?? null;
      if (ev.state === 'stopped' || ev.state === 'error') {
        rt.peers = [];
        rt.can = null;
      } else if ('can' in ev) {
        rt.can = ev.can ?? null;
      }
      emit('runtime', ev.channelId);
      break;
    case 'channel.lines':
      if (!rt) break;
      rt.modemLines = ev.modemLines ?? null;
      emit('runtime', ev.channelId);
      break;
    case 'peer.connected':
      if (rt && !rt.peers.some((p) => p.peerId === ev.peer.peerId)) rt.peers.push(ev.peer);
      emit('runtime', ev.channelId);
      emit('peer', ev);
      break;
    case 'peer.disconnected':
      if (rt) rt.peers = rt.peers.filter((p) => p.peerId !== ev.peerId);
      emit('runtime', ev.channelId);
      emit('peer', ev);
      break;
    case 'peer.rejected': emit('peer', ev); break;
    case 'line.error':
      recordError(ev.channelId);
      emit('lineError', ev);
      break;
    case 'operation':
      storeOperation(ev.operation);
      if (ev.operation.kind === 'modbus' && ev.operation.channelId) {
        refreshModbusBusy(ev.operation.channelId);
        if (ev.operation.state === 'failed') recordError(ev.operation.channelId);
      }
      emit('operation', ev.operation);
      break;
    case 'modbus.frame':
      if (ERROR_FRAME_STATUS.has(ev.status)) recordError(ev.channelId);
      emit('frame', ev);
      break;
    case 'can.frame': {
      const c = S.counters.get(ev.channelId);
      const byteLen = ev.frameType === 'remote' ? 0 : Number(ev.dlc || 0);
      if (c) {
        const n = BigInt(byteLen);
        if (ev.direction === 'tx') { c.txBytes += n; c.txEvents += 1n; } else { c.rxBytes += n; c.rxEvents += 1n; }
      }
      if (ev.direction === 'tx') S.throughput.curTx += byteLen;
      else S.throughput.curRx += byteLen;
      recordFrameStamp(ev.channelId);
      emit('canFrame', ev);
      emit('counters', ev.channelId);
      break;
    }
    case 'can.status': {
      if (rt) {
        rt.can = {
          ...(rt.can || {}),
          channelCount: ev.channelCount,
          subChannels: Array.isArray(ev.subChannels) ? ev.subChannels : [],
        };
      }
      emit('canStatus', ev);
      emit('runtime', ev.channelId);
      break;
    }
    case 'can.error':
      recordError(ev.channelId);
      emit('canError', ev);
      break;
    case 'can.txTask':
      if (rt) rt.can = { ...(rt.can || {}), txTask: ev };
      emit('canTxTask', ev);
      break;
    case 'can.capture':
      if (rt) rt.can = { ...(rt.can || {}), capture: ev };
      emit('canCapture', ev);
      break;
    case 'can.detect':
      if (rt) rt.can = { ...(rt.can || {}), detect: ev };
      emit('canDetect', ev);
      break;
    case 'project.updated': {
      const before = S.selectedChannelId;
      if (ev.cause === 'load') { S.projectEpoch++; resetMetrics(); }
      if (ev.projectGeneration != null) S.serverProjectGeneration = String(ev.projectGeneration);
      setProject(ev, ev.cause === 'load');
      setRuntimes(ev.channels);
      emit('project', ev);
      if (before !== S.selectedChannelId) emit('selection', S.selectedChannelId);
      break;
    }
    case 'project.saved':
      advanceProjectRevision(ev.projectRevision);
      S.savedRevision = ev.savedRevision ?? null;
      S.dirty = !!ev.dirty || big(S.projectRevision) > big(ev.projectRevision);
      S.projectFile = ev.projectFile ?? null;
      emit('project', ev);
      break;
    default: break; // unknown types are ignored; the cursor still advances
  }
}
