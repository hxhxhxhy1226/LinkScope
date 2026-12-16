// Behavioral regression tests for CAN / CANFD helpers, channel dialog and CAN workbench.
// Zero external dependencies; runs in Node >= 20 (`node --test tests/test_canfd.mjs`).
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { test } from 'node:test';

class FakeElement {
  constructor(tag = 'div') {
    this.tagName = tag.toUpperCase();
    this.value = '';
    this._text = '';
    this.children = [];
    this.attributes = new Map();
    this.events = new Map();
    this.dataset = {};
    this.style = {};
    this.checked = false;
    this.disabled = false;
    this.hidden = false;
    this.scrollTop = 0;
    this.scrollHeight = 0;
    this.clientHeight = 100;
    this.classes = new Set();
    this.classList = {
      add: (...cls) => { for (const c of cls) this.classes.add(c); },
      remove: (...cls) => { for (const c of cls) this.classes.delete(c); },
      toggle: (cls, force) => {
        const next = force === undefined ? !this.classes.has(cls) : !!force;
        if (next) this.classes.add(cls); else this.classes.delete(cls);
        return next;
      },
      contains: (cls) => this.classes.has(cls),
    };
    this.isConnected = true;
  }
  set className(v) {
    this._className = String(v);
    this.classes = new Set(String(v).split(/\s+/).filter(Boolean));
  }
  get className() { return this._className || ''; }
  set textContent(v) {
    this._text = v == null ? '' : String(v);
    this.children = [];
  }
  get textContent() {
    if (!this.children.length) return this._text;
    return this._text + this.children.map((c) => (typeof c === 'object' && c !== null ? c.textContent : String(c))).join('');
  }
  addEventListener(type, fn) {
    if (!this.events.has(type)) this.events.set(type, []);
    this.events.get(type).push(fn);
  }
  fire(type, extra = {}) {
    const event = { target: this, preventDefault() {}, ...extra };
    return Promise.all((this.events.get(type) || []).map((fn) => fn(event)));
  }
  setAttribute(key, value) {
    this.attributes.set(key, String(value));
    if (key === 'id') elements.set(String(value), this);
  }
  getAttribute(key) { return this.attributes.get(key) ?? null; }
  removeAttribute(key) { this.attributes.delete(key); }
  replaceChildren(...nodes) {
    this._text = '';
    this.children = [];
    this.append(...nodes);
  }
  append(...nodes) {
    for (const node of nodes) {
      if (node && node.tagName === '#FRAGMENT') this.children.push(...node.children);
      else if (node !== null && node !== undefined && node !== false) this.children.push(node);
    }
  }
  remove() {}
  insertBefore(node, ref) {
    const idx = ref ? this.children.indexOf(ref) : -1;
    if (idx >= 0) this.children.splice(idx, 0, node);
    else this.children.push(node);
  }
  get childElementCount() { return this.children.length; }
  get firstElementChild() { return this.children[0] || null; }
  querySelector(selector) {
    const attrMatch = /^\[data-([a-zA-Z0-9_-]+)="([^"]+)"\]$/.exec(selector);
    if (attrMatch) {
      const [, key, val] = attrMatch;
      const visit = (nodes) => {
        for (const n of nodes) {
          if (!(n instanceof FakeElement)) continue;
          if (n.dataset[key] === val) return n;
          const inner = visit(n.children);
          if (inner) return inner;
        }
        return null;
      };
      return visit(this.children);
    }
    return null;
  }
  querySelectorAll() { return []; }
  contains(node) { return this === node || this.children.some((c) => c instanceof FakeElement && c.contains(node)); }
  focus() { document.activeElement = this; }
  click() { return this.fire('click'); }
  showModal() { this.open = true; }
  close() { this.open = false; this.fire('close'); }
}

