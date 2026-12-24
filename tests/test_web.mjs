// 纯行为回归：使用最小 DOM 和 fetch 替身检查前端字节规则、流式解码合包、两步式弹窗、目标选择与异步竞态。
// 不替代真实浏览器的布局、键盘操作或真实设备验收。Node 仅用于开发验证，
// 产品运行时不依赖 Node，也不需要 package.json 或第三方测试库。
// 运行：node --test tests/test_web.mjs（已在 Node v24.16.0 验证）。
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { test } from 'node:test';

class FakeElement {
  constructor(tag = 'div') {
    this.tagName = tag.toUpperCase();
    this.value = '';
    this.textContent = '';
    this.children = [];
    this.attributes = new Map();
    this.events = new Map();
    this.dataset = {};
    this.style = {};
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
  replaceChildren(...nodes) { this.children = nodes; }
  append(node) {
    if (node && node.tagName === '#FRAGMENT') this.children.push(...node.children);
    else if (node !== null && node !== undefined) this.children.push(node);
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
    const cls = selector.startsWith('.') ? selector.slice(1) : null;
    return this.children.find((node) => node instanceof FakeElement && (
      selector === `.${node.className}` || (cls && node.classes.has(cls))
    ));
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
const radios = new Map(['hex', 'text', 'base64'].map((s) => {
  const radio = new FakeElement('input');
  radio.value = s;
  radio.checked = s === 'hex';
  return [s, radio];
}));
const viewRadios = new Map(['auto', 'hex', 'text'].map((value) => {
  const radio = new FakeElement('input');
  radio.value = value;
  radio.checked = value === 'auto';
  return [value, radio];
}));
const dirRadios = new Map(['', 'rx', 'tx'].map((value) => {
  const radio = new FakeElement('input');
  radio.value = value;
  radio.checked = value === '';
  return [value, radio];
}));
const modeRadios = new Map(['single', 'multi', 'file'].map((value) => {
  const radio = new FakeElement('input');
  radio.value = value;
  radio.checked = value === 'single';
  return [value, radio];
}));
globalThis.Node = FakeElement;
const docEvents = new Map();
globalThis.document = {
  activeElement: null,
  documentElement: new FakeElement('html'),
  body: Object.assign(new FakeElement('body'), { dataset: { view: 'terminal' } }),
  getElementById: get,
  createElement: (tag) => new FakeElement(tag),
  createElementNS: (_ns, tag) => new FakeElement(tag),
  createDocumentFragment: () => new FakeElement('#fragment'),
  addEventListener: (type, fn) => {
    if (!docEvents.has(type)) docEvents.set(type, []);
    docEvents.get(type).push(fn);
  },
  querySelector: (query) => query === 'input[name="send-enc"]:checked'
    ? [...radios.values()].find((r) => r.checked)
    : radios.get(query.match(/value="([^"]+)"/)?.[1]),
  querySelectorAll: (query) => query === 'dialog'
    ? [get('dlg-confirm'), get('dlg-channel'), get('dlg-jlink-device'), get('dlg-can-info'), get('dlg-can-filters'), get('dlg-can-subcfg'), get('dlg-can-calc'), get('dlg-update')]
    : query === 'input[name="term-view"]' ? [...viewRadios.values()]
      : query === 'input[name="filter-dir"]' ? [...dirRadios.values()]
        : query === 'input[name="send-mode"]' ? [...modeRadios.values()]
          : query === 'input[name="send-enc"]' ? [...radios.values()] : [],
};
// Rendering is outside this behavior-only fixture unless a test explicitly flushes frames.
const frames = [];
globalThis.requestAnimationFrame = (fn) => { frames.push(fn); return frames.length; };
const flushFrames = () => { while (frames.length) frames.shift()(); };
const stored = new Map();
globalThis.sessionStorage = {
  getItem: (key) => stored.get(key) ?? null,
  setItem: (key, value) => stored.set(key, value),
  removeItem: (key) => stored.delete(key),
};
const moduleUrl = (name) => new URL(`../web/${name}.js`, import.meta.url);
const util = await import(moduleUrl('util'));
const { S, select, emit, applyEvent, tickThroughput, channelErrors, channelFrameRate } = await import(moduleUrl('state'));
const { useSession } = await import(moduleUrl('api'));
const { fillSendbar, initSendbar, switchSendMode } = await import(moduleUrl('sendbar'));
const { initModbus } = await import(moduleUrl('modbus'));
const { initDialogs } = await import(moduleUrl('dialogs'));
const { initChannelDialog, openChannelDialog } = await import(moduleUrl('channel-dialog'));
const { initChannels } = await import(moduleUrl('channels'));
const { initTerminal, applyTerminalFilter, classifyRttLogLine, getTerminalFilter } = await import(moduleUrl('terminal'));
const { initAnalysis } = await import(moduleUrl('analysis'));
const updates = await import(moduleUrl('updates'));
const checksum = await import(moduleUrl('checksum'));
const multisend = await import(moduleUrl('multisend'));
const filesend = await import(moduleUrl('file-send'));
const waveform = await import(moduleUrl('waveform'));
const ops = await import(moduleUrl('ops'));
useSession({ token: 'test-only-token', instanceId: 'test-only-instance' });

S.sync = 'ready';
S.project = { channels: [
  { id: 'a', displayName: 'A', type: 'tcpClient', settings: { host: '127.0.0.1', port: 5001 } },
  { id: 'b', displayName: 'B', type: 'tcpClient', settings: { host: '127.0.0.1', port: 5002 } },
] };
S.selectedChannelId = 'a';
S.capabilities = { modbusRequests: { tcpClient: 'tcp' } };
S.runtimes = new Map(['a', 'b'].map((id) => [id, { state: 'running', peers: [], modbusBusy: false }]));
for (const [id, value] of Object.entries({
  'mb-fc': '3', 'mb-unit': '1', 'mb-addr': '0', 'mb-qty': '2',
  'mb-timeout': '1000', 'mb-maxresp': '', 'mb-value': '10',
})) get(id).value = value;
initModbus();
initDialogs();
initChannelDialog();
initChannels();

const requests = [];
let pending = [];
const response = (data, status = 200) => ({ ok: status < 400, status, text: async () => JSON.stringify(data) });
globalThis.fetch = (url, init) => {
  requests.push({ url, init });
  return new Promise((resolve) => pending.push(resolve));
};
const preview = (adu) => ({ preview: { adu, pdu: '03 00 00 00 02', summary: 'test', transactionIdPlaceholder: true } });
const renderedText = (node) => node instanceof FakeElement
  ? [node.textContent, ...node.children.map(renderedText)].join(' ')
  : String(node);

await test('input validation preserves bytes and rejects malformed Hex/Base64', () => {
  const decoded = util.parseHex('00 FF 41\n0D0A').bytes;
  assert.deepEqual([...decoded], [0, 255, 65, 13, 10]);
  assert.ok(util.parseHex('0 FF').error);
  assert.ok(util.parseHex('GG').error);
  assert.ok(util.parseBase64('Af==').error, 'nonzero Base64 padding bits must not be sent');
  assert.deepEqual([...util.parseBase64('AP9B').bytes], [0, 255, 65]);
  assert.equal(util.big('9007199254740993'), 9007199254740993n, 'event IDs retain precision above Number.MAX_SAFE_INTEGER');
  util.textView(decoded);
  assert.deepEqual([...decoded], [0, 255, 65, 13, 10], 'displaying invalid UTF-8 does not alter captured bytes');
});

await test('bound presets select their device; unbound presets retain the current target', () => {
  fillSendbar({ channelId: 'b', encoding: 'text', data: 'hello' });
  assert.equal(S.selectedChannelId, 'b');
  assert.equal(get('send-data').value, 'hello');
  fillSendbar({ encoding: 'hex', data: '00 FF' });
  assert.equal(S.selectedChannelId, 'b');
  assert.equal(requests.length, 0, 'filling a preset never sends a command');
  select('a');
});

await test('editing the Modbus form discards the old in-flight preview', async () => {
  const result = get('mb-preview').fire('click');
  get('mb-addr').value = '1';
  await get('form-mb').fire('input');
  pending.shift()(response(preview('stale')));
  await result;
  assert.equal(get('mb-preview-out').children.length, 0);
});

await test('out-of-order Modbus preview responses keep the latest preview', async () => {
  const older = get('mb-preview').fire('click');
  const latest = get('mb-preview').fire('click');
  const [resolveOlder, resolveLatest] = pending.splice(0);
  resolveLatest(response(preview('latest-adu')));
  await latest;
  assert.match(renderedText(get('mb-preview-out')), /latest-adu/);
  resolveOlder(response(preview('older-adu')));
  await older;
  assert.match(renderedText(get('mb-preview-out')), /latest-adu/);
  assert.doesNotMatch(renderedText(get('mb-preview-out')), /older-adu/);
});

await test('switching channels discards the previous target preview', async () => {
  const result = get('mb-preview').fire('click');
  select('b');
  pending.shift()(response(preview('old-target')));
  await result;
  assert.equal(get('mb-preview-out').children.length, 0);
  select('a');
});

await test('a target edited during write confirmation is not written using the old confirmation', async () => {
  get('mb-fc').value = '6';
  const before = requests.length;
  const result = get('mb-send').fire('click');
  const original = S.project.channels[0];
  S.project.channels[0] = { ...original, settings: { host: '127.0.0.1', port: 5010 } };
  await get('confirm-ok').fire('click');
  await result;
  assert.equal(requests.length, before);
  S.project.channels[0] = original;
});

await test('an old channel-save response preserves the reopened dialog and its new draft', async () => {
  openChannelDialog({ type: 'tcpClient' });
  get('ch-host').value = '127.0.0.1';
  get('ch-tport').value = '5003';
  const result = get('form-channel').fire('submit');
  await get('ch-cancel').fire('click');
  openChannelDialog({ type: 'tcpClient' });
  get('ch-name').value = 'new draft';
  pending.shift()(response({ channel: { id: 'created-old' }, projectRevision: '2' }, 201));
  await result;
  assert.equal(get('dlg-channel').open, true);
  assert.equal(get('ch-name').value, 'new draft');
  assert.equal(S.selectedChannelId, 'a', 'a superseded dialog cannot change the selected target');
  await get('ch-cancel').fire('click');
});

await test('two-step Add Channel dialog exposes 6 real types and validates RTT USB/bridge', async () => {
  assert.equal(get('btn-add-rtt'), undefined, 'independent Add RTT button must not exist');
  assert.equal(get('ch-type-grid').children.length, 6, 'all 6 backend-supported channel types must appear');
  const cardTypes = get('ch-type-grid').children.map((c) => c.dataset.type);
  assert.deepEqual(cardTypes, ['serial', 'jlinkRtt', 'tcpClient', 'tcpServer', 'udp', 'canFd']);

  const before = requests.length;
  await get('btn-add-channel').fire('click');
  // Step 1: type picker grid
  assert.equal(get('ch-step1').hidden, false);
  assert.equal(get('ch-step2').hidden, true);
  assert.equal(get('ch-type').value, 'serial');
  assert.equal(requests.length, before, 'ports are fetched only once entering serial config');

  // Advance to Step 2 with default serial
  await get('ch-next').fire('click');
  assert.equal(get('ch-step1').hidden, true);
  assert.equal(get('ch-step2').hidden, false);
  assert.equal(get('fs-serial').hidden, false);
  assert.equal(get('fs-jlinkRtt').hidden, true);
  assert.equal(requests.length, before + 1);
  pending.shift()(response({ ports: [] }));

  // Step back to Step 1 and pick J-Link RTT card
  await get('ch-back').fire('click');
  assert.equal(get('ch-step1').hidden, false);
  assert.equal(get('ch-step2').hidden, true);
  const rttCard = get('ch-type-grid').children.find((c) => c.dataset.type === 'jlinkRtt');
  await rttCard.fire('click');
  await get('ch-next').fire('click');
  assert.equal(requests.length, before + 1);
  assert.equal(get('fs-serial').hidden, true);
  assert.equal(get('fs-jlinkRtt').hidden, false);
  assert.equal(get('ch-rtt-usb').hidden, false);
  assert.equal(get('ch-rtt-bridge').hidden, true);

  await get('form-channel').fire('submit');
  assert.equal(get('ch-rtt-device').getAttribute('aria-invalid'), 'true');
  get('ch-rtt-device').value = 'STM32F407VG';
  get('ch-rtt-serial').value = '4294967296';
  await get('form-channel').fire('submit');
  assert.equal(get('ch-rtt-serial').getAttribute('aria-invalid'), 'true');
  assert.equal(requests.length, before + 1);
  get('ch-rtt-mode').value = 'bridge';
  await get('ch-rtt-mode').fire('change');
  assert.equal(get('ch-rtt-bridge').hidden, false);
  assert.equal(get('ch-rtt-usb').hidden, true);
  get('ch-rtt-host').value = 'bad host';
  await get('form-channel').fire('submit');
  assert.equal(get('ch-rtt-host').getAttribute('aria-invalid'), 'true');
  get('ch-rtt-mode').value = 'usb';
  await get('ch-rtt-mode').fire('change');
  assert.equal(get('ch-error').hidden, true);
  get('ch-rtt-serial').value = '001234567';
  get('ch-rtt-addr').value = '20000400'; // missing 0x prefix
  await get('form-channel').fire('submit');
  assert.equal(get('ch-rtt-addr').getAttribute('aria-invalid'), 'true');
  get('ch-rtt-addr').value = '0x20000000 0x0'; // zero-length search range
  await get('form-channel').fire('submit');
  assert.equal(get('ch-rtt-addr').getAttribute('aria-invalid'), 'true');
  get('ch-rtt-addr').value = '0x24000000   0x80000'; // normalized whitespace
  const saved = get('form-channel').fire('submit');
  assert.equal(requests.at(-1).url, '/api/v1/channels');
  assert.deepEqual(JSON.parse(requests.at(-1).init.body).settings, {
    mode: 'usb', device: 'STM32F407VG', interface: 'SWD', speedKHz: 4000,
    serialNumber: '001234567', rttAddress: '0x24000000 0x80000', connectTimeoutMs: 10000,
  });
  pending.shift()(response({ channel: { id: 'rtt' } }, 201));
  await saved;
  select('a');
});

await test('RTT edit jumps directly to Step 2, restores bridge settings, switches modes and submits only active fields', async () => {
  const settings = { mode: 'bridge', host: '::1', port: 19100, connectTimeoutMs: 42 };
  openChannelDialog({ channel: { id: 'rtt', type: 'jlinkRtt', settings } });
  assert.equal(get('ch-step1').hidden, true);
  assert.equal(get('ch-step2').hidden, false);
  assert.equal(get('ch-steps').hidden, true);
  assert.equal(get('ch-rtt-mode').value, 'bridge');
  assert.equal(get('ch-rtt-host').value, '::1');
  assert.equal(get('ch-rtt-port').value, '19100');
  get('ch-rtt-mode').value = 'usb';
  await get('ch-rtt-mode').fire('change');
  assert.equal(get('ch-rtt-bridge').hidden, true);
  assert.equal(get('ch-rtt-usb-timeout').value, '10000');
  get('ch-rtt-device').value = 'unsubmitted';
  get('ch-rtt-mode').value = 'bridge';
  await get('ch-rtt-mode').fire('change');
  const saved = get('form-channel').fire('submit');
  assert.equal(requests.at(-1).init.method, 'PUT');
  assert.deepEqual(JSON.parse(requests.at(-1).init.body).settings, settings);
  pending.shift()(response({ channel: { id: 'rtt' } }));
  await saved;
  select('a');
});

await test('RTT, serial, TCP & UDP terminal: fragmented UTF-8, 1B+14B coalescing, UDP non-coalescing and strict row boundaries', async () => {
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  globalThis.ResizeObserver = class { observe() {} };
  const rttCh = { id: 'rtt', displayName: '固件', type: 'jlinkRtt', settings: { mode: 'bridge', host: '127.0.0.1', port: 19021 } };
  const serCh = { id: 'ser', displayName: '串口12', type: 'serial', settings: { portName: 'COM12', baudRate: 1000000, dataBits: 8, parity: 'none', stopBits: 1, flowControl: 'none' } };
  const srvCh = { id: 'srv', displayName: '服务端', type: 'tcpServer', settings: { localAddress: '127.0.0.1', localPort: 9000 } };
  const udpCh = { id: 'udp', displayName: '数据报', type: 'udp', settings: { localAddress: '127.0.0.1', localPort: 8000, remoteAddress: '127.0.0.1', remotePort: 8001 } };
  S.project.channels.push(rttCh, serCh, srvCh, udpCh);
  S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
  for (const c of [rttCh, serCh, srvCh, udpCh]) S.runtimes.set(c.id, { state: 'running', peers: [] });

  let clockUs = 1_000_000n;
  const dataAt = (bytes, { channelId = rttCh.id, direction = 'rx', tsUs = null, gapUs = 25000n, peerId, truncated } = {}) => {
    if (tsUs != null) clockUs = BigInt(tsUs);
    else clockUs += BigInt(gapUs);
    emit('data', {
      channelId, direction, timestampUs: String(clockUs), byteCount: bytes.length,
      data: util.bytesToB64(Uint8Array.from(bytes)),
      ...(peerId ? { peerId } : {}),
      ...(truncated ? { truncated: true } : {}),
    });
  };
  const lastRow = () => get('msglist').children.at(-1);
  const lastBytes = () => lastRow().querySelector('.bytes').textContent;
  const lastLen = () => lastRow().querySelector('.len').textContent;
  const chooseView = async (value) => {
    for (const r of viewRadios.values()) r.checked = r.value === value;
    await viewRadios.get(value).fire('change');
  };

  try {
    initTerminal();
    assert.equal(get('filter-channel'), undefined, 'redundant top channel dropdown must be removed');
    assert.ok(get('btn-all-channels'), 'all-channels toggle button must exist');
    assert.equal(getTerminalFilter().channelId, 'a', 'terminal initially follows selected channel');
    applyTerminalFilter({ direction: 'both', channelId: '' });
    // 1. Existing RTT cross-chunk UTF-8, Hex view, search, gap & EOF behavior
    const encoded = util.utf8('接收\r\n第二行\t\x00');
    dataAt(encoded.subarray(0, 2));
    assert.equal(lastBytes(), '');
    dataAt([0x41], { channelId: 'a' });
    assert.equal(lastBytes(), '41'); // generic binary channel alongside RTT text
    dataAt([0x21], { channelId: rttCh.id, direction: 'tx' });
    assert.equal(lastBytes(), '!');
    dataAt(encoded.subarray(2));
    assert.equal(lastBytes(), '接收\r\n第二行\t␀');
    await chooseView('hex');
    assert.equal(lastBytes(), util.toHex(encoded.subarray(2)));
    select(rttCh.id);
    dataAt([0x42]);
    assert.equal(lastBytes(), '42'); // explicit view survives selection and more input
    await chooseView('auto');
    assert.equal(lastBytes(), 'B');
    const totalBeforeSearch = get('msglist').childElementCount;
    get('filter-search').value = '第二行';
    await get('filter-search').fire('input');
    assert.equal(get('msglist').childElementCount, 1);
    assert.match(lastBytes(), /第二行/);
    get('filter-search').value = '';
    await get('filter-search').fire('input');
    assert.equal(get('msglist').childElementCount, totalBeforeSearch);
    dataAt(encoded.subarray(0, 2));
    emit('gap', 'sequence_gap');
    dataAt(encoded.subarray(2, 3));
    assert.equal(lastBytes(), '\uFFFD');
    dataAt(encoded.subarray(0, 2));
    S.runtimes.get(rttCh.id).state = 'stopped';
    emit('runtime', rttCh.id);
    assert.equal(lastBytes(), '\uFFFD'); // EOF reports an unfinished character on the original row
    const before = requests.length;
    await get('mb-preview').fire('click');
    await get('mb-send').fire('click');
    assert.equal(requests.length, before, 'RTT exposes no Modbus request or preview');

    // 2. Serial 1 B + 14 B split ("the tatle is sb") coalesces within <= 15 ms & preserves exact Hex
    applyTerminalFilter({ direction: 'both', channelId: '' });
    await get('btn-clear').fire('click');
    await chooseView('text');
    const sentence = util.utf8('the tatle is sb');
    const rowsBeforeSerial = get('msglist').childElementCount;
    dataAt(sentence.subarray(0, 1), { channelId: serCh.id, direction: 'rx', gapUs: 30000n }); // 1 B ('t')
    dataAt(sentence.subarray(1), { channelId: serCh.id, direction: 'rx', gapUs: 2000n });     // 14 B ('he tatle is sb') 2 ms later
    assert.equal(get('msglist').childElementCount, rowsBeforeSerial + 1, '1B + 14B within 2 ms must coalesce into 1 row');
    assert.equal(lastLen(), '15 B');
    assert.equal(lastBytes(), 'the tatle is sb');
    await chooseView('hex');
    assert.equal(lastBytes(), util.toHex(sentence), 'coalesced row must preserve all 15 original bytes');

    // Gap > 15 ms starts a new row
    dataAt([0xAA, 0x55], { channelId: serCh.id, direction: 'rx', gapUs: 20000n });
    assert.equal(get('msglist').childElementCount, rowsBeforeSerial + 2);
    assert.equal(lastLen(), '2 B');

    // Coalesce toggle button disables coalescing when turned off
    await get('btn-coalesce').fire('click');
    assert.equal(get('btn-coalesce').getAttribute('aria-pressed'), 'false');
    dataAt([0x31], { channelId: serCh.id, direction: 'rx', gapUs: 30000n });
    dataAt([0x32], { channelId: serCh.id, direction: 'rx', gapUs: 1000n }); // 1 ms later, but coalesce is off
    assert.equal(get('msglist').childElementCount, rowsBeforeSerial + 4);
    await get('btn-coalesce').fire('click');
    assert.equal(get('btn-coalesce').getAttribute('aria-pressed'), 'true');

    // 3. Cross-chunk Chinese UTF-8 on Serial & TCP (including multi-peer tcpServer isolation)
    await get('btn-clear').fire('click');
    await chooseView('text');
    const cnSerial = util.utf8('串口中文不乱码');
    dataAt(cnSerial.subarray(0, 1), { channelId: serCh.id, direction: 'rx', gapUs: 30000n });
    dataAt(cnSerial.subarray(1, 5), { channelId: serCh.id, direction: 'rx', gapUs: 3000n });
    dataAt(cnSerial.subarray(5), { channelId: serCh.id, direction: 'rx', gapUs: 4000n });
    assert.equal(lastBytes(), '串口中文不乱码');
    assert.equal(lastLen(), `${cnSerial.length} B`);

    // Even when > 15 ms apart (separate rows), tcpClient stateful TextDecoder prevents U+FFFD!
    const cnTcp = util.utf8('跨包解码');
    dataAt(cnTcp.subarray(0, 2), { channelId: 'a', direction: 'rx', gapUs: 30000n });
    assert.equal(lastBytes(), '');
    dataAt(cnTcp.subarray(2), { channelId: 'a', direction: 'rx', gapUs: 30000n });
    assert.equal(lastBytes(), '跨包解码');

    // tcpServer isolates decoders per peerId AND never coalesces across different peerIds
    const p1Bytes = util.utf8('甲');
    const p2Bytes = util.utf8('乙');
    const beforePeers = get('msglist').childElementCount;
    dataAt(p1Bytes.subarray(0, 2), { channelId: srvCh.id, direction: 'rx', peerId: 'p-1', gapUs: 30000n });
    dataAt(p2Bytes.subarray(0, 2), { channelId: srvCh.id, direction: 'rx', peerId: 'p-2', gapUs: 1000n });
    dataAt(p1Bytes.subarray(2), { channelId: srvCh.id, direction: 'rx', peerId: 'p-1', gapUs: 1000n });
    dataAt(p2Bytes.subarray(2), { channelId: srvCh.id, direction: 'rx', peerId: 'p-2', gapUs: 1000n });
    assert.equal(get('msglist').childElementCount, beforePeers + 4, 'interleaved peerIds must never coalesce');
    assert.equal(get('msglist').children.at(-2).querySelector('.bytes').textContent, '甲');
    assert.equal(get('msglist').children.at(-1).querySelector('.bytes').textContent, '乙');

    // 4. UDP datagrams NEVER coalesce even at 0 ms gap, preserving empty datagrams
    const beforeUdp = get('msglist').childElementCount;
    dataAt([0x00, 0xFF], { channelId: udpCh.id, direction: 'rx', gapUs: 30000n });
    dataAt([0x41], { channelId: udpCh.id, direction: 'rx', gapUs: 0n });
    dataAt([], { channelId: udpCh.id, direction: 'rx', gapUs: 0n });
    assert.equal(get('msglist').childElementCount, beforeUdp + 3, 'UDP datagrams must strictly preserve boundaries');
    assert.match(renderedText(lastRow()), /空数据报/);

    // 5. Direction alternation (RX <-> TX), lineError event, and 4096B boundary force row breaks
    const beforeBounds = get('msglist').childElementCount;
    dataAt([0x41], { channelId: serCh.id, direction: 'rx', gapUs: 30000n });
    dataAt([0x42], { channelId: serCh.id, direction: 'tx', gapUs: 1000n });
    dataAt([0x43], { channelId: serCh.id, direction: 'rx', gapUs: 1000n });
    assert.equal(get('msglist').childElementCount, beforeBounds + 3, 'RX <-> TX alternation must force line break');

    emit('lineError', { channelId: serCh.id, timestampUs: String(clockUs + 500n), errors: ['framing'] });
    dataAt([0x44], { channelId: serCh.id, direction: 'rx', gapUs: 1000n });
    assert.equal(get('msglist').childElementCount, beforeBounds + 5, 'event row must seal previous data row');

    const beforeCap = get('msglist').childElementCount;
    dataAt(new Uint8Array(3000).fill(0x55), { channelId: serCh.id, direction: 'rx', gapUs: 60000n });
    dataAt(new Uint8Array(2000).fill(0xAA), { channelId: serCh.id, direction: 'rx', gapUs: 25000n });
    assert.equal(get('msglist').childElementCount, beforeCap + 2, 'coalescing must not exceed MAX_ROW_BYTES=4096');

    // 6. Auto-wrap toggle defaults ON (no .nowrap), and single stream burst > 4096 B splits cleanly across rows
    assert.equal(get('btn-wrap').getAttribute('aria-pressed'), 'true');
    assert.equal(get('msglist').classList.contains('nowrap'), false);
    await get('btn-wrap').fire('click');
    assert.equal(get('btn-wrap').getAttribute('aria-pressed'), 'false');
    assert.equal(get('msglist').classList.contains('nowrap'), true);
    await get('btn-wrap').fire('click');
    assert.equal(get('btn-wrap').getAttribute('aria-pressed'), 'true');
    assert.equal(get('msglist').classList.contains('nowrap'), false);

    const beforeBurst = get('msglist').childElementCount;
    const giant = new Uint8Array(10000);
    for (let i = 0; i < giant.length; i++) giant[i] = 0x30 + (i % 10);
    dataAt(giant, { channelId: serCh.id, direction: 'rx', gapUs: 60000n });
    assert.equal(get('msglist').childElementCount, beforeBurst + 3, '10000 B stream burst must split into 4096 + 4096 + 1808 B rows');
    const sliceRows = get('msglist').children.slice(-3);
    assert.deepEqual(sliceRows.map((r) => r.querySelector('.len').textContent), ['4096 B', '4096 B', '1808 B']);
    assert.equal(sliceRows.map((r) => r.querySelector('.bytes').textContent).join(''), new TextDecoder().decode(giant));

    // 7. RTT newline-terminated lines stay as distinct timestamped rows even within 1 ms
    S.runtimes.get(rttCh.id).state = 'running';
    const beforeRttLines = get('msglist').childElementCount;
    dataAt(util.utf8('[001] boot ok\r\n'), { channelId: rttCh.id, direction: 'rx', gapUs: 50000n });
    dataAt(util.utf8('[002] sensor ready\r\n'), { channelId: rttCh.id, direction: 'rx', gapUs: 1000n });
    assert.equal(get('msglist').childElementCount, beforeRttLines + 2, 'RTT complete lines must not merge across LF');

    // Saved filter syncs segmented direction radios
    applyTerminalFilter({ direction: 'rx', channelId: serCh.id });
    assert.equal(dirRadios.get('rx').checked, true);
    applyTerminalFilter({ direction: 'both', channelId: '' });
    assert.equal(dirRadios.get('').checked, true);
    await chooseView('auto');
  } finally {
    globalThis.requestAnimationFrame = priorRaf;
    delete globalThis.ResizeObserver;
    S.project.channels.splice(-4, 4);
    S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
    for (const c of [rttCh, serCh, srvCh, udpCh]) S.runtimes.delete(c.id);
    select('a');
  }
});

await test('late POST responses cannot strand operation waiters after session expiry', () => {
  S.sync = 'expired';
  let result = 'pending';
  ops.track({ id: 'op-after-expiry', state: 'queued' }, (op) => { result = op; });
  assert.equal(result, null, 'report an unknown result after the event stream is closed');
  assert.equal(ops.isWaiting('op-after-expiry'), false);
  S.sync = 'ready';
});

await test('a transient operation-result failure is recovered with GET only, without resending', async () => {
  const originalFetch = globalThis.fetch;
  const originalTimeout = globalThis.setTimeout;
  const originalClear = globalThis.clearTimeout;
  const timers = new Map();
  let timerId = 0;
  globalThis.setTimeout = (fn) => { timers.set(++timerId, fn); return timerId; };
  globalThis.clearTimeout = (id) => timers.delete(id);
  let result = null;
  const queries = [];
  ops.track({ id: 'op-recover', state: 'queued' }, (op) => { result = op; });
  globalThis.fetch = async (url, init) => {
    queries.push({ url, method: init.method });
    if (queries.length === 1) throw new Error('temporary disconnect');
    return response({ operation: { id: 'op-recover', state: 'succeeded', bytesWritten: 2 } });
  };
  try {
    await ops.reconcile(false);
    assert.equal(result, null);
    assert.equal(timers.size, 1, 'the failed read-only query must schedule recovery');
    await [...timers.values()][0]();
    assert.equal(result?.state, 'succeeded');
    assert.deepEqual(queries, [
      { url: '/api/v1/operations/op-recover', method: 'GET' },
      { url: '/api/v1/operations/op-recover', method: 'GET' },
    ]);
  } finally {
    ops.abandonAll();
    globalThis.fetch = originalFetch;
    globalThis.setTimeout = originalTimeout;
    globalThis.clearTimeout = originalClear;
  }
});

await test('sendbar updates placeholder per encoding and navigates send history via Alt+Up/Down', async () => {
  flushFrames();
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  S.capabilities.rawSend = { tcpClient: true };
  initSendbar();
  try {
    for (const r of radios.values()) r.checked = r.value === 'text';
    await radios.get('text').fire('change');
    assert.match(get('send-data').placeholder, /UTF-8/);
    get('send-data').value = 'status';
    const fetchBefore = globalThis.fetch;
    globalThis.fetch = (url, init) => {
      requests.push({ url, init });
      return new Promise((resolve) => pending.push(resolve));
    };
    const sending = get('send-btn').fire('click');
    pending.shift()(response({ operation: { id: 'op-hist-1', state: 'succeeded', bytesWritten: 6 } }));
    await sending;
    globalThis.fetch = fetchBefore;
    get('send-data').value = 'draft-cmd';
    await get('send-data').fire('input');
    await get('send-data').fire('keydown', { altKey: true, key: 'ArrowUp' });
    assert.equal(get('send-data').value, 'status');
    await get('send-data').fire('keydown', { altKey: true, key: 'ArrowDown' });
    assert.equal(get('send-data').value, 'draft-cmd');
  } finally {
    globalThis.requestAnimationFrame = priorRaf;
  }
});

await test('serial dialog supports preset and custom baud rates plus clickable port chips', async () => {
  await get('btn-add-channel').fire('click');
  assert.equal(get('ch-step1').hidden, false);
  await get('ch-next').fire('click');
  assert.equal(get('ch-step2').hidden, false);
  assert.equal(get('ch-baud').value, '115200');
  assert.equal(get('ch-baud-custom').hidden, true);
  pending.shift()(response({ ports: [{ portName: 'COM12', friendlyName: 'USB-SERIAL CH340 (COM12)' }] }));
  await new Promise((r) => setTimeout(r, 0));
  assert.equal(get('ch-port-chips').hidden, false);
  assert.equal(get('ch-port-chips').children.length, 1);
  await get('ch-port-chips').children[0].fire('click');
  assert.equal(get('ch-port').value, 'COM12');
  get('ch-baud').value = 'custom';
  await get('ch-baud').fire('change');
  assert.equal(get('ch-baud-custom').hidden, false);
  get('ch-baud-custom').value = '74880';
  const saved = get('form-channel').fire('submit');
  assert.equal(JSON.parse(requests.at(-1).init.body).settings.baudRate, 74880);
  pending.shift()(response({ channel: { id: 'com12' } }, 201));
  await saved;
  // Editing restores non-standard baud rate into custom input cleanly and jumps directly to Step 2.
  openChannelDialog({ channel: { id: 'com12', type: 'serial', settings: { portName: 'COM12', baudRate: 74880, dataBits: 8, parity: 'none', stopBits: 1, flowControl: 'none' } } });
  assert.equal(get('ch-step2').hidden, false);
  assert.equal(get('ch-baud').value, 'custom');
  assert.equal(get('ch-baud-custom').value, '74880');
  assert.equal(get('ch-baud-custom').hidden, false);
  await get('ch-cancel').fire('click');
  select('a');
});

await test('LinkScope live Modbus frame preview, throughput SVG chart and error metrics stay accurate', async () => {
  flushFrames();
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  try {
    // 1. Live local Modbus frame preview (TCP on channel 'a', RTU CRC16 on serial)
    get('mb-fc').value = '3';
    get('mb-unit').value = '1';
    get('mb-addr').value = '0';
    get('mb-qty').value = '2';
    await get('form-mb').fire('input');
    assert.equal(get('mb-frame-hex').textContent, '00 00 00 00 00 06 01 03 00 00 00 02');
    const ser = { id: 'rtu-check', displayName: 'RTU', type: 'serial', settings: { portName: 'COM12', baudRate: 115200, dataBits: 8, parity: 'none', stopBits: 1, flowControl: 'none' } };
    S.project.channels.push(ser);
    S.channelMap.set(ser.id, ser);
    S.runtimes.set(ser.id, { state: 'running', peers: [] });
    S.counters.set(ser.id, { rxBytes: 0n, txBytes: 0n, rxEvents: 0n, txEvents: 0n });
    S.capabilities.modbusRequests = { ...S.capabilities.modbusRequests, serial: 'rtu' };
    select(ser.id);
    assert.equal(get('mb-frame-hex').textContent, '01 03 00 00 00 02 C4 0B', 'RTU CRC16 live preview must match spec vector');

    // 2. Real-time throughput series, SVG chart DOM nodes and channel error counters
    initAnalysis();
    applyEvent({ type: 'data', channelId: ser.id, direction: 'rx', byteCount: 64, timestampUs: '1000000', data: 'AA==' });
    applyEvent({ type: 'data', channelId: ser.id, direction: 'tx', byteCount: 32, timestampUs: '1000500', data: 'AA==' });
    applyEvent({ type: 'line.error', channelId: ser.id, timestampUs: '1001000', errors: ['framing'] });
    applyEvent({ type: 'modbus.frame', channelId: ser.id, timestampUs: '1001500', status: 'crc_error', direction: 'rx', bytes: '01 03 00 00' });
    assert.equal(channelErrors(ser.id), 2);
    assert.ok(channelFrameRate(ser.id) >= 2);
    tickThroughput();
    assert.equal(S.throughput.rx.at(-1), 64);
    assert.equal(S.throughput.tx.at(-1), 32);
    assert.ok(get('an-chart').children.length >= 6, 'SVG chart must render defs, grid, areas, lines and endpoint circles via DOM');
    assert.equal(get('stat-err-val').textContent, '2');
    assert.equal(get('stat-err-val').classList.contains('has-err'), true);
    assert.equal(get('cur-card').hidden, false);
    assert.equal(get('term-id').hidden, false);
    assert.equal(get('term-id-name').textContent, 'COM12');
    assert.match(get('btn-primary-text').textContent, /断开连接/);

    // Cleanup
    S.project.channels.pop();
    S.channelMap.delete(ser.id);
    S.runtimes.delete(ser.id);
    S.counters.delete(ser.id);
    select('a');
  } finally {
    globalThis.requestAnimationFrame = priorRaf;
  }
});

await test('v0.7.0 full-mode newline, non-empty rule and checksum vectors match protocol specs', () => {
  // 1. Empty input in all encodings appends neither checksum nor newline.
  for (const enc of ['hex', 'text', 'base64']) {
    const res = checksum.buildFramePayload('', { encoding: enc, newline: 'crlf', checksum: 'sum8', checksumSkip: 2 });
    assert.equal(res.error, null);
    assert.equal(res.bytes.length, 0);
  }
  assert.equal(checksum.buildFramePayload('   \t  ', { encoding: 'hex', newline: 'lf', checksum: 'sum8', checksumSkip: 0 }).bytes.length, 0);

  // 2. Non-empty input appends checksum first, then newline in Hex / Text / Base64 modes.
  assert.equal(util.toHex(checksum.buildFramePayload('AA 55', { encoding: 'hex', newline: 'crlf' }).bytes), 'AA 55 0D 0A');
  assert.equal(util.toHex(checksum.buildFramePayload('AA 55', { encoding: 'hex', newline: 'lf' }).bytes), 'AA 55 0A');
  assert.equal(util.toHex(checksum.buildFramePayload('AA 55', { encoding: 'hex', newline: 'cr' }).bytes), 'AA 55 0D');
  assert.equal(util.toHex(checksum.buildFramePayload('OK', { encoding: 'text', newline: 'crlf' }).bytes), '4F 4B 0D 0A');
  assert.equal(util.toHex(checksum.buildFramePayload('AQID', { encoding: 'base64', newline: 'lf' }).bytes), '01 02 03 0A');

  // 3. Real device protocol frames from v0.7.0 plan (Sum8 skip 2B, XOR8, CRC16-Modbus, CRC16-CCITT).
  const f1 = checksum.buildFramePayload('AA 55 C9 01 01', { encoding: 'hex', checksum: 'sum8', checksumSkip: 2 });
  assert.equal(f1.error, null);
  assert.equal(util.toHex(f1.bytes), 'AA 55 C9 01 01 CB');

  const f2 = checksum.buildFramePayload('AA 55 C5 01 01', { encoding: 'hex', checksum: 'sum8', checksumSkip: 2 });
  assert.equal(util.toHex(f2.bytes), 'AA 55 C5 01 01 C7');

  const f3 = checksum.buildFramePayload('AA 55 C3 04 63 84 00 00', { encoding: 'hex', checksum: 'sum8', checksumSkip: 2 });
  assert.equal(util.toHex(f3.bytes), 'AA 55 C3 04 63 84 00 00 AE');

  const f4 = checksum.buildFramePayload('01 03 00 00 00 02', { encoding: 'hex', checksum: 'crc16_modbus', checksumSkip: 0 });
  assert.equal(util.toHex(f4.bytes), '01 03 00 00 00 02 C4 0B');

  const f5 = checksum.buildFramePayload('AA 55 C9 01 01', { encoding: 'hex', checksum: 'sum8', checksumSkip: 2, newline: 'crlf' });
  assert.equal(util.toHex(f5.bytes), 'AA 55 C9 01 01 CB 0D 0A');

  const fXor = checksum.buildFramePayload('AA 55 0F F0', { encoding: 'hex', checksum: 'xor8', checksumSkip: 2 });
  assert.equal(util.toHex(fXor.bytes), 'AA 55 0F F0 FF');

  // CRC16-CCITT-FALSE standard test vector: "123456789" -> 0x29B1 (big-endian: 29 B1)
  const fCcitt = checksum.buildFramePayload('123456789', { encoding: 'text', checksum: 'crc16_ccitt', checksumSkip: 0 });
  assert.equal(util.toHex(fCcitt.checksumBytes), '29 B1');

  // 4. Boundary protection: bytes.length <= skip returns explicit error.
  const tooShort = checksum.buildFramePayload('AA 55', { encoding: 'hex', checksum: 'sum8', checksumSkip: 2 });
  assert.match(tooShort.error, /参与校验的数据不足/);
  assert.equal(tooShort.bytes.length, 0);

  // 5. #send-newline stays enabled in Hex and Base64 modes when unlocked.
  for (const r of radios.values()) r.checked = r.value === 'hex';
  radios.get('hex').fire('change');
  flushFrames();
  assert.equal(get('send-newline').disabled, false, '#send-newline must stay enabled in Hex mode');
});

await test('v0.7.0 multi-send paging, checked loop, disconnect stop, project sync and JSON import/export', async () => {
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  const originalFetch = globalThis.fetch;
  S.sync = 'ready';
  S.projectRevision = '10';
  S.capabilities.rawSend = { tcpClient: true };
  S.runtimes.set('a', { state: 'running', peers: [], modbusBusy: false });
  select('a');
  get('send-newline').value = '';
  get('send-checksum').value = 'sum8';
  get('send-cs-skip').value = '2';

  const sentPayloads = [];
  const settingsPatches = [];
  let opSeq = 100;
  globalThis.fetch = async (url, init) => {
    const body = init.body ? JSON.parse(init.body) : null;
    if (url.endsWith('/send')) {
      const bytes = util.b64ToBytes(body.data);
      sentPayloads.push(util.toHex(bytes));
      const id = `op-ms-${++opSeq}`;
      return response({ operation: { id, kind: 'send', channelId: 'a', state: 'succeeded', bytesWritten: bytes.length, result: { requestedBytes: bytes.length, bytesWritten: bytes.length } } });
    }
    if (url === '/api/v1/projects/settings') {
      settingsPatches.push(body);
      S.projectRevision = String(Number(S.projectRevision) + 1);
      return response({ projectRevision: S.projectRevision });
    }
    return response({});
  };

  try {
    multisend.initMultiSend();
    assert.equal(get('ms-slots').children.length, 10, 'multi-send renders 10 slots per page');
    assert.equal(get('ms-page').textContent, '第 1 / 1 页');

    // Fill slot 0 and slot 1 with checksum enabled, test single slot send.
    get('ms-checksum').checked = true;
    await get('ms-checksum').fire('change');
    get('ms-chk-0').checked = true;
    await get('ms-chk-0').fire('change');
    get('ms-name-0').value = '查状态';
    await get('ms-name-0').fire('input');
    get('ms-data-0').value = 'AA 55 C9 01 01';
    await get('ms-data-0').fire('input');

    get('ms-chk-1').checked = true;
    await get('ms-chk-1').fire('change');
    get('ms-data-1').value = 'AA 55 C5 01 01';
    await get('ms-data-1').fire('input');

    await get('ms-send-0').fire('click');
    assert.deepEqual(sentPayloads, ['AA 55 C9 01 01 CB']);

    // Checked sequential send once with 15 ms period.
    get('ms-period').value = '15';
    await get('ms-period').fire('change');
    await get('ms-once').fire('click');
    assert.deepEqual(sentPayloads.slice(1), ['AA 55 C9 01 01 CB', 'AA 55 C5 01 01 C7']);

    // Add page, verify paging, remove page.
    await get('ms-add').fire('click');
    assert.equal(get('ms-page').textContent, '第 2 / 2 页');
    await get('ms-prev').fire('click');
    assert.equal(get('ms-page').textContent, '第 1 / 2 页');
    await get('ms-next').fire('click');
    await get('ms-remove').fire('click');
    assert.equal(get('ms-page').textContent, '第 1 / 1 页');

    // Flush project settings sync.
    const synced = await multisend.flushMultiSendSync(true);
    assert.equal(synced, true);
    assert.ok(settingsPatches.length >= 1);
    assert.equal(settingsPatches.at(-1).multiSend.pages[0][0].name, '查状态');

    // Export JSON and re-import; verify invalid import is rejected cleanly.
    const exported = JSON.parse(multisend.exportMultiSendJson());
    assert.equal(exported.schema, 'edt.multiSend.v1');
    assert.equal(exported.multiSend.pages[0][0].data, 'AA 55 C9 01 01');
    assert.ok(multisend.importMultiSendObject({ periodMs: 5 }).error, 'periodMs < 10 must be rejected');
    assert.ok(multisend.importMultiSendObject({ unknownField: 1 }).error, 'unknown fields must be rejected');
    assert.equal(multisend.importMultiSendObject(exported).ok, true);

    // Channel disconnect automatically stops running multi-send loop.
    const loopPromise = get('ms-loop').fire('click');
    await new Promise((r) => setTimeout(r, 10));
    S.runtimes.get('a').state = 'stopped';
    emit('runtime', 'a');
    await loopPromise;
    assert.equal(get('ms-stop').disabled, true, 'disconnect must stop multi-send loop cleanly');
  } finally {
    multisend.stopMultiSend();
    S.runtimes.get('a').state = 'running';
    get('send-checksum').value = '';
    globalThis.fetch = originalFetch;
    globalThis.requestAnimationFrame = priorRaf;
  }
});

await test('v0.7.0 file-send chunking, size guard, cancellation and progress tracking', async () => {
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  const originalFetch = globalThis.fetch;
  S.sync = 'ready';
  S.capabilities.rawSend = { tcpClient: true };
  S.limits.maxSendBytes = 1048576;
  S.limits.maxJsonBodyBytes = 1048576;
  S.runtimes.set('a', { state: 'running', peers: [], modbusBusy: false });
  select('a');

  const received = [];
  let opSeq = 200;
  let holdSecondChunk = null;
  globalThis.fetch = async (url, init) => {
    const body = JSON.parse(init.body);
    const bytes = util.b64ToBytes(body.data);
    received.push(bytes);
    if (holdSecondChunk && received.length === 2) {
      await new Promise((r) => { holdSecondChunk = r; });
    }
    const id = `op-fs-${++opSeq}`;
    return response({ operation: { id, kind: 'send', channelId: 'a', state: 'succeeded', bytesWritten: bytes.length, result: { requestedBytes: bytes.length, bytesWritten: bytes.length } } });
  };

  try {
    filesend.initFileSend();
    // 1. Oversize guard (> 16 MiB rejected)
    const huge = new Uint8Array(filesend.MAX_FILE_SEND_BYTES + 1);
    assert.ok(filesend.setSelectedFileBytes('too-big.bin', huge).error);

    // 2. Multi-packet transfer preserves exact byte stream
    const payload = new Uint8Array(150);
    for (let i = 0; i < payload.length; i++) payload[i] = i & 0xff;
    assert.equal(filesend.setSelectedFileBytes('fw.bin', payload).ok, true);
    get('fs-size').value = '64';
    get('fs-delay').value = '0';
    await get('fs-start').fire('click');
    assert.equal(received.length, 3, '150 B with 64 B chunk size must send 3 packets (64 + 64 + 22)');
    assert.deepEqual(received.map((b) => b.length), [64, 64, 22]);
    const joined = new Uint8Array(150);
    joined.set(received[0], 0);
    joined.set(received[1], 64);
    joined.set(received[2], 128);
    assert.deepEqual([...joined], [...payload]);
    assert.equal(filesend.getFileSendProgress().confirmed, 150);

    // 3. Stopping mid-transfer prevents subsequent packets from being submitted
    received.length = 0;
    let releaseChunk = null;
    globalThis.fetch = async (url, init) => {
      const bytes = util.b64ToBytes(JSON.parse(init.body).data);
      received.push(bytes);
      if (received.length === 1) await new Promise((r) => { releaseChunk = r; });
      const id = `op-fs-${++opSeq}`;
      return response({ operation: { id, kind: 'send', channelId: 'a', state: 'succeeded', bytesWritten: bytes.length } });
    };
    const run = get('fs-start').fire('click');
    await new Promise((r) => setTimeout(r, 10));
    filesend.stopFileSend();
    releaseChunk?.();
    await run;
    assert.equal(received.length, 1, 'stopFileSend must prevent packets 2 and 3 from being sent');
  } finally {
    filesend.stopFileSend();
    globalThis.fetch = originalFetch;
    globalThis.requestAnimationFrame = priorRaf;
  }
});

await test('v0.7.0 VOFA+ waveform parsers (FireWater, JustFloat, CustomFrame) and 5000-pt ring CSV', () => {
  // 1. FireWater: fragmented floats, key=value aliases, noisy boot text, >8 KiB flood recovery
  const fw = new waveform.FireWaterParser();
  const noisy = util.utf8('System boot OK\r\n[INFO] sensors ready\r\n');
  assert.equal(fw.feed(noisy).length, 0, 'non-numeric boot logs must not emit spurious points');

  const splitLine = util.utf8('pid: 1.25, -4.5, 7.89\r\ntemp=25.4, pwm=800\n');
  const fwFrames = [];
  for (let i = 0; i < splitLine.length; i += 3) {
    fwFrames.push(...fw.feed(splitLine.subarray(i, i + 3)));
  }
  assert.equal(fwFrames.length, 2);
  assert.deepEqual(fwFrames[0].values, [1.25, -4.5, 7.89]);
  assert.deepEqual(fwFrames[1].values, [25.4, 800]);
  assert.deepEqual(fwFrames[1].names, ['temp', 'pwm']);

  // Unterminated > 8 KiB flood is discarded until LF, never treated as a new numeric line.
  const flood = new Uint8Array(10000).fill(0x41);
  assert.equal(fw.feed(flood).length, 0);
  const afterFlood = fw.feed(util.utf8('\n10.5, 20.5\n'));
  assert.equal(afterFlood.length, 1);
  assert.deepEqual(afterFlood[0].values, [10.5, 20.5]);

  // 2. JustFloat: 1-byte-at-a-time streaming, tail 00 00 80 7F alignment, NaN/Infinity/garbage self-recovery
  const jf = new waveform.JustFloatParser();
  const makeJustFloat = (floats) => {
    const buf = new ArrayBuffer(floats.length * 4 + 4);
    const dv = new DataView(buf);
    floats.forEach((v, idx) => dv.setFloat32(idx * 4, v, true));
    const u8 = new Uint8Array(buf);
    u8.set([0x00, 0x00, 0x80, 0x7f], floats.length * 4);
    return u8;
  };
  const garbageAndBad = new Uint8Array([
    0xde, 0xad, 0xbe, // misaligned garbage before first tail
    0x00, 0x00, 0x80, 0x7f, // tail (3 bytes -> discarded, resyncs here)
    ...makeJustFloat([NaN, 1.0]), // contains NaN -> discarded cleanly
    ...makeJustFloat([Infinity, -Infinity]), // non-finite -> discarded cleanly
    ...makeJustFloat([3.25, -6.5, 12.75]), // valid 3-channel frame
    ...makeJustFloat([4.5, -1.25, 0.0]), // second valid 3-channel frame
  ]);
  const jfFrames = [];
  for (let i = 0; i < garbageAndBad.length; i++) {
    jfFrames.push(...jf.feed(garbageAndBad.subarray(i, i + 1)));
  }
  assert.equal(jfFrames.length, 2);
  assert.deepEqual(jfFrames[0].values, [3.25, -6.5, 12.75]);
  assert.deepEqual(jfFrames[1].values, [4.5, -1.25, 0.0]);

  // 3. CustomFrame: AA 55 sliding header sync, Sum8 skip 2B check, signed/unsigned multi-type + scale
  const cf = new waveform.CustomFrameParser({
    headerHex: 'AA 55',
    frameLength: 10,
    checksum: 'sum8',
    checksumSkip: 2,
    fields: [
      { name: 'u8', offset: 2, type: 'uint8', scale: 1 },
      { name: 's16le', offset: 3, type: 'int16_le', scale: 0.1 },
      { name: 'u16be', offset: 5, type: 'uint16_be', scale: 1 },
      { name: 's8', offset: 7, type: 'int8', scale: 1 },
    ],
  });
  // Payload body: AA 55 | 0A | 9C FF (-100 int16_le -> -10.0) | 01 00 (256 uint16_be) | FE (-2 int8) | 00 | sum8(skip 2B)
  const rawBody = Uint8Array.of(0xaa, 0x55, 0x0a, 0x9c, 0xff, 0x01, 0x00, 0xfe, 0x00);
  const sum = checksum.computeChecksum(rawBody, 'sum8', 2).suffix[0];
  const validFrame = Uint8Array.of(...rawBody, sum);
  const badFrame = Uint8Array.of(...rawBody, (sum + 1) & 0xff);
  const stream = Uint8Array.of(0x99, 0xaa, ...badFrame, 0x00, ...validFrame);
  const cfFrames = [];
  for (let i = 0; i < stream.length; i += 2) cfFrames.push(...cf.feed(stream.subarray(i, i + 2)));
  assert.equal(cfFrames.length, 1);
  assert.deepEqual(cfFrames[0].names, ['u8', 's16le', 'u16be', 's8']);
  assert.equal(cfFrames[0].values[0], 10);
  assert.ok(Math.abs(cfFrames[0].values[1] - (-10.0)) < 1e-9);
  assert.equal(cfFrames[0].values[2], 256);
  assert.equal(cfFrames[0].values[3], -2);

  // 4. WaveformRing 5000-point wrap-around and CSV export
  const ring = new waveform.WaveformRing(4);
  for (let i = 1; i <= 6; i++) ring.push([i * 10, -i], ['A', 'B'], 1000 + i);
  assert.equal(ring.count, 4);
  assert.equal(ring.totalSamples, 6);
  assert.equal(ring.latest[0], 60);
  assert.equal(ring.min[1], -6);
  const csvLines = ring.toCsv().trim().split('\n');
  assert.equal(csvLines.length, 5, 'header + 4 wrapped points');
  assert.equal(csvLines[0], 'sample_index,timestamp_ms,A,B');
  assert.equal(csvLines[1], '2,1003,30,-3');
  assert.equal(csvLines[4], '5,1006,60,-6');
});

await test('v0.8.0 clicking left channel card switches terminal receive view directly and RTT logs highlight by level', async () => {
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  const rttCh = { id: 'rtt-080', displayName: 'jlink', type: 'jlinkRtt', settings: { mode: 'bridge', host: '127.0.0.1', port: 19021 } };
  const serCh = { id: 'ser-080', displayName: 'COM12', type: 'serial', settings: { portName: 'COM12', baudRate: 1000000, dataBits: 8, parity: 'none', stopBits: 1, flowControl: 'none' } };
  S.project.channels.push(rttCh, serCh);
  S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
  S.runtimes.set(rttCh.id, { state: 'running', peers: [] });
  S.runtimes.set(serCh.id, { state: 'running', peers: [] });
  emit('project', { cause: 'snapshot', projectRevision: S.projectRevision });

  let ts = 5_000_000n;
  const rx = (channelId, text) => {
    ts += 30_000n;
    const bytes = util.utf8(text);
    emit('data', { channelId, direction: 'rx', timestampUs: String(ts), byteCount: bytes.length, data: util.bytesToB64(bytes) });
  };
  const chooseView = async (value) => {
    for (const r of viewRadios.values()) r.checked = r.value === value;
    await viewRadios.get(value).fire('change');
  };

  try {
    await get('btn-clear').fire('click');
    await chooseView('auto');
    rx(serCh.id, 'SERIAL_RX_PAYLOAD');
    rx(rttCh.id, 'I/SYS system initialized\r\n');
    rx(rttCh.id, 'D/PLATFORM app_system heartbeat\r\n');
    rx(rttCh.id, 'W/BAT voltage warning\r\n');
    rx(rttCh.id, 'E/FLASH erase failed\r\n');
    rx(rttCh.id, 'plain unprefixed banner\r\n');

    // Find left-sidebar channel cards rendered by channels.js
    const cardOf = (id) => {
      const idx = S.project.channels.findIndex((c) => c.id === id);
      return get('channel-list').children[idx].children[0];
    };

    // 1. Clicking COM12 on the left directly switches terminal receive view to COM12
    await cardOf(serCh.id).fire('click');
    assert.equal(S.selectedChannelId, serCh.id);
    assert.equal(getTerminalFilter().channelId, serCh.id);
    const serRows = get('msglist').children.filter((r) => r.classList.contains('rx'));
    assert.equal(serRows.length, 1);
    assert.equal(serRows[0].querySelector('.bytes').textContent, toHexForTest('SERIAL_RX_PAYLOAD'));
    for (const cls of ['rtt-info', 'rtt-debug', 'rtt-warn', 'rtt-error', 'rtt-other']) {
      assert.equal(serRows[0].querySelector('.bytes').classList.contains(cls), false, 'non-RTT channel must not get RTT color classes');
    }

    // 2. Clicking jlink on the left directly switches terminal receive view to jlink (no second click at top)
    await cardOf(rttCh.id).fire('click');
    assert.equal(S.selectedChannelId, rttCh.id);
    assert.equal(getTerminalFilter().channelId, rttCh.id);
    const rttRows = get('msglist').children.filter((r) => r.classList.contains('rx'));
    assert.equal(rttRows.length, 5);
    assert.equal(rttRows[0].querySelector('.bytes').classList.contains('rtt-info'), true);
    assert.equal(rttRows[1].querySelector('.bytes').classList.contains('rtt-debug'), true);
    assert.equal(rttRows[2].querySelector('.bytes').classList.contains('rtt-warn'), true);
    assert.equal(rttRows[3].querySelector('.bytes').classList.contains('rtt-error'), true);
    assert.equal(rttRows[4].querySelector('.bytes').classList.contains('rtt-other'), true);

    // 3. Toggling #btn-all-channels shows mixed logs; clicking the ALREADY-selected jlink card on left switches back to jlink
    await get('btn-all-channels').fire('click');
    assert.equal(get('btn-all-channels').getAttribute('aria-pressed'), 'true');
    assert.equal(getTerminalFilter().channelId, '');
    assert.equal(get('msglist').children.filter((r) => r.classList.contains('rx')).length, 6);
    await cardOf(rttCh.id).fire('click');
    assert.equal(get('btn-all-channels').getAttribute('aria-pressed'), 'false');
    assert.equal(getTerminalFilter().channelId, rttCh.id);
    assert.equal(get('msglist').children.filter((r) => r.classList.contains('rx')).length, 5);

    // 4. Multi-line burst within a single RTT chunk renders per-line level spans; Hex mode strips RTT color classes
    rx(rttCh.id, 'I/BOOT start\r\nE/BUS fault\r\nother tail\r\n');
    const mixedBytes = get('msglist').children.at(-1).querySelector('.bytes');
    assert.equal(mixedBytes.children.length, 3);
    assert.deepEqual(mixedBytes.children.map((s) => s.className), ['rtt-info', 'rtt-error', 'rtt-other']);
    assert.equal(mixedBytes.children.map((s) => s.textContent).join(''), 'I/BOOT start\r\nE/BUS fault\r\nother tail\r\n');

    await chooseView('hex');
    const hexBytes = get('msglist').children.at(-1).querySelector('.bytes');
    assert.equal(hexBytes.children.length, 0);
    for (const cls of ['rtt-info', 'rtt-debug', 'rtt-warn', 'rtt-error', 'rtt-other']) {
      assert.equal(hexBytes.classList.contains(cls), false);
    }
    await chooseView('auto');

    // 5. Prefix classifier covers timestamps, brackets, ANSI CSI and avoids mid-line or lowercase false positives
    assert.equal(classifyRttLogLine('I/MAIN boot'), 'rtt-info');
    assert.equal(classifyRttLogLine('D/PLATFORM app_system heartbeat'), 'rtt-debug');
    assert.equal(classifyRttLogLine('W/SENSOR high temp'), 'rtt-warn');
    assert.equal(classifyRttLogLine('E/DMA timeout'), 'rtt-error');
    assert.equal(classifyRttLogLine('[0012.34] D/NET ok'), 'rtt-debug');
    assert.equal(classifyRttLogLine('[W/ADC] clipped'), 'rtt-warn');
    assert.equal(classifyRttLogLine('\u241b[32mI/ULOG colored\u241b[0m'), 'rtt-info');
    assert.equal(classifyRttLogLine('V/TRACE verbose'), 'rtt-other');
    assert.equal(classifyRttLogLine('i/o timeout'), 'rtt-other');
    assert.equal(classifyRttLogLine('system URI/path'), 'rtt-other');
  } finally {
    globalThis.requestAnimationFrame = priorRaf;
    S.project.channels.splice(-2, 2);
    S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
    S.runtimes.delete(rttCh.id);
    S.runtimes.delete(serCh.id);
    emit('project', { cause: 'snapshot', projectRevision: S.projectRevision });
    select('a');
  }

  function toHexForTest(str) {
    return util.toHex(util.utf8(str));
  }
});

await test('v0.8.1 composer fold toggle collapses sendbar and auto-expands on mode switch or preset fill', async () => {
  const cmp = get('composer');
  const foldBtn = get('btn-cmp-fold');
  assert.ok(cmp && foldBtn);
  assert.equal(cmp.classList.contains('folded'), false);
  assert.equal(foldBtn.getAttribute('aria-expanded'), 'true');
  assert.equal(get('btn-cmp-fold-text').textContent, '收起');

  await foldBtn.fire('click');
  assert.equal(cmp.classList.contains('folded'), true);
  assert.equal(foldBtn.getAttribute('aria-expanded'), 'false');
  assert.equal(get('btn-cmp-fold-text').textContent, '展开');

  switchSendMode('multi');
  assert.equal(cmp.classList.contains('folded'), false, 'switching send mode must auto-expand folded composer');
  assert.equal(get('btn-cmp-fold-text').textContent, '收起');

  await foldBtn.fire('click');
  assert.equal(cmp.classList.contains('folded'), true);
  fillSendbar({ encoding: 'text', data: 'AT' });
  assert.equal(cmp.classList.contains('folded'), false, 'filling preset must auto-expand folded composer');
});

await test('J-Link target device picker searches catalog, filters and populates device input', async () => {
  pending.splice(0);
  openChannelDialog({ type: 'jlinkRtt' });
  get('ch-rtt-device').value = 'STM32F411';
  const before = requests.length;
  await get('ch-rtt-pick-device').fire('click');
  assert.equal(get('dlg-jlink-device').open, true);
  assert.equal(get('jdev-query').value, 'STM32F411');
  assert.equal(requests.length, before + 1);
  assert.equal(requests.at(-1).url, '/api/v1/jlink-devices/search');
  assert.deepEqual(JSON.parse(requests.at(-1).init.body), {
    manufacturer: '', core: '', query: 'STM32F411', limit: 300,
  });

  pending.pop()(response({
    source: 'jlink_dll',
    total: 12144,
    matched: 2,
    manufacturers: ['ST', 'GigaDevice'],
    cores: ['Cortex-M3', 'Cortex-M4'],
    devices: [
      { manufacturer: 'ST', name: 'STM32F411CC', core: 'Cortex-M4', flashKB: 256, ramKB: 128 },
      { manufacturer: 'ST', name: 'STM32F411CE', core: 'Cortex-M4', flashKB: 512, ramKB: 128 },
    ],
  }));
  await new Promise((r) => setTimeout(r, 0));

  const rows = get('jdev-rows').children;
  assert.equal(rows.length, 2);
  assert.ok(get('jdev-source').textContent.includes('12,144'));
  assert.equal(get('jdev-ok').disabled, true);
  await rows[1].fire('click');
  assert.equal(get('jdev-ok').disabled, false);
  assert.ok(get('jdev-selected-info').textContent.includes('STM32F411CE'));
  await get('jdev-ok').fire('click');
  assert.equal(get('dlg-jlink-device').open, false);
  assert.equal(get('dlg-channel').open, true);
  assert.equal(get('ch-rtt-device').value, 'STM32F411CE');

  await get('ch-cancel').fire('click');
});

await test('Hidden terminal defers DOM work, virtualizes 2000 x 4KiB binary bursts, and preserves lazy UTF-8 carry on switch', async () => {
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  const ml = get('msglist');
  const prevViewHidden = get('view-terminal').hidden;
  const prevCH = ml.clientHeight;
  const prevCW = ml.clientWidth;
  const rttCh = { id: 'rtt-virt', displayName: 'RTT Virt', type: 'jlinkRtt', settings: { mode: 'bridge', host: '127.0.0.1', port: 19021 } };
  S.project.channels.push(rttCh);
  S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
  S.runtimes.set(rttCh.id, { state: 'running', peers: [] });
  try {
    select(rttCh.id);
    await get('btn-clear').fire('click');
    // Simulate real browser viewport size and switch away from terminal (hidden)
    ml.clientWidth = 960;
    ml.clientHeight = 540;
    ml.scrollTop = 0;
    ml.scrollHeight = 540;
    get('view-terminal').hidden = true;
    ml.replaceChildren();

    const payload4k = new Uint8Array(4096);
    for (let i = 0; i < payload4k.length; i++) payload4k[i] = (i * 37 + 11) & 0xff;
    const b64_4k = util.bytesToB64(payload4k);
    let ts = 2_000_000_000n;
    for (let i = 0; i < 2005; i++) {
      ts += 30000n;
      emit('data', { channelId: rttCh.id, direction: 'rx', timestampUs: String(ts), byteCount: 4096, data: b64_4k });
    }
    // Split a 3-byte Chinese UTF-8 char across the last two rows while terminal is STILL hidden!
    const splitCn = util.utf8('切换零卡顿\n');
    ts += 30000n;
    emit('data', { channelId: rttCh.id, direction: 'rx', timestampUs: String(ts), byteCount: 2, data: util.bytesToB64(splitCn.subarray(0, 2)) });
    ts += 30000n;
    emit('data', { channelId: rttCh.id, direction: 'rx', timestampUs: String(ts), byteCount: splitCn.length - 2, data: util.bytesToB64(splitCn.subarray(2)) });

    assert.equal(ml.childElementCount, 0, 'hidden terminal must perform zero DOM insertions');

    // Switch back to terminal: only a small virtual slice mounts, binary rows auto-render as Hex,
    // and valid UTF-8 Chinese text rows decode cleanly without corruption!
    get('view-terminal').hidden = false;
    emit('viewChanged', 'terminal');
    assert.equal(ml.dataset.totalRows, '2000');
    assert.ok(ml.childElementCount >= 2 && ml.childElementCount <= 40, `virtualized DOM should stay tiny (got ${ml.childElementCount})`);
    assert.equal(ml.children.at(-1).querySelector('.bytes').textContent, '切换零卡顿\n');
    const prevBinRow = ml.children.at(-3).querySelector('.bytes').textContent;
    assert.match(prevBinRow, /^[0-9A-F]{2}(?: [0-9A-F]{2})+$/, 'raw binary RTT rows in auto mode must render as clean Hex');
  } finally {
    globalThis.requestAnimationFrame = priorRaf;
    get('view-terminal').hidden = prevViewHidden;
    ml.clientHeight = prevCH;
    ml.clientWidth = prevCW;
    S.project.channels.pop();
    S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
    S.runtimes.delete(rttCh.id);
    select('a');
  }
});

await test('J-Link RTT dialog remembers last chip and connection config across new channel opens', async () => {
  const store = new Map();
  const prevLS = globalThis.localStorage;
  globalThis.localStorage = {
    getItem: (k) => (store.has(k) ? store.get(k) : null),
    setItem: (k, v) => store.set(k, String(v)),
    removeItem: (k) => store.delete(k),
  };
  try {
    openChannelDialog({ type: 'jlinkRtt' });
    get('ch-rtt-mode').value = 'usb';
    await get('ch-rtt-mode').fire('change');
    get('ch-rtt-device').value = 'STM32F411CE';
    get('ch-rtt-interface').value = 'SWD';
    get('ch-rtt-speed').value = '8000';
    get('ch-rtt-serial').value = '99887766';
    get('ch-rtt-addr').value = '0x20000400';
    get('ch-rtt-usb-timeout').value = '6000';
    const saved = get('form-channel').fire('submit');
    pending.shift()(response({ channel: { id: 'rtt-mem' } }, 201));
    await saved;

    // Re-opening Add Channel for J-Link RTT automatically restores all last settings
    openChannelDialog({ type: 'jlinkRtt' });
    assert.equal(get('ch-rtt-mode').value, 'usb');
    assert.equal(get('ch-rtt-device').value, 'STM32F411CE');
    assert.equal(get('ch-rtt-interface').value, 'SWD');
    assert.equal(get('ch-rtt-speed').value, '8000');
    assert.equal(get('ch-rtt-serial').value, '99887766');
    assert.equal(get('ch-rtt-addr').value, '0x20000400');
    assert.equal(get('ch-rtt-usb-timeout').value, '6000');
    await get('ch-cancel').fire('click');

    // Editing an existing RTT channel still loads that channel's own settings instead of lastRtt
    openChannelDialog({ channel: { id: 'rtt-other', type: 'jlinkRtt', settings: { mode: 'usb', device: 'NRF52840_XXAA', interface: 'SWD', speedKHz: 4000, connectTimeoutMs: 10000 } } });
    assert.equal(get('ch-rtt-device').value, 'NRF52840_XXAA');
    assert.equal(get('ch-rtt-speed').value, '4000');
    await get('ch-cancel').fire('click');

    // Even after a full app restart on a new random port (empty localStorage), backend snapshot lastJLinkRtt restores config
    store.clear();
    S.lastJLinkRtt = { mode: 'usb', usb: { device: 'STM32H743VI', interface: 'SWD', speedKHz: 12000, serialNumber: '', rttAddress: '0x24000000 0x80000', connectTimeoutMs: 10000 } };
    openChannelDialog({ type: 'jlinkRtt' });
    assert.equal(get('ch-rtt-device').value, 'STM32H743VI');
    assert.equal(get('ch-rtt-speed').value, '12000');
    assert.equal(get('ch-rtt-addr').value, '0x24000000 0x80000');
    await get('ch-cancel').fire('click');
  } finally {
    S.lastJLinkRtt = null;
    if (prevLS === undefined) delete globalThis.localStorage;
    else globalThis.localStorage = prevLS;
    select('a');
  }
});

await test('High-baud serial presets (3M/4M/6M/12M) and streaming UTF-8 / CH340 32B packet-framing edge cases', async () => {
  const priorRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => { fn(); return 1; };
  globalThis.ResizeObserver = class { observe() {} };

  // 1. High-baud dropdown presets restore directly without falling back to "custom"
  for (const baud of [3000000, 4000000, 6000000, 12000000]) {
    openChannelDialog({ channel: { id: `ser-${baud}`, type: 'serial', settings: { portName: 'COM11', baudRate: baud, dataBits: 8, parity: 'none', stopBits: 1, flowControl: 'none' } } });
    assert.equal(get('ch-baud').value, String(baud), `preset ${baud} must select dropdown option directly`);
    assert.equal(get('ch-baud-custom').hidden, true);
    await get('ch-cancel').fire('click');
  }

  const serSlow = { id: 'ser-9600', displayName: 'CH340-9600', type: 'serial', settings: { portName: 'COM11', baudRate: 9600, dataBits: 8, parity: 'none', stopBits: 1, flowControl: 'none' } };
  const rttSplit = { id: 'rtt-split', displayName: 'RTT-Split', type: 'jlinkRtt', settings: { mode: 'bridge', host: '127.0.0.1', port: 19021 } };
  S.project.channels.push(serSlow, rttSplit);
  S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
  S.runtimes.set(serSlow.id, { state: 'running', peers: [] });
  S.runtimes.set(rttSplit.id, { state: 'running', peers: [] });

  let ts = 9_000_000n;
  const emitRx = (channelId, bytes, gapUs) => {
    ts += BigInt(gapUs);
    emit('data', {
      channelId, direction: 'rx', timestampUs: String(ts),
      byteCount: bytes.length, data: util.bytesToB64(Uint8Array.from(bytes)),
    });
  };
  const chooseView = async (value) => {
    for (const r of viewRadios.values()) r.checked = r.value === value;
    await viewRadios.get(value).fire('change');
  };

  try {
    applyTerminalFilter({ direction: 'both', channelId: '' });
    await get('btn-clear').fire('click');
    await chooseView('text');

    // 2. 4-byte emoji split 1+1+1+1 across >15 ms gaps (non-coalesced rows) decodes with zero U+FFFD
    const emoji = util.utf8('🚀🔥');
    const beforeEmoji = get('msglist').childElementCount;
    for (let i = 0; i < emoji.length; i++) emitRx(serSlow.id, emoji.subarray(i, i + 1), 30000n);
    const emojiRows = get('msglist').children.slice(beforeEmoji);
    assert.equal(emojiRows.length, 8);
    assert.equal(emojiRows.map((r) => r.querySelector('.bytes').textContent).join(''), '🚀🔥');

    // 3. 3-byte Chinese split right across MAX_ROW_BYTES (4096 B) boundary preserves exact character
    const boundary = new Uint8Array(4098);
    boundary.fill(0x41, 0, 4095); // 4095 'A's + 3-byte '中' (E4 B8 AD) -> E4 in row 1, B8 AD in row 2
    boundary[4095] = 0xe4; boundary[4096] = 0xb8; boundary[4097] = 0xad;
    const beforeBoundary = get('msglist').childElementCount;
    emitRx(serSlow.id, boundary, 60000n);
    const bRows = get('msglist').children.slice(beforeBoundary);
    assert.equal(bRows.length, 2);
    assert.equal(bRows.map((r) => r.querySelector('.bytes').textContent).join(''), 'A'.repeat(4095) + '中');

    // 4. Mid-stream UTF-8 BOM (EF BB BF) across row boundary is preserved (ignoreBOM: true)
    const beforeBom = get('msglist').childElementCount;
    emitRx(serSlow.id, [0xef, 0xbb], 60000n);
    emitRx(serSlow.id, [0xbf, 0x41], 60000n);
    const bomText = get('msglist').children.slice(beforeBom).map((r) => r.querySelector('.bytes').textContent).join('');
    assert.equal(bomText, '\uFEFFA', 'mid-stream U+FEFF must not be silently stripped on row reset');

    // 5. CH340 9600 bps 32-byte USB-packet boundary (~33.3 ms wire time per 32 B chunk) coalesces cleanly,
    //    while a real 60 ms inter-frame pause splits into 2 rows without mangling Chinese UTF-8!
    const ch340Msg = util.utf8('帧一：串口9600测试中文不会在32字节USB边界被拆乱码');
    assert.ok(ch340Msg.length > 64);
    const beforeCh340 = get('msglist').childElementCount;
    emitRx(serSlow.id, ch340Msg.subarray(0, 32), 100000n);
    emitRx(serSlow.id, ch340Msg.subarray(32, 64), 34000n); // ~33.3 ms wire time -> ~0.7 ms true silence -> coalesce!
    emitRx(serSlow.id, ch340Msg.subarray(64), BigInt(Math.ceil((ch340Msg.length - 64) * 10 * 1_000_000 / 9600) + 1000));
    assert.equal(get('msglist').childElementCount, beforeCh340 + 1, 'continuous 9600 bps 32B USB chunks must coalesce into 1 frame');
    assert.equal(get('msglist').children.at(-1).querySelector('.bytes').textContent, new TextDecoder().decode(ch340Msg));
    // Next frame after real 40 ms wire silence + wire time must start a new row
    const f2 = util.utf8('帧二：独立新行');
    const f2WireUs = BigInt(Math.ceil(f2.length * 10 * 1_000_000 / 9600));
    emitRx(serSlow.id, f2, f2WireUs + 40000n);
    assert.equal(get('msglist').childElementCount, beforeCh340 + 2);
    assert.equal(get('msglist').children.at(-1).querySelector('.bytes').textContent, '帧二：独立新行');

    // 6. Auto-mode RTT short Chinese row starting with split continuation bytes stays Text (not misdetected as binary Hex)
    await chooseView('auto');
    const rttCn = util.utf8('I/传感器温度正常：25.6℃\n');
    const beforeRttSplit = get('msglist').childElementCount;
    emitRx(rttSplit.id, rttCn.subarray(0, 3), 60000n); // 'I/' + 1st byte of '传' (0xE4)
    emitRx(rttSplit.id, rttCn.subarray(3), 60000n);    // starts with 2 continuation bytes (0xBC 0xA0) + rest
    assert.equal(get('msglist').children.at(-1).querySelector('.bytes').textContent, '传感器温度正常：25.6℃\n');
  } finally {
    globalThis.requestAnimationFrame = priorRaf;
    delete globalThis.ResizeObserver;
    S.project.channels.splice(-2, 2);
    S.channelMap = new Map(S.project.channels.map((c) => [c.id, c]));
    S.runtimes.delete(serSlow.id);
    S.runtimes.delete(rttSplit.id);
    await chooseView('auto');
    select('a');
  }
});

await test('update reminder bar, modal XSS safety, dismiss and auto-check toggle', async () => {
  pending.splice(0);
  assert.equal(updates.isSafeReleaseUrl('https://github.com/hxhxhxhy1226/LinkScope/releases/tag/v0.9.9'), true);
  assert.equal(updates.isSafeReleaseUrl('https://evil.example/releases/tag/v0.9.9'), false);
  assert.equal(updates.isSafeReleaseUrl('javascript:alert(1)'), false);

  updates.initUpdates();
  const sampleUpdate = {
    currentVersion: '0.9.8',
    autoCheck: true,
    checking: false,
    status: 'update_available',
    updateAvailable: true,
    ignoredVersion: null,
    dismissed: false,
    checkedAtUs: '1766560000000000',
    error: null,
    latest: {
      version: '0.9.9',
      tag: 'v0.9.9',
      name: 'LinkScope v0.9.9',
      publishedAt: '2026-12-25T10:00:00Z',
      releaseUrl: 'https://github.com/hxhxhxhy1226/LinkScope/releases/tag/v0.9.9',
      downloadUrl: 'https://github.com/hxhxhxhy1226/LinkScope/releases/download/v0.9.9/LinkScope-0.9.9-win64.exe',
      downloadName: 'LinkScope-0.9.9-win64.exe',
      downloadSize: 1880000,
      notes: 'Highlights <script>alert(1)</script>',
    },
  };

  const loadP = updates.loadUpdates();
  assert.equal(requests.at(-1).url, '/api/v1/updates');
  pending.shift()(response(sampleUpdate));
  await loadP;

  assert.equal(get('update-bar').hidden, false);
  assert.match(get('update-bar-msg').textContent, /发现新版本 v0\.9\.9/);
  assert.equal(get('nav-settings-dot').hidden, false);
  assert.equal(get('side-update-pill').hidden, false);
  assert.equal(get('btn-view-update').hidden, false);
  assert.equal(get('update-bar-download').getAttribute('href'), sampleUpdate.latest.downloadUrl);

  // Open detail modal and verify plain-text rendering & verified hrefs.
  await get('update-bar-detail').fire('click');
  assert.equal(get('dlg-update').open, true);
  assert.equal(get('upd-dlg-notes').textContent, 'Highlights <script>alert(1)</script>');
  assert.equal(get('upd-dlg-download').getAttribute('href'), sampleUpdate.latest.downloadUrl);
  assert.equal(get('upd-dlg-release').getAttribute('href'), sampleUpdate.latest.releaseUrl);

  // Dismiss version -> POST /api/v1/updates/dismiss hides banner and closes modal.
  const ignP = get('upd-dlg-ignore').fire('click');
  assert.equal(requests.at(-1).url, '/api/v1/updates/dismiss');
  assert.deepEqual(JSON.parse(requests.at(-1).init.body), { version: '0.9.9' });
  pending.shift()(response({ ...sampleUpdate, ignoredVersion: '0.9.9', dismissed: true }));
  await ignP;
  assert.equal(get('update-bar').hidden, true);
  assert.equal(get('nav-settings-dot').hidden, true);
  assert.equal(get('dlg-update').open, false);
  assert.equal(get('btn-unignore-update').hidden, false);

  // Toggle auto-check preference -> PUT /api/v1/updates/settings.
  get('set-auto-update').checked = false;
  const togP = get('set-auto-update').fire('change');
  assert.equal(requests.at(-1).url, '/api/v1/updates/settings');
  assert.deepEqual(JSON.parse(requests.at(-1).init.body), { autoCheck: false });
  pending.shift()(response({ ...sampleUpdate, autoCheck: false, dismissed: true }));
  await togP;
  assert.match(get('upd-note').textContent, /已关闭启动时自动检查更新/);

  // Manual check returning up_to_date.
  const chkP = get('btn-check-update').fire('click');
  assert.equal(requests.at(-1).url, '/api/v1/updates/check');
  assert.deepEqual(JSON.parse(requests.at(-1).init.body), { force: true });
  pending.shift()(response({
    currentVersion: '0.9.9',
    autoCheck: false,
    checking: false,
    status: 'up_to_date',
    updateAvailable: false,
    ignoredVersion: null,
    dismissed: false,
    checkedAtUs: '1766560100000000',
    error: null,
    latest: sampleUpdate.latest,
  }));
  await chkP;
  assert.equal(get('update-bar').hidden, true);
  assert.equal(get('btn-view-update').hidden, true);
  assert.match(get('upd-note').textContent, /已是最新版本/);
});
