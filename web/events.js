// events.js: event stream (docs/API.md §10, ARCHITECTURE.md 事件流 items 2–4).
// One single-use ticket per connection; numbered events arrive in onmessage, control
// events through addEventListener. On any error the stream is closed at once and a new
// ticket is signed from the last processed ID (backoff 1, 2, 5, 10 s). 15 s without
// any message counts as a drop. Gaps get a notice and a fresh snapshot.
import { api } from './api.js';
import { S, on, emit, setSync, applyEvent, applySnapshot } from './state.js';
import { reconcile } from './ops.js';

const BACKOFF_MS = [1000, 2000, 5000, 10000];
const WATCHDOG_MS = 15000;
let source = null;
let attempt = 0;
let retryTimer = 0;
let watchdog = 0;
let lastActivityAt = 0;
let stopped = true;
let generation = 0;
let handlers = { onExpired() {}, onShutdown() {}, onSnapshot() {} };

on('settingsConflict', () => { if (!stopped) resync('settings_revision_conflict'); });

export function startEvents(h) {
  handlers = { ...handlers, ...h };
  stopped = false;
  attempt = 0;
  connect();
}

export function stopEvents() {
  stopped = true;
  generation++;
  closeSource();
  clearTimeout(retryTimer);
}

function closeSource() {
  clearTimeout(watchdog);
  watchdog = 0;
  if (source) { source.close(); source = null; }
}

const nextDelay = () => BACKOFF_MS[Math.min(attempt++, BACKOFF_MS.length - 1)];

function scheduleRetry(fn) {
  if (stopped) return;
  clearTimeout(retryTimer);
  retryTimer = setTimeout(fn, nextDelay());
}

function drop() {
  closeSource();
  setSync('syncing');
  scheduleRetry(connect);
}

function scheduleWatchdog(src, delayMs) {
  clearTimeout(watchdog);
  watchdog = setTimeout(() => {
    if (source !== src) return;
    const elapsed = Date.now() - lastActivityAt;
    if (elapsed >= WATCHDOG_MS) drop();
    else scheduleWatchdog(src, Math.max(50, WATCHDOG_MS - elapsed));
  }, delayMs);
}

function armWatchdog(src) {
  lastActivityAt = Date.now();
  if (!watchdog) scheduleWatchdog(src, WATCHDOG_MS);
}

function parse(raw) {
  try { return JSON.parse(raw); } catch { return null; }
}

async function connect() {
  if (stopped) return;
  const gen = ++generation;
  closeSource();
  setSync('syncing');
  let ticket;
  try {
    const body = { instanceId: S.instanceId, afterEventId: S.lastEventId.toString() };
    ticket = (await api('POST', '/events-ticket', body)).data.ticket;
  } catch (e) {
    if (gen !== generation || stopped || e.status === 401) return;
    if (e.status === 409 && e.code === 'resync_required') { resync(e.detail.reason || 'resync_required'); return; }
    if (e.status === 409 && e.code === 'shutting_down') { handlers.onShutdown(); return; }
    scheduleRetry(connect); // 429 quota_exceeded, network failure, 5xx
    return;
  }
  if (gen !== generation || stopped) return;
  open(ticket, gen);
}

function open(ticket, gen) {
  const src = new EventSource(`/api/v1/events?ticket=${encodeURIComponent(ticket)}`);
  source = src;
  const live = () => source === src && gen === generation && !stopped;
  armWatchdog(src);
  src.onmessage = (m) => {
    if (!live()) return;
    armWatchdog(src);
    numbered(m.data);
  };
  // EventSource cannot read the HTTP status (401 invalid_ticket looks like a network
  // error). Close explicitly so the browser never reconnects with the used ticket.
  src.onerror = () => { if (live()) drop(); };
  src.addEventListener('heartbeat', () => { if (live()) armWatchdog(src); });
  src.addEventListener('ready', (m) => {
    if (!live()) return;
    armWatchdog(src);
    const d = parse(m.data);
    if (d && d.instanceId && d.instanceId !== S.instanceId) { resync('instance_changed'); return; }
    attempt = 0;
    setSync('ready');
  });
  src.addEventListener('resync_required', (m) => {
    if (!live()) return;
    const d = parse(m.data);
    resync((d && d.reason) || 'resync_required');
  });
  src.addEventListener('session_expired', () => { if (live()) { closeSource(); handlers.onExpired(); } });
  src.addEventListener('shutdown', () => { if (live()) { closeSource(); handlers.onShutdown(); } });
}

function numbered(raw) {
  const ev = parse(raw);
  if (!ev || typeof ev.eventId !== 'string' || !/^\d+$/.test(ev.eventId)) return;
  const id = BigInt(ev.eventId);
  if (id <= S.lastEventId) return;                                    // duplicate
  if (id !== S.lastEventId + 1n) { resync('sequence_gap'); return; }  // IDs are consecutive
  S.lastEventId = id;
  applyEvent(ev);
}

// Mark the gap, take a fresh snapshot and sign a ticket from its cursor.
function resync(reason) {
  generation++;
  closeSource();
  setSync('syncing');
  emit('gap', reason);
  refetch();
}

async function refetch() {
  if (stopped) return;
  const gen = ++generation;
  try {
    const { data } = await api('GET', '/snapshot');
    if (gen !== generation || stopped) return;
    const changed = applySnapshot(data);
    handlers.onSnapshot(data, changed);
    reconcile(changed);
    connect();
  } catch (e) {
    if (gen !== generation || stopped || e.status === 401) return;
    scheduleRetry(refetch);
  }
}