const html = await readFile(new URL('../web/index.html', import.meta.url), 'utf8');
const elements = new Map([...html.matchAll(/\bid="([^"]+)"/g)].map((m) => [m[1], new FakeElement()]));
const get = (id) => elements.get(id);

globalThis.Node = FakeElement;
globalThis.document = {
  activeElement: null,
  documentElement: new FakeElement('html'),
  body: Object.assign(new FakeElement('body'), { dataset: { view: 'can' } }),
  getElementById: get,
  createElement: (tag) => new FakeElement(tag),
  createElementNS: (_ns, tag) => new FakeElement(tag),
  createDocumentFragment: () => new FakeElement('#fragment'),
  addEventListener: () => {},
  querySelector: () => null,
  querySelectorAll: (q) => q === 'dialog'
    ? [get('dlg-confirm'), get('dlg-channel'), get('dlg-can-info'), get('dlg-can-filters'), get('dlg-can-subcfg'), get('dlg-can-calc')]
    : [],
};
const frames = [];
globalThis.requestAnimationFrame = (fn) => { frames.push(fn); return frames.length; };
const flushFrames = () => { while (frames.length) frames.shift()(); };

const stored = new Map();
globalThis.sessionStorage = {
  getItem: (key) => stored.get(key) ?? null,
  setItem: (key, value) => stored.set(key, value),
  removeItem: (key) => stored.delete(key),
};
globalThis.localStorage = {
  getItem: () => null,
  setItem: () => {},
  removeItem: () => {},
};

let lastDownload = null;
globalThis.Blob = class FakeBlob {
  constructor(parts) { this.content = parts.join(''); }
};
globalThis.URL.createObjectURL = (blob) => { lastDownload = blob.content; return 'blob://mock'; };
globalThis.URL.revokeObjectURL = () => {};
// Patch createElement('a') so click() works seamlessly
const origCreate = globalThis.document.createElement;
globalThis.document.createElement = (tag) => {
  const n = origCreate(tag);
  if (tag === 'a') n.click = () => {};
  return n;
};
globalThis.document.body.append = () => {};

const moduleUrl = (name) => new URL(`../web/${name}.js`, import.meta.url);
const canCommon = await import(moduleUrl('can-common'));
const { S, applySnapshot, applyEvent, select, channelErrors } = await import(moduleUrl('state'));
const { useSession } = await import(moduleUrl('api'));
const { initDialogs } = await import(moduleUrl('dialogs'));
const { initChannelDialog, openChannelDialog } = await import(moduleUrl('channel-dialog'));
const { initCan, matchesCanFilter, computeCanDisplayRows, stopCanTx } = await import(moduleUrl('can'));

useSession({ token: 'can-test-token', instanceId: 'inst-can-1' });

const apiResponses = [];
const apiCalls = [];
globalThis.fetch = async (url, init = {}) => {
  const path = url.replace('/api/v1', '');
  const body = init.body ? JSON.parse(init.body) : null;
  apiCalls.push({ method: init.method || 'GET', path, body });
  const handler = apiResponses.shift();
  if (!handler) throw new Error(`Unexpected fetch: ${init.method || 'GET'} ${path}`);
  const out = typeof handler === 'function' ? handler(path, body, init) : handler;
  return {
    ok: (out.status || 200) < 400,
    status: out.status || 200,
    text: async () => JSON.stringify(out.body),
  };
};

initDialogs();
initChannelDialog();
initCan();
flushFrames();

await test('can-common pure helpers cover tables, DLC, ID/data math, merge key & CSV/TXT export', () => {
  assert.equal(canCommon.CAN_ARB_BAUDS.length, 15);
  assert.equal(canCommon.CAN_DATA_BAUDS.length, 11);
  assert.equal(canCommon.normalizeCanFdDlc(0), 0);
  assert.equal(canCommon.normalizeCanFdDlc(9), 12);
  assert.equal(canCommon.normalizeCanFdDlc(25), 32);
  assert.equal(canCommon.normalizeCanFdDlc(60), 64);

  assert.equal(canCommon.parseCanHexId('0x7FF', false).value, 0x7FF);
  assert.ok(canCommon.parseCanHexId('0x800', false).error);
  assert.equal(canCommon.parseCanHexId('1FFFFFFF', true).value, 0x1FFFFFFF);
  assert.ok(canCommon.parseCanHexId('20000000', true).error);

  const prep = canCommon.prepareCanData('AA BB', 8, false);
  assert.equal(prep.error, null);
  assert.equal(prep.hex, 'AA BB 00 00 00 00 00 00');
  assert.ok(canCommon.prepareCanData('01 02 03', 2, false).error);
  assert.deepEqual([...canCommon.prepareCanData('FF', 8, true).bytes], []);

  assert.equal(canCommon.incrementCanId(0x7FF, false), 0);
  assert.equal(canCommon.incrementCanId(0x1FFFFFFF, true), 0);
  assert.deepEqual(
    [...canCommon.incrementCanDataLe(new Uint8Array([0xFF, 0x01, 0, 0, 0, 0, 0, 0, 0xAA, 0xBB]))],
    [0x00, 0x02, 0, 0, 0, 0, 0, 0, 0xAA, 0xBB],
    'little-endian carry increments first 8 bytes and leaves bytes >=8 untouched',
  );

  const kRx = canCommon.canMergeKey({ subChannel: 0, direction: 'rx', format: 'standard', id: 0x100 });
  const kTx = canCommon.canMergeKey({ subChannel: 0, direction: 'tx', format: 'standard', id: 0x100 });
  assert.notEqual(kRx, kTx, 'opposite directions must never share a merge key');

  const sampleRows = [{
    seq: 1, count: 3, timeText: '12:00:00.001', direction: 'rx', subChannel: 0,
    id: 0x123, idHex: '0x123', frameType: 'data', format: 'standard', protocol: 'canfd', brs: true,
    dlc: 8, dataHex: '01 02 03 04 05 06 07 08',
  }];
  const csv = canCommon.formatCanCsv(sampleRows, false);
  assert.ok(csv.startsWith('\uFEFF序号,时间,方向,通道,帧ID,帧类型,帧格式,协议类型,长度,数据(HEX)'));
  assert.match(csv, /CAN0,0x123,数据帧,标准帧,CANFD\+BRS,8,01 02 03 04 05 06 07 08/);
  const txt = canCommon.formatCanTxt(sampleRows, true);
  assert.match(txt, /^次数/);
  assert.match(txt, /0x123/);

  // v0.9.0 Group Send & Error CSV helpers
  const defGrp = canCommon.defaultCanGroupSend(true);
  assert.equal(defGrp.items.length, 1);
  const normGrp = canCommon.normalizeCanGroupSend({
    periodMs: 0,
    repeatCount: -1,
    txMode: 2,
    items: [{ enabled: true, channelIndex: 9, id: 0x100, extended: false, remote: false, canfd: true, brs: true, dlc: 4, dataHex: 'AA BB', delayMs: 5 }],
  }, 2, true);
  assert.equal(normGrp.periodMs, 0);
  assert.equal(normGrp.items[0].channelIndex, 0);
  assert.equal(normGrp.items[0].dataHex, 'AA BB 00 00');
  const errCsv = canCommon.formatCanErrorCsv([{ seq: 1, timeText: '12:00:00.000', subChannel: 0, busState: 'busOff', txErrorCount: 255, rxErrorCount: 0, detail: 'Bus-Off' }]);
  assert.ok(errCsv.startsWith('\uFEFF序号,时间,通道,总线状态,TEC,REC,说明'));
  assert.match(errCsv, /总线关闭,255,0,Bus-Off/);
});

await test('channel-dialog scans ZQWL CAN devices, validates constraints and submits strict schema', async () => {
  assert.equal(get('ch-type-grid').children.length, 6);
  const canCard = get('ch-type-grid').children.find((c) => c.dataset.type === 'canFd');
  assert.ok(canCard);

  apiResponses.push({
    body: {
      devices: [{
        vid: 0x3562, pid: 0x0100, portName: 'COM7', friendlyName: 'ZQWL USB-CANFD (COM7)',
        modelCode: 'UCANFD-200', modelName: 'USB-CANFD 双通道', channelCount: 2,
        supportsCanFd: true, zlgDeviceType: 41, deviceIndex: 0,
      }],
      zlgDll: { available: false, path: '', message: 'not found' },
    },
  });

  openChannelDialog({ type: 'canFd' });
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(apiCalls.at(-1).path, '/can-devices');
  assert.equal(get('ch-can-chips').children.length, 1);

  // Click discovered ZQWL chip
  await get('ch-can-chips').children[0].click();
  assert.equal(get('ch-can-port').value, 'COM7');
  assert.equal(get('ch-can-devtype').value, '41');
  assert.equal(get('ch-can-chcount').value, '2');
  assert.equal(get('ch-can-sub-tabs').hidden, false);
  assert.equal(get('ch-can-sub-tabs').children.length, 2);

  // Native 533B mode supports nonIso while still restricting listenOnly
  const stdSel = get('ch-can-sub-std');
  const workSel = get('ch-can-sub-work');
  assert.equal(stdSel.children.find((o) => o.value === 'nonIso').disabled, false);
  assert.equal(workSel.children.find((o) => o.value === 'listenOnly').disabled, true);

  // Switch to CAN1 tab and change arbBaud to 1000000
  await get('ch-can-sub-tabs').children[1].click();
  get('ch-can-sub-arb').value = '1000000';
  await get('ch-can-sub-arb').fire('change');

  apiResponses.push((path, body) => {
    assert.equal(path, '/channels');
    assert.equal(body.type, 'canFd');
    assert.equal(body.settings.driverMode, 'native');
    assert.equal(body.settings.portName, 'COM7');
    assert.equal(body.settings.channelCount, 2);
    assert.equal(body.settings.channels.length, 2);
    assert.equal(body.settings.channels[1].arbBaud, 1000000);
    return {
      status: 201,
      body: {
        channel: { id: 'can-1', displayName: 'CAN 测试卡', type: 'canFd', settings: body.settings },
        projectRevision: '2',
      },
    };
  });

  get('ch-name').value = 'CAN 测试卡';
  await get('form-channel').fire('submit');
  assert.equal(get('dlg-channel').open, false);
  assert.equal(S.selectedChannelId, 'can-1');
});

await test('can.js handles SSE frames, 6 filters, direction-isolated merge, TX increment & modals', async () => {
  applySnapshot({
    instanceId: 'inst-can-1',
    eventId: '10',
    projectGeneration: '1',
    projectRevision: '2',
    capabilities: { can: true, rawSend: { canFd: false } },
    limits: { maxSendBytes: 1048576 },
    server: { name: 'EmbeddedDebugTerminal', version: '0.9.5' },
    session: { expiresAtUs: '9999999999999' },
    serverTimeUs: '1000000',
    project: {
      projectId: 'proj-1',
      projectName: 'CAN Test',
      channels: [{
        id: 'can-1',
        displayName: 'ZQWL Dual',
        type: 'canFd',
        settings: {
          driverMode: 'native',
          portName: 'COM7',
          deviceType: 41,
          deviceIndex: 0,
          channelCount: 2,
          saveToFlash: false,
          channels: [
            canCommon.defaultCanSubChannel(true),
            canCommon.defaultCanSubChannel(true),
          ],
        },
      }],
    },
    channels: [{
      id: 'can-1',
      state: 'stopped',
      peers: [],
      counters: { rxBytes: '0', txBytes: '0', rxEvents: '0', txEvents: '0' },
      can: null,
    }],
  });
  S.sync = 'ready';
  select('can-1');
  flushFrames();
  assert.equal(get('can-tx-sub').value, '0');
  assert.equal(get('can-flt-sub').value, '');

  // Live channel.state -> running with can metadata
  applyEvent({
    type: 'channel.state',
    channelId: 'can-1',
    state: 'running',
    stateReason: null,
    can: {
      driverMode: 'native',
      channelCount: 2,
      deviceInfo: { model: 'UCANFD-200U', firmwareVersion: 'V2.1', serialNumber: 'SN123456' },
      repeaterMode: 'disabled',
      subChannels: [
        { index: 0, open: true, busState: 'normal', txRateFps: 10, rxRateFps: 20, txErrorCount: 0, rxErrorCount: 0, busLoadPct: 12.5 },
        { index: 1, open: true, busState: 'normal', txRateFps: 0, rxRateFps: 0, txErrorCount: 0, rxErrorCount: 0, busLoadPct: 0.0 },
      ],
    },
  });
  flushFrames();
  assert.equal(get('can-sub-cards').children.length, 2);

  // Inject RX & TX frames with same ID 0x123 + another RX 0x456 remote CAN frame
  applyEvent({
    type: 'can.frame',
    channelId: 'can-1',
    subChannel: 0,
    direction: 'rx',
    protocol: 'canfd',
    format: 'standard',
    frameType: 'data',
    brs: true,
    esi: false,
    id: 0x123,
    idHex: '0x123',
    dlc: 8,
    dataHex: '01 02 03 04 05 06 07 08',
    eventTimeUs: '1700000000000000',
  });
  applyEvent({
    type: 'can.frame',
    channelId: 'can-1',
    subChannel: 0,
    direction: 'tx',
    protocol: 'canfd',
    format: 'standard',
    frameType: 'data',
    brs: true,
    esi: false,
    id: 0x123,
    idHex: '0x123',
    dlc: 8,
    dataHex: 'AA BB CC DD EE FF 00 11',
    eventTimeUs: '1700000000001000',
  });
  applyEvent({
    type: 'can.frame',
    channelId: 'can-1',
    subChannel: 0,
    direction: 'rx',
    protocol: 'canfd',
    format: 'standard',
    frameType: 'data',
    brs: true,
    esi: false,
    id: 0x123,
    idHex: '0x123',
    dlc: 8,
    dataHex: '11 22 33 44 55 66 77 88',
    eventTimeUs: '1700000000002000',
  });
  applyEvent({
    type: 'can.frame',
    channelId: 'can-1',
    subChannel: 1,
    direction: 'rx',
    protocol: 'can',
    format: 'extended',
    frameType: 'remote',
    brs: false,
    esi: false,
    id: 0x18DAF110,
    idHex: '0x18DAF110',
    dlc: 4,
    dataHex: '',
    eventTimeUs: '1700000000003000',
  });
  flushFrames();
  assert.equal(get('can-frame-list').children.length, 4);
  assert.equal(S.counters.get('can-1').rxBytes, 16n);
  assert.equal(S.counters.get('can-1').txBytes, 8n);

  // Merge same ID must keep RX (count=2) and TX (count=1) separate!
  await get('can-btn-merge').click();
  flushFrames();
  assert.equal(get('can-frame-list').children.length, 3);
  assert.equal(get('can-col-seq').textContent, '次数');
  const mergedRows = get('can-frame-list').children;
  assert.equal(mergedRows[0].children[0].textContent, '2'); // rx 0x123
  assert.equal(mergedRows[1].children[0].textContent, '1'); // tx 0x123

  // Export CSV
  await get('can-btn-exp-csv').click();
  assert.ok(lastDownload.includes('0x18DAF110'));
  await get('can-btn-merge').click();
  flushFrames();

  // Filter by ID + remote frame
  get('can-flt-id').value = 'DAF1';
  await get('can-flt-id').fire('input');
  flushFrames();
  assert.equal(get('can-frame-list').children.length, 1);
  get('can-flt-id').value = '';
  await get('can-flt-id').fire('input');
  flushFrames();
  assert.equal(get('can-frame-list').children.length, 4);

  // Backend 0ms / cyclic TX routes through /can/tx-task/start
  get('can-tx-sub').value = '0';
  get('can-tx-proto').value = 'canfd';
  get('can-tx-fmt').value = 'standard';
  get('can-tx-dlc').value = '4';
  get('can-tx-id').value = '0x100';
  get('can-tx-data').value = 'FF 00 00 00';
  get('can-tx-count').value = '2';
  get('can-tx-period').value = '0';
  get('can-tx-inc-id').checked = true;
  get('can-tx-inc-data').checked = true;

  apiResponses.push((path, body) => {
    assert.equal(path, '/channels/can-1/can/tx-task/start');
    assert.equal(body.mode, 'single');
    assert.equal(body.periodMs, 0);
    assert.equal(body.repeatCount, 2);
    assert.equal(body.idIncrement, true);
    assert.equal(body.dataIncrement, true);
    assert.equal(body.frame.id, 0x100);
    return { body: { txTask: { running: true, mode: 'single', sentFrames: '0', roundsCompleted: '0' } } };
  });
  await get('can-tx-send').click();
  applyEvent({ type: 'can.txTask', channelId: 'can-1', running: false, mode: 'single', sentFrames: '2', roundsCompleted: '2', lastError: null });
  flushFrames();
  assert.equal(get('can-tx-sent-stat').textContent, '已发送 2 帧');

  // Group Send tab: add row, export, save project & start/stop
  get('can-tab-group').checked = true;
  await get('can-tab-group').fire('change');
  flushFrames();
  assert.equal(get('can-grp-pane').hidden, false);
  await get('can-grp-add').click();
  assert.equal(get('can-grp-rows').children.length, 2);
  await get('can-grp-export').click();
  assert.match(lastDownload, /edt\.canGroupSend\.v1/);

  apiResponses.push((path, body) => {
    assert.equal(path, '/channels/can-1/can/tx-task/start');
    assert.equal(body.mode, 'group');
    assert.equal(body.items.length, 2);
    return { body: { txTask: { running: true, mode: 'group', sentFrames: '0', roundsCompleted: '0' } } };
  });
  await get('can-grp-start').click();
  apiResponses.push((path) => {
    assert.equal(path, '/channels/can-1/can/tx-task/stop');
    return { body: { txTask: { running: false, mode: 'group', sentFrames: '2', roundsCompleted: '1' } } };
  });
  await stopCanTx();

  // Bus Utilization toggle & clear + Error event log & modal + Repeater + Real-time Capture + Baudrate Detect
  await get('can-btn-load').click();
  flushFrames();
  assert.equal(get('can-load-panel').hidden, false);
  applyEvent({
    type: 'can.status',
    channelId: 'can-1',
    channelCount: 2,
    subChannels: [
      { index: 0, open: true, busState: 'normal', txRateFps: 100, rxRateFps: 50, txErrorCount: 0, rxErrorCount: 0, busLoadPct: 37.5 },
      { index: 1, open: true, busState: 'normal', txRateFps: 0, rxRateFps: 0, txErrorCount: 0, rxErrorCount: 0, busLoadPct: 0 },
    ],
  });
  flushFrames();
  assert.match(get('can-load-legend').children[0].textContent, /37\.5%/);
  await get('can-load-clear').click();

  assert.equal(channelErrors('can-1'), 0);
  applyEvent({ type: 'can.error', channelId: 'can-1', subChannel: 0, busState: 'passive', txErrorCount: 128, rxErrorCount: 0 });
  flushFrames();
  assert.equal(channelErrors('can-1'), 1);
  assert.equal(get('can-err-badge').hidden, false);
  await get('can-btn-errors').click();
  assert.equal(get('dlg-can-errors').open, true);
  assert.equal(get('can-err-rows').children.length, 1);
  await get('can-err-exp').click();
  assert.match(lastDownload, /错误被动/);
  await get('can-err-close').click();

  // Real-time Capture dialog
  await get('can-btn-capture').click();
  assert.equal(get('dlg-can-capture').open, true);
  get('can-cap-fmt').value = 'csv';
  get('can-cap-split').value = '0';
  apiResponses.push((path, body) => {
    assert.equal(path, '/channels/can-1/can/capture/start');
    assert.equal(body.format, 'csv');
    return { body: { cancelled: false, capture: { active: true, path: 'C:\\tmp\\cap.csv', savedFrames: '3', savedBytes: '200' } } };
  });
  await get('form-can-capture').fire('submit');
  assert.equal(get('dlg-can-capture').open, false);

  // Baudrate Auto-Detection dialog + 1-click apply
  await get('can-btn-detect').click();
  assert.equal(get('dlg-can-detect').open, true);
  get('can-det-mode').value = 'quick';
  get('can-det-dwell').value = '350';
  apiResponses.push((path, body) => {
    assert.equal(path, '/channels/can-1/can/detect-baud/start');
    assert.equal(body.mode, 'quick');
    return { body: { detect: { running: true, phase: 'arb', currentIndex: 1, totalSteps: 15, currentLabel: '500 kbps', matches: [] } } };
  });
  await get('form-can-detect').fire('submit');
  applyEvent({
    type: 'can.detect',
    channelId: 'can-1',
    subChannel: 0,
    running: false,
    done: true,
    matched: true,
    matches: [{ label: '500k / 2M', protocol: 'canfd', arbBaud: 500000, dataBaud: 2000000, customBaud: false }],
  });
  assert.equal(get('can-det-results').children.length, 1);
  await get('can-det-close').click();

  // Repeater mode change
  apiResponses.push((path, body) => {
    assert.equal(path, '/channels/can-1/can/repeater');
    assert.equal(body.mode, 'bidirectional');
    return { body: { operation: { id: 'op-rep-1', state: 'succeeded' } } };
  });
  get('can-repeater').value = 'bidirectional';
  await get('can-repeater').fire('change');

  // 14-group hardware filter modal
  await get('can-btn-filters').click();
  assert.equal(get('dlg-can-filters').open, true);
  assert.equal(get('can-flt-cfg-rows').children.length, 14);
  get('can-flt-cfg-en').checked = true;
  get('can-flt-cfg-rows').children[0].querySelector('[data-role="en"]').checked = true;
  get('can-flt-cfg-rows').children[0].querySelector('[data-role="acc"]').value = '0x200';
  get('can-flt-cfg-rows').children[0].querySelector('[data-role="msk"]').value = '0x7F0';

  apiResponses.push((path, body) => {
    assert.equal(path, '/channels/can-1/can/filters');
    assert.equal(body.channelIndex, 0);
    assert.equal(body.filterEnabled, true);
    assert.equal(body.filters.length, 1);
    assert.equal(body.filters[0].acceptId, 0x200);
    assert.equal(body.filters[0].mask, 0x7F0);
    return { body: { operation: { id: 'op-flt-1', state: 'succeeded' } } };
  });
  await get('form-can-filters').fire('submit');
  assert.equal(get('dlg-can-filters').open, false);

  // 60 MHz Calculator modal
  get('can-calc-arb').value = '500000';
  get('can-calc-data').value = '2000000';
  get('can-calc-arb-sjw').value = '1';
  get('can-calc-data-sjw').value = '1';
  get('can-calc-diff').value = '0.5';
  get('can-calc-ge').checked = true;
  apiResponses.push((path, body) => {
    assert.equal(path, '/can/calc-baud');
    assert.equal(body.arbBaud, 500000);
    return {
      body: {
        clockHz: 60000000,
        arbCandidates: [{ brp: 6, tseg1: 14, tseg2: 5, sjw: 1, samplePointPct: 75, actualBaud: 500000, diffPct: 0 }],
        dataCandidates: [{ brp: 3, tseg1: 6, tseg2: 3, sjw: 1, samplePointPct: 70, actualBaud: 2000000, diffPct: 0 }],
        defaultCustomBaudString: '(60,06800E05,03800603)',
      },
    };
  });
  await get('can-btn-calc').click();
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(get('dlg-can-calc').open, true);
  assert.equal(get('can-calc-str').value, '(60,06800E05,03800603)');
  await get('can-calc-close').click();
  assert.equal(get('dlg-can-calc').open, false);

  // Check matchesCanFilter / computeCanDisplayRows exports directly
  assert.equal(matchesCanFilter({ subChannel: 0, direction: 'rx', frameType: 'data', format: 'standard', protocol: 'can', brs: false, id: 0x55, idHex: '0x055' }, { sub: '', id: '55', dir: 'rx', type: '', fmt: '', proto: 'can' }), true);
  assert.equal(computeCanDisplayRows([], {}, false).length, 0);

  // CAN workbench open/close button
  assert.equal(get('can-btn-conn').textContent, '关闭设备');
  assert.equal(get('can-btn-edit').disabled, true);
  apiResponses.push((path) => {
    assert.equal(path, '/channels/can-1/close');
    return { body: { operation: { id: 'op-close-1', state: 'succeeded' } } };
  });
  await get('can-btn-conn').click();
});

await test('v0.8.3 serial port scan distinguishes CANFD devices, parses ZLG string & edits draft filters', async () => {
  apiResponses.push({
    body: {
      ports: [
        { portName: 'COM3', friendlyName: 'USB-SERIAL CH340 (COM3)', isCanDevice: false },
        { portName: 'COM8', friendlyName: 'USB 串行设备 (COM8)', isCanDevice: true, canModelCode: 'UCANFD-100', canChannelCount: 1, canDeviceType: 42, canDeviceIndex: 0 },
      ],
    },
  });

  openChannelDialog({ type: 'serial' });
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(get('ch-port-chips').children.length, 2);

  // Clicking ZQWL COM8 shows switch-to-CANFD suggestion bar
  await get('ch-port-chips').children[1].click();
  assert.equal(get('ch-port-can-hint').hidden, false);

  apiResponses.push({
    body: {
      devices: [{
        vid: 0x3562, pid: 0x0101, portName: 'COM8', friendlyName: 'ZQWL (COM8)',
        modelCode: 'UCANFD-100', modelName: 'USB-CANFD 单通道', channelCount: 1,
        supportsCanFd: true, zlgDeviceType: 42, deviceIndex: 0,
      }],
      zlgDll: { available: false, path: '', message: 'not found' },
    },
  });
  await get('ch-port-switch-can').click();
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(get('ch-type').value, 'canFd');
  assert.equal(get('ch-can-port').value, 'COM8');
  assert.equal(get('ch-can-devtype').value, '42');
  assert.equal(get('ch-can-chcount').value, '1');

  // Reverse parse custom ZLG baud string inside add-channel subconfig
  get('ch-can-sub-zlgstr').value = '(60,03800E05,01800803)';
  apiResponses.push((path, body) => {
    assert.equal(path, '/can/calc-baud');
    assert.equal(body.customBaudString, '(60,03800E05,01800803)');
    return {
      body: {
        arbTiming: { brp: 3, tseg1: 14, tseg2: 5, sjw: 1 },
        dataTiming: { brp: 1, tseg1: 8, tseg2: 3, sjw: 1 },
        customBaudString: '(60,03800E05,01800803)',
      },
    };
  });
  await get('ch-can-sub-parse').click();
  assert.equal(get('ch-can-sub-custom').checked, true);
  assert.equal(get('ch-can-sub-abr').value, '3');
  assert.equal(get('ch-can-sub-dbr').value, '1');

  // Edit draft 14-group filters right from Add Channel wizard
  await get('ch-can-sub-fltbtn').click();
  assert.equal(get('dlg-can-filters').open, true);
  get('can-flt-cfg-en').checked = true;
  get('can-flt-cfg-rows').children[0].querySelector('[data-role="en"]').checked = true;
  get('can-flt-cfg-rows').children[0].querySelector('[data-role="acc"]').value = '0x123';
  get('can-flt-cfg-rows').children[0].querySelector('[data-role="msk"]').value = '0x7FF';
  await get('form-can-filters').fire('submit');
  assert.equal(get('dlg-can-filters').open, false);

  apiResponses.push((path, body) => {
    assert.equal(path, '/channels');
    assert.equal(body.settings.channels[0].filterEnabled, true);
    assert.equal(body.settings.channels[0].filters.length, 1);
    assert.equal(body.settings.channels[0].filters[0].acceptId, 0x123);
    assert.equal(body.settings.channels[0].customBaud, true);
    assert.equal(body.settings.channels[0].arbTiming.brp, 3);
    return {
      status: 201,
      body: { channel: { id: 'can-2', displayName: 'CANFD COM8', type: 'canFd', settings: body.settings }, projectRevision: '3' },
    };
  });
  get('ch-name').value = 'CANFD COM8';
  await get('form-channel').fire('submit');
  assert.equal(get('dlg-channel').open, false);
});
