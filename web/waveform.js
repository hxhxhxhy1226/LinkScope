// waveform.js: VOFA+ 风格实时波形示波器引擎（FireWater / JustFloat / CustomFrame 流式解析、
// 可配置 5000–100000 点环形缓冲、像素列 Min-Max 降采样、右侧 Y 轴独立缩放/平移、
// 时间轴回放滑块、可锁定双竖线测量游标、右侧通道参数面板、CSV 导出与可折叠快捷调参）。
import { $, el, svgEl, option, b64ToBytes, parseHex, fmtTime, toast, downloadTextFile } from './util.js';
import { S, on, channels, channelById, runtime, isLocked } from './state.js';
import { channelName } from './labels.js';
import { buildFramePayload, computeChecksum } from './checksum.js';
import { currentFrameOptions, dispatchRawSend, captureSendTarget } from './sendbar.js';
import { getActiveMultiSendQuickSlots, sendMultiSlot } from './multisend.js';

export const WF_MAX_CHANNELS = 16;
export const WF_CAPACITY = 50000;
export const WF_MAX_CAPACITY = 100000;
export const WF_MAX_STREAMS = 128; // TCP peers / UDP 来源的 LRU 上限，避免来源洪泛占满内存
export const FIREWATER_MAX_BUF = 8192;
const JUSTFLOAT_MAX_FRAME = WF_MAX_CHANNELS * 4 + 4;
const JUSTFLOAT_TAIL_WORD = 0x0000807f;
const FLOAT_RE = /^[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?$/;
const HEX_COLOR_RE = /^#[0-9a-fA-F]{6}$/;

export const WF_PALETTE = [
  '#e0316a', '#2ca02c', '#2962ff', '#ff9500',
  '#9c36b5', '#0ca678', '#f03e3e', '#5c7cfa',
  '#00b894', '#e17055', '#0984e3', '#e6a800',
  '#7950f2', '#15aabf', '#d63031', '#636e72',
];

const SWATCH_COLORS = WF_PALETTE.slice(0, 8);

const EYE_OPEN_SHAPES = [
  ['path', { d: 'M2 12s3.5-6 10-6 10 6 10 6-3.5 6-10 6-10-6-10-6z' }],
  ['circle', { cx: '12', cy: '12', r: '3' }],
];
const EYE_OFF_SHAPES = [
  ['path', { d: 'M3 3l18 18' }],
  ['path', { d: 'M10.6 10.6a2 2 0 0 0 2.8 2.8' }],
  ['path', { d: 'M9.5 5.3A10.7 10.7 0 0 1 12 5c6.5 0 10 7 10 7a17 17 0 0 1-3.3 4.3' }],
  ['path', { d: 'M6.2 6.8A16.5 16.5 0 0 0 2 12s3.5 7 10 7a10.4 10.4 0 0 0 4.5-1' }],
];
const GEAR_SHAPES = [
  ['circle', { cx: '12', cy: '12', r: '3' }],
  ['path', { d: 'M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 1 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 1 1-4 0v-.09a1.65 1.65 0 0 0-1-1.51 1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 1 1-2.83-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 1 1 0-4h.09a1.65 1.65 0 0 0 1.51-1 1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 1 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33h.08a1.65 1.65 0 0 0 .92-1.51V3a2 2 0 1 1 4 0v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 1 1 2.83 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82v.08a1.65 1.65 0 0 0 1.51.92H21a2 2 0 1 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1z' }],
];

export const CUSTOM_FIELD_TYPES = {
  uint8: { size: 1, label: 'uint8', read: (dv, o) => dv.getUint8(o) },
  int8: { size: 1, label: 'int8', read: (dv, o) => dv.getInt8(o) },
  uint16_le: { size: 2, label: 'uint16 LE', read: (dv, o) => dv.getUint16(o, true) },
  int16_le: { size: 2, label: 'int16 LE', read: (dv, o) => dv.getInt16(o, true) },
  uint16_be: { size: 2, label: 'uint16 BE', read: (dv, o) => dv.getUint16(o, false) },
  int16_be: { size: 2, label: 'int16 BE', read: (dv, o) => dv.getInt16(o, false) },
  int32_le: { size: 4, label: 'int32 LE', read: (dv, o) => dv.getInt32(o, true) },
  float32_le: { size: 4, label: 'float32 LE', read: (dv, o) => dv.getFloat32(o, true) },
};

// ============================================================================
// 1. 纯流式协议解析引擎（零 DOM 依赖，可独立单测）
// ============================================================================

function parseFiniteFloat(token) {
  const s = token.trim();
  if (!s || !FLOAT_RE.test(s)) return null;
  const v = Number(s);
  return Number.isFinite(v) ? v : null;
}

export function parseFireWaterLine(rawLine) {
  const line = String(rawLine ?? '').trim();
  if (!line) return null;
  let parts = line.split(',');
  if (parts.length > 1 && parts[parts.length - 1].trim() === '') parts.pop();
  if (!parts.length || parts.length > WF_MAX_CHANNELS) return null;

  // 模式 A: key=value（如 temp=25.4, pwm=800）
  if (parts.every((p) => p.includes('='))) {
    const values = [];
    const names = [];
    for (let i = 0; i < parts.length && values.length < WF_MAX_CHANNELS; i++) {
      const idx = parts[i].indexOf('=');
      const key = parts[i].slice(0, idx).trim();
      const val = parseFiniteFloat(parts[i].slice(idx + 1));
      if (val === null) return null;
      values.push(val);
      names.push(key.slice(0, 32) || null);
    }
    return values.length ? { values, names } : null;
  }

  // 模式 B: 每项均为 key:value（如 a:1.2, b:3.4）
  if (parts.length > 1 && parts.every((p) => p.includes(':'))) {
    const values = [];
    const names = [];
    for (let i = 0; i < parts.length && values.length < WF_MAX_CHANNELS; i++) {
      const idx = parts[i].indexOf(':');
      const key = parts[i].slice(0, idx).trim();
      const val = parseFiniteFloat(parts[i].slice(idx + 1));
      if (val === null) return null;
      values.push(val);
      names.push(key.slice(0, 32) || null);
    }
    return values.length ? { values, names } : null;
  }

  // 模式 C: VOFA+ 标准 prefix: v0, v1, v2 或纯 CSV v0, v1, v2
  let body = line;
  const colonIdx = line.indexOf(':');
  if (colonIdx !== -1) {
    const before = line.slice(0, colonIdx);
    if (!before.includes(',')) body = line.slice(colonIdx + 1).trim();
  }
  parts = body.split(',');
  if (parts.length > 1 && parts[parts.length - 1].trim() === '') parts.pop();
  if (!parts.length || parts.length > WF_MAX_CHANNELS) return null;

  const values = [];
  for (let i = 0; i < parts.length && values.length < WF_MAX_CHANNELS; i++) {
    const val = parseFiniteFloat(parts[i]);
    if (val === null) return null;
    values.push(val);
  }
  return values.length ? { values, names: null } : null;
}

export class FireWaterParser {
  constructor() {
    this.decoder = new TextDecoder('utf-8', { fatal: false });
    this._line = new Uint8Array(FIREWATER_MAX_BUF);
    this.reset();
  }
  reset() {
    this.length = 0;
    this.droppingLine = false;
  }
  get pending() { return this.decoder.decode(this._line.subarray(0, this.length)); }
  discardPartial(forceBoundary = false) {
    if (forceBoundary || this.length || this.droppingLine) this.droppingLine = true;
    this.length = 0;
  }
  feed(bytes) {
    const out = [];
    if (!bytes || !bytes.length) return out;
    let start = 0;
    while (start < bytes.length) {
      const nl = bytes.indexOf(0x0a, start);
      const end = nl < 0 ? bytes.length : nl;
      const size = end - start;
      if (!this.droppingLine) {
        if (this.length + size > FIREWATER_MAX_BUF) {
          this.length = 0;
          this.droppingLine = true;
        } else {
          this._line.set(bytes.subarray(start, end), this.length);
          this.length += size;
        }
      }
      if (nl < 0) break;
      if (!this.droppingLine) {
        const parsed = parseFireWaterLine(this.decoder.decode(this._line.subarray(0, this.length)));
        if (parsed) out.push(parsed);
      }
      this.length = 0;
      this.droppingLine = false;
      start = nl + 1;
    }
    return out;
  }
}

export class JustFloatParser {
  constructor() {
    this._frame = new Uint8Array(JUSTFLOAT_MAX_FRAME);
    this._view = new DataView(this._frame.buffer);
    this.reset();
  }
  get buf() { return this._frame.subarray(0, this.length); }
  reset() {
    this.length = 0;
    this.tailWord = 0;
    this.tailSeen = 0;
    this.droppingFrame = false;
  }
  discardPartial(forceBoundary = false) {
    if (forceBoundary || this.length || this.droppingFrame) this.droppingFrame = true;
    this.length = 0;
  }
  feed(bytes) {
    const out = [];
    if (!bytes || !bytes.length) return out;
    for (let i = 0; i < bytes.length; i++) {
      const b = bytes[i];
      this.tailWord = ((this.tailWord << 8) | b) >>> 0;
      this.tailSeen = Math.min(4, this.tailSeen + 1);
      if (!this.droppingFrame) {
        if (this.length < this._frame.length) this._frame[this.length++] = b;
        else { this.length = 0; this.droppingFrame = true; }
      }
      if (this.tailSeen !== 4 || this.tailWord !== JUSTFLOAT_TAIL_WORD) continue;
      const frameLength = this.length - 4;
      if (!this.droppingFrame && frameLength >= 4 && frameLength % 4 === 0) {
        const values = [];
        let valid = true;
        for (let off = 0; off < frameLength; off += 4) {
          const v = this._view.getFloat32(off, true);
          if (!Number.isFinite(v)) { valid = false; break; }
          values.push(v);
        }
        if (valid) out.push({ values, names: null });
      }
      this.reset();
    }
    return out;
  }
}

export function defaultCustomFrameConfig() {
  return {
    headerHex: 'AA 55',
    frameLength: 6,
    checksum: '',
    checksumSkip: 2,
    fields: [
      { name: 'Cmd', offset: 2, type: 'uint8', scale: 1 },
      { name: 'Val', offset: 3, type: 'uint16_le', scale: 1 },
    ],
  };
}

function configNumber(value) {
  if (typeof value === 'number') return Number.isFinite(value) ? value : null;
  if (typeof value !== 'string' || !FLOAT_RE.test(value.trim())) return null;
  const n = Number(value);
  return Number.isFinite(n) ? n : null;
}

export function validateCustomFrameConfig(config = defaultCustomFrameConfig()) {
  const bad = (error, field) => ({ ok: false, error, field, config: null, header: null });
  if (!config || typeof config !== 'object' || Array.isArray(config)) {
    return bad('自定义帧配置须为对象', 'config');
  }
  const allowed = ['headerHex', 'frameLength', 'checksum', 'checksumSkip', 'fields'];
  if (Object.keys(config).some((k) => !allowed.includes(k))) return bad('自定义帧配置包含未知设置', 'config');
  const cfg = { ...defaultCustomFrameConfig(), ...config };
  if (typeof cfg.headerHex !== 'string' || cfg.headerHex.length > 256) return bad('帧头须为 1–32 字节 Hex', 'headerHex');
  const hdr = parseHex(cfg.headerHex);
  if (hdr.error) return bad(`帧头 Hex 无效：${hdr.error}`, 'headerHex');
  if (!hdr.bytes.length || hdr.bytes.length > 32) return bad('帧头须为 1–32 字节 Hex', 'headerHex');
  const frameLength = configNumber(cfg.frameLength);
  if (!Number.isInteger(frameLength) || frameLength < 1 || frameLength > 256) return bad('整帧长度须为 1–256 的整数', 'frameLength');
  if (!['', 'sum8', 'xor8', 'crc16_modbus', 'crc16_ccitt'].includes(cfg.checksum)) return bad('未知的自定义帧校验算法', 'checksum');
  const csLen = cfg.checksum ? (cfg.checksum === 'sum8' || cfg.checksum === 'xor8' ? 1 : 2) : 0;
  if (frameLength < hdr.bytes.length + csLen) return bad('整帧长度不能小于帧头与校验码长度之和', 'frameLength');
  const checksumSkip = configNumber(cfg.checksumSkip);
  if (!Number.isInteger(checksumSkip) || checksumSkip < 0 || checksumSkip > 32) return bad('校验跳过字节数须为 0–32 的整数', 'checksumSkip');
  if (csLen && checksumSkip >= frameLength - csLen) return bad('参与校验的数据不足：校验跳过字节数须小于校验前数据长度', 'checksumSkip');
  if (!Array.isArray(cfg.fields) || !cfg.fields.length || cfg.fields.length > 8) return bad('自定义帧须配置 1–8 个提取字段', 'fields');
  const fields = [];
  for (let i = 0; i < cfg.fields.length; i++) {
    const f = cfg.fields[i];
    const label = `字段 ${i + 1}`;
    if (!f || typeof f !== 'object' || Array.isArray(f)) return bad(`${label}须为对象`, `fields.${i}`);
    if (Object.keys(f).some((k) => !['name', 'offset', 'type', 'scale'].includes(k))) return bad(`${label}包含未知设置`, `fields.${i}`);
    if (f.name !== undefined && (typeof f.name !== 'string' || f.name.length > 32)) return bad(`${label}名称须为不超过 32 字符的文本`, `fields.${i}.name`);
    if (typeof f.type !== 'string' || !Object.hasOwn(CUSTOM_FIELD_TYPES, f.type)) return bad(`${label}类型无效，请选择受支持的数值类型`, `fields.${i}.type`);
    const offset = configNumber(f.offset);
    if (!Number.isInteger(offset) || offset < 0 || offset + CUSTOM_FIELD_TYPES[f.type].size > frameLength) return bad(`${label}偏移须为非负整数，且提取范围不能超出整帧长度`, `fields.${i}.offset`);
    const scale = configNumber(f.scale);
    if (scale === null) return bad(`${label}缩放系数须为有限数值（允许 0）`, `fields.${i}.scale`);
    fields.push({ name: f.name?.trim() || `F${i}`, offset, type: f.type, scale });
  }
  return { ok: true, error: null, field: null, header: hdr.bytes,
    config: { headerHex: cfg.headerHex, frameLength, checksum: cfg.checksum, checksumSkip, fields } };
}

export class CustomFrameParser {
  constructor(config = defaultCustomFrameConfig()) { this.setConfig(config); }
  get buf() { return this._frame.subarray(0, this.length); }
  reset() { this.length = 0; this.headerMatch = 0; }
  discardPartial() { this.reset(); }
  setConfig(config) {
    const checked = validateCustomFrameConfig(config);
    this.configError = checked.error;
    this.headerError = checked.error;
    this.header = checked.header || new Uint8Array(0);
    this.frameLength = checked.config?.frameLength || 0;
    this.checksum = checked.config?.checksum || '';
    this.checksumSkip = checked.config?.checksumSkip ?? 0;
    this.fields = checked.config?.fields || [];
    this._frame = new Uint8Array(this.frameLength);
    this._replay = new Uint8Array(this.frameLength);
    this._view = new DataView(this._frame.buffer);
    this._prefix = new Uint8Array(this.header.length);
    for (let i = 1, j = 0; i < this.header.length; i++) {
      while (j && this.header[i] !== this.header[j]) j = this._prefix[j - 1];
      if (this.header[i] === this.header[j]) j++;
      this._prefix[i] = j;
    }
    this.reset();
    return checked;
  }
  _decodeFrame(out) {
    const csLen = this.checksum ? (this.checksum === 'sum8' || this.checksum === 'xor8' ? 1 : 2) : 0;
    if (csLen) {
      const res = computeChecksum(this._frame.subarray(0, this.frameLength - csLen), this.checksum, this.checksumSkip);
      if (res.error || res.suffix.some((b, i) => b !== this._frame[this.frameLength - csLen + i])) return false;
    }
    const values = [];
    const names = [];
    for (const f of this.fields) {
      const v = CUSTOM_FIELD_TYPES[f.type].read(this._view, f.offset) * f.scale;
      if (!Number.isFinite(v)) return false;
      values.push(v);
      names.push(f.name);
    }
    out.push({ values, names });
    return true;
  }
  _consume(b, out) {
    if (this.length) {
      this._frame[this.length++] = b;
    } else {
      while (this.headerMatch && b !== this.header[this.headerMatch]) this.headerMatch = this._prefix[this.headerMatch - 1];
      if (b === this.header[this.headerMatch]) this.headerMatch++;
      if (this.headerMatch !== this.header.length) return;
      this._frame.set(this.header);
      this.length = this.header.length;
      this.headerMatch = 0;
    }
    if (this.length < this.frameLength) return;
    if (this._decodeFrame(out)) { this.reset(); return; }
    this._replay.set(this._frame);
    this.reset();
    for (let i = 1; i < this.frameLength; i++) this._consume(this._replay[i], out);
  }
  feed(bytes) {
    const out = [];
    if (!bytes || !bytes.length || this.configError) return out;
    for (let i = 0; i < bytes.length; i++) this._consume(bytes[i], out);
    return out;
  }
}

// ============================================================================
// 2. 固定容量 Float64Array 环形缓冲区（默认 50000 点、上限 100000 点，O(1) 写入）
// ============================================================================

export class WaveformRing {
  constructor(capacity = WF_CAPACITY) {
    if (!Number.isInteger(capacity) || capacity < 1 || capacity > WF_MAX_CAPACITY) {
      throw new RangeError(`波形容量须为 1–${WF_MAX_CAPACITY} 的整数`);
    }
    this.capacity = capacity;
    this.timestamps = new Float64Array(capacity);
    this.series = Array.from({ length: WF_MAX_CHANNELS }, () => new Float64Array(capacity).fill(NaN));
    this.active = new Array(WF_MAX_CHANNELS).fill(false);
    this.visible = new Array(WF_MAX_CHANNELS).fill(true);
    this.names = Array.from({ length: WF_MAX_CHANNELS }, (_, i) => `CH${i}`);
    this.latest = new Array(WF_MAX_CHANNELS).fill(NaN);
    this.min = new Array(WF_MAX_CHANNELS).fill(Infinity);
    this.max = new Array(WF_MAX_CHANNELS).fill(-Infinity);
    this.writeIndex = 0;
    this.count = 0;
    this.totalSamples = 0;
  }
  clear() {
    this.timestamps.fill(0);
    for (let c = 0; c < WF_MAX_CHANNELS; c++) {
      this.series[c].fill(NaN);
      this.active[c] = false;
      this.visible[c] = true;
      this.names[c] = `CH${c}`;
      this.latest[c] = NaN;
      this.min[c] = Infinity;
      this.max[c] = -Infinity;
    }
    this.writeIndex = 0;
    this.count = 0;
    this.totalSamples = 0;
  }
  push(values, names = null, timestampMs = Date.now()) {
    const n = Math.min(values?.length || 0, WF_MAX_CHANNELS);
    let hasValue = false;
    for (let c = 0; c < n; c++) if (Number.isFinite(values[c])) { hasValue = true; break; }
    if (!hasValue) return false;
    const idx = this.writeIndex;
    this.timestamps[idx] = Number.isFinite(timestampMs) ? timestampMs : Date.now();
    for (let c = 0; c < WF_MAX_CHANNELS; c++) {
      if (c < n && Number.isFinite(values[c])) {
        const v = values[c];
        this.series[c][idx] = v;
        this.active[c] = true;
        this.latest[c] = v;
        if (v < this.min[c]) this.min[c] = v;
        if (v > this.max[c]) this.max[c] = v;
        if (names && names[c]) this.names[c] = String(names[c]);
      } else {
        this.series[c][idx] = NaN;
      }
    }
    this.writeIndex = (idx + 1) % this.capacity;
    if (this.count < this.capacity) this.count++;
    this.totalSamples++;
    return true;
  }
  ringIndex(logicalIdx) {
    if (this.count < this.capacity) return logicalIdx;
    return (this.writeIndex + logicalIdx) % this.capacity;
  }
  oldestSeq() { return this.totalSamples - this.count; }
  logicalFromSeq(seq) {
    const idx = Math.round(seq - this.oldestSeq());
    if (idx < 0 || idx >= this.count) return -1;
    return idx;
  }
  activeChannels() {
    const list = [];
    for (let c = 0; c < WF_MAX_CHANNELS; c++) if (this.active[c]) list.push(c);
    return list;
  }
  toCsv(nameFn = null, valueFn = null) {
    const active = this.activeChannels();
    if (!active.length || this.count === 0) return '';
    const esc = (s) => (/[",\r\n]/.test(s) ? `"${s.replace(/"/g, '""')}"` : s);
    const header = active.map((c) => esc(nameFn ? nameFn(c) : this.names[c])).join(',');
    const lines = [`sample_index,timestamp_ms,${header}`];
    const startSeq = this.oldestSeq();
    for (let i = 0; i < this.count; i++) {
      const r = this.ringIndex(i);
      const row = [String(startSeq + i), String(Math.round(this.timestamps[r]))];
      for (const c of active) {
        const raw = this.series[c][r];
        const v = valueFn ? valueFn(c, raw) : raw;
        row.push(Number.isFinite(v) ? String(v) : '');
      }
      lines.push(row.join(','));
    }
    return `${lines.join('\n')}\n`;
  }
}

// ============================================================================
// 3. 视图状态、通道参数、VOFA+ 风格右侧 Y 轴示波器渲染、双竖线游标与时间轴滑块
// ============================================================================

function makeDefaultChannelPrefs() {
  return Array.from({ length: WF_MAX_CHANNELS }, (_, i) => ({
    customName: '',
    color: WF_PALETTE[i % WF_PALETTE.length],
    gain: 1,
    offset: 0,
    expanded: false,
  }));
}

let ring = new WaveformRing(WF_CAPACITY);
let channelPrefs = makeDefaultChannelPrefs();
const parsers = new Map();
const resyncSources = new Map();

let listenChannelId = '';
let observedListenChannelId = null;
let observedInstanceId = S.instanceId;
let observedProjectEpoch = S.projectEpoch;
let protocol = 'firewater';
let windowPoints = 500;
let panOffset = 0;
let autoScale = true;
let yMinLock = -10;
let yMaxLock = 10;
let lastRenderedYMin = -10;
let lastRenderedYMax = 10;
let rangeError = '';
let paused = false;
let decimals = 4; // 与 VOFA+ 一致，支持 0–6 位全局小数精度
let xMode = 'time'; // 'time' | 'index'
let cursorMode = 'hover'; // 'hover' | 'dual'
let cursorSeq1 = null;
let cursorSeq2 = null;
let cursorRatio1 = 0.3;
let cursorRatio2 = 0.7;
let cursorPinnedExplicit = false;
let tuneExpanded = true; // 停靠在右侧栏底部红框区，默认展开不占画布高度，可一键收起
let customConfig = defaultCustomFrameConfig();
let customValidation = validateCustomFrameConfig(customConfig);
let customSignature = JSON.stringify(customConfig);

let crosshair = null;
let hoverZone = 'none'; // 'none' | 'plot' | 'yAxis' | 'xAxis' | 'cursor1' | 'cursor2'
let dragging = null;
let scrubDrag = null;
let dirty = true;
let toolbarDirty = true;
let rafId = 0;
let legendBuiltMask = '';
let canvasError = '';
let initialized = false;
let lastLayout = { padL: 14, padR: 74, padT: 18, padB: 30, plotW: 552, plotH: 312, w: 640, h: 360 };

function channelDisplayName(c) {
  return channelPrefs[c]?.customName || ring.names[c] || `CH${c}`;
}

function channelColor(c) {
  return channelPrefs[c]?.color || WF_PALETTE[c % WF_PALETTE.length];
}

function transformValue(c, raw) {
  if (!Number.isFinite(raw)) return NaN;
  const p = channelPrefs[c];
  if (!p || (p.gain === 1 && p.offset === 0)) return raw;
  const v = raw * p.gain + p.offset;
  return Number.isFinite(v) ? v : NaN;
}

function transformBounds(c, rawLo, rawHi) {
  if (!Number.isFinite(rawLo) || !Number.isFinite(rawHi)) return { lo: NaN, hi: NaN };
  const a = transformValue(c, rawLo);
  const b = transformValue(c, rawHi);
  if (!Number.isFinite(a) || !Number.isFinite(b)) return { lo: NaN, hi: NaN };
  return a <= b ? { lo: a, hi: b } : { lo: b, hi: a };
}

export function waveformSourceKey(channelId, source = null) {
  if (typeof source?.peerId === 'string' && source.peerId) return JSON.stringify([channelId, 'peer', source.peerId]);
  if (typeof source?.remoteAddress === 'string' && Number.isInteger(source?.remotePort)) {
    return JSON.stringify([channelId, 'remote', source.remoteAddress, source.remotePort]);
  }
  return JSON.stringify([channelId, 'stream']);
}

function rememberResync(key, channelId, peerId = null) {
  if (!resyncSources.has(key) && resyncSources.size >= WF_MAX_STREAMS) resyncSources.delete(resyncSources.keys().next().value);
  resyncSources.set(key, { channelId, peerId });
}

function discardSource(chId, source) {
  const key = waveformSourceKey(chId, source);
  parsers.delete(key);
  rememberResync(key, chId, source?.peerId || null);
}

function getSourceParser(chId, source) {
  const key = waveformSourceKey(chId, source);
  let entry = parsers.get(key);
  if (entry) parsers.delete(key);
  else {
    if (parsers.size >= WF_MAX_STREAMS) parsers.delete(parsers.keys().next().value);
    const parser = protocol === 'justfloat' ? new JustFloatParser()
      : protocol === 'custom' ? new CustomFrameParser(customConfig) : new FireWaterParser();
    if (resyncSources.delete(key)) parser.discardPartial(true);
    entry = { channelId: chId, peerId: source?.peerId || null, parser };
  }
  parsers.set(key, entry);
  return entry.parser;
}

function resetAllParsers(requireBoundary = false) {
  if (requireBoundary) {
    for (const [key, entry] of parsers) rememberResync(key, entry.channelId, entry.peerId);
  } else resyncSources.clear();
  parsers.clear();
}

function resetChannelParser(chId, peerId = null) {
  for (const map of [parsers, resyncSources]) {
    for (const [key, entry] of map) {
      if (entry.channelId === chId && (peerId === null || entry.peerId === peerId)) map.delete(key);
    }
  }
}

function effectiveChannelId() { return listenChannelId || S.selectedChannelId || ''; }

function ensureListeningContext() {
  if (listenChannelId && !channelById(listenChannelId)) listenChannelId = '';
  const current = effectiveChannelId();
  if (observedListenChannelId !== current) {
    clearWaveform();
    toolbarDirty = true;
  }
}

function isWaveformVisible() {
  if (typeof document === 'undefined' || document.hidden) return false;
  const view = $('view-waveform');
  return !!(view && !view.hidden);
}

function fmtVal(v, dec = decimals) {
  if (!Number.isFinite(v)) return '—';
  const abs = Math.abs(v);
  if (abs !== 0 && (abs >= 1e7 || abs < 1e-4)) return v.toExponential(Math.max(1, Math.min(4, dec)));
  const clean = Object.is(v, -0) ? 0 : v;
  return clean.toFixed(dec);
}

function fmtCompact(v) {
  if (!Number.isFinite(v)) return '—';
  const abs = Math.abs(v);
  if (abs !== 0 && (abs >= 1e6 || abs < 1e-3)) return v.toExponential(2);
  return Number(v.toFixed(Math.min(3, decimals))).toString();
}

function fmtDeltaTime(dtMs) {
  if (!Number.isFinite(dtMs)) return '—';
  const abs = Math.abs(dtMs);
  if (abs >= 1000) return `${(dtMs / 1000).toFixed(3)} s`;
  if (abs >= 10) return `${dtMs.toFixed(1)} ms`;
  return `${dtMs.toFixed(2)} ms`;
}

function fmtAxisTime(relMs, spanMs) {
  if (!Number.isFinite(relMs)) return '—';
  const abs = Math.abs(relMs);
  if (spanMs >= 10000 || abs >= 10000) return `${(relMs / 1000).toFixed(2)}s`;
  if (spanMs < 50) return `${relMs.toFixed(1)}ms`;
  return `${Math.round(relMs)}ms`;
}

function scheduleDraw() {
  dirty = true;
  if (!isWaveformVisible() || rafId || typeof requestAnimationFrame !== 'function') return;
  rafId = requestAnimationFrame(() => {
    rafId = 0;
    if (!dirty || !isWaveformVisible()) return;
    dirty = false;
    if (toolbarDirty) {
      toolbarDirty = false;
      updateToolbarDom();
    }
    try {
      drawCanvas();
      canvasError = '';
    } catch {
      canvasError = '波形画布暂不可用，请检查浏览器 Canvas 支持';
    }
    renderTimeline();
    renderCursorReadout();
    renderLegend();
  });
}

function renderToolbar() {
  ensureListeningContext();
  toolbarDirty = true;
  scheduleDraw();
}

function readThemePalette() {
  const st = typeof getComputedStyle === 'function'
    ? getComputedStyle(document.documentElement)
    : null;
  const get = (k, fallback) => (st && st.getPropertyValue(k).trim()) || fallback;
  const dark = document.documentElement.getAttribute('data-theme') === 'dark'
    || (!document.documentElement.getAttribute('data-theme')
      && typeof matchMedia === 'function' && matchMedia('(prefers-color-scheme: dark)').matches);
  return {
    bg: get('--panel', dark ? '#191c24' : '#ffffff'),
    grid: get('--line', dark ? '#272c3a' : '#e7eaf2'),
    axis: get('--line-2', dark ? '#363d50' : '#d4dae8'),
    text: get('--text', dark ? '#eceef5' : '#1c2333'),
    muted: get('--text-2', dark ? '#a0a9bd' : '#525c72'),
    accent: get('--accent', '#007aff'),
    accentSoft: dark ? 'rgba(0, 122, 255, 0.14)' : 'rgba(0, 122, 255, 0.08)',
    axisHover: dark ? 'rgba(255, 255, 255, 0.06)' : 'rgba(0, 122, 255, 0.05)',
    cursor1: '#007aff',
    cursor2: '#ff9500',
    cursorBand: dark ? 'rgba(0, 122, 255, 0.12)' : 'rgba(0, 122, 255, 0.07)',
    tooltipBg: dark ? 'rgba(20, 22, 29, 0.94)' : 'rgba(255, 255, 255, 0.96)',
  };
}

function visibleSlice() {
  const count = ring.count;
  const win = Math.max(20, Math.min(ring.capacity, Math.round(windowPoints)));
  const maxPan = Math.max(0, count - win);
  if (panOffset > maxPan) panOffset = maxPan;
  if (panOffset < 0) panOffset = 0;
  const end = Math.max(0, count - Math.round(panOffset));
  const start = Math.max(0, end - win);
  return { start, end, win, maxPan, span: Math.max(1, win - 1) };
}

export function validateWaveformRange(minimum, maximum) {
  const yMin = configNumber(minimum);
  const yMax = configNumber(maximum);
  if (yMin === null || yMax === null) return { ok: false, error: 'Y 轴上下限须为非空的有限数值' };
  if (yMin >= yMax) return { ok: false, error: 'Y 轴上限须大于下限' };
  return { ok: true, error: null, yMin, yMax };
}

export function waveformYRatio(value, yMin, yMax) {
  if (!Number.isFinite(value) || !Number.isFinite(yMin) || !Number.isFinite(yMax) || yMin >= yMax) return null;
  if (value <= yMin) return 0;
  if (value >= yMax) return 1;
  const span = yMax - yMin;
  return Number.isFinite(span) ? (value - yMin) / span
    : ((value / 2) - (yMin / 2)) / ((yMax / 2) - (yMin / 2));
}

export function interpolateWaveformRange(yMin, yMax, ratio) {
  if (ratio <= 0) return yMin;
  if (ratio >= 1) return yMax;
  const span = yMax - yMin;
  return Number.isFinite(span) ? yMin + span * ratio : yMin * (1 - ratio) + yMax * ratio;
}

export function paddedWaveformRange(lo, hi) {
  if (!Number.isFinite(lo) || !Number.isFinite(hi) || lo > hi) return { yMin: -1, yMax: 1 };
  const scale = Math.max(Math.abs(lo), Math.abs(hi), 1);
  const pad = lo === hi ? Math.max(1, Math.abs(lo) * 0.15) : ((hi / scale) - (lo / scale)) * 0.1 * scale;
  const lower = lo - pad;
  const upper = hi + pad;
  return { yMin: Number.isFinite(lower) ? lower : -Number.MAX_VALUE,
    yMax: Number.isFinite(upper) ? upper : Number.MAX_VALUE };
}

function computeYRange(start, end, activeChs) {
  if (!autoScale) return { yMin: yMinLock, yMax: yMaxLock };
  let lo = Infinity;
  let hi = -Infinity;
  for (const c of activeChs) {
    if (!ring.visible[c]) continue;
    const arr = ring.series[c];
    for (let i = start; i < end; i++) {
      const v = transformValue(c, arr[ring.ringIndex(i)]);
      if (!Number.isFinite(v)) continue;
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
  }
  return paddedWaveformRange(lo, hi);
}

export function computeWaveformMetrics(start, end, yMin, yMax, xTicks = 8, yTicks = 6) {
  const count = Math.max(0, end - start);
  const ySpan = yMax - yMin;
  const yDiv = Number.isFinite(ySpan) && yTicks > 0 ? ySpan / yTicks : NaN;
  let spanMs = NaN;
  let xDivMs = NaN;
  let sampleRateHz = NaN;
  let latestTs = NaN;
  let startTs = NaN;
  if (ring.count > 0 && count > 0) {
    latestTs = ring.timestamps[ring.ringIndex(ring.count - 1)];
    startTs = ring.timestamps[ring.ringIndex(start)];
    const endTs = ring.timestamps[ring.ringIndex(end - 1)];
    if (Number.isFinite(startTs) && Number.isFinite(endTs) && endTs > startTs) {
      spanMs = endTs - startTs;
      const win = Math.max(20, Math.min(ring.capacity, Math.round(windowPoints)));
      const fullWinMs = count > 1 ? (spanMs / (count - 1)) * (win - 1) : spanMs;
      xDivMs = xTicks > 0 ? fullWinMs / xTicks : NaN;
      sampleRateHz = ((count - 1) * 1000) / spanMs;
    }
  }
  return { yDiv, spanMs, xDivMs, sampleRateHz, startTs, latestTs };
}

function syncManualYInputs() {
  if ($('wf-autoscale')) $('wf-autoscale').checked = autoScale;
  if ($('wf-yrange')) $('wf-yrange').hidden = autoScale;
  if (!autoScale) {
    if ($('wf-ymin') && document.activeElement !== $('wf-ymin')) $('wf-ymin').value = fmtCompact(yMinLock);
    if ($('wf-ymax') && document.activeElement !== $('wf-ymax')) $('wf-ymax').value = fmtCompact(yMaxLock);
  }
}

export function zoomWaveformY(factor, anchorRatio = 0.5) {
  if (!Number.isFinite(factor) || factor <= 0) return false;
  const ratio = Math.max(0, Math.min(1, Number.isFinite(anchorRatio) ? anchorRatio : 0.5));
  const curMin = autoScale ? lastRenderedYMin : yMinLock;
  const curMax = autoScale ? lastRenderedYMax : yMaxLock;
  if (!Number.isFinite(curMin) || !Number.isFinite(curMax) || curMin >= curMax) return false;
  const anchor = interpolateWaveformRange(curMin, curMax, ratio);
  const span = curMax - curMin;
  if (!Number.isFinite(span)) return false;
  const minSpan = Math.max(1e-9, Math.abs(anchor) * 1e-7);
  const nextSpan = Math.max(minSpan, span * factor);
  const nextMin = anchor - nextSpan * ratio;
  const nextMax = anchor + nextSpan * (1 - ratio);
  if (!Number.isFinite(nextMin) || !Number.isFinite(nextMax) || nextMin >= nextMax) return false;
  autoScale = false;
  yMinLock = nextMin;
  yMaxLock = nextMax;
  rangeError = '';
  syncManualYInputs();
  renderToolbar();
  return true;
}

export function panWaveformY(deltaRatio) {
  if (!Number.isFinite(deltaRatio) || deltaRatio === 0) return false;
  const curMin = autoScale ? lastRenderedYMin : yMinLock;
  const curMax = autoScale ? lastRenderedYMax : yMaxLock;
  const span = curMax - curMin;
  if (!Number.isFinite(span) || span <= 0) return false;
  const shift = deltaRatio * span;
  const nextMin = curMin + shift;
  const nextMax = curMax + shift;
  if (!Number.isFinite(nextMin) || !Number.isFinite(nextMax) || nextMin >= nextMax) return false;
  autoScale = false;
  yMinLock = nextMin;
  yMaxLock = nextMax;
  rangeError = '';
  syncManualYInputs();
  scheduleDraw();
  return true;
}

export function setWaveformAutoFit() {
  autoScale = true;
  panOffset = 0;
  rangeError = '';
  syncManualYInputs();
  renderToolbar();
  return true;
}

function ensureDualCursorsInRange(start, end) {
  if (cursorMode !== 'dual' || ring.count === 0) return;
  const oldest = ring.oldestSeq();
  const newest = ring.totalSamples - 1;
  const visStart = oldest + start;
  const visEnd = oldest + Math.max(start, end - 1);
  // 实时流模式下按屏幕相对比例跟踪，避免几秒后滑出左边界；暂停/回看/显式设定时锁定精确样本号。
  if (!paused && panOffset <= 0 && !cursorPinnedExplicit) {
    cursorSeq1 = Math.round(visStart + (visEnd - visStart) * cursorRatio1);
    cursorSeq2 = Math.round(visStart + (visEnd - visStart) * cursorRatio2);
    return;
  }
  if (cursorSeq1 === null || cursorSeq1 < oldest || cursorSeq1 > newest) {
    cursorSeq1 = Math.round(visStart + (visEnd - visStart) * cursorRatio1);
  }
  if (cursorSeq2 === null || cursorSeq2 < oldest || cursorSeq2 > newest) {
    cursorSeq2 = Math.round(visStart + (visEnd - visStart) * cursorRatio2);
  }
}

function recenterDualCursors() {
  cursorRatio1 = 0.3;
  cursorRatio2 = 0.7;
  cursorPinnedExplicit = false;
  if (ring.count === 0) { cursorSeq1 = null; cursorSeq2 = null; return; }
  const { start, end } = visibleSlice();
  const oldest = ring.oldestSeq();
  const visStart = oldest + start;
  const visEnd = oldest + Math.max(start, end - 1);
  cursorSeq1 = Math.round(visStart + (visEnd - visStart) * cursorRatio1);
  cursorSeq2 = Math.round(visStart + (visEnd - visStart) * cursorRatio2);
  scheduleDraw();
}

function getCursorStats() {
  if (cursorMode !== 'dual' || ring.count === 0) return null;
  const { start, end } = visibleSlice();
  ensureDualCursorsInRange(start, end);
  const idx1 = ring.logicalFromSeq(cursorSeq1);
  const idx2 = ring.logicalFromSeq(cursorSeq2);
  if (idx1 < 0 || idx2 < 0) return null;
  const r1 = ring.ringIndex(idx1);
  const r2 = ring.ringIndex(idx2);
  const ts1 = ring.timestamps[r1];
  const ts2 = ring.timestamps[r2];
  const dtMs = Number.isFinite(ts1) && Number.isFinite(ts2) ? ts2 - ts1 : NaN;
  const freqHz = Number.isFinite(dtMs) && Math.abs(dtMs) > 0.001 ? 1000 / Math.abs(dtMs) : NaN;
  const dSeq = cursorSeq2 - cursorSeq1;
  return { seq1: cursorSeq1, seq2: cursorSeq2, idx1, idx2, r1, r2, ts1, ts2, dtMs, freqHz, dSeq };
}

function drawSeriesCurve(ctx, c, start, visibleCount, padL, padT, plotW, plotH, span, yMin, yMax) {
  const arr = ring.series[c];
  ctx.strokeStyle = channelColor(c);
  ctx.lineWidth = 1.8;
  ctx.lineJoin = 'round';
  ctx.beginPath();

  // 大窗口（如 50000 点）按像素列做 Min-Max 峰值包络降采样：不丢任何尖峰，且 O(plotW) 恒定渲染开销。
  if (visibleCount > plotW * 2) {
    const cols = Math.max(1, Math.floor(plotW));
    let penDown = false;
    let curCol = -1;
    let firstY = NaN, minY = Infinity, maxY = -Infinity, lastY = NaN;
    const flushCol = () => {
      if (curCol < 0 || !Number.isFinite(firstY)) return;
      const x = padL + curCol + 0.5;
      const emitPt = (py) => {
        if (!penDown) { ctx.moveTo(x, py); penDown = true; }
        else ctx.lineTo(x, py);
      };
      emitPt(firstY);
      if (minY !== firstY && minY !== lastY) emitPt(minY);
      if (maxY !== firstY && maxY !== lastY && maxY !== minY) emitPt(maxY);
      if (lastY !== firstY) emitPt(lastY);
    };
    for (let k = 0; k < visibleCount; k++) {
      const col = Math.min(cols - 1, Math.floor((k * cols) / span));
      const v = transformValue(c, arr[ring.ringIndex(start + k)]);
      if (col !== curCol) {
        flushCol();
        curCol = col;
        firstY = NaN; minY = Infinity; maxY = -Infinity; lastY = NaN;
      }
      if (!Number.isFinite(v)) {
        if (Number.isFinite(firstY)) { flushCol(); firstY = NaN; minY = Infinity; maxY = -Infinity; lastY = NaN; }
        penDown = false;
        continue;
      }
      const py = padT + (1 - waveformYRatio(v, yMin, yMax)) * plotH;
      if (!Number.isFinite(firstY)) firstY = py;
      if (py < minY) minY = py;
      if (py > maxY) maxY = py;
      lastY = py;
    }
    flushCol();
    ctx.stroke();
    return;
  }

  const xStep = plotW / span;
  let penDown = false;
  for (let k = 0; k < visibleCount; k++) {
    const v = transformValue(c, arr[ring.ringIndex(start + k)]);
    if (!Number.isFinite(v)) { penDown = false; continue; }
    const x = padL + k * xStep;
    const y = padT + (1 - waveformYRatio(v, yMin, yMax)) * plotH;
    if (!penDown) { ctx.moveTo(x, y); penDown = true; }
    else ctx.lineTo(x, y);
  }
  ctx.stroke();
}

function drawCanvas() {
  const canvas = $('wf-canvas');
  if (!canvas || typeof canvas.getContext !== 'function') return;
  const ctx = canvas.getContext('2d');
  if (!ctx) throw new Error('Canvas 2D unavailable');

  const dimension = (v, fallback, minimum) => Number.isFinite(v) && v > 0 ? Math.min(16384, Math.max(minimum, v)) : fallback;
  const w = dimension(canvas.clientWidth, 640, 240);
  const h = dimension(canvas.clientHeight, 360, 180);
  const rawDpr = typeof window !== 'undefined' ? window.devicePixelRatio : 1;
  const requestedDpr = Number.isFinite(rawDpr) ? Math.min(3, Math.max(1, rawDpr)) : 1;
  const dpr = Math.min(requestedDpr, 8192 / w, 8192 / h, Math.sqrt(16777216 / (w * h)));
  const bw = Math.max(1, Math.floor(w * dpr));
  const bh = Math.max(1, Math.floor(h * dpr));
  if (canvas.width !== bw || canvas.height !== bh) {
    canvas.width = bw;
    canvas.height = bh;
  }
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

  const pal = readThemePalette();
  ctx.fillStyle = pal.bg;
  ctx.fillRect(0, 0, w, h);

  // 右侧 Y 轴布局（与 VOFA+ 保持一致，紧邻右侧数据栏）
  const padL = 14;
  const padR = 76;
  const padT = 18;
  const padB = 32;
  const plotW = Math.max(40, w - padL - padR);
  const plotH = Math.max(40, h - padT - padB);
  lastLayout = { padL, padR, padT, padB, plotW, plotH, w, h };

  const activeChs = ring.activeChannels();
  const { start, end, span } = visibleSlice();
  const { yMin, yMax } = computeYRange(start, end, activeChs);
  lastRenderedYMin = yMin;
  lastRenderedYMax = yMax;

  const yTicks = 6;
  const xTicks = 8;
  const metrics = computeWaveformMetrics(start, end, yMin, yMax, xTicks, yTicks);

  // 悬停轴区轻淡高亮，提示可直接滚轮缩放/拖拽平移
  if (hoverZone === 'yAxis' || dragging?.kind === 'yAxis') {
    ctx.fillStyle = pal.axisHover;
    ctx.fillRect(padL + plotW, padT, padR - 2, plotH);
  } else if (hoverZone === 'xAxis' || dragging?.kind === 'xAxis') {
    ctx.fillStyle = pal.axisHover;
    ctx.fillRect(padL, padT + plotH, plotW, padB - 2);
  }

  // 网格线与刻度（虚线内网 + 实线外框）
  ctx.font = '11px "Cascadia Mono", Consolas, monospace';
  ctx.lineWidth = 1;

  for (let i = 0; i <= yTicks; i++) {
    const ratio = i / yTicks;
    const y = Math.round(padT + ratio * plotH) + 0.5;
    const isBorder = i === 0 || i === yTicks;
    ctx.save();
    if (!isBorder) ctx.setLineDash([2, 3]);
    ctx.strokeStyle = isBorder ? pal.axis : pal.grid;
    ctx.beginPath();
    ctx.moveTo(padL, y);
    ctx.lineTo(padL + plotW, y);
    ctx.stroke();
    ctx.restore();

    // 右侧 Y 轴刻度线与标签
    ctx.strokeStyle = pal.axis;
    ctx.beginPath();
    ctx.moveTo(padL + plotW, y);
    ctx.lineTo(padL + plotW + 4, y);
    ctx.stroke();

    const val = interpolateWaveformRange(yMin, yMax, 1 - ratio);
    ctx.fillStyle = hoverZone === 'yAxis' ? pal.text : pal.muted;
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    ctx.fillText(fmtCompact(val), padL + plotW + 7, y);
  }

  const visibleCount = end - start;
  const xStep = plotW / span;
  const useTimeAxis = xMode === 'time' && Number.isFinite(metrics.spanMs) && metrics.spanMs > 0 && visibleCount > 1;
  const baseSeq = ring.oldestSeq() + start;

  for (let i = 0; i <= xTicks; i++) {
    const ratio = i / xTicks;
    const x = Math.round(padL + ratio * plotW) + 0.5;
    const isBorder = i === 0 || i === xTicks;
    ctx.save();
    if (!isBorder) ctx.setLineDash([2, 3]);
    ctx.strokeStyle = isBorder ? pal.axis : pal.grid;
    ctx.beginPath();
    ctx.moveTo(x, padT);
    ctx.lineTo(x, padT + plotH);
    ctx.stroke();
    ctx.restore();

    // 底部 X 轴刻度小线
    ctx.strokeStyle = pal.axis;
    ctx.beginPath();
    ctx.moveTo(x, padT + plotH);
    ctx.lineTo(x, padT + plotH + 4);
    ctx.stroke();

    let label;
    if (useTimeAxis) {
      const k = Math.min(visibleCount - 1, Math.max(0, Math.round(ratio * span)));
      const t = ring.timestamps[ring.ringIndex(start + k)];
      const relMs = Number.isFinite(t) && Number.isFinite(metrics.latestTs) ? t - metrics.latestTs : 0;
      label = fmtAxisTime(relMs, metrics.spanMs);
    } else {
      const sampleNo = Math.round(baseSeq + ratio * span);
      label = `#${Math.max(0, sampleNo)}`;
    }
    ctx.fillStyle = hoverZone === 'xAxis' ? pal.text : pal.muted;
    ctx.textAlign = i === xTicks ? 'right' : i === 0 ? 'left' : 'center';
    ctx.textBaseline = 'top';
    ctx.fillText(label, x, padT + plotH + 7);
  }

  // Y = 0 零基准参考线（正负对称/三相/交流波形过零点更清晰）
  if (yMin < 0 && yMax > 0) {
    const zRatio = waveformYRatio(0, yMin, yMax);
    if (zRatio !== null && zRatio > 0.02 && zRatio < 0.98) {
      const zy = Math.round(padT + (1 - zRatio) * plotH) + 0.5;
      ctx.save();
      ctx.strokeStyle = pal.axis;
      ctx.lineWidth = 1.1;
      ctx.beginPath();
      ctx.moveTo(padL, zy);
      ctx.lineTo(padL + plotW, zy);
      ctx.stroke();
      ctx.restore();
    }
  }

  if (ring.count === 0 || !activeChs.length) {
    ctx.fillStyle = pal.muted;
    ctx.font = '13px system-ui, "Microsoft YaHei UI", sans-serif';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    ctx.fillText('等待实时波形数据…（支持 VOFA+ FireWater / JustFloat / 自定义 Hex 帧）', padL + plotW / 2, padT + plotH / 2);
    return;
  }

  // 裁剪到绘图区并渲染各通道曲线
  ctx.save();
  ctx.beginPath();
  ctx.rect(padL, padT, plotW, plotH);
  ctx.clip();

  // 双竖线游标区间阴影
  const cStats = getCursorStats();
  let cx1 = null;
  let cx2 = null;
  if (cStats) {
    cx1 = padL + (cStats.idx1 - start) * xStep;
    cx2 = padL + (cStats.idx2 - start) * xStep;
    const leftX = Math.max(padL, Math.min(cx1, cx2));
    const rightX = Math.min(padL + plotW, Math.max(cx1, cx2));
    if (rightX > leftX) {
      ctx.fillStyle = pal.cursorBand;
      ctx.fillRect(leftX, padT, rightX - leftX, plotH);
    }
  }

  for (const c of activeChs) {
    if (!ring.visible[c]) continue;
    drawSeriesCurve(ctx, c, start, visibleCount, padL, padT, plotW, plotH, span, yMin, yMax);
  }

  // 双竖线游标本体与交点圆点
  if (cStats) {
    const drawVLine = (cx, rIdx, color, tag) => {
      if (!Number.isFinite(cx) || cx < padL - 1 || cx > padL + plotW + 1) return;
      ctx.save();
      ctx.setLineDash([5, 3]);
      ctx.strokeStyle = color;
      ctx.lineWidth = 1.5;
      ctx.beginPath();
      ctx.moveTo(cx, padT);
      ctx.lineTo(cx, padT + plotH);
      ctx.stroke();
      ctx.restore();

      for (const c of activeChs) {
        if (!ring.visible[c]) continue;
        const v = transformValue(c, ring.series[c][rIdx]);
        if (!Number.isFinite(v)) continue;
        const py = padT + (1 - waveformYRatio(v, yMin, yMax)) * plotH;
        if (py >= padT && py <= padT + plotH) {
          ctx.fillStyle = channelColor(c);
          ctx.strokeStyle = pal.bg;
          ctx.lineWidth = 1.5;
          ctx.beginPath();
          ctx.arc(cx, py, 4, 0, Math.PI * 2);
          ctx.fill();
          ctx.stroke();
        }
      }

      // 顶部可拖拽小标签 V1 / V2
      const tagW = 24;
      const tagH = 16;
      const tx = Math.max(padL + 2, Math.min(padL + plotW - tagW - 2, cx - tagW / 2));
      ctx.fillStyle = color;
      ctx.beginPath();
      ctx.roundRect ? ctx.roundRect(tx, padT + 2, tagW, tagH, 4) : ctx.rect(tx, padT + 2, tagW, tagH);
      ctx.fill();
      ctx.fillStyle = '#ffffff';
      ctx.font = 'bold 10px "Cascadia Mono", Consolas, monospace';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText(tag, tx + tagW / 2, padT + 2 + tagH / 2);
    };
    drawVLine(cx1, cStats.r1, pal.cursor1, 'V1');
    drawVLine(cx2, cStats.r2, pal.cursor2, 'V2');
  }
  ctx.restore();

  // 悬停十字准星、右侧 Y 轴实时数值标签与采样读数浮窗
  if (crosshair
      && crosshair.x >= padL && crosshair.x <= padL + plotW
      && crosshair.y >= padT && crosshair.y <= padT + plotH
      && visibleCount > 0) {
    const k = Math.max(0, Math.min(visibleCount - 1, Math.round((crosshair.x - padL) / xStep)));
    const snapX = padL + k * xStep;
    const rIdx = ring.ringIndex(start + k);
    const seqNo = baseSeq + k;
    const tsUs = String(Math.round(ring.timestamps[rIdx]) * 1000);

    ctx.save();
    ctx.setLineDash([4, 4]);
    ctx.strokeStyle = pal.muted;
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(snapX, padT);
    ctx.lineTo(snapX, padT + plotH);
    ctx.moveTo(padL, crosshair.y);
    ctx.lineTo(padL + plotW, crosshair.y);
    ctx.stroke();
    ctx.restore();

    // 在右侧 Y 轴上同步标出当前水平虚线对应的精确数值
    const yRatioHover = 1 - (crosshair.y - padT) / plotH;
    const yValHover = interpolateWaveformRange(yMin, yMax, yRatioHover);
    if (Number.isFinite(yValHover)) {
      const yTxt = fmtCompact(yValHover);
      const pillW = padR - 6;
      const pillH = 18;
      const py = Math.max(padT, Math.min(padT + plotH - pillH, crosshair.y - pillH / 2));
      ctx.fillStyle = pal.accent;
      ctx.beginPath();
      ctx.roundRect ? ctx.roundRect(padL + plotW + 3, py, pillW, pillH, 4) : ctx.rect(padL + plotW + 3, py, pillW, pillH);
      ctx.fill();
      ctx.fillStyle = '#ffffff';
      ctx.font = '10.5px "Cascadia Mono", Consolas, monospace';
      ctx.textAlign = 'left';
      ctx.textBaseline = 'middle';
      ctx.fillText(yTxt, padL + plotW + 7, py + pillH / 2);
    }

    // 悬停读数浮窗（双竖线拖拽时不遮挡）
    if (!dragging || dragging.kind === 'none') {
      const rows = [`#${seqNo}  ${fmtTime(tsUs)}`];
      for (const c of activeChs) {
        if (!ring.visible[c]) continue;
        const v = transformValue(c, ring.series[c][rIdx]);
        if (!Number.isFinite(v)) continue;
        const py = padT + (1 - waveformYRatio(v, yMin, yMax)) * plotH;
        if (py >= padT && py <= padT + plotH) {
          ctx.fillStyle = channelColor(c);
          ctx.beginPath();
          ctx.arc(snapX, py, 3.5, 0, Math.PI * 2);
          ctx.fill();
        }
        rows.push({ color: channelColor(c), text: `${channelDisplayName(c)}: ${fmtVal(v)}` });
      }

      ctx.font = '11px "Cascadia Mono", Consolas, monospace';
      let boxW = ctx.measureText(rows[0]).width + 20;
      for (let i = 1; i < rows.length; i++) {
        boxW = Math.max(boxW, ctx.measureText(rows[i].text).width + 30);
      }
      const lineH = 16;
      const boxH = 12 + rows.length * lineH;
      let bx = snapX + 14;
      if (bx + boxW > padL + plotW) bx = snapX - boxW - 14;
      bx = Math.max(padL + 4, bx);
      const by = Math.max(padT + 4, Math.min(padT + plotH - boxH - 4, crosshair.y - boxH / 2));

      ctx.fillStyle = pal.tooltipBg;
      ctx.strokeStyle = pal.axis;
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.roundRect ? ctx.roundRect(bx, by, boxW, boxH, 8) : ctx.rect(bx, by, boxW, boxH);
      ctx.fill();
      ctx.stroke();

      ctx.textAlign = 'left';
      ctx.textBaseline = 'middle';
      ctx.fillStyle = pal.muted;
      ctx.fillText(rows[0], bx + 9, by + 6 + lineH * 0.5);
      for (let i = 1; i < rows.length; i++) {
        const cy = by + 6 + lineH * (i + 0.5);
        ctx.fillStyle = rows[i].color;
        ctx.fillRect(bx + 9, cy - 4, 8, 8);
        ctx.fillStyle = pal.text;
        ctx.fillText(rows[i].text, bx + 22, cy);
      }
    }
  }
}

// ============================================================================
// 4. 底部 VOFA+ 时间轴滑块与统计条渲染
// ============================================================================

function renderTimeline() {
  const { start, end, win } = visibleSlice();
  const metrics = computeWaveformMetrics(start, end, lastRenderedYMin, lastRenderedYMax);

  const bufNode = $('wf-buf-stat');
  if (bufNode) {
    const t = `${ring.count} / ${ring.capacity}`;
    if (bufNode.textContent !== t) bufNode.textContent = t;
  }
  const winBadge = $('wf-win-badge');
  if (winBadge) {
    const t = `${win} 点`;
    if (winBadge.textContent !== t) winBadge.textContent = t;
  }
  const divNode = $('wf-div-stat');
  if (divNode) {
    const parts = [];
    if (Number.isFinite(metrics.xDivMs)) parts.push(`${fmtDeltaTime(metrics.xDivMs)}/格`);
    if (Number.isFinite(metrics.yDiv)) parts.push(`Y ${fmtCompact(metrics.yDiv)}/格`);
    if (Number.isFinite(metrics.sampleRateHz) && metrics.sampleRateHz > 0) {
      parts.push(`~${metrics.sampleRateHz >= 100 ? Math.round(metrics.sampleRateHz) : metrics.sampleRateHz.toFixed(1)} Hz`);
    }
    const t = parts.join(' · ') || '—';
    if (divNode.textContent !== t) divNode.textContent = t;
  }
  const fillNode = $('wf-scrub-fill');
  if (fillNode) {
    const pct = ring.capacity > 0 ? Math.min(100, (ring.count / ring.capacity) * 100) : 0;
    fillNode.style.width = `${pct.toFixed(1)}%`;
  }
  const liveNode = $('wf-live-pill');
  if (liveNode) {
    const isLive = panOffset <= 0 && !paused;
    const t = paused ? '已暂停' : (panOffset > 0 ? `回看 -${Math.round(panOffset)}` : 'LIVE');
    if (liveNode.textContent !== t) liveNode.textContent = t;
    liveNode.classList.toggle('is-live', isLive);
    liveNode.classList.toggle('is-history', !paused && panOffset > 0);
    liveNode.classList.toggle('is-paused', paused);
  }

  // 更新滑槽内的当前视窗块位置与宽度
  const thumb = $('wf-scrub-thumb');
  const track = $('wf-scrub-track');
  if (thumb && track) {
    if (ring.count === 0) {
      thumb.style.left = '0%';
      thumb.style.width = '100%';
    } else {
      const denom = Math.max(1, ring.count);
      const rawLeft = (start / denom) * 100;
      const rawWidth = Math.max(4, Math.min(100, ((end - start) / denom) * 100));
      const left = Math.max(0, Math.min(100 - rawWidth, rawLeft));
      thumb.style.left = `${left.toFixed(2)}%`;
      thumb.style.width = `${rawWidth.toFixed(2)}%`;
    }
    thumb.classList.toggle('is-live', panOffset <= 0);
  }

  const autoBtn = $('wf-auto-btn');
  if (autoBtn) {
    const isAutoLive = autoScale && panOffset <= 0;
    autoBtn.classList.toggle('active', isAutoLive);
    autoBtn.setAttribute('aria-pressed', String(isAutoLive));
  }
}

function renderCursorReadout() {
  const bar = $('wf-cursor-panel');
  if (!bar) return;
  bar.hidden = cursorMode !== 'dual';
  if (cursorMode !== 'dual') return;
  const stats = getCursorStats();
  const summary = $('wf-cursor-summary');
  if (!summary) return;
  if (!stats) {
    summary.textContent = '等待数据以放置 V1 / V2 测量竖线…';
    return;
  }
  const dtTxt = Number.isFinite(stats.dtMs) ? fmtDeltaTime(stats.dtMs) : '—';
  const freqTxt = Number.isFinite(stats.freqHz)
    ? `${stats.freqHz >= 100 ? stats.freqHz.toFixed(1) : stats.freqHz.toFixed(2)} Hz`
    : '—';
  const text = `V1:#${stats.seq1}  V2:#${stats.seq2}  |  ΔN=${stats.dSeq}  Δt=${dtTxt}  f=${freqTxt}`;
  if (summary.textContent !== text) summary.textContent = text;
}

// ============================================================================
// 5. 右侧 VOFA+ 风格「数据」与通道参数面板
// ============================================================================

const legendItems = new Map();

function buildChannelCard(c) {
  const pref = channelPrefs[c];
  const color = channelColor(c);

  const eyeIcon = el('span', { class: 'wf-eye-ico', 'aria-hidden': 'true' },
    svgEl('0 0 24 24', ring.visible[c] ? EYE_OPEN_SHAPES : EYE_OFF_SHAPES));
  const eyeBtn = el('button', {
    type: 'button', class: 'wf-ico-btn wf-eye-btn',
    'aria-label': `显隐 ${channelDisplayName(c)}`,
    'aria-pressed': String(ring.visible[c]),
    title: '点击显隐曲线 · Alt+点击独显此通道',
    onclick: (e) => {
      if (e?.altKey) {
        const active = ring.activeChannels();
        const othersVisible = active.some((idx) => idx !== c && ring.visible[idx]);
        if (othersVisible) {
          for (const idx of active) ring.visible[idx] = idx === c;
        } else {
          for (const idx of active) ring.visible[idx] = true;
        }
      } else {
        ring.visible[c] = !ring.visible[c];
      }
      legendBuiltMask = '';
      scheduleDraw();
    },
  }, eyeIcon);

  const dot = el('span', { class: 'wf-ch-dot', 'aria-hidden': 'true' });
  dot.style.backgroundColor = color;

  const nameNode = el('span', {
    class: 'wf-ch-name', text: channelDisplayName(c),
    title: '双击编辑通道参数（名称/配色/增益/偏置）',
    ondblclick: () => {
      channelPrefs[c].expanded = !channelPrefs[c].expanded;
      legendBuiltMask = '';
      scheduleDraw();
    },
  });

  const curNode = el('span', { class: 'wf-ch-val mono', text: fmtVal(transformValue(c, ring.latest[c])) });
  curNode.style.color = color;

  const gearBtn = el('button', {
    type: 'button', class: `wf-ico-btn wf-gear-btn${pref.expanded ? ' active' : ''}`,
    'aria-label': `设置 ${channelDisplayName(c)}`,
    'aria-expanded': String(!!pref.expanded),
    title: '通道参数设置（改名 / 配色 / 增益 / 偏置）',
    onclick: () => {
      channelPrefs[c].expanded = !channelPrefs[c].expanded;
      legendBuiltMask = '';
      scheduleDraw();
    },
  }, svgEl('0 0 24 24', GEAR_SHAPES));

  const top = el('div', { class: 'wf-ch-top' }, eyeBtn, dot, nameNode, curNode, gearBtn);
  const minNode = el('span', {});
  const maxNode = el('span', {});
  const vppNode = el('span', {});
  const statNode = el('div', { class: 'wf-ch-stat mono' }, minNode, maxNode, vppNode);
  const scaleNode = el('div', { class: 'wf-ch-scale mono', hidden: true });
  const cursorNode = el('div', { class: 'wf-ch-cursor mono', hidden: true });

  const children = [top, statNode, scaleNode, cursorNode];

  if (pref.expanded) {
    const nameIn = el('input', {
      type: 'text', class: 'wf-pref-input', value: pref.customName, maxlength: '32',
      placeholder: ring.names[c] || `CH${c}`, 'aria-label': `通道 ${c + 1} 名称`,
      oninput: () => setWaveformChannelPref(c, { customName: nameIn.value }),
    });
    const gainIn = el('input', {
      type: 'number', class: 'wf-pref-num mono', value: String(pref.gain), step: 'any',
      'aria-label': `通道 ${c + 1} 增益`,
      oninput: () => {
        const g = configNumber(gainIn.value);
        if (g !== null) setWaveformChannelPref(c, { gain: g });
      },
    });
    const offIn = el('input', {
      type: 'number', class: 'wf-pref-num mono', value: String(pref.offset), step: 'any',
      'aria-label': `通道 ${c + 1} 偏置`,
      oninput: () => {
        const o = configNumber(offIn.value);
        if (o !== null) setWaveformChannelPref(c, { offset: o });
      },
    });
    const swatches = SWATCH_COLORS.map((hex) => {
      const sw = el('button', {
        type: 'button', class: `wf-swatch${pref.color.toLowerCase() === hex.toLowerCase() ? ' active' : ''}`,
        'aria-label': `颜色 ${hex}`,
        onclick: () => { setWaveformChannelPref(c, { color: hex }); legendBuiltMask = ''; },
      });
      sw.style.backgroundColor = hex;
      return sw;
    });
    const colorPick = el('input', {
      type: 'color', class: 'wf-color-pick', value: pref.color, 'aria-label': `自定义通道 ${c + 1} 颜色`,
      oninput: () => { setWaveformChannelPref(c, { color: colorPick.value }); },
    });
    const resetOne = el('button', {
      type: 'button', class: 'small btn-plain wf-pref-reset',
      onclick: () => {
        channelPrefs[c] = { customName: '', color: WF_PALETTE[c % WF_PALETTE.length], gain: 1, offset: 0, expanded: true };
        legendBuiltMask = '';
        scheduleDraw();
      },
    }, '还原');

    const drawer = el('div', { class: 'wf-ch-drawer' },
      el('div', { class: 'wf-pref-row' }, el('span', { class: 'wf-pref-lbl', text: '名称' }), nameIn, resetOne),
      el('div', { class: 'wf-pref-row' },
        el('label', { class: 'wf-pref-pair' }, el('span', { class: 'wf-pref-lbl', text: '增益×' }), gainIn),
        el('label', { class: 'wf-pref-pair' }, el('span', { class: 'wf-pref-lbl', text: '偏置+' }), offIn)),
      el('div', { class: 'wf-pref-row wf-swatch-row' }, ...swatches, colorPick));
    children.push(drawer);
  }

  const card = el('div', { class: `wf-ch-item${ring.visible[c] ? '' : ' muted'}` }, ...children);
  card.style.borderLeftColor = color;
  const li = el('li', {}, card);
  return { li, card, dot, eyeBtn, nameNode, curNode, minNode, maxNode, vppNode, scaleNode, cursorNode };
}

function renderLegend() {
  const active = ring.activeChannels();
  const empty = $('wf-legend-empty');
  if (empty) empty.hidden = active.length > 0;
  const chCountBadge = $('wf-ch-count');
  if (chCountBadge) {
    const t = `${active.length} 通道`;
    if (chCountBadge.textContent !== t) chCountBadge.textContent = t;
  }
  const statNode = $('wf-status');
  if (statNode) {
    const ch = channelById(effectiveChannelId());
    const chTxt = ch ? channelName(ch) : '未选择通道';
    const panTxt = panOffset > 0 ? ` · 历史回看 -${Math.round(panOffset)} 点` : '';
    const error = canvasError || (protocol === 'custom' ? customValidation.error : '') || (!autoScale ? rangeError : '');
    const text = `${chTxt} · ${active.length} 通道 · ${ring.count} / ${ring.capacity} 点${paused ? ' · 已暂停采样' : ''}${panTxt}${error ? ` · ✕ ${error}` : ''}`;
    if (statNode.textContent !== text) statNode.textContent = text;
  }

  const list = $('wf-legend');
  if (!list) return;
  const mask = active.map((c) => `${c}:${ring.visible[c] ? 1 : 0}:${channelPrefs[c].expanded ? 1 : 0}`).join(',');
  if (mask !== legendBuiltMask) {
    legendBuiltMask = mask;
    legendItems.clear();
    list.replaceChildren(...active.map((c) => {
      const it = buildChannelCard(c);
      legendItems.set(c, it);
      return it.li;
    }));
  }

  const cStats = getCursorStats();
  for (const c of active) {
    const it = legendItems.get(c);
    if (!it) continue;
    const pref = channelPrefs[c];
    const color = channelColor(c);
    const dispName = channelDisplayName(c);
    const current = fmtVal(transformValue(c, ring.latest[c]));
    const bounds = transformBounds(c, ring.min[c], ring.max[c]);
    const vpp = Number.isFinite(bounds.lo) && Number.isFinite(bounds.hi) ? bounds.hi - bounds.lo : NaN;
    const minTxt = `Min ${fmtCompact(bounds.lo)}`;
    const maxTxt = `Max ${fmtCompact(bounds.hi)}`;
    const vppTxt = `Vpp ${fmtCompact(vpp)}`;
    const hasScale = pref.gain !== 1 || pref.offset !== 0;
    const scaleTag = hasScale
      ? `×${fmtCompact(pref.gain)}${pref.offset >= 0 ? ` +${fmtCompact(pref.offset)}` : ` ${fmtCompact(pref.offset)}`}`
      : '';

    if (it.nameNode.textContent !== dispName) it.nameNode.textContent = dispName;
    if (it.curNode.textContent !== current) it.curNode.textContent = current;
    if (it.curNode.style.color !== color) it.curNode.style.color = color;
    if (it.dot.style.backgroundColor !== color) it.dot.style.backgroundColor = color;
    if (it.card.style.borderLeftColor !== color) it.card.style.borderLeftColor = color;
    if (it.minNode.textContent !== minTxt) it.minNode.textContent = minTxt;
    if (it.maxNode.textContent !== maxTxt) it.maxNode.textContent = maxTxt;
    if (it.vppNode.textContent !== vppTxt) it.vppNode.textContent = vppTxt;
    it.scaleNode.hidden = !hasScale;
    if (hasScale && it.scaleNode.textContent !== scaleTag) it.scaleNode.textContent = scaleTag;

    if (cStats) {
      const v1 = transformValue(c, ring.series[c][cStats.r1]);
      const v2 = transformValue(c, ring.series[c][cStats.r2]);
      const dy = Number.isFinite(v1) && Number.isFinite(v2) ? v2 - v1 : NaN;
      const cText = `V1:${fmtVal(v1)} V2:${fmtVal(v2)} Δ:${fmtVal(dy)}`;
      it.cursorNode.hidden = false;
      if (it.cursorNode.textContent !== cText) {
        it.cursorNode.textContent = cText;
        it.cursorNode.title = `V1 = ${fmtVal(v1)}  |  V2 = ${fmtVal(v2)}  |  ΔY = ${fmtVal(dy)}`;
      }
    } else {
      it.cursorNode.hidden = true;
    }
  }
}

// ============================================================================
// 6. 工具栏与自定义帧配置 DOM 同步
// ============================================================================

const customFieldNodes = new Map();
let customEditorDirty = true;

function markField(node, invalid) {
  if (!node) return;
  node.setAttribute('aria-invalid', String(invalid));
  node.classList.toggle('invalid', invalid);
}

export function waveformSendTargetLabel(target = captureSendTarget()) {
  const ch = channelById(target.channelId);
  if (!ch) return '发送至当前选中通道：未选择（监听设置不改变发送目标）';
  const peer = ch.type === 'tcpServer' ? ` · 对端 ${target.peerId || '未选择'}`
    : ch.type === 'udp' ? ` · ${ch.settings?.remoteAddress || '未设远端'}:${ch.settings?.remotePort || '—'}` : '';
  return `发送至当前选中通道：${channelName(ch)}${peer}（监听设置不改变发送目标）`;
}

function syncWindowSelect() {
  const sel = $('wf-window');
  if (!sel || !sel.options) return;
  const target = String(Math.round(windowPoints));
  const opts = [...sel.options];
  const existing = opts.find((o) => !o.dataset?.custom && o.value === target);
  const customOpt = opts.find((o) => o.dataset?.custom === '1');
  if (existing) {
    if (customOpt && typeof customOpt.remove === 'function') customOpt.remove();
    sel.value = target;
  } else {
    if (customOpt) {
      customOpt.value = target;
      customOpt.textContent = `${target} 点`;
    } else if (typeof sel.append === 'function') {
      sel.append(el('option', { value: target, dataset: { custom: '1' }, text: `${target} 点` }));
    }
    sel.value = target;
  }
}

function syncTuneEncodingUi() {
  const enc = $('wf-tx-enc')?.value === 'hex' ? 'hex' : 'text';
  const inp = $('wf-tx-data');
  if (inp) inp.placeholder = enc === 'hex' ? '输入 Hex，如 AA 55 01 02' : '输入指令，如 amp=220';
  const nl = $('wf-tx-nl');
  const termNl = $('send-newline');
  if (nl && termNl && nl.value !== termNl.value) nl.value = termNl.value;
}

function updateToolbarDom() {
  const chSel = $('wf-channel');
  if (chSel) {
    chSel.replaceChildren(option('', '跟随当前通道'), ...channels().map((c) => option(c.id, channelName(c))));
    chSel.value = listenChannelId;
  }
  if ($('wf-proto')) $('wf-proto').value = protocol;
  if ($('wf-capacity')) $('wf-capacity').value = String(ring.capacity);
  if ($('wf-xmode')) $('wf-xmode').value = xMode;
  syncWindowSelect();
  if ($('wf-decimals')) $('wf-decimals').textContent = String(decimals);
  const cursorBtn = $('wf-cursor-btn');
  if (cursorBtn) {
    cursorBtn.setAttribute('aria-pressed', String(cursorMode === 'dual'));
    cursorBtn.classList.toggle('active', cursorMode === 'dual');
  }
  const locked = isLocked();
  if ($('wf-custom-bar')) $('wf-custom-bar').hidden = protocol !== 'custom';
  if ($('wf-autoscale')) $('wf-autoscale').checked = autoScale;
  if ($('wf-yrange')) $('wf-yrange').hidden = autoScale;
  if ($('wf-pause')) {
    $('wf-pause').setAttribute('aria-pressed', String(paused));
    $('wf-pause').textContent = paused ? '继续' : '暂停';
    $('wf-pause').title = '暂停只停止记录采样，仍消费数据保持分帧同步；跨暂停的残帧会丢弃';
  }
  if ($('wf-tune-body')) $('wf-tune-body').hidden = !tuneExpanded;
  if ($('wf-tune-toggle')) {
    $('wf-tune-toggle').setAttribute('aria-expanded', String(tuneExpanded));
    $('wf-tune-toggle').textContent = tuneExpanded ? '收起 ▾' : '展开 ▴';
  }
  if ($('wf-tx-data')) $('wf-tx-data').disabled = locked;
  if ($('wf-tx-enc')) $('wf-tx-enc').disabled = locked;
  if ($('wf-tx-nl')) $('wf-tx-nl').disabled = locked;
  if ($('wf-tx-send')) {
    $('wf-tx-send').disabled = locked;
    $('wf-tx-send').title = waveformSendTargetLabel();
  }
  syncTuneEncodingUi();
  const targetTxt = waveformSendTargetLabel();
  if ($('wf-tx-target')) $('wf-tx-target').textContent = targetTxt;
  if ($('wf-tx-target-brief')) {
    const ch = channelById(captureSendTarget().channelId);
    $('wf-tx-target-brief').textContent = ch ? `→ ${channelName(ch)}` : '未选通道';
  }
  if (customEditorDirty) { customEditorDirty = false; renderCustomFieldsEditor(); }
  const cfError = $('wf-cf-error');
  if (cfError) {
    cfError.textContent = customValidation.error ? `✕ ${customValidation.error}，已停止自定义帧采样` : '';
    cfError.hidden = !customValidation.error;
  }
  for (const [id, path] of [['wf-cf-header', 'headerHex'], ['wf-cf-len', 'frameLength'], ['wf-cf-cs', 'checksum'], ['wf-cf-cs-skip', 'checksumSkip']]) {
    markField($(id), customValidation.field === path);
  }
  for (const [path, node] of customFieldNodes) markField(node, customValidation.field === path);
  const yError = $('wf-range-error');
  if (yError) {
    yError.textContent = rangeError ? `✕ ${rangeError}，继续使用上次有效范围 ${fmtCompact(yMinLock)}–${fmtCompact(yMaxLock)}` : '';
    yError.hidden = !rangeError || autoScale;
  }
  markField($('wf-ymin'), !!rangeError);
  markField($('wf-ymax'), !!rangeError);
  renderQuickSlots();
}

function renderQuickSlots() {
  const wrap = $('wf-quick-slots');
  if (!wrap) return;
  const slots = getActiveMultiSendQuickSlots();
  const locked = isLocked();
  if (!slots.length) {
    wrap.hidden = true;
    wrap.replaceChildren();
    return;
  }
  wrap.hidden = false;
  wrap.replaceChildren(...slots.map((s) => el('button', {
    type: 'button', class: 'small btn-plain wf-qbtn', disabled: locked,
    title: `${waveformSendTargetLabel()}\n${s.data}`,
    onclick: async () => {
      const note = $('wf-tx-note');
      const label = waveformSendTargetLabel();
      const epoch = S.projectEpoch;
      const instanceId = S.instanceId;
      const result = await sendMultiSlot(s.slot, s.page);
      if (note && epoch === S.projectEpoch && instanceId === S.instanceId) {
        note.textContent = `${result.ok ? '✓ 已提交快捷指令' : `✕ ${result.reason || '发送失败'}`} · ${label}`;
      }
    },
  }, s.name.trim() ? `${s.slot}·${s.name.trim()}` : `指令 ${s.slot}`)));
}

function renderCustomFieldsEditor() {
  const box = $('wf-cf-fields');
  if (!box) return;
  customFieldNodes.clear();
  const rows = customConfig.fields.map((f, idx) => {
    const nameIn = el('input', {
      type: 'text', class: 'wf-cf-name', value: f.name, maxlength: '32', placeholder: `CH${idx}`,
      'aria-label': `字段 ${idx + 1} 名称`, 'aria-describedby': 'wf-cf-error',
      oninput: () => { f.name = nameIn.value; applyCustomConfig(); },
    });
    const offIn = el('input', {
      type: 'number', class: 'short-number mono', value: String(f.offset), min: '0', max: '255', step: '1',
      'aria-label': `字段 ${idx + 1} 偏移`, 'aria-describedby': 'wf-cf-error',
      oninput: () => { f.offset = offIn.value; applyCustomConfig(); },
    });
    const typeSel = el('select', {
      class: 'compact-sel', 'aria-label': `字段 ${idx + 1} 类型`, 'aria-describedby': 'wf-cf-error',
      onchange: () => { f.type = typeSel.value; applyCustomConfig(); },
    }, ...Object.entries(CUSTOM_FIELD_TYPES).map(([k, spec]) => option(k, spec.label, k === f.type)));
    const scaleIn = el('input', {
      type: 'number', class: 'short-number mono', value: String(f.scale), step: 'any',
      'aria-label': `字段 ${idx + 1} 缩放系数`, 'aria-describedby': 'wf-cf-error',
      oninput: () => { f.scale = scaleIn.value; applyCustomConfig(); },
    });
    for (const [key, node] of [['name', nameIn], ['offset', offIn], ['type', typeSel], ['scale', scaleIn]]) {
      customFieldNodes.set(`fields.${idx}.${key}`, node);
    }
    const delBtn = el('button', {
      type: 'button', class: 'small btn-plain', 'aria-label': `移除字段 ${idx + 1}`,
      disabled: customConfig.fields.length <= 1,
      onclick: () => {
        if (customConfig.fields.length <= 1) return;
        customConfig.fields.splice(idx, 1);
        applyCustomConfig(true);
      },
    }, '×');
    return el('div', { class: 'wf-cf-row' },
      el('span', { class: 'hint mono', text: `#${idx}` }), nameIn,
      el('label', { class: 'fld-inline' }, '偏移', offIn), typeSel,
      el('label', { class: 'fld-inline' }, '缩放', scaleIn), delBtn);
  });
  box.replaceChildren(...rows);
}

function applyCustomConfig(rebuildEditor = false) {
  if ($('wf-cf-header')) customConfig.headerHex = $('wf-cf-header').value;
  if ($('wf-cf-len')) customConfig.frameLength = $('wf-cf-len').value;
  if ($('wf-cf-cs')) customConfig.checksum = $('wf-cf-cs').value;
  if ($('wf-cf-cs-skip')) customConfig.checksumSkip = $('wf-cf-cs-skip').value;
  customValidation = validateCustomFrameConfig(customConfig);
  const signature = JSON.stringify(customConfig);
  if (signature !== customSignature) {
    customSignature = signature;
    if (protocol === 'custom') clearWaveform();
  }
  if (rebuildEditor) customEditorDirty = true;
  renderToolbar();
  return customValidation;
}

// ============================================================================
// 7. 公共 API（含单测钩子）
// ============================================================================

export function ingestWaveformBytes(channelId, bytes, timestampMs = Date.now(), source = null) {
  ensureListeningContext();
  if (typeof channelId !== 'string' || !channelId || channelId !== effectiveChannelId()) return 0;
  if (source?.truncated) { discardSource(channelId, source); return 0; }
  if (!(bytes instanceof Uint8Array) || !bytes.length) return 0;
  const ch = channelById(channelId);
  if (ch?.type === 'tcpServer' && (typeof source?.peerId !== 'string' || !source.peerId)) return 0;
  if (ch?.type === 'udp' && (typeof source?.remoteAddress !== 'string' || !source.remoteAddress || !Number.isInteger(source?.remotePort) || source.remotePort < 0 || source.remotePort > 65535)) return 0;
  const rt = runtime(channelId);
  if (rt && rt.state !== 'running') { resetChannelParser(channelId); return 0; }
  if (protocol === 'custom' && !customValidation.ok) return 0;
  const frames = getSourceParser(channelId, source).feed(bytes);
  if (paused || !frames.length) return 0;
  // 若同一次数据事件解析出多帧，保持原始事件时间（不伪造设备采样时钟）
  for (const fr of frames) ring.push(fr.values, fr.names, timestampMs);
  scheduleDraw();
  return frames.length;
}

export function getWaveformSnapshot() {
  ensureListeningContext();
  const active = ring.activeChannels();
  const cStats = getCursorStats();
  return {
    protocol, paused, windowPoints, panOffset, autoScale,
    capacity: ring.capacity, decimals, xMode, cursorMode, tuneExpanded,
    cursors: cStats ? { seq1: cStats.seq1, seq2: cStats.seq2, dSeq: cStats.dSeq, dtMs: cStats.dtMs, freqHz: cStats.freqHz } : null,
    listenChannelId, effectiveChannelId: effectiveChannelId(), streamCount: parsers.size, resyncCount: resyncSources.size,
    customError: customValidation.error, rangeError, canvasError, yMinLock, yMaxLock,
    sampleCount: ring.count, totalSamples: ring.totalSamples, channelCount: active.length,
    channels: active.map((c) => {
      const b = transformBounds(c, ring.min[c], ring.max[c]);
      return {
        index: c, name: channelDisplayName(c), rawName: ring.names[c],
        color: channelColor(c), gain: channelPrefs[c].gain, offset: channelPrefs[c].offset,
        visible: ring.visible[c],
        latest: transformValue(c, ring.latest[c]),
        min: b.lo, max: b.hi,
      };
    }),
    csv: ring.toCsv(channelDisplayName, transformValue),
  };
}

export function setWaveformCapacity(nextCapacity) {
  const cap = Number(nextCapacity);
  if (!Number.isInteger(cap) || cap < 100 || cap > WF_MAX_CAPACITY) {
    toast(`缓冲区上限须为 100–${WF_MAX_CAPACITY} 的整数`);
    return false;
  }
  if (cap === ring.capacity) return true;
  const nextRing = new WaveformRing(cap);
  const keep = Math.min(ring.count, cap);
  const start = ring.count - keep;
  const active = ring.activeChannels();
  for (let i = 0; i < keep; i++) {
    const r = ring.ringIndex(start + i);
    const vals = new Array(WF_MAX_CHANNELS).fill(NaN);
    for (const c of active) vals[c] = ring.series[c][r];
    nextRing.push(vals, ring.names, ring.timestamps[r]);
  }
  for (let c = 0; c < WF_MAX_CHANNELS; c++) {
    nextRing.visible[c] = ring.visible[c];
    nextRing.names[c] = ring.names[c];
  }
  nextRing.totalSamples = ring.totalSamples;
  ring = nextRing;
  if (windowPoints > cap) windowPoints = cap;
  panOffset = Math.min(panOffset, Math.max(0, ring.count - windowPoints));
  renderToolbar();
  return true;
}

export function setWaveformDecimals(nextDec) {
  const d = Number(nextDec);
  if (!Number.isInteger(d) || d < 0 || d > 6) return false;
  decimals = d;
  renderToolbar();
  return true;
}

export function setWaveformXMode(nextMode) {
  if (nextMode !== 'time' && nextMode !== 'index') return false;
  xMode = nextMode;
  renderToolbar();
  return true;
}

export function setWaveformCursorMode(nextMode) {
  if (nextMode !== 'hover' && nextMode !== 'dual') return false;
  cursorMode = nextMode;
  if (cursorMode === 'dual') recenterDualCursors();
  renderToolbar();
  return true;
}

export function setWaveformCursors(seq1, seq2) {
  if (!Number.isFinite(seq1) || !Number.isFinite(seq2)) return false;
  cursorSeq1 = Math.round(seq1);
  cursorSeq2 = Math.round(seq2);
  cursorPinnedExplicit = true;
  scheduleDraw();
  return true;
}

export function setWaveformChannelPref(channelIndex, patch = {}) {
  if (!Number.isInteger(channelIndex) || channelIndex < 0 || channelIndex >= WF_MAX_CHANNELS) return false;
  const p = channelPrefs[channelIndex];
  if (typeof patch.customName === 'string') p.customName = patch.customName.trim().slice(0, 32);
  if (typeof patch.color === 'string' && HEX_COLOR_RE.test(patch.color)) p.color = patch.color;
  if (patch.gain !== undefined && Number.isFinite(Number(patch.gain))) p.gain = Number(patch.gain);
  if (patch.offset !== undefined && Number.isFinite(Number(patch.offset))) p.offset = Number(patch.offset);
  if (typeof patch.expanded === 'boolean') p.expanded = patch.expanded;
  if (typeof patch.visible === 'boolean') ring.visible[channelIndex] = patch.visible;
  scheduleDraw();
  return true;
}

export function resetWaveformChannelPrefs() {
  channelPrefs = makeDefaultChannelPrefs();
  decimals = 4;
  for (let c = 0; c < WF_MAX_CHANNELS; c++) ring.visible[c] = true;
  legendBuiltMask = '';
  renderToolbar();
  toast('已重置所有通道名称、配色、增益偏置与小数位');
  return true;
}

export function setWaveformProtocol(nextProto, customCfg = null) {
  if (!['firewater', 'justfloat', 'custom'].includes(nextProto)) { toast('未知的波形协议'); return false; }
  if (customCfg !== null) {
    const checked = validateCustomFrameConfig(customCfg);
    if (!checked.ok) {
      customValidation = checked;
      if (protocol === 'custom') clearWaveform();
      renderToolbar();
      toast(checked.error);
      return false;
    }
    customConfig = checked.config;
    customValidation = checked;
    customSignature = JSON.stringify(customConfig);
    for (const [id, key] of [['wf-cf-header', 'headerHex'], ['wf-cf-len', 'frameLength'], ['wf-cf-cs', 'checksum'], ['wf-cf-cs-skip', 'checksumSkip']]) {
      if ($(id)) $(id).value = String(customConfig[key]);
    }
  } else customValidation = validateCustomFrameConfig(customConfig);
  protocol = nextProto;
  clearWaveform();
  customEditorDirty = true;
  renderToolbar();
  return true;
}

export function setWaveformListenChannel(channelId = '') {
  if (typeof channelId !== 'string' || (channelId && !channelById(channelId))) { toast('监听通道不存在'); return false; }
  if (listenChannelId !== channelId) { listenChannelId = channelId; clearWaveform(); }
  renderToolbar();
  return true;
}

export function setWaveformPaused(next) {
  if (typeof next !== 'boolean') return false;
  if (paused !== next) {
    for (const entry of parsers.values()) entry.parser.discardPartial();
    paused = next;
  }
  renderToolbar();
  return true;
}

export function clearWaveform() {
  ring.clear();
  panOffset = 0;
  crosshair = null;
  cursorSeq1 = null;
  cursorSeq2 = null;
  cursorPinnedExplicit = false;
  legendBuiltMask = '';
  observedListenChannelId = effectiveChannelId();
  resetAllParsers();
  scheduleDraw();
}

export function exportWaveformCsv() {
  const csv = ring.toCsv(channelDisplayName, transformValue);
  if (!csv) {
    toast('当前没有可导出的波形数据');
    return '';
  }
  const ok = downloadTextFile('linkscope-waveform.csv', csv);
  if (ok) toast(`已导出 ${ring.count} 点波形 CSV`);
  return csv;
}

async function sendQuickTune() {
  const enc = $('wf-tx-enc')?.value === 'text' ? 'text' : 'hex';
  const raw = $('wf-tx-data')?.value || '';
  const fOpts = currentFrameOptions();
  const built = buildFramePayload(raw, {
    encoding: enc,
    newline: fOpts.newline,
    checksum: fOpts.checksum,
    checksumSkip: fOpts.checksumSkip,
  });
  const note = $('wf-tx-note');
  if (built.error) {
    if (note) note.textContent = `✕ ${built.error}`;
    return;
  }
  if (!built.bytes.length) {
    if (note) note.textContent = '数据为空';
    return;
  }
  const target = captureSendTarget();
  const label = waveformSendTargetLabel(target);
  const epoch = S.projectEpoch;
  const instanceId = S.instanceId;
  const r = await dispatchRawSend(target.channelId, built.bytes, { peerId: target.peerId, wait: true });
  if (note && epoch === S.projectEpoch && instanceId === S.instanceId) {
    note.textContent = `${r.ok ? `✓ 本地已写 ${built.bytes.length} B` : `✕ ${r.reason || '发送失败'}`} · ${label}`;
  }
}

// ============================================================================
// 8. 交互绑定：画布分区命中（右侧 Y 轴 / 底部 X 轴 / 双竖线 / 绘图区）与时间轴滑块
// ============================================================================

function hitTestCanvas(x, y) {
  const { padL, padT, plotW, plotH } = lastLayout;
  if (x >= padL + plotW && y >= padT && y <= padT + plotH) return 'yAxis';
  if (x >= padL && x <= padL + plotW && y > padT + plotH) return 'xAxis';
  if (x >= padL && x <= padL + plotW && y >= padT && y <= padT + plotH) {
    if (cursorMode === 'dual' && ring.count > 0) {
      const { start, span } = visibleSlice();
      const cStats = getCursorStats();
      if (cStats) {
        const xStep = plotW / span;
        const cx1 = padL + (cStats.idx1 - start) * xStep;
        const cx2 = padL + (cStats.idx2 - start) * xStep;
        const d1 = Math.abs(x - cx1);
        const d2 = Math.abs(x - cx2);
        if (d1 <= 9 || d2 <= 9) return d1 <= d2 ? 'cursor1' : 'cursor2';
      }
    }
    return 'plot';
  }
  return 'none';
}

function updateCanvasCursorClass(canvas) {
  if (!canvas) return;
  const mode = dragging ? dragging.kind : hoverZone;
  canvas.classList.toggle('dragging', !!dragging && (mode === 'plot' || mode === 'xAxis'));
  canvas.classList.toggle('cursor-ns', mode === 'yAxis');
  canvas.classList.toggle('cursor-ew', mode === 'xAxis');
  canvas.classList.toggle('cursor-col', mode === 'cursor1' || mode === 'cursor2');
}

function zoomXAt(factor, ratioX) {
  const prevWin = Math.max(20, Math.min(ring.capacity, Math.round(windowPoints)));
  const nextWin = Math.max(20, Math.min(ring.capacity, Math.round(prevWin * factor)));
  if (nextWin === prevWin) return;
  if (panOffset > 0 && ring.count > 0) {
    const r = Math.max(0, Math.min(1, ratioX));
    const anchorOffsetFromRight = panOffset + (1 - r) * prevWin;
    const maxPan = Math.max(0, ring.count - nextWin);
    panOffset = Math.max(0, Math.min(maxPan, anchorOffsetFromRight - (1 - r) * nextWin));
  }
  windowPoints = nextWin;
  syncWindowSelect();
  scheduleDraw();
}

function bindScrubBar() {
  const track = $('wf-scrub-track');
  const thumb = $('wf-scrub-thumb');
  const leftHandle = $('wf-scrub-l');
  const rightHandle = $('wf-scrub-r');
  if (!track || !thumb) return;

  const startScrub = (kind, e) => {
    if (e.button !== 0 || ring.count === 0) return;
    e.preventDefault();
    e.stopPropagation();
    const { start, end, win } = visibleSlice();
    scrubDrag = {
      kind,
      startX: e.clientX,
      trackRect: track.getBoundingClientRect(),
      initStart: start,
      initEnd: end,
      initWin: win,
      initPan: panOffset,
    };
  };

  thumb.addEventListener('mousedown', (e) => startScrub('move', e));
  leftHandle?.addEventListener('mousedown', (e) => startScrub('resizeL', e));
  rightHandle?.addEventListener('mousedown', (e) => startScrub('resizeR', e));

  track.addEventListener('mousedown', (e) => {
    if (e.button !== 0 || e.target !== track || ring.count === 0) return;
    const rect = track.getBoundingClientRect();
    const ratio = Math.max(0, Math.min(1, (e.clientX - rect.left) / Math.max(1, rect.width)));
    const targetCenter = ratio * ring.count;
    const { win, maxPan } = visibleSlice();
    const desiredEnd = Math.max(win, Math.min(ring.count, targetCenter + win / 2));
    panOffset = Math.max(0, Math.min(maxPan, ring.count - desiredEnd));
    scheduleDraw();
  });

  track.addEventListener('wheel', (e) => {
    e.preventDefault();
    const factor = e.deltaY > 0 ? 1.25 : 0.8;
    zoomXAt(factor, 0.5);
  }, { passive: false });

  if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
    window.addEventListener('mousemove', (e) => {
      if (!scrubDrag || ring.count === 0) return;
      const w = Math.max(20, scrubDrag.trackRect.width);
      const dxSamples = ((e.clientX - scrubDrag.startX) / w) * ring.count;
      if (scrubDrag.kind === 'move') {
        const maxPan = Math.max(0, ring.count - scrubDrag.initWin);
        panOffset = Math.max(0, Math.min(maxPan, scrubDrag.initPan - dxSamples));
      } else if (scrubDrag.kind === 'resizeL') {
        const nextStart = Math.max(0, Math.min(scrubDrag.initEnd - 20, scrubDrag.initStart + dxSamples));
        windowPoints = Math.max(20, Math.min(ring.capacity, Math.round(scrubDrag.initEnd - nextStart)));
        syncWindowSelect();
      } else if (scrubDrag.kind === 'resizeR') {
        const nextEnd = Math.max(scrubDrag.initStart + 20, Math.min(ring.count, scrubDrag.initEnd + dxSamples));
        windowPoints = Math.max(20, Math.min(ring.capacity, Math.round(nextEnd - scrubDrag.initStart)));
        panOffset = Math.max(0, ring.count - nextEnd);
        syncWindowSelect();
      }
      scheduleDraw();
    });
    window.addEventListener('mouseup', () => { scrubDrag = null; });
  }
}

export function initWaveform() {
  if (initialized) return;
  initialized = true;
  for (const [id, value] of [['wf-cf-header', customConfig.headerHex], ['wf-cf-len', customConfig.frameLength], ['wf-cf-cs-skip', customConfig.checksumSkip], ['wf-ymin', yMinLock], ['wf-ymax', yMaxLock]]) {
    if ($(id) && !$(id).value) $(id).value = String(value);
  }
  $('wf-channel')?.addEventListener('change', (e) => setWaveformListenChannel(e.target.value));
  $('wf-proto')?.addEventListener('change', (e) => setWaveformProtocol(e.target.value));
  $('wf-capacity')?.addEventListener('change', (e) => setWaveformCapacity(e.target.value));
  $('wf-xmode')?.addEventListener('change', (e) => setWaveformXMode(e.target.value));
  $('wf-window')?.addEventListener('change', (e) => {
    const v = configNumber(e.target.value);
    if (!Number.isInteger(v) || v < 20 || v > ring.capacity) {
      markField(e.target, true);
      toast(`波形窗口点数须为 20–${ring.capacity} 的整数`);
      return;
    }
    markField(e.target, false);
    windowPoints = v;
    scheduleDraw();
  });

  const applyRange = () => {
    const checked = validateWaveformRange($('wf-ymin')?.value ?? yMinLock, $('wf-ymax')?.value ?? yMaxLock);
    rangeError = checked.error || '';
    if (checked.ok) { yMinLock = checked.yMin; yMaxLock = checked.yMax; }
    renderToolbar();
  };
  $('wf-autoscale')?.addEventListener('change', (e) => {
    autoScale = !!e.target.checked;
    if (!autoScale) applyRange();
    renderToolbar();
  });
  $('wf-ymin')?.addEventListener('input', applyRange);
  $('wf-ymax')?.addEventListener('input', applyRange);
  $('wf-auto-btn')?.addEventListener('click', () => setWaveformAutoFit());
  $('wf-cursor-btn')?.addEventListener('click', () => setWaveformCursorMode(cursorMode === 'dual' ? 'hover' : 'dual'));
  $('wf-cursor-center')?.addEventListener('click', recenterDualCursors);
  $('wf-cursor-close')?.addEventListener('click', () => setWaveformCursorMode('hover'));
  $('wf-dec-minus')?.addEventListener('click', () => setWaveformDecimals(Math.max(0, decimals - 1)));
  $('wf-dec-plus')?.addEventListener('click', () => setWaveformDecimals(Math.min(6, decimals + 1)));
  $('wf-reset-ch')?.addEventListener('click', resetWaveformChannelPrefs);
  $('wf-pause')?.addEventListener('click', () => setWaveformPaused(!paused));
  $('wf-clear')?.addEventListener('click', () => { clearWaveform(); toast('已清空波形'); });
  $('wf-scrub-clear')?.addEventListener('click', () => { clearWaveform(); toast('已清空波形'); });
  $('wf-export')?.addEventListener('click', exportWaveformCsv);
  $('wf-tune-toggle')?.addEventListener('click', () => {
    tuneExpanded = !tuneExpanded;
    renderToolbar();
  });

  for (const id of ['wf-cf-header', 'wf-cf-len', 'wf-cf-cs', 'wf-cf-cs-skip']) {
    $(id)?.addEventListener('input', () => applyCustomConfig());
    $(id)?.addEventListener('change', () => applyCustomConfig());
  }
  $('wf-cf-add')?.addEventListener('click', () => {
    if (customConfig.fields.length >= 8) { toast('自定义帧最多提取 8 个字段'); return; }
    if (!customValidation.ok) { toast('请先修正自定义帧配置后再添加字段'); return; }
    const fields = customValidation.config.fields;
    const last = fields[fields.length - 1];
    const nextOff = last.offset + CUSTOM_FIELD_TYPES[last.type].size;
    if (nextOff >= customValidation.config.frameLength) { toast('新字段超出整帧长度，请先增大整帧长度'); return; }
    customConfig.fields.push({ name: `F${fields.length}`, offset: nextOff, type: 'uint8', scale: 1 });
    applyCustomConfig(true);
  });

  $('wf-tx-enc')?.addEventListener('change', syncTuneEncodingUi);
  $('wf-tx-nl')?.addEventListener('change', (e) => {
    const termNl = $('send-newline');
    if (termNl) {
      termNl.value = e.target.value;
      termNl.dispatchEvent(new Event('change'));
    }
  });
  $('send-newline')?.addEventListener('change', syncTuneEncodingUi);
  $('wf-tx-send')?.addEventListener('click', sendQuickTune);
  $('wf-tx-data')?.addEventListener('keydown', (e) => {
    if (e.key === 'Enter') { e.preventDefault(); return sendQuickTune(); }
  });

  bindScrubBar();

  // Canvas 交互：右侧 Y 轴独立缩放/平移、X 轴缩放/平移、双竖线拖拽、双击一键 Auto
  const canvas = $('wf-canvas');
  if (canvas) {
    canvas.addEventListener('wheel', (e) => {
      e.preventDefault();
      const rect = canvas.getBoundingClientRect();
      const mx = e.clientX - rect.left;
      const my = e.clientY - rect.top;
      const zone = hitTestCanvas(mx, my);
      const factor = e.deltaY > 0 ? 1.25 : 0.8;
      if (zone === 'yAxis' || e.ctrlKey || e.shiftKey) {
        const yRatio = 1 - Math.max(0, Math.min(1, (my - lastLayout.padT) / Math.max(1, lastLayout.plotH)));
        zoomWaveformY(factor, yRatio);
      } else {
        const xRatio = (mx - lastLayout.padL) / Math.max(1, lastLayout.plotW);
        zoomXAt(factor, xRatio);
      }
    }, { passive: false });

    canvas.addEventListener('mousedown', (e) => {
      if (e.button !== 0) return;
      const rect = canvas.getBoundingClientRect();
      const mx = e.clientX - rect.left;
      const my = e.clientY - rect.top;
      const zone = hitTestCanvas(mx, my);
      if (zone === 'none') return;
      dragging = {
        kind: zone,
        startX: e.clientX,
        startY: e.clientY,
        lastY: e.clientY,
        startPan: panOffset,
        panYEnabled: zone === 'yAxis' || !autoScale || !!e.shiftKey,
      };
      updateCanvasCursorClass(canvas);
    });

    const handleDragMove = (e) => {
      if (!dragging) return;
      const rect = canvas.getBoundingClientRect();
      const mx = e.clientX - rect.left;
      const { start, span, maxPan } = visibleSlice();
      if (dragging.kind === 'cursor1' || dragging.kind === 'cursor2') {
        const ratio = Math.max(0, Math.min(1, (mx - lastLayout.padL) / Math.max(1, lastLayout.plotW)));
        const k = Math.max(0, Math.min(ring.count - 1, start + Math.round(ratio * span)));
        const seq = ring.oldestSeq() + k;
        if (dragging.kind === 'cursor1') { cursorSeq1 = seq; cursorRatio1 = ratio; }
        else { cursorSeq2 = seq; cursorRatio2 = ratio; }
        cursorPinnedExplicit = paused || panOffset > 0;
      } else if (dragging.kind === 'yAxis') {
        const dy = e.clientY - dragging.lastY;
        dragging.lastY = e.clientY;
        panWaveformY(dy / Math.max(40, lastLayout.plotH));
      } else {
        const dx = e.clientX - dragging.startX;
        const deltaSamples = (dx / Math.max(80, lastLayout.plotW)) * windowPoints;
        panOffset = Math.max(0, Math.min(maxPan, dragging.startPan + deltaSamples));
        if (dragging.panYEnabled && dragging.kind === 'plot') {
          const dy = e.clientY - dragging.lastY;
          dragging.lastY = e.clientY;
          if (Math.abs(dy) >= 1) panWaveformY(dy / Math.max(40, lastLayout.plotH));
        }
      }
      scheduleDraw();
    };
    const endDrag = () => {
      if (!dragging) return;
      dragging = null;
      updateCanvasCursorClass(canvas);
      scheduleDraw();
    };
    if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
      window.addEventListener('mousemove', handleDragMove);
      window.addEventListener('mouseup', endDrag);
      window.addEventListener('resize', scheduleDraw);
    }

    canvas.addEventListener('mousemove', (e) => {
      const rect = canvas.getBoundingClientRect();
      const mx = e.clientX - rect.left;
      const my = e.clientY - rect.top;
      crosshair = { x: mx, y: my };
      const prevZone = hoverZone;
      hoverZone = hitTestCanvas(mx, my);
      if (hoverZone !== prevZone) updateCanvasCursorClass(canvas);
      if (dragging && (typeof window === 'undefined' || typeof window.addEventListener !== 'function')) {
        handleDragMove(e);
      }
      scheduleDraw();
    });

    canvas.addEventListener('mouseleave', () => {
      crosshair = null;
      hoverZone = 'none';
      updateCanvasCursorClass(canvas);
      scheduleDraw();
    });

    canvas.addEventListener('dblclick', (e) => {
      const rect = canvas.getBoundingClientRect();
      const zone = hitTestCanvas(e.clientX - rect.left, e.clientY - rect.top);
      if (zone === 'yAxis') {
        autoScale = true;
        rangeError = '';
        syncManualYInputs();
        renderToolbar();
      } else {
        setWaveformAutoFit();
      }
    });

    if (typeof ResizeObserver === 'function') {
      new ResizeObserver(() => scheduleDraw()).observe(canvas);
    }
  }

  on('data', (ev) => {
    if (!ev || ev.direction !== 'rx' || typeof ev.data !== 'string' || ev.channelId !== effectiveChannelId()) return;
    let bytes;
    try { bytes = b64ToBytes(ev.data); }
    catch { discardSource(ev.channelId, ev); return; }
    let tsMs = Date.now();
    if (typeof ev.timestampUs === 'string' && /^\d{1,20}$/.test(ev.timestampUs)) {
      const value = Number(BigInt(ev.timestampUs) / 1000n);
      if (value <= 8640000000000000) tsMs = value;
    }
    ingestWaveformBytes(ev.channelId, bytes, tsMs, ev);
  });
  on('gap', () => resetAllParsers(true));
  on('peer', (ev) => {
    if (ev?.type === 'peer.disconnected') resetChannelParser(ev.channelId, ev.peerId);
    renderToolbar();
  });
  on('runtime', (chId) => {
    const rt = runtime(chId);
    if (!rt || rt.state !== 'running') resetChannelParser(chId);
    else if (channelById(chId)?.type === 'tcpServer') {
      for (const map of [parsers, resyncSources]) {
        for (const entry of map.values()) {
          if (entry.channelId === chId && entry.peerId && !rt.peers?.some((p) => p.peerId === entry.peerId)) resetChannelParser(chId, entry.peerId);
        }
      }
    }
    renderToolbar();
  });
  on('selection', renderToolbar);
  on('channelActivate', () => {
    if (listenChannelId) listenChannelId = '';
    renderToolbar();
  });
  on('project', (ev) => {
    if (ev?.cause === 'load' || observedInstanceId !== S.instanceId || observedProjectEpoch !== S.projectEpoch) {
      clearWaveform();
      channelPrefs = makeDefaultChannelPrefs();
      if ($('wf-tx-note')) $('wf-tx-note').textContent = '';
    } else if (ev?.cause === 'snapshot') resetAllParsers(true);
    observedInstanceId = S.instanceId;
    observedProjectEpoch = S.projectEpoch;
    for (const map of [parsers, resyncSources]) {
      for (const entry of map.values()) {
        const ch = channelById(entry.channelId);
        const rt = runtime(entry.channelId);
        if (!ch || rt?.state !== 'running') resetChannelParser(entry.channelId);
        else if (ch.type === 'tcpServer' && entry.peerId && !rt.peers?.some((p) => p.peerId === entry.peerId)) resetChannelParser(entry.channelId, entry.peerId);
      }
    }
    renderToolbar();
  });
  on('multiSendSlots', renderToolbar);
  on('viewChanged', (v) => { if (v === 'waveform') renderToolbar(); });
  on('themeChanged', scheduleDraw);
  on('sync', (next) => { if (next !== 'ready') resetAllParsers(true); renderToolbar(); });
  document.addEventListener('visibilitychange', () => { if (!document.hidden && isWaveformVisible()) scheduleDraw(); });

  renderToolbar();
}
