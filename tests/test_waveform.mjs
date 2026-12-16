// Pure Node parser/stream lifecycle/RAF behavior tests; no dependencies, browser or real network.
// These algorithmic stress checks are not a 60 FPS benchmark or real-device acceptance.
// Run: node --test tests/test_waveform.mjs
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { test } from 'node:test';

class FakeElement {
  constructor(tag = 'div') {
    this.tagName = tag.toUpperCase();
    this.value = ''; this.textContent = ''; this.children = []; this.attributes = new Map();
    this.events = new Map(); this.dataset = {}; this.style = {}; this.hidden = false;
    this.classes = new Set(); this.isConnected = true;
    this.classList = {
      add: (...items) => items.forEach((x) => this.classes.add(x)),
      remove: (...items) => items.forEach((x) => this.classes.delete(x)),
      contains: (x) => this.classes.has(x),
      toggle: (x, force) => {
        const next = force === undefined ? !this.classes.has(x) : !!force;
        if (next) this.classes.add(x); else this.classes.delete(x);
        return next;
      },
    };
  }
  set className(value) { this.classes = new Set(String(value).split(/\s+/).filter(Boolean)); }
  get className() { return [...this.classes].join(' '); }
  setAttribute(key, value) { this.attributes.set(key, String(value)); }
  getAttribute(key) { return this.attributes.get(key) ?? null; }
  removeAttribute(key) { this.attributes.delete(key); }
  addEventListener(type, callback) {
    if (!this.events.has(type)) this.events.set(type, []);
    this.events.get(type).push(callback);
  }
  fire(type, extra = {}) {
    return Promise.all((this.events.get(type) || []).map((f) => f({ target: this, preventDefault() {}, ...extra })));
  }
  replaceChildren(...nodes) { this.children = nodes; }
  append(node) { this.children.push(node); }
  querySelectorAll() { return []; }
  contains(node) { return this === node || this.children.some((c) => c instanceof FakeElement && c.contains(node)); }
  focus() { document.activeElement = this; }
  getBoundingClientRect() { return { left: 0, top: 0, width: this.clientWidth || 640, height: this.clientHeight || 360 }; }
}
const html = await readFile(new URL('../web/index.html', import.meta.url), 'utf8');
const elements = new Map([...html.matchAll(/\bid="([^"]+)"/g)].map((m) => [m[1], new FakeElement()]));
for (const id of ['wf-cf-error', 'wf-range-error', 'wf-tx-target']) if (!elements.has(id)) elements.set(id, new FakeElement());
const get = (id) => elements.get(id);
const documentEvents = new Map();
globalThis.Node = FakeElement;
globalThis.document = {
  hidden: false, activeElement: null, documentElement: new FakeElement('html'), body: new FakeElement('body'),
  getElementById: get, createElement: (tag) => new FakeElement(tag),
  createElementNS: (_ns, tag) => new FakeElement(tag), createDocumentFragment: () => new FakeElement('#fragment'),
  addEventListener: (type, callback) => {
    if (!documentEvents.has(type)) documentEvents.set(type, []);
    documentEvents.get(type).push(callback);
  },
  querySelector: () => ({ value: 'hex' }), querySelectorAll: () => [],
};
globalThis.window = { devicePixelRatio: 2, addEventListener() {} };
const stored = new Map();
globalThis.sessionStorage = {
  getItem: (key) => stored.get(key) ?? null,
  setItem: (key, value) => stored.set(key, String(value)),
  removeItem: (key) => stored.delete(key),
};
const raf = new Map(); let rafSequence = 0;
globalThis.requestAnimationFrame = (callback) => { raf.set(++rafSequence, callback); return rafSequence; };
const flushFrames = () => {
  let remaining = 100;
  while (raf.size) {
    assert.ok(remaining-- > 0, 'RAF must not continuously requeue when idle');
    const entries = [...raf]; raf.clear();
    for (const [, callback] of entries) callback();
  }
};
const numericCanvasCalls = [];
const context = { measureText: (text) => ({ width: String(text).length * 6 }) };
for (const name of ['setTransform', 'fillRect', 'beginPath', 'moveTo', 'lineTo', 'stroke', 'fillText', 'save', 'rect', 'clip', 'restore', 'setLineDash', 'arc', 'fill', 'roundRect']) {
  context[name] = (...args) => {
    for (const value of args) if (typeof value === 'number') assert.ok(Number.isFinite(value), `${name} must receive finite coordinates`);
    numericCanvasCalls.push([name, ...args]);
  };
}
const canvas = get('wf-canvas');
canvas.clientWidth = 640; canvas.clientHeight = 360;
canvas.getContext = () => context;
get('view-waveform').hidden = true;

const wf = await import(new URL('../web/waveform.js', import.meta.url));
const { S, emit, applySnapshot } = await import(new URL('../web/state.js', import.meta.url));
const { computeChecksum } = await import(new URL('../web/checksum.js', import.meta.url));
const utf8 = (text) => new TextEncoder().encode(text);
const concat = (...chunks) => {
  const out = new Uint8Array(chunks.reduce((n, b) => n + b.length, 0));
  let offset = 0; for (const b of chunks) { out.set(b, offset); offset += b.length; }
  return out;
};
const makeJF = (values) => {
  const bytes = new Uint8Array(values.length * 4 + 4);
  const dv = new DataView(bytes.buffer);
  values.forEach((v, i) => dv.setFloat32(i * 4, v, true));
  bytes.set([0, 0, 0x80, 0x7f], values.length * 4);
  return bytes;
};
const makeCF = (v = 7) => Uint8Array.of(0xaa, 0x55, v, 0, 0, v);
const cfConfig = () => ({ headerHex: 'AA 55', frameLength: 6, checksum: 'sum8', checksumSkip: 2,
  fields: [{ name: 'value', offset: 2, type: 'uint8', scale: 1 }] });
const splitFeed = (parser, bytes, stride = 1) => {
  const frames = [];
  for (let i = 0; i < bytes.length; i += stride) frames.push(...parser.feed(bytes.subarray(i, i + stride)));
  return frames;
};
function setupChannel(type = 'tcpClient', id = 'a') {
  S.sync = 'ready'; S.instanceId = 'wf-test';
  S.project = { channels: [
    { id: 'a', displayName: 'A', type: id === 'a' ? type : 'tcpClient', settings: {} },
    { id: 'b', displayName: 'B', type: id === 'b' ? type : 'tcpClient', settings: {} },
  ] };
  S.channelMap = new Map(S.project.channels.map((ch) => [ch.id, ch]));
  S.selectedChannelId = id;
  S.runtimes = new Map(['a', 'b'].map((ch) => [ch, { state: 'running', peers: [{ peerId: 'p1' }, { peerId: 'p2' }], modbusBusy: false }]));
  wf.setWaveformListenChannel(''); wf.setWaveformPaused(false); wf.setWaveformProtocol('firewater');
  wf.clearWaveform();
}
wf.initWaveform();

await test('FireWater preserves UTF-8 aliases and numbers across 1B fragments, ignoring logs', () => {
  const parser = new wf.FireWaterParser();
  const out = splitFeed(parser, utf8('System boot OK\r\n温度=25.4, pwm=-8e2\r\npid: +.5, -4.5, 0.\n'));
  assert.deepEqual(out, [
    { values: [25.4, -800], names: ['温度', 'pwm'] },
    { values: [0.5, -4.5, 0], names: null },
  ]);
});
await test('FireWater rejects malformed/non-finite tokens and excess channels, not just the first 16', () => {
  for (const line of ['', 'Boot OK', '1,NaN', '1,Infinity', '1,1e309', '0x10', '1 trailing', 'x=1,y=', '1,,2', `${'1,'.repeat(16)}boot`]) {
    assert.equal(wf.parseFireWaterLine(line), null, line);
  }
  assert.deepEqual(wf.parseFireWaterLine('a:1, b:2,').values, [1, 2]);
  assert.equal(wf.parseFireWaterLine('1,'.repeat(17)), null);
});
await test('FireWater handles >8KiB batches of complete legal lines without clipping any frame', () => {
  const count = 10000;
  const batch = utf8(Array.from({ length: count }, (_, i) => `${i},-${i}\n`).join('') + '12.');
  assert.ok(batch.length > 8192);
  const parser = new wf.FireWaterParser();
  const out = parser.feed(batch);
  assert.equal(out.length, count);
  assert.deepEqual(out[0].values, [0, -0]);
  assert.deepEqual(out.at(-1).values, [count - 1, -(count - 1)]);
  assert.deepEqual(parser.feed(utf8('5\n'))[0].values, [12.5]);
  assert.equal(parser.pending, '');
});
await test('FireWater exact 8KiB line is accepted; overlong residual is discarded through LF', () => {
  const parser = new wf.FireWaterParser();
  assert.deepEqual(parser.feed(utf8('1' + ' '.repeat(8191) + '\n'))[0].values, [1]);
  assert.equal(parser.feed(utf8('9'.repeat(9000))).length, 0);
  assert.equal(parser.feed(utf8('1.25\n')).length, 0, 'suffix of the overlong line must never become a false sample');
  assert.deepEqual(parser.feed(utf8('2.5\n'))[0].values, [2.5]);
  assert.deepEqual(parser.feed(utf8('A'.repeat(9000) + '\n3\n4\n')).map((f) => f.values), [[3], [4]]);
  assert.ok(parser.length <= wf.FIREWATER_MAX_BUF);
});
await test('FireWater reset and discardPartial do not join old fragments into new samples', () => {
  const parser = new wf.FireWaterParser();
  parser.feed(utf8('7.')); parser.discardPartial();
  assert.deepEqual(parser.feed(utf8('5\n2\n')).map((f) => f.values), [[2]]);
  parser.feed(utf8('3.')); parser.reset();
  assert.deepEqual(parser.feed(utf8('4\n'))[0].values, [4]);
});

await test('JustFloat 1B fragments preserve 16 channels and signed zero', () => {
  const values = Array.from({ length: 16 }, (_, i) => i - 8); values[3] = -0;
  const out = splitFeed(new wf.JustFloatParser(), concat(makeJF(values), makeJF([1.25, -3.5])));
  assert.equal(out.length, 2); assert.deepEqual(out[0].values, values);
  assert.deepEqual(out[1].values, [1.25, -3.5]);
});
await test('JustFloat resynchronizes malformed, overlong and non-finite frames at exact tail', () => {
  const out = splitFeed(new wf.JustFloatParser(), concat(
    Uint8Array.of(1, 2, 3, 0, 0, 0x80, 0x7f), makeJF([NaN, 1]),
    makeJF([Infinity, -Infinity]), makeJF(Array(17).fill(1)), makeJF([3.25]), makeJF([-6.5]),
  ));
  assert.deepEqual(out.map((f) => f.values), [[3.25], [-6.5]]);
});
await test('JustFloat >64KiB single batch retains every legal frame, including its beginning', () => {
  const count = 20000; const bytes = new Uint8Array(count * 12); const dv = new DataView(bytes.buffer);
  for (let i = 0; i < count; i++) {
    dv.setFloat32(i * 12, i, true); dv.setFloat32(i * 12 + 4, -i, true);
    bytes.set([0, 0, 0x80, 0x7f], i * 12 + 8);
  }
  const out = new wf.JustFloatParser().feed(bytes);
  assert.equal(out.length, count); assert.deepEqual(out[0].values, [0, -0]);
  assert.deepEqual(out.at(-1).values, [count - 1, -(count - 1)]);
});
await test('JustFloat no-tail flood and 1B pressure reuse constant storage instead of concat/re-scan', () => {
  const parser = new wf.JustFloatParser(); const storage = parser._frame;
  assert.equal(parser.feed(new Uint8Array(2 * 1024 * 1024).fill(0xcc)).length, 0);
  const one = Uint8Array.of(0xcc);
  for (let i = 0; i < 200000; i++) assert.equal(parser.feed(one).length, 0);
  assert.equal(parser._frame, storage); assert.ok(parser.buf.length <= 68);
  assert.equal(splitFeed(parser, Uint8Array.of(0, 0, 0x80, 0x7f)).length, 0);
  assert.deepEqual(parser.feed(makeJF([8]))[0].values, [8]);
});
await test('JustFloat all two-chunk boundaries, including tail splits, are equivalent', () => {
  const bytes = concat(makeJF([1.5, 2.25]), makeJF([-4]));
  for (let split = 1; split < bytes.length; split++) {
    const parser = new wf.JustFloatParser();
    assert.deepEqual([...parser.feed(bytes.subarray(0, split)), ...parser.feed(bytes.subarray(split))].map((f) => f.values), [[1.5, 2.25], [-4]]);
  }
  const parser = new wf.JustFloatParser(); parser.feed(concat(makeJF([1]).subarray(0, 6)));
  parser.discardPartial();
  assert.deepEqual(parser.feed(concat(Uint8Array.of(0x80, 0x7f), makeJF([9]))).map((f) => f.values), [[9]]);
});

await test('CustomFrame configuration is strict, Chinese errors are explicit, and scale=0 stays zero', () => {
  const invalid = [null, [], { headerHex: '' }, { headerHex: 'A' }, { headerHex: 'GG' }, { headerHex: 'AA '.repeat(33) },
    ...[0, -1, 257, 1.5, Infinity, true, '', '0x10'].map((frameLength) => ({ frameLength })),
    { checksum: 'unknown' }, { checksum: 'sum8', checksumSkip: 5 }, { frameLength: 2, checksum: 'sum8' },
    ...[-1, 1.5, 33, false, ''].map((checksumSkip) => ({ checksumSkip })), { fields: [] },
    { fields: Array(9).fill(cfConfig().fields[0]) },
    ...['toString', '__proto__', 'uint64', ''].map((type) => ({ fields: [{ ...cfConfig().fields[0], type }] })),
    ...[-1, 5, 1.5, true, ''].map((offset) => ({ fields: [{ ...cfConfig().fields[0], type: 'uint16_le', offset }] })),
    ...[NaN, Infinity, null, false, '', 'wat', undefined].map((scale) => ({ fields: [{ ...cfConfig().fields[0], scale }] })),
    { fields: [{ ...cfConfig().fields[0], name: 'x'.repeat(33) }] }, { extra: true },
  ];
  for (const config of invalid) {
    const result = wf.validateCustomFrameConfig(config);
    assert.equal(result.ok, false, JSON.stringify(config)); assert.match(result.error, /[\u4e00-\u9fff]/);
    const parser = new wf.CustomFrameParser(config);
    assert.equal(parser.feed(makeCF()).length, 0); assert.ok(parser.configError);
  }
  const zero = { ...cfConfig(), frameLength: '6', fields: [{ name: 'z', type: 'uint8', offset: '2', scale: '0' }] };
  const checked = wf.validateCustomFrameConfig(zero);
  assert.equal(checked.ok, true); assert.equal(checked.config.fields[0].scale, 0);
  assert.deepEqual(new wf.CustomFrameParser(zero).feed(makeCF(127))[0].values, [0]);
});
await test('CustomFrame reads every supported signed/unsigned/endian type and CRC16', () => {
  const config = { headerHex: 'AA 55', frameLength: 22, checksum: 'crc16_modbus', checksumSkip: 2,
    fields: Object.keys(wf.CUSTOM_FIELD_TYPES).map((type, i) => ({ name: type, type,
      offset: [2, 3, 4, 6, 8, 10, 12, 16][i], scale: i === 7 ? -0.5 : 1 })) };
  const body = new Uint8Array(20); body.set([0xaa, 0x55]); const dv = new DataView(body.buffer);
  dv.setUint8(2, 250); dv.setInt8(3, -2); dv.setUint16(4, 50000, true); dv.setInt16(6, -1234, true);
  dv.setUint16(8, 40000, false); dv.setInt16(10, -2345, false); dv.setInt32(12, -2147483648, true); dv.setFloat32(16, 3.25, true);
  const frame = concat(body, computeChecksum(body, config.checksum, 2).suffix);
  assert.deepEqual(splitFeed(new wf.CustomFrameParser(config), frame)[0].values, [250, -2, 50000, -1234, 40000, -2345, -2147483648, -1.625]);
});
await test('CustomFrame checksum modes reject bad frames and preserve embedded/overlapping headers', () => {
  for (const checksum of ['sum8', 'xor8', 'crc16_modbus', 'crc16_ccitt']) {
    const body = Uint8Array.of(0xaa, 0x55, 7, 9);
    const suffix = computeChecksum(body, checksum, 2).suffix; const good = concat(body, suffix);
    const bad = good.slice(); bad[bad.length - 1] ^= 1;
    const config = { ...cfConfig(), checksum, frameLength: good.length };
    assert.deepEqual(splitFeed(new wf.CustomFrameParser(config), concat(bad, good)).map((f) => f.values), [[7]]);
  }
  const overlapConfig = { headerHex: 'AA AA 55', frameLength: 6, checksum: 'sum8', checksumSkip: 3,
    fields: [{ name: 'v', offset: 3, type: 'uint8', scale: 1 }] };
  assert.deepEqual(splitFeed(new wf.CustomFrameParser(overlapConfig), Uint8Array.of(0xaa, 0xaa, 0xaa, 0x55, 4, 0, 4))[0].values, [4]);
  const embedded = concat(Uint8Array.of(0xaa, 0x55), makeCF(5));
  assert.deepEqual(splitFeed(new wf.CustomFrameParser(cfConfig()), embedded).map((f) => f.values), [[5]]);
});
await test('CustomFrame >64KiB batch retains every legal frame and 1B garbage uses constant storage', () => {
  const count = 30000; const bytes = new Uint8Array(count * 6);
  for (let i = 0; i < count; i++) bytes.set(makeCF(i % 128), i * 6);
  const parser = new wf.CustomFrameParser(cfConfig()); const storage = parser._frame;
  const out = parser.feed(bytes); assert.equal(out.length, count);
  assert.deepEqual(out[0].values, [0]); assert.deepEqual(out.at(-1).values, [(count - 1) % 128]);
  assert.equal(parser.feed(new Uint8Array(2 * 1024 * 1024).fill(0xcc)).length, 0);
  const one = Uint8Array.of(0xaa);
  for (let i = 0; i < 200000; i++) assert.equal(parser.feed(one).length, 0);
  assert.equal(parser._frame, storage); assert.ok(parser.buf.length <= 256);
  assert.deepEqual(parser.feed(makeCF(11))[0].values, [11]);
});
await test('CustomFrame invalid reconfiguration resets state instead of silently clamping or retaining old rules', () => {
  const parser = new wf.CustomFrameParser(cfConfig()); parser.feed(makeCF(4).subarray(0, 3));
  assert.equal(parser.setConfig({ ...cfConfig(), fields: [{ ...cfConfig().fields[0], type: 'bad' }] }).ok, false);
  assert.equal(parser.feed(makeCF(4)).length, 0); assert.equal(parser.frameLength, 0);
  parser.setConfig(cfConfig()); assert.deepEqual(parser.feed(makeCF(8))[0].values, [8]);
  const overflow = { ...cfConfig(), fields: [{ ...cfConfig().fields[0], scale: Number.MAX_VALUE }] };
  assert.equal(new wf.CustomFrameParser(overflow).feed(makeCF(2)).length, 0);
  const floatConfig = { headerHex: 'AA 55', frameLength: 6, checksum: '', checksumSkip: 2,
    fields: [{ name: 'f', offset: 2, type: 'float32_le', scale: 1 }] };
  const floating = (v) => { const a = new Uint8Array(6); a.set([0xaa, 0x55]); new DataView(a.buffer).setFloat32(2, v, true); return a; };
  assert.deepEqual(new wf.CustomFrameParser(floatConfig).feed(concat(floating(NaN), floating(1.5))).map((f) => f.values), [[1.5]]);
});
await test('All three protocols give identical results under deterministic arbitrary chunking', () => {
  const cases = [
    [() => new wf.FireWaterParser(), utf8('boot\n1,2\n温度=3.25,pwm=4\n5.5\n6.')],
    [() => new wf.JustFloatParser(), concat(makeJF([1, 2]), makeJF([3.25]), makeJF([4, 5]).subarray(0, 9))],
    [() => new wf.CustomFrameParser(cfConfig()), concat(Uint8Array.of(9, 0xaa), makeCF(3), makeCF(4), makeCF(5).subarray(0, 3))],
  ];
  for (const [create, bytes] of cases) {
    const expected = create().feed(bytes);
    for (let seed = 1; seed <= 20; seed++) {
      const parser = create(); const actual = []; let offset = 0; let random = seed;
      while (offset < bytes.length) {
        random = (Math.imul(random, 1664525) + 1013904223) >>> 0;
        const end = Math.min(bytes.length, offset + 1 + random % 17);
        actual.push(...parser.feed(bytes.subarray(offset, end))); offset = end;
      }
      assert.deepEqual(actual, expected);
    }
  }
});

function csvRecords(csv) {
  const rows = []; let row = []; let field = ''; let quoted = false;
  for (let i = 0; i < csv.length; i++) {
    const ch = csv[i];
    if (ch === '"') {
      if (quoted && csv[i + 1] === '"') { field += '"'; i++; } else quoted = !quoted;
    } else if (!quoted && (ch === ',' || ch === '\n')) {
      row.push(field); field = '';
      if (ch === '\n') { rows.push(row); row = []; }
    } else field += ch;
  }
  assert.equal(quoted, false); return rows;
}
await test('Ring 50000-point bound, chronological wrap, ragged channels and quoted CSV names', () => {
  const ring = new wf.WaveformRing(); const storage = ring.series[0];
  for (let i = 0; i < 60000; i++) ring.push(i % 2 ? [i] : [i, -i], ['A,"line\nname', 'B'], 1000 + i);
  assert.equal(ring.count, 50000); assert.equal(ring.totalSamples, 60000); assert.equal(ring.series[0], storage);
  const rows = csvRecords(ring.toCsv());
  assert.equal(rows.length, 50001); assert.deepEqual(rows[0], ['sample_index', 'timestamp_ms', 'A,"line\nname', 'B']);
  assert.deepEqual(rows[1], ['10000', '11000', '10000', '-10000']);
  assert.deepEqual(rows.at(-1), ['59999', '60999', '59999', '']);
  assert.equal(ring.min[0], 0); assert.equal(ring.max[0], 59999);
});
await test('Ring invalid samples/capacities and clear retain no stale channel state', () => {
  for (const size of [0, -1, wf.WF_MAX_CAPACITY + 1, 1.5, NaN, Infinity, '4']) assert.throws(() => new wf.WaveformRing(size), RangeError);
  const ring = new wf.WaveformRing(4);
  assert.equal(ring.push([NaN, Infinity]), false); assert.equal(ring.count, 0);
  ring.push([1, 2], ['A', 'B'], 10); ring.push([3], null, 11); ring.visible[0] = false;
  assert.deepEqual(csvRecords(ring.toCsv()).at(-1), ['1', '11', '3', '']);
  ring.clear(); assert.equal(ring.toCsv(), ''); assert.equal(ring.count, 0);
  assert.deepEqual(ring.activeChannels(), []); assert.equal(ring.visible[0], true);
  assert.equal(ring.names[0], 'CH0'); assert.equal(ring.min[0], Infinity); assert.ok(Number.isNaN(ring.latest[0]));
});
await test('Y-range validation and arithmetic remain finite for ±MAX_VALUE, constants and subnormals', () => {
  for (const [min, max] of [['', 1], [null, 1], [true, 2], ['Infinity', 1], [2, 1], [1, 1]]) assert.equal(wf.validateWaveformRange(min, max).ok, false);
  assert.equal(wf.validateWaveformRange('-1e308', '1e308').ok, true);
  for (const [lo, hi] of [[-Number.MAX_VALUE, Number.MAX_VALUE], [Number.MAX_VALUE, Number.MAX_VALUE], [-Number.MAX_VALUE, -Number.MAX_VALUE], [0, 0], [0, Number.MIN_VALUE]]) {
    const range = wf.paddedWaveformRange(lo, hi);
    assert.ok(Number.isFinite(range.yMin) && Number.isFinite(range.yMax)); assert.ok(range.yMin < range.yMax);
    for (let i = 0; i <= 10; i++) {
      const value = wf.interpolateWaveformRange(range.yMin, range.yMax, i / 10);
      assert.ok(Number.isFinite(value)); assert.ok(Number.isFinite(wf.waveformYRatio(value, range.yMin, range.yMax)));
    }
  }
  assert.equal(wf.waveformYRatio(0, -Number.MAX_VALUE, Number.MAX_VALUE), 0.5);
  assert.equal(wf.waveformYRatio(NaN, -1, 1), null);
});

await test('TCP peer and UDP address+port isolate fragmented parser state', () => {
  setupChannel('tcpServer');
  const p1 = { peerId: 'p1' }; const p2 = { peerId: 'p2' };
  assert.notEqual(wf.waveformSourceKey('a', p1), wf.waveformSourceKey('a', p2));
  assert.equal(wf.ingestWaveformBytes('a', utf8('1.'), 10, p1), 0);
  assert.equal(wf.ingestWaveformBytes('a', utf8('2.'), 10, p2), 0);
  assert.equal(wf.ingestWaveformBytes('a', utf8('25\n'), 11, p1), 1);
  assert.equal(wf.ingestWaveformBytes('a', utf8('5\n'), 12, p2), 1);
  assert.equal(wf.getWaveformSnapshot().sampleCount, 2); assert.equal(wf.getWaveformSnapshot().channels[0].latest, 2.5);
  assert.equal(wf.ingestWaveformBytes('a', utf8('9\n')), 0, 'ambiguous TCP-server data has no peer identity');
  setupChannel('udp');
  const s1 = { remoteAddress: '127.0.0.1', remotePort: 5001 }; const s2 = { remoteAddress: '127.0.0.1', remotePort: 5002 };
  wf.ingestWaveformBytes('a', utf8('1.'), 1, s1); wf.ingestWaveformBytes('a', utf8('2.'), 1, s2);
  wf.ingestWaveformBytes('a', utf8('25\n'), 2, s1); wf.ingestWaveformBytes('a', utf8('5\n'), 2, s2);
  assert.equal(wf.getWaveformSnapshot().channels[0].latest, 2.5); assert.equal(wf.getWaveformSnapshot().streamCount, 2);
});
await test('Peer/channel disconnect, event gaps, snapshot replacement and project load clean parser state', () => {
  setupChannel('tcpServer');
  wf.ingestWaveformBytes('a', utf8('1.'), 1, { peerId: 'p1' }); wf.ingestWaveformBytes('a', utf8('2.'), 1, { peerId: 'p2' });
  emit('peer', { type: 'peer.disconnected', channelId: 'a', peerId: 'p1' });
  assert.equal(wf.getWaveformSnapshot().streamCount, 1);
  assert.equal(wf.ingestWaveformBytes('a', utf8('bad\n'), 2, { peerId: 'p1' }), 0);
  assert.equal(wf.ingestWaveformBytes('a', utf8('5\n'), 2, { peerId: 'p2' }), 1);
  emit('gap'); assert.equal(wf.getWaveformSnapshot().streamCount, 0);
  wf.ingestWaveformBytes('a', utf8('3.'), 3, { peerId: 'p2' });
  S.runtimes.get('a').state = 'stopped'; emit('runtime', 'a');
  assert.equal(wf.getWaveformSnapshot().streamCount, 0);
  assert.equal(wf.ingestWaveformBytes('a', utf8('4\n'), 4, { peerId: 'p2' }), 0);
  S.runtimes.get('a').state = 'running';
  emit('project', { cause: 'load' }); assert.equal(wf.getWaveformSnapshot().sampleCount, 0);
  wf.ingestWaveformBytes('a', utf8('5\n'), 5, { peerId: 'p2' });
  S.instanceId = 'new-backend'; emit('project', { cause: 'snapshot' });
  assert.equal(wf.getWaveformSnapshot().sampleCount, 0); assert.equal(wf.getWaveformSnapshot().streamCount, 0);
});
await test('Same-instance snapshots preserve history unless project generation changes, including gap-hidden reloads', () => {
  setupChannel(); S.serverProjectGeneration = null;
  const snapshot = (generation) => ({
    instanceId: 'same-backend', eventId: '0', projectGeneration: generation,
    projectRevision: '1', savedRevision: null, projectFile: 'same-project.edt',
    project: { projectId: 'same-project', channels: [{ id: 'a', displayName: 'A', type: 'tcpClient', settings: {} }], uiState: { selectedChannelId: 'a' } },
    channels: [{ id: 'a', state: 'running', peers: [] }], operations: [],
  });
  applySnapshot(snapshot('7'));
  wf.ingestWaveformBytes('a', utf8('5\n12.'), 1); emit('gap');
  const epoch = S.projectEpoch;
  applySnapshot(snapshot('7'));
  assert.equal(S.projectEpoch, epoch); assert.equal(wf.getWaveformSnapshot().sampleCount, 1);
  assert.equal(wf.getWaveformSnapshot().resyncCount, 1, 'normal resync keeps history and waits for the line boundary');
  applySnapshot(snapshot('8'));
  assert.ok(S.projectEpoch > epoch); assert.equal(wf.getWaveformSnapshot().sampleCount, 0);
  assert.equal(wf.getWaveformSnapshot().streamCount, 0); assert.equal(wf.getWaveformSnapshot().resyncCount, 0);
  assert.equal(wf.ingestWaveformBytes('a', utf8('9\n'), 2), 1, 'new project starts with clean parser state');
});
await test('Protocol and listening-channel switches clear old series as well as residual bytes', () => {
  setupChannel(); wf.ingestWaveformBytes('a', utf8('1\n9.'), 1);
  wf.setWaveformProtocol('justfloat'); assert.equal(wf.getWaveformSnapshot().sampleCount, 0);
  wf.ingestWaveformBytes('a', makeJF([2]), 2); assert.equal(wf.getWaveformSnapshot().channels[0].name, 'CH0');
  S.selectedChannelId = 'b'; emit('selection', 'b'); assert.equal(wf.getWaveformSnapshot().sampleCount, 0);
  wf.ingestWaveformBytes('b', makeJF([3]), 3);
  wf.setWaveformListenChannel('b'); wf.ingestWaveformBytes('b', makeJF([4]), 4);
  S.selectedChannelId = 'a'; emit('selection', 'a'); assert.equal(wf.getWaveformSnapshot().sampleCount, 1, 'fixed listening must not change with the send selection');
  wf.setWaveformListenChannel('a'); assert.equal(wf.getWaveformSnapshot().sampleCount, 0);
});
await test('After an event gap, known streams discard a text/binary suffix until the next protocol boundary', () => {
  for (const proto of ['firewater', 'justfloat', 'custom']) {
    setupChannel(); wf.setWaveformProtocol(proto, proto === 'custom' ? cfConfig() : null);
    const first = proto === 'firewater' ? utf8('12.5\n') : proto === 'justfloat' ? makeJF([1, 2]) : makeCF(3);
    const next = proto === 'firewater' ? utf8('9\n') : proto === 'justfloat' ? makeJF([9]) : makeCF(9);
    // JF loses its first entire float: the suffix would otherwise look like a valid 1-channel frame.
    const split = proto === 'firewater' ? 3 : proto === 'justfloat' ? 4 : 3;
    wf.ingestWaveformBytes('a', first.subarray(0, split), 1); emit('gap');
    assert.equal(wf.getWaveformSnapshot().streamCount, 0); assert.equal(wf.getWaveformSnapshot().resyncCount, 1);
    assert.equal(wf.ingestWaveformBytes('a', first.subarray(split), 2), 0, proto);
    assert.equal(wf.ingestWaveformBytes('a', next, 3), 1, proto);
    assert.equal(wf.getWaveformSnapshot().sampleCount, 1); assert.equal(wf.getWaveformSnapshot().channels[0].latest, 9);
    wf.clearWaveform(); assert.equal(wf.getWaveformSnapshot().resyncCount, 0);
  }
});
await test('Pause consumes and synchronizes each protocol without joining fragments across pause boundaries', () => {
  for (const proto of ['firewater', 'justfloat', 'custom']) {
    setupChannel(); wf.setWaveformProtocol(proto, proto === 'custom' ? cfConfig() : null);
    const frame = (v) => proto === 'firewater' ? utf8(`${v}.5\n`) : proto === 'justfloat' ? makeJF([v]) : makeCF(v);
    const first = frame(1), during = frame(2), partial = frame(3), last = frame(4);
    const split = proto === 'firewater' ? 2 : 3;
    wf.ingestWaveformBytes('a', first.subarray(0, split), 1);
    wf.setWaveformPaused(true);
    wf.ingestWaveformBytes('a', first.subarray(split), 2); wf.ingestWaveformBytes('a', during, 2);
    wf.ingestWaveformBytes('a', partial.subarray(0, split), 3);
    wf.setWaveformPaused(false);
    wf.ingestWaveformBytes('a', partial.subarray(split), 4); wf.ingestWaveformBytes('a', last, 4);
    assert.equal(wf.getWaveformSnapshot().sampleCount, 1, proto);
    assert.equal(wf.getWaveformSnapshot().channels[0].latest, proto === 'firewater' ? 4.5 : 4, proto);
  }
});
await test('UDP source flood is LRU-bounded; truncated datagrams discard only that origin state', () => {
  setupChannel('udp');
  for (let i = 0; i < wf.WF_MAX_STREAMS + 10; i++) wf.ingestWaveformBytes('a', utf8('1.'), 1, { remoteAddress: '127.0.0.1', remotePort: 1000 + i });
  assert.equal(wf.getWaveformSnapshot().streamCount, wf.WF_MAX_STREAMS);
  const source = { remoteAddress: '127.0.0.1', remotePort: 9000 };
  wf.ingestWaveformBytes('a', utf8('2.'), 2, source);
  assert.equal(wf.ingestWaveformBytes('a', utf8('5\n'), 3, { ...source, truncated: true }), 0);
  assert.equal(wf.ingestWaveformBytes('a', utf8('bad\n3\n'), 4, source), 1);
  assert.equal(wf.getWaveformSnapshot().channels[0].latest, 3);
});
await test('Malformed base64 and timestamp events do not throw or leave stale decoder fragments', () => {
  setupChannel(); const errors = []; const oldError = console.error; console.error = (...x) => errors.push(x);
  try {
    emit('data', { channelId: 'a', direction: 'rx', data: btoa('1.'), timestampUs: '1000' });
    emit('data', { channelId: 'a', direction: 'rx', data: '%%%invalid%%%', timestampUs: 'not a bigint' });
    emit('data', { channelId: 'a', direction: 'rx', data: btoa('bad\n5\n'), timestampUs: 'not a bigint' });
    assert.deepEqual(errors, []); assert.equal(wf.getWaveformSnapshot().channels[0].latest, 5);
  } finally { console.error = oldError; }
});

await test('Only visible dirty waveform work schedules RAF; repeated input coalesces and idle stops', () => {
  get('view-waveform').hidden = true; flushFrames(); setupChannel();
  for (let i = 0; i < 100; i++) wf.ingestWaveformBytes('a', utf8(`${i}\n`), i);
  assert.equal(raf.size, 0);
  get('view-waveform').hidden = false; emit('viewChanged', 'waveform');
  for (let i = 0; i < 100; i++) wf.ingestWaveformBytes('a', utf8(`${i}\n`), i);
  assert.equal(raf.size, 1); flushFrames(); assert.equal(raf.size, 0);
  const before = numericCanvasCalls.length;
  emit('themeChanged'); get('view-waveform').hidden = true; flushFrames(); assert.equal(numericCanvasCalls.length, before);
  get('view-waveform').hidden = false; emit('viewChanged', 'waveform'); flushFrames(); assert.ok(numericCanvasCalls.length > before);
  document.hidden = true; wf.ingestWaveformBytes('a', utf8('3\n'), 3); assert.equal(raf.size, 0);
  document.hidden = false; for (const f of documentEvents.get('visibilitychange') || []) f(); flushFrames();
  assert.equal(raf.size, 0);
});
await test('Canvas handles extreme finite values, huge dimensions and context errors without page exceptions', async () => {
  setupChannel(); get('view-waveform').hidden = false;
  wf.ingestWaveformBytes('a', utf8('1e308,-1e308\n-1e308,1e308\n'), 1);
  get('wf-autoscale').checked = false; await get('wf-autoscale').fire('change');
  get('wf-ymin').value = '-1e308'; get('wf-ymax').value = '1e308'; await get('wf-ymax').fire('input');
  await canvas.fire('mousemove', { clientX: 200, clientY: 100 }); flushFrames(); assert.equal(wf.getWaveformSnapshot().canvasError, '');
  canvas.clientWidth = 1e308; canvas.clientHeight = 1e308; window.devicePixelRatio = Infinity;
  emit('themeChanged'); flushFrames(); assert.ok(canvas.width * canvas.height <= 16777216);
  canvas.getContext = () => { throw new Error('unsupported'); }; emit('themeChanged'); flushFrames();
  assert.match(wf.getWaveformSnapshot().canvasError, /画布暂不可用/);
  canvas.getContext = () => context; canvas.clientWidth = 640; canvas.clientHeight = 360; window.devicePixelRatio = 2;
  emit('themeChanged'); flushFrames(); assert.equal(wf.getWaveformSnapshot().canvasError, '');
  get('wf-autoscale').checked = true; await get('wf-autoscale').fire('change'); flushFrames();
});
const descendants = (node) => [node, ...node.children.filter((c) => c instanceof FakeElement).flatMap(descendants)];
await test('Custom UI preserves zero and invalid raw input, highlights Chinese errors and disables invalid sampling', async () => {
  setupChannel(); get('view-waveform').hidden = false; wf.setWaveformProtocol('custom', cfConfig()); flushFrames();
  const scale = descendants(get('wf-cf-fields')).find((n) => n.getAttribute('aria-label') === '字段 1 缩放系数');
  scale.value = '0'; await scale.fire('input'); flushFrames();
  assert.equal(wf.getWaveformSnapshot().customError, null); assert.equal(wf.ingestWaveformBytes('a', makeCF(127)), 1);
  assert.equal(wf.getWaveformSnapshot().channels[0].latest, 0);
  scale.value = ''; await scale.fire('input'); flushFrames();
  assert.equal(scale.value, ''); assert.equal(scale.getAttribute('aria-invalid'), 'true'); assert.equal(wf.ingestWaveformBytes('a', makeCF()), 0);
  assert.match(get('wf-cf-error').textContent, /缩放系数须为有限数值/);
  get('wf-cf-len').value = '1.5'; await get('wf-cf-len').fire('input'); flushFrames();
  assert.equal(get('wf-cf-len').value, '1.5'); assert.match(get('wf-cf-error').textContent, /整帧长度须为/);
  assert.equal(wf.getWaveformSnapshot().sampleCount, 0);
  wf.setWaveformProtocol('firewater', wf.defaultCustomFrameConfig()); flushFrames();
});
await test('Y lock UI does not coerce blank input to zero or silently use autoscale for reversed bounds', async () => {
  setupChannel(); get('view-waveform').hidden = false;
  get('wf-ymin').value = '-2'; get('wf-ymax').value = '2'; await get('wf-ymax').fire('input');
  get('wf-autoscale').checked = false; await get('wf-autoscale').fire('change'); flushFrames();
  get('wf-ymin').value = ''; await get('wf-ymin').fire('input'); flushFrames();
  assert.equal(wf.getWaveformSnapshot().yMinLock, -2); assert.equal(get('wf-ymin').value, '');
  assert.match(get('wf-range-error').textContent, /非空的有限数值/);
  get('wf-ymin').value = '3'; await get('wf-ymin').fire('input'); flushFrames();
  assert.match(get('wf-range-error').textContent, /上限须大于下限/); assert.equal(wf.getWaveformSnapshot().autoScale, false);
  get('wf-ymin').value = '-2'; await get('wf-ymin').fire('input'); flushFrames();
  assert.equal(get('wf-range-error').hidden, true);
  get('wf-autoscale').checked = true; await get('wf-autoscale').fire('change'); flushFrames();
});
await test('Quick tune always sends to current selected send channel, never the fixed listener', async () => {
  setupChannel(); get('view-waveform').hidden = false; wf.setWaveformListenChannel('a');
  S.selectedChannelId = 'b'; emit('selection', 'b'); flushFrames();
  assert.match(get('wf-tx-target').textContent, /当前选中通道：B/);
  S.capabilities = { rawSend: { tcpClient: true } }; S.limits = { maxSendBytes: 65536, maxJsonBodyBytes: 1048576 };
  get('wf-tx-data').value = 'AA 55'; get('wf-tx-enc').value = 'hex'; get('send-newline').value = '';
  get('send-checksum').value = ''; get('send-cs-skip').value = '0';
  const { useSession } = await import(new URL('../web/api.js', import.meta.url));
  useSession({ token: 'wf-test-only', instanceId: 'wf-test' });
  const requests = []; const oldFetch = globalThis.fetch;
  let nextResp = () => ({ ok: true, status: 200, text: async () => JSON.stringify({ operation: {
    id: 'wf-send', kind: 'send', state: 'succeeded', channelId: 'b', bytesWritten: 2, result: { requestedBytes: 2 },
  } }) });
  globalThis.fetch = async (url, init) => {
    requests.push({ url, body: JSON.parse(init.body) });
    return nextResp();
  };
  try {
    await get('wf-tx-send').fire('click');
    assert.equal(requests.length, 1); assert.equal(requests[0].url, '/api/v1/channels/b/send');
    assert.equal(requests[0].body.data, btoa(String.fromCharCode(0xaa, 0x55)));
    assert.equal(wf.getWaveformSnapshot().effectiveChannelId, 'a');
    assert.match(get('wf-tx-note').textContent, /✓ 本地已写 2 B · .*当前选中通道：B/);
    // Unknown byte count (missing top-level bytesWritten) must report failure, not success.
    nextResp = () => ({ ok: true, status: 200, text: async () => JSON.stringify({ operation: {
      id: 'wf-send-unknown', kind: 'send', state: 'succeeded', channelId: 'b', bytesWritten: null, result: { requestedBytes: 2 },
    } }) });
    await get('wf-tx-send').fire('click');
    assert.equal(requests.length, 2);
    assert.match(get('wf-tx-note').textContent, /✕ 写出字节数未知 · .*当前选中通道：B/);
  } finally { globalThis.fetch = oldFetch; }
  flushFrames();
});

await test('A late quick-tune result cannot overwrite the new project note after epoch changes', async () => {
  setupChannel(); get('view-waveform').hidden = false;
  S.capabilities = { rawSend: { tcpClient: true } }; S.limits = { maxSendBytes: 65536, maxJsonBodyBytes: 1048576 };
  get('wf-tx-data').value = 'AA 55'; get('wf-tx-enc').value = 'hex';
  get('send-newline').value = ''; get('send-checksum').value = ''; get('send-cs-skip').value = '0';
  const { useSession } = await import(new URL('../web/api.js', import.meta.url));
  useSession({ token: 'wf-test-only', instanceId: 'wf-test' });
  const oldFetch = globalThis.fetch; let release;
  globalThis.fetch = () => new Promise((resolve) => { release = resolve; });
  try {
    const sending = get('wf-tx-send').fire('click'); assert.equal(typeof release, 'function');
    S.projectEpoch++; emit('project', { cause: 'snapshot' });
    get('wf-tx-note').textContent = '新工程';
    release({ ok: true, status: 200, text: async () => JSON.stringify({ operation: {
      id: 'wf-old-project-send', kind: 'send', state: 'succeeded', channelId: 'a', bytesWritten: 2, result: { requestedBytes: 2 },
    } }) });
    await sending; assert.equal(get('wf-tx-note').textContent, '新工程');
  } finally { globalThis.fetch = oldFetch; }
  flushFrames();
});

await test('VOFA+ Y-axis zoom/pan, dual vertical cursors, channel prefs, capacity resize, decimation and docked quick-tune', async () => {
  setupChannel(); get('view-waveform').hidden = false;
  // Docked quick-tune panel starts expanded in the bottom-right sidebar and can collapse/expand cleanly
  assert.equal(wf.getWaveformSnapshot().tuneExpanded, true);
  assert.equal(get('wf-tune-body').hidden, false);
  await get('wf-tune-toggle').fire('click'); flushFrames();
  assert.equal(wf.getWaveformSnapshot().tuneExpanded, false);
  assert.equal(get('wf-tune-body').hidden, true);
  await get('wf-tune-toggle').fire('click'); flushFrames();
  assert.equal(wf.getWaveformSnapshot().tuneExpanded, true);
  assert.equal(get('wf-tune-body').hidden, false);

  // Push 2000 samples (triggers pixel-column Min-Max decimation when windowPoints=2000 on 640px canvas)
  for (let i = 0; i < 2000; i++) {
    const a = Math.sin((i * 2 * Math.PI) / 100) * 100;
    const b = Math.sin((i * 2 * Math.PI) / 100 - (2 * Math.PI) / 3) * 100;
    const c = Math.sin((i * 2 * Math.PI) / 100 + (2 * Math.PI) / 3) * 100;
    wf.ingestWaveformBytes('a', utf8(`${a.toFixed(2)},${b.toFixed(2)},${c.toFixed(2)}\n`), 10000 + i * 10);
  }
  get('wf-window').value = '2000'; await get('wf-window').fire('change');
  flushFrames();
  assert.equal(wf.getWaveformSnapshot().canvasError, '');
  assert.equal(wf.getWaveformSnapshot().sampleCount, 2000);

  // Y-axis zoom & pan unlock autoScale and Auto-Fit restores both autoScale and live edge
  assert.equal(wf.zoomWaveformY(0.5, 0.5), true);
  assert.equal(wf.getWaveformSnapshot().autoScale, false);
  const zoomedMin = wf.getWaveformSnapshot().yMinLock;
  assert.equal(wf.panWaveformY(0.2), true);
  assert.ok(wf.getWaveformSnapshot().yMinLock > zoomedMin);
  assert.equal(wf.setWaveformAutoFit(), true);
  assert.equal(wf.getWaveformSnapshot().autoScale, true);
  assert.equal(wf.getWaveformSnapshot().panOffset, 0);

  // Dual vertical cursors compute exact ΔN, Δt (ms) and frequency (Hz)
  assert.equal(wf.setWaveformCursorMode('dual'), true);
  assert.equal(wf.setWaveformCursors(100, 200), true);
  flushFrames();
  const cSnap = wf.getWaveformSnapshot();
  assert.equal(cSnap.cursorMode, 'dual');
  assert.equal(cSnap.cursors.dSeq, 100);
  assert.equal(cSnap.cursors.dtMs, 1000);
  assert.equal(cSnap.cursors.freqHz, 1);
  assert.match(get('wf-cursor-summary').textContent, /ΔN=100/);
  assert.match(get('wf-cursor-summary').textContent, /f=1\.00 Hz/);
  assert.equal(wf.setWaveformCursorMode('hover'), true);

  // Channel prefs: rename, color, gain, offset, decimals and CSV output + full reset
  assert.equal(wf.setWaveformDecimals(2), true);
  assert.equal(wf.setWaveformChannelPref(0, { customName: 'Ua', color: '#112233', gain: 2, offset: 5 }), true);
  flushFrames();
  const pSnap = wf.getWaveformSnapshot();
  assert.equal(pSnap.decimals, 2);
  assert.equal(pSnap.channels[0].name, 'Ua');
  assert.equal(pSnap.channels[0].color, '#112233');
  assert.equal(pSnap.channels[0].gain, 2);
  assert.equal(pSnap.channels[0].offset, 5);
  assert.ok(pSnap.csv.startsWith('sample_index,timestamp_ms,Ua,CH1,CH2\n'));

  // Capacity resize keeps chronological latest samples
  assert.equal(wf.setWaveformCapacity(1000), true);
  assert.equal(wf.getWaveformSnapshot().capacity, 1000);
  assert.equal(wf.getWaveformSnapshot().sampleCount, 1000);
  assert.equal(wf.setWaveformCapacity(wf.WF_CAPACITY), true);

  // Reset restores defaults
  assert.equal(wf.resetWaveformChannelPrefs(), true);
  assert.equal(wf.getWaveformSnapshot().decimals, 4);
  assert.equal(wf.getWaveformSnapshot().channels[0].name, 'CH0');
  assert.equal(wf.getWaveformSnapshot().channels[0].gain, 1);
  assert.equal(wf.getWaveformSnapshot().channels[0].offset, 0);
  flushFrames();
});

await test('WaveformRing two-level block mipmap rangeMinMax is bit-exact across wraps, NaNs and spikes', () => {
  const cap = 1000;
  const ring = new wf.WaveformRing(cap);
  for (let i = 0; i < 1650; i++) {
    const spike = i === 777 ? 99999.5 : i === 1234 ? -88888.25 : Math.sin(i * 0.13) * 50;
    const ch1 = (i % 73 === 0) ? NaN : Math.cos(i * 0.07) * 20;
    ring.push([spike, ch1], null, 1000 + i);
  }
  const brute = (c, s, e) => {
    let lo = Infinity, hi = -Infinity;
    for (let i = s; i < e; i++) {
      const v = ring.series[c][ring.ringIndex(i)];
      if (Number.isFinite(v)) { if (v < lo) lo = v; if (v > hi) hi = v; }
    }
    return { lo, hi };
  };
  for (const [s, e] of [[0, cap], [0, 1], [15, 17], [16, 256], [100, 950], [312, 777], [511, 513], [650, 651], [650, 660], [650, 700], [700, 1000]]) {
    for (let c = 0; c < 2; c++) {
      assert.deepEqual(ring.rangeMinMax(c, s, e), brute(c, s, e), `ch=${c} [${s},${e})`);
    }
  }
  let rng = 1234567;
  for (let t = 0; t < 200; t++) {
    rng = (Math.imul(rng, 1664525) + 1013904223) >>> 0;
    const a = rng % cap;
    rng = (Math.imul(rng, 1664525) + 1013904223) >>> 0;
    const b = a + 1 + (rng % (cap - a));
    assert.deepEqual(ring.rangeMinMax(0, a, b), brute(0, a, b), `fuzz ch0 [${a},${b})`);
    assert.deepEqual(ring.rangeMinMax(1, a, b), brute(1, a, b), `fuzz ch1 [${a},${b})`);
  }
});

await test('Zero-alloc feedRing matches feed() across arbitrary chunk boundaries for all 3 protocols', () => {
  const cases = [
    [() => new wf.FireWaterParser(), utf8('boot\n1,2\n温度=3.25,pwm=4\n5.5,-6.25,0\n6.')],
    [() => new wf.JustFloatParser(), concat(makeJF([1, 2, -3.5]), makeJF([4.25]), makeJF([5, 6]).subarray(0, 7))],
    [() => new wf.CustomFrameParser(cfConfig()), concat(Uint8Array.of(9, 0xaa), makeCF(3), makeCF(4), makeCF(5).subarray(0, 3))],
  ];
  for (const [create, bytes] of cases) {
    const refRing = new wf.WaveformRing(64);
    for (const f of create().feed(bytes)) refRing.push(f.values, f.names, 42);
    for (let stride = 1; stride <= 11; stride += 2) {
      const fastRing = new wf.WaveformRing(64);
      const parser = create();
      for (let off = 0; off < bytes.length; off += stride) {
        parser.feedRing(bytes.subarray(off, Math.min(bytes.length, off + stride)), fastRing, 42, true);
      }
      assert.equal(fastRing.toCsv(), refRing.toCsv(), `stride=${stride}`);
    }
  }
});

await test('Fixed & estimated sample-rate timebase: uniform sub-ms X-axis, kHz/µs dual cursors and 10%->90% rise time', async () => {
  setupChannel();
  get('view-waveform').hidden = false;
  wf.setWaveformProtocol('justfloat');
  wf.setWaveformXMode('time');
  wf.setWaveformTimeBase('timestamp');

  // Simulate 20 kHz RTT JustFloat data arriving in 100-sample PC batches (5 ms per batch).
  // Within each batch every sample shares the exact same PC millisecond timestamp!
  const totalPts = 400;
  for (let batch = 0; batch < 4; batch++) {
    const chunks = [];
    for (let j = 0; j < 100; j++) {
      const idx = batch * 100 + j;
      const ref = idx >= 365 ? 0.2 : 0.0;
      // First-order step response starting at idx=365: crosses 10% at 366 and 90% at 376 (ΔN=10 -> 0.500 ms @ 20 kHz)
      const k = idx - 365;
      const resp = k <= 0 ? 0.0 : 0.2 * (1 - Math.exp(-k / 4.3));
      chunks.push(makeJF([0, 0, ref, resp]));
    }
    wf.ingestWaveformBytes('a', concat(...chunks), 10000 + batch * 5);
  }

  // Zoom to 56 points inside the final batch (all 56 samples share timestamp 10015 ms)
  get('wf-window').value = '56';
  await get('wf-window').fire('change');
  wf.setWaveformCursorMode('dual');
  wf.setWaveformCursors(366, 376);
  numericCanvasCalls.length = 0;
  flushFrames();

  // Even in default timestamp mode, within-batch microsecond interpolation resolves 50 µs/pt -> Δt=0.500 ms (500 µs), f=2.00 kHz
  assert.equal(wf.getWaveformSnapshot().cursors.dSeq, 10);
  assert.ok(Math.abs(wf.getWaveformSnapshot().cursors.dtMs - 0.5) < 1e-6);
  assert.ok(Math.abs(wf.getWaveformSnapshot().cursors.freqHz - 2000) < 1e-3);
  assert.match(get('wf-cursor-summary').textContent, /ΔN=10\s+Δt=0\.500 ms \(500 µs\)\s+f=2\.00 kHz/);
  const tsXAxisTexts = numericCanvasCalls
    .filter((c) => c[0] === 'fillText' && typeof c[1] === 'string' && /ms$|µs$|s$/.test(c[1]) && c[3] > 320)
    .map((c) => c[1]);
  assert.equal(tsXAxisTexts.length, 9);
  assert.equal(new Set(tsXAxisTexts).size, 9, `expected 9 distinct timestamp X ticks, got: ${tsXAxisTexts.join(', ')}`);

  // Single-sample delta (ΔN=1) also reaches microsecond resolution (50 µs) in default timestamp mode
  wf.setWaveformCursors(366, 367);
  flushFrames();
  assert.ok(Math.abs(wf.getWaveformSnapshot().cursors.dtMs - 0.05) < 1e-6);
  assert.match(get('wf-cursor-summary').textContent, /ΔN=1\s+Δt=0\.050 ms \(50 µs\)\s+f=20\.00 kHz/);
  wf.setWaveformCursors(366, 376);
  flushFrames();

  // Switch to fixed sample rate = 20000 Hz via toolbar DOM controls
  get('wf-timebase').value = 'fixed';
  await get('wf-timebase').fire('change');
  flushFrames();
  assert.equal(get('wf-fs-wrap').hidden, false);
  get('wf-fs').value = '20000';
  await get('wf-fs').fire('input');
  numericCanvasCalls.length = 0;
  flushFrames();

  const fixedSnap = wf.getWaveformSnapshot();
  assert.equal(fixedSnap.timeBaseMode, 'fixed');
  assert.equal(fixedSnap.fixedSampleRateHz, 20000);
  assert.equal(fixedSnap.effectiveSampleRateHz, 20000);
  assert.equal(fixedSnap.cursors.dSeq, 10);
  assert.ok(Math.abs(fixedSnap.cursors.dtMs - 0.5) < 1e-9);
  assert.ok(Math.abs(fixedSnap.cursors.freqHz - 2000) < 1e-9);
  assert.match(get('wf-cursor-summary').textContent, /ΔN=10\s+Δt=0\.500 ms \(500 µs\)\s+f=2\.00 kHz/);
  assert.match(get('wf-div-stat').textContent, /343\.8 µs\/格/);
  assert.match(get('wf-div-stat').textContent, /20\.00 kHz/);

  // Verify all 9 X-axis tick labels rendered on the canvas are unique time labels (no duplicates!)
  const xAxisTexts = numericCanvasCalls
    .filter((c) => c[0] === 'fillText' && typeof c[1] === 'string' && /ms$|µs$|s$/.test(c[1]) && c[3] > 320)
    .map((c) => c[1]);
  assert.equal(xAxisTexts.length, 9);
  assert.equal(new Set(xAxisTexts).size, 9, `expected 9 distinct X ticks, got: ${xAxisTexts.join(', ')}`);
  assert.equal(xAxisTexts[0], '-2.75ms');
  assert.equal(xAxisTexts[8], '0.00ms');

  // Invalid Fs input marks field invalid and preserves last valid sample rate
  get('wf-fs').value = '';
  await get('wf-fs').fire('input');
  flushFrames();
  assert.equal(wf.getWaveformSnapshot().fixedSampleRateHz, 20000);
  assert.equal(get('wf-fs').getAttribute('aria-invalid'), 'true');
  get('wf-fs').value = '-100';
  await get('wf-fs').fire('input');
  flushFrames();
  assert.equal(wf.getWaveformSnapshot().fixedSampleRateHz, 20000);
  get('wf-fs').value = '20000';
  await get('wf-fs').fire('input');
  flushFrames();
  assert.equal(get('wf-fs').getAttribute('aria-invalid'), 'false');

  // Estimated sample rate mode computes Fs from full ring buffer (~26600 Hz over 399 pts / 15 ms)
  wf.setWaveformTimeBase('estimated');
  flushFrames();
  const estSnap = wf.getWaveformSnapshot();
  assert.equal(estSnap.timeBaseMode, 'estimated');
  assert.equal(get('wf-fs-wrap').hidden, true);
  assert.ok(estSnap.effectiveSampleRateHz > 20000 && estSnap.effectiveSampleRateHz < 30000);
  assert.ok(estSnap.cursors.dtMs > 0.3 && estSnap.cursors.dtMs < 0.5);

  // One-click 10%->90% rise time locks V1/V2 onto CH3's plant response (skipping flat CH0/CH1 and 1-sample ideal CH2)
  wf.setWaveformTimeBase('fixed', 20000);
  const rise = wf.measureWaveformRiseTime();
  flushFrames();
  assert.equal(rise.ok, true);
  assert.equal(rise.channelIndex, 3);
  assert.equal(rise.rising, true);
  assert.equal(rise.dSeq, 9);
  assert.ok(Math.abs(rise.dtMs - 0.45) < 1e-9);
  assert.match(get('wf-cursor-summary').textContent, /ΔN=9\s+Δt=0\.450 ms \(450 µs\)/);

  // Restore defaults for cleanliness
  wf.setWaveformTimeBase('timestamp');
  wf.setWaveformCursorMode('hover');
  wf.setWaveformProtocol('firewater');
});

await test('Quick tune supports independent send channel (e.g. RTT RX waveform + USART TX tuning)', async () => {
  setupChannel();
  get('view-waveform').hidden = false;
  // Channel 'a' = RTT (selected & receiving waveform), Channel 'b' = USART (tuning target)
  S.selectedChannelId = 'a';
  wf.setWaveformListenChannel('');
  wf.setWaveformQuickTuneChannel('');
  emit('selection', 'a');
  flushFrames();
  assert.equal(wf.getWaveformSnapshot().effectiveChannelId, 'a');
  assert.equal(wf.getWaveformSnapshot().quickTuneChannelId, '');
  assert.match(get('wf-tx-target').textContent, /当前选中通道：A/);

  // Select independent channel 'b' in Quick Tune dropdown without changing waveform RX channel 'a'
  get('wf-tx-channel').value = 'b';
  await get('wf-tx-channel').fire('change');
  flushFrames();
  assert.equal(wf.getWaveformSnapshot().effectiveChannelId, 'a');
  assert.equal(wf.getWaveformSnapshot().quickTuneChannelId, 'b');
  assert.match(get('wf-tx-target').textContent, /指定通道：B/);
  assert.match(get('wf-tx-target-brief').textContent, /→ B/);

  // Sending via Quick Tune dispatches to 'b' while waveform still ingests from 'a'
  S.capabilities = { rawSend: { tcpClient: true } };
  S.limits = { maxSendBytes: 65536, maxJsonBodyBytes: 1048576 };
  get('wf-tx-data').value = 'kp=1.2';
  get('wf-tx-enc').value = 'text';
  get('send-newline').value = 'lf';
  get('send-checksum').value = '';
  get('send-cs-skip').value = '0';
  const { useSession } = await import(new URL('../web/api.js', import.meta.url));
  useSession({ token: 'wf-test-only', instanceId: 'wf-test' });
  const requests = [];
  const oldFetch = globalThis.fetch;
  globalThis.fetch = async (url, init) => {
    requests.push({ url, body: JSON.parse(init.body) });
    return {
      ok: true, status: 200,
      text: async () => JSON.stringify({
        operation: { id: 'wf-tune-usart', kind: 'send', state: 'succeeded', channelId: 'b', bytesWritten: 7, result: { requestedBytes: 7 } },
      }),
    };
  };
  try {
    assert.equal(wf.ingestWaveformBytes('a', utf8('1.5,2.5\n'), 2000), 1);
    await get('wf-tx-send').fire('click');
    assert.equal(requests.length, 1);
    assert.equal(requests[0].url, '/api/v1/channels/b/send');
    assert.equal(atob(requests[0].body.data), 'kp=1.2\n');
    assert.match(get('wf-tx-note').textContent, /✓ 本地已写 7 B · 发送至指定通道：B/);
  } finally {
    globalThis.fetch = oldFetch;
  }

  // Reset back to follow-selected channel
  get('wf-tx-channel').value = '';
  await get('wf-tx-channel').fire('change');
  flushFrames();
  assert.equal(wf.getWaveformSnapshot().quickTuneChannelId, '');
  assert.match(get('wf-tx-target').textContent, /当前选中通道：A/);
});
