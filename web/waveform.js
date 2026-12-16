// waveform.js: VOFA+ 风格实时波形示波器引擎（FireWater / JustFloat / CustomFrame 流式解析、
// 可配置 5000–100000 点环形缓冲、像素列 Min-Max 降采样、右侧 Y 轴独立缩放/平移、
// 时间轴回放滑块、可锁定双竖线测量游标、右侧通道参数面板、CSV 导出与可折叠快捷调参）。
import { $, el, svgEl, option, eventBytes, parseHex, fmtTime, toast, downloadTextFile } from './util.js';
import { S, on, channels, channelById, runtime, isLocked } from './state.js';
import { selectedPeer } from './channels.js';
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
    this._scratch = new Float64Array(WF_MAX_CHANNELS);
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
  _parseAsciiCsvLine(buf, len) {
    let end = len;
    while (end > 0 && (buf[end - 1] === 0x0d || buf[end - 1] === 0x20 || buf[end - 1] === 0x09)) end--;
    let pos = 0;
    while (pos < end && (buf[pos] === 0x20 || buf[pos] === 0x09)) pos++;
    if (pos >= end) return -1;
    // Only take the fast ASCII path if the entire line is plain numeric CSV (no ':' / '=' / UTF-8).
    for (let i = pos; i < end; i++) {
      const c = buf[i];
      if (!((c >= 48 && c <= 57) || c === 44 || c === 46 || c === 45 || c === 43 || c === 101 || c === 69 || c === 32 || c === 9)) {
        return -2; // contains aliases/prefix/UTF-8 -> fall back to full parser
      }
    }
    let ch = 0;
    let tokStart = pos;
    const out = this._scratch;
    for (let i = pos; i <= end; i++) {
      if (i < end && buf[i] !== 44) continue;
      let a = tokStart;
      let b = i;
      while (a < b && (buf[a] === 32 || buf[a] === 9)) a++;
      while (b > a && (buf[b - 1] === 32 || buf[b - 1] === 9)) b--;
      if (a === b) {
        // Trailing comma allowed when there is already at least 1 value and it's the final token.
        if (i === end && ch > 0) break;
        return -1;
      }
      if (ch >= WF_MAX_CHANNELS) return -1;
      let s = '';
      for (let k = a; k < b; k++) s += String.fromCharCode(buf[k]);
      if (!FLOAT_RE.test(s)) return -1;
      const v = Number(s);
      if (!Number.isFinite(v)) return -1;
      out[ch++] = v;
      tokStart = i + 1;
    }
    return ch > 0 ? ch : -1;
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
        const fastN = this._parseAsciiCsvLine(this._line, this.length);
        if (fastN > 0) {
          const values = new Array(fastN);
          for (let c = 0; c < fastN; c++) values[c] = this._scratch[c];
          out.push({ values, names: null });
        } else if (fastN === -2) {
          const parsed = parseFireWaterLine(this.decoder.decode(this._line.subarray(0, this.length)));
          if (parsed) out.push(parsed);
        }
      }
      this.length = 0;
      this.droppingLine = false;
      start = nl + 1;
    }
    return out;
  }
  feedRing(bytes, targetRing, timestampMs, emitSamples = true) {
    if (!bytes || !bytes.length) return 0;
    let count = 0;
    let start = 0;
    const len = bytes.length;
    while (start < len) {
      const nl = bytes.indexOf(0x0a, start);
      const end = nl < 0 ? len : nl;
      const size = end - start;
      if (nl >= 0 && this.length === 0 && !this.droppingLine) {
        // Zero-copy line directly inside input bytes
        if (emitSamples && size <= FIREWATER_MAX_BUF) {
          const slice = bytes.subarray(start, end);
          const fastN = this._parseAsciiCsvLine(slice, size);
          if (fastN > 0) {
            if (targetRing.pushFixed(this._scratch, fastN, null, timestampMs)) count++;
          } else if (fastN === -2) {
            const parsed = parseFireWaterLine(this.decoder.decode(slice));
            if (parsed && targetRing.push(parsed.values, parsed.names, timestampMs)) count++;
          }
        }
        start = nl + 1;
        continue;
      }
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
      if (!this.droppingLine && emitSamples) {
        const fastN = this._parseAsciiCsvLine(this._line, this.length);
        if (fastN > 0) {
          if (targetRing.pushFixed(this._scratch, fastN, null, timestampMs)) count++;
        } else if (fastN === -2) {
          const parsed = parseFireWaterLine(this.decoder.decode(this._line.subarray(0, this.length)));
          if (parsed && targetRing.push(parsed.values, parsed.names, timestampMs)) count++;
        }
      }
      this.length = 0;
      this.droppingLine = false;
      start = nl + 1;
    }
    return count;
  }
}

export class JustFloatParser {
  constructor() {
    this._frame = new Uint8Array(JUSTFLOAT_MAX_FRAME);
    this._view = new DataView(this._frame.buffer);
    this._scratch = new Float64Array(WF_MAX_CHANNELS);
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
    const len = bytes.length;
    let i = 0;
    // Drain any partial frame / resync boundary byte-by-byte until cleanly aligned.
    while (i < len && (this.length > 0 || this.droppingFrame || this.tailSeen > 0)) {
      const b = bytes[i++];
      this.tailWord = ((this.tailWord << 8) | b) >>> 0;
      if (this.tailSeen < 4) this.tailSeen++;
      if (!this.droppingFrame) {
        if (this.length < JUSTFLOAT_MAX_FRAME) this._frame[this.length++] = b;
        else { this.length = 0; this.droppingFrame = true; }
      }
      if (this.tailSeen === 4 && this.tailWord === JUSTFLOAT_TAIL_WORD) {
        const frameLength = this.length - 4;
        if (!this.droppingFrame && frameLength >= 4 && (frameLength & 3) === 0) {
          const chCount = frameLength >> 2;
          const values = new Array(chCount);
          let valid = true;
          for (let c = 0; c < chCount; c++) {
            const v = this._view.getFloat32(c << 2, true);
            if (!Number.isFinite(v)) { valid = false; break; }
            values[c] = v;
          }
          if (valid) out.push({ values, names: null });
        }
        this.reset();
        break;
      }
    }
    if (i >= len) return out;
    // SIMD-accelerated indexOf(0x7f) bulk scan for aligned frames inside bytes.
    let dv = null;
    let frameStart = i;
    while (i < len) {
      const p = bytes.indexOf(0x7f, i);
      if (p < 0) {
        const rem = len - frameStart;
        if (rem > JUSTFLOAT_MAX_FRAME) {
          this.length = 0;
          this.droppingFrame = true;
        } else if (rem > 0) {
          this._frame.set(bytes.subarray(frameStart, len), 0);
          this.length = rem;
        }
        const tailStart = Math.max(frameStart, len - 4);
        let tw = 0;
        for (let t = tailStart; t < len; t++) tw = ((tw << 8) | bytes[t]) >>> 0;
        this.tailWord = tw;
        this.tailSeen = len - tailStart;
        return out;
      }
      if (p >= frameStart + 3 && bytes[p - 1] === 0x80 && bytes[p - 2] === 0x00 && bytes[p - 3] === 0x00) {
        const frameLength = (p - 3) - frameStart;
        if (frameLength >= 4 && frameLength <= WF_MAX_CHANNELS * 4 && (frameLength & 3) === 0) {
          if (!dv) dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
          const chCount = frameLength >> 2;
          const values = new Array(chCount);
          let valid = true;
          for (let c = 0; c < chCount; c++) {
            const v = dv.getFloat32(frameStart + (c << 2), true);
            if (!Number.isFinite(v)) { valid = false; break; }
            values[c] = v;
          }
          if (valid) out.push({ values, names: null });
        }
        frameStart = p + 1;
        i = p + 1;
      } else {
        i = p + 1;
      }
    }
    return out;
  }
  feedRing(bytes, targetRing, timestampMs, emitSamples = true) {
    if (!bytes || !bytes.length) return 0;
    const len = bytes.length;
    const scratch = this._scratch;
    let count = 0;
    let i = 0;
    while (i < len && (this.length > 0 || this.droppingFrame || this.tailSeen > 0)) {
      const b = bytes[i++];
      this.tailWord = ((this.tailWord << 8) | b) >>> 0;
      if (this.tailSeen < 4) this.tailSeen++;
      if (!this.droppingFrame) {
        if (this.length < JUSTFLOAT_MAX_FRAME) this._frame[this.length++] = b;
        else { this.length = 0; this.droppingFrame = true; }
      }
      if (this.tailSeen === 4 && this.tailWord === JUSTFLOAT_TAIL_WORD) {
        const frameLength = this.length - 4;
        if (emitSamples && !this.droppingFrame && frameLength >= 4 && (frameLength & 3) === 0) {
          const chCount = frameLength >> 2;
          let valid = true;
          for (let c = 0; c < chCount; c++) {
            const v = this._view.getFloat32(c << 2, true);
            if (!Number.isFinite(v)) { valid = false; break; }
            scratch[c] = v;
          }
          if (valid && targetRing.pushFixed(scratch, chCount, null, timestampMs)) count++;
        }
        this.reset();
        break;
      }
    }
    if (i >= len) return count;
    let dv = null;
    let frameStart = i;
    while (i < len) {
      const p = bytes.indexOf(0x7f, i);
      if (p < 0) {
        const rem = len - frameStart;
        if (rem > JUSTFLOAT_MAX_FRAME) {
          this.length = 0;
          this.droppingFrame = true;
        } else if (rem > 0) {
          this._frame.set(bytes.subarray(frameStart, len), 0);
          this.length = rem;
        }
        const tailStart = Math.max(frameStart, len - 4);
        let tw = 0;
        for (let t = tailStart; t < len; t++) tw = ((tw << 8) | bytes[t]) >>> 0;
        this.tailWord = tw;
        this.tailSeen = len - tailStart;
        return count;
      }
      if (p >= frameStart + 3 && bytes[p - 1] === 0x80 && bytes[p - 2] === 0x00 && bytes[p - 3] === 0x00) {
        const frameLength = (p - 3) - frameStart;
        if (emitSamples && frameLength >= 4 && frameLength <= WF_MAX_CHANNELS * 4 && (frameLength & 3) === 0) {
          if (!dv) dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
          const chCount = frameLength >> 2;
          let valid = true;
          for (let c = 0; c < chCount; c++) {
            const v = dv.getFloat32(frameStart + (c << 2), true);
            if (!Number.isFinite(v)) { valid = false; break; }
            scratch[c] = v;
          }
          if (valid && targetRing.pushFixed(scratch, chCount, null, timestampMs)) count++;
        }
        frameStart = p + 1;
        i = p + 1;
      } else {
        i = p + 1;
      }
    }
    return count;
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
  constructor(config = defaultCustomFrameConfig()) {
    this._scratch = new Float64Array(8);
    this.setConfig(config);
  }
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
    this._compiled = this.fields.map((f) => ({
      read: CUSTOM_FIELD_TYPES[f.type].read, offset: f.offset, scale: f.scale, name: f.name,
    }));
    this._fieldNames = this.fields.map((f) => f.name);
    this._csLen = this.checksum ? (this.checksum === 'sum8' || this.checksum === 'xor8' ? 1 : 2) : 0;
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
  _decodeToScratch() {
    const csLen = this._csLen;
    if (csLen) {
      const res = computeChecksum(this._frame.subarray(0, this.frameLength - csLen), this.checksum, this.checksumSkip);
      if (res.error) return false;
      const base = this.frameLength - csLen;
      for (let i = 0; i < csLen; i++) if (res.suffix[i] !== this._frame[base + i]) return false;
    }
    const compiled = this._compiled;
    const scratch = this._scratch;
    for (let i = 0; i < compiled.length; i++) {
      const f = compiled[i];
      const v = f.read(this._view, f.offset) * f.scale;
      if (!Number.isFinite(v)) return false;
      scratch[i] = v;
    }
    return true;
  }
  _decodeFrame(out) {
    if (!this._decodeToScratch()) return false;
    const n = this._compiled.length;
    const values = new Array(n);
    const names = new Array(n);
    for (let i = 0; i < n; i++) {
      values[i] = this._scratch[i];
      names[i] = this._fieldNames[i];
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
  _consumeRing(b, targetRing, timestampMs, emitSamples) {
    if (this.length) {
      this._frame[this.length++] = b;
    } else {
      while (this.headerMatch && b !== this.header[this.headerMatch]) this.headerMatch = this._prefix[this.headerMatch - 1];
      if (b === this.header[this.headerMatch]) this.headerMatch++;
      if (this.headerMatch !== this.header.length) return 0;
      this._frame.set(this.header);
      this.length = this.header.length;
      this.headerMatch = 0;
    }
    if (this.length < this.frameLength) return 0;
    if (this._decodeToScratch()) {
      this.reset();
      if (emitSamples && targetRing.pushFixed(this._scratch, this._compiled.length, this._fieldNames, timestampMs)) return 1;
      return 0;
    }
    this._replay.set(this._frame);
    this.reset();
    let count = 0;
    for (let i = 1; i < this.frameLength; i++) count += this._consumeRing(this._replay[i], targetRing, timestampMs, emitSamples);
    return count;
  }
  feed(bytes) {
    const out = [];
    if (!bytes || !bytes.length || this.configError) return out;
    for (let i = 0; i < bytes.length; i++) this._consume(bytes[i], out);
    return out;
  }
  feedRing(bytes, targetRing, timestampMs, emitSamples = true) {
    if (!bytes || !bytes.length || this.configError) return 0;
    let count = 0;
    for (let i = 0; i < bytes.length; i++) count += this._consumeRing(bytes[i], targetRing, timestampMs, emitSamples);
    return count;
  }
}

// ============================================================================
// 2. 固定容量 Float64Array 环形缓冲区（默认 50000 点、上限 100000 点，O(1) 写入 +
//    两级无损 Min-Max 块级金字塔：L1=16 点 / L2=256 点，O(1) 增量标脏，渲染零失真）
// ============================================================================

const BLK1_SHIFT = 3;                  // 8 samples per L1 block (cuts unaligned head/tail scans in half)
const BLK1_SIZE = 1 << BLK1_SHIFT;
const BLK1_MASK = BLK1_SIZE - 1;
const BLK2_SHIFT = 7;                  // 128 samples (16 L1 blocks) per L2 superblock
const BLK2_SIZE = 1 << BLK2_SHIFT;
const BLK2_MASK = BLK2_SIZE - 1;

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
    this._maxActiveCh = 0;

    this._nBlk1 = (capacity + BLK1_MASK) >>> BLK1_SHIFT;
    this._nBlk2 = (capacity + BLK2_MASK) >>> BLK2_SHIFT;
    this._b1Min = Array.from({ length: WF_MAX_CHANNELS }, () => new Float64Array(this._nBlk1).fill(Infinity));
    this._b1Max = Array.from({ length: WF_MAX_CHANNELS }, () => new Float64Array(this._nBlk1).fill(-Infinity));
    this._b1Flags = Array.from({ length: WF_MAX_CHANNELS }, () => new Uint8Array(this._nBlk1).fill(2));
    this._b1Dirty = Array.from({ length: WF_MAX_CHANNELS }, () => new Uint8Array(this._nBlk1));
    this._b2Min = Array.from({ length: WF_MAX_CHANNELS }, () => new Float64Array(this._nBlk2).fill(Infinity));
    this._b2Max = Array.from({ length: WF_MAX_CHANNELS }, () => new Float64Array(this._nBlk2).fill(-Infinity));
    this._b2Flags = Array.from({ length: WF_MAX_CHANNELS }, () => new Uint8Array(this._nBlk2).fill(2));
    this._dirtyLo = new Int32Array(WF_MAX_CHANNELS).fill(this._nBlk1);
    this._dirtyHi = new Int32Array(WF_MAX_CHANNELS).fill(-1);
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
      this._b1Min[c].fill(Infinity);
      this._b1Max[c].fill(-Infinity);
      this._b1Flags[c].fill(2);
      this._b1Dirty[c].fill(0);
      this._b2Min[c].fill(Infinity);
      this._b2Max[c].fill(-Infinity);
      this._b2Flags[c].fill(2);
      this._dirtyLo[c] = this._nBlk1;
      this._dirtyHi[c] = -1;
    }
    this.writeIndex = 0;
    this.count = 0;
    this.totalSamples = 0;
    this._maxActiveCh = 0;
  }
  pushFixed(values, rawLen, names = null, timestampMs = Date.now()) {
    const n = rawLen < WF_MAX_CHANNELS ? rawLen : WF_MAX_CHANNELS;
    let hasValue = false;
    for (let c = 0; c < n; c++) if (Number.isFinite(values[c])) { hasValue = true; break; }
    if (!hasValue) return false;
    const idx = this.writeIndex;
    const blk = idx >>> BLK1_SHIFT;
    this.timestamps[idx] = Number.isFinite(timestampMs) ? timestampMs : Date.now();
    if (n > this._maxActiveCh) this._maxActiveCh = n;
    const limit = this._maxActiveCh;
    const series = this.series;
    const active = this.active;
    const latest = this.latest;
    const mins = this.min;
    const maxs = this.max;
    const b1Dirty = this._b1Dirty;
    const dirtyLo = this._dirtyLo;
    const dirtyHi = this._dirtyHi;
    for (let c = 0; c < limit; c++) {
      if (c < n) {
        const v = values[c];
        if (Number.isFinite(v)) {
          series[c][idx] = v;
          active[c] = true;
          latest[c] = v;
          if (v < mins[c]) mins[c] = v;
          if (v > maxs[c]) maxs[c] = v;
          if (names && names[c]) this.names[c] = String(names[c]);
        } else {
          series[c][idx] = NaN;
        }
      } else {
        series[c][idx] = NaN;
      }
      b1Dirty[c][blk] = 1;
      if (blk < dirtyLo[c]) dirtyLo[c] = blk;
      if (blk > dirtyHi[c]) dirtyHi[c] = blk;
    }
    const nextIdx = idx + 1;
    this.writeIndex = nextIdx === this.capacity ? 0 : nextIdx;
    if (this.count < this.capacity) this.count++;
    this.totalSamples++;
    return true;
  }
  push(values, names = null, timestampMs = Date.now()) {
    return this.pushFixed(values, values ? values.length : 0, names, timestampMs);
  }
  ensureBlocks(c) {
    const lo = this._dirtyLo[c];
    const hi = this._dirtyHi[c];
    if (lo > hi) return;
    const arr = this.series[c];
    const cap = this.capacity;
    const b1Min = this._b1Min[c];
    const b1Max = this._b1Max[c];
    const b1Flags = this._b1Flags[c];
    const b1Dirty = this._b1Dirty[c];
    const b2Min = this._b2Min[c];
    const b2Max = this._b2Max[c];
    const b2Flags = this._b2Flags[c];
    const nBlk1 = this._nBlk1;
    let lastL2 = -1;
    for (let b = lo; b <= hi; b++) {
      if (!b1Dirty[b]) continue;
      b1Dirty[b] = 0;
      const p0 = b << BLK1_SHIFT;
      const p1 = p0 + BLK1_SIZE < cap ? p0 + BLK1_SIZE : cap;
      let mn = Infinity;
      let mx = -Infinity;
      let flags = 0;
      for (let p = p0; p < p1; p++) {
        const v = arr[p];
        if (v === v) { // fast finite check (series stores only finite numbers or NaN)
          flags |= 1;
          if (v < mn) mn = v;
          if (v > mx) mx = v;
        } else {
          flags |= 2;
        }
      }
      b1Min[b] = mn;
      b1Max[b] = mx;
      b1Flags[b] = flags;
      const b2 = b >>> 4;
      if (b2 !== lastL2) {
        if (lastL2 >= 0) this._rebuildL2(lastL2, nBlk1, b1Min, b1Max, b1Flags, b2Min, b2Max, b2Flags);
        lastL2 = b2;
      }
    }
    if (lastL2 >= 0) this._rebuildL2(lastL2, nBlk1, b1Min, b1Max, b1Flags, b2Min, b2Max, b2Flags);
    this._dirtyLo[c] = nBlk1;
    this._dirtyHi[c] = -1;
  }
  _rebuildL2(b2, nBlk1, b1Min, b1Max, b1Flags, b2Min, b2Max, b2Flags) {
    const start1 = b2 << 4;
    const end1 = start1 + 16 < nBlk1 ? start1 + 16 : nBlk1;
    let mn = Infinity;
    let mx = -Infinity;
    let flags = 0;
    for (let b = start1; b < end1; b++) {
      const f = b1Flags[b];
      flags |= f;
      if (f & 1) {
        if (b1Min[b] < mn) mn = b1Min[b];
        if (b1Max[b] > mx) mx = b1Max[b];
      }
    }
    b2Min[b2] = mn;
    b2Max[b2] = mx;
    b2Flags[b2] = flags;
  }
  rangeMinMax(c, start, end) {
    this.ensureBlocks(c);
    const len = end - start;
    if (len <= 0) return { lo: Infinity, hi: -Infinity };
    const arr = this.series[c];
    const b1Min = this._b1Min[c];
    const b1Max = this._b1Max[c];
    const b1Flags = this._b1Flags[c];
    const b2Min = this._b2Min[c];
    const b2Max = this._b2Max[c];
    const b2Flags = this._b2Flags[c];
    const cap = this.capacity;
    let lo = Infinity;
    let hi = -Infinity;
    const scanSpan = (p0, p1) => {
      let p = p0;
      const headEnd = Math.min(p1, (p + BLK1_MASK) & ~BLK1_MASK);
      while (p < headEnd) {
        const v = arr[p++];
        if (v === v) { if (v < lo) lo = v; if (v > hi) hi = v; }
      }
      if (p < p1) {
        const b1End = p1 >>> BLK1_SHIFT;
        let b1 = p >>> BLK1_SHIFT;
        if (b1 < b1End) {
          const b1ToL2 = Math.min(b1End, (b1 + 15) & ~15);
          while (b1 < b1ToL2) {
            if (b1Flags[b1] & 1) {
              if (b1Min[b1] < lo) lo = b1Min[b1];
              if (b1Max[b1] > hi) hi = b1Max[b1];
            }
            b1++;
          }
          if (b1 < b1End) {
            const b2End = b1End >>> 4;
            let b2 = b1 >>> 4;
            while (b2 < b2End) {
              if (b2Flags[b2] & 1) {
                if (b2Min[b2] < lo) lo = b2Min[b2];
                if (b2Max[b2] > hi) hi = b2Max[b2];
              }
              b2++;
            }
            b1 = b2 << 4;
            while (b1 < b1End) {
              if (b1Flags[b1] & 1) {
                if (b1Min[b1] < lo) lo = b1Min[b1];
                if (b1Max[b1] > hi) hi = b1Max[b1];
              }
              b1++;
            }
          }
          p = b1End << BLK1_SHIFT;
        }
        while (p < p1) {
          const v = arr[p++];
          if (v === v) { if (v < lo) lo = v; if (v > hi) hi = v; }
        }
      }
    };
    const physStart = this.count < cap ? start : (this.writeIndex + start) % cap;
    if (physStart + len <= cap) {
      scanSpan(physStart, physStart + len);
    } else {
      scanSpan(physStart, cap);
      scanSpan(0, physStart + len - cap);
    }
    return { lo, hi };
  }
  ringIndex(logicalIdx) {
    if (this.count < this.capacity) return logicalIdx;
    const idx = this.writeIndex + logicalIdx;
    return idx >= this.capacity ? idx - this.capacity : idx;
  }
  oldestSeq() { return this.totalSamples - this.count; }
  logicalFromSeq(seq) {
    const idx = Math.round(seq - this.oldestSeq());
    if (idx < 0 || idx >= this.count) return -1;
    return idx;
  }
  activeChannels() {
    const list = [];
    for (let c = 0; c < this._maxActiveCh; c++) if (this.active[c]) list.push(c);
    return list;
  }
  toCsv(nameFn = null, valueFn = null, timeFn = null) {
    const active = this.activeChannels();
    if (!active.length || this.count === 0) return '';
    const esc = (s) => (/[",\r\n]/.test(s) ? `"${s.replace(/"/g, '""')}"` : s);
    const header = active.map((c) => esc(nameFn ? nameFn(c) : this.names[c])).join(',');
    const lines = [`sample_index,timestamp_ms,${header}`];
    const startSeq = this.oldestSeq();
    for (let i = 0; i < this.count; i++) {
      const r = this.ringIndex(i);
      const seq = startSeq + i;
      const tsCell = timeFn ? timeFn(seq, this.timestamps[r]) : String(Math.round(this.timestamps[r]));
      const row = [String(seq), tsCell];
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
let quickTuneChannelId = '';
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
let timeBaseMode = 'timestamp'; // 'timestamp' | 'fixed' | 'estimated'
let fixedSampleRateHz = 20000;
let sampleRateError = false;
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
let domDirty = true;
let rafId = 0;
let domFlushTimer = 0;
let liveDrawTimer = 0;
let lastDrawMs = 0;
let lastDomMs = 0;
let legendBuiltMask = '';
let canvasError = '';
let initialized = false;
let cachedPalette = null;
let cachedCanvasW = 0;
let cachedCanvasH = 0;
let lastXAxisMs = 0;
let cachedXLabels = null;
let cachedXLabelsMode = '';
let lastLayout = { padL: 14, padR: 74, padT: 18, padB: 30, plotW: 552, plotH: 312, w: 640, h: 360 };
const DOM_THROTTLE_MS = 80;
const XAXIS_THROTTLE_MS = 200; // smooth 5 Hz X-axis timestamp refresh so static 2D background stays cached 95% of frames!
const LIVE_DRAW_INTERVAL_MS = 16; // smooth 60 FPS streaming cap (avoids 165/240 Hz GPU saturation); interactions stay instant

// Hardware-accelerated WebGL curve layer + transparent 2D overlay (auto-falls back to Canvas2D in headless/Node tests)
let glLayer = null; // { glCanvas, gl, prog, vbo, aPos, uScale, uColor, verts, vboCap, ovCanvas, ovCtx, ovHasContent, lastBgKey, lost }
const rgbaCache = new Map();

function hexToRgba(hex) {
  let c = rgbaCache.get(hex);
  if (c) return c;
  const s = typeof hex === 'string' && hex.startsWith('#') && hex.length === 7 ? hex : '#007aff';
  c = [
    parseInt(s.slice(1, 3), 16) / 255,
    parseInt(s.slice(3, 5), 16) / 255,
    parseInt(s.slice(5, 7), 16) / 255,
    1,
  ];
  rgbaCache.set(hex, c);
  return c;
}

function initGlResources(gl) {
  const vs = gl.createShader(gl.VERTEX_SHADER);
  gl.shaderSource(vs, 'attribute vec2 a_pos; uniform vec2 u_scale; void main(){ gl_Position = vec4(a_pos.x * u_scale.x - 1.0, a_pos.y * u_scale.y + 1.0, 0.0, 1.0); }');
  gl.compileShader(vs);
  if (!gl.getShaderParameter(vs, gl.COMPILE_STATUS)) return null;
  const fs = gl.createShader(gl.FRAGMENT_SHADER);
  gl.shaderSource(fs, 'precision mediump float; uniform vec4 u_color; void main(){ gl_FragColor = u_color; }');
  gl.compileShader(fs);
  if (!gl.getShaderParameter(fs, gl.COMPILE_STATUS)) return null;
  const prog = gl.createProgram();
  gl.attachShader(prog, vs);
  gl.attachShader(prog, fs);
  gl.linkProgram(prog);
  if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) return null;
  const vbos = [gl.createBuffer(), gl.createBuffer()];
  const initFloats = 262144; // 1 MB fixed ping-pong VBOs (zero D3D11 reallocations & zero stalls!)
  const verts = new Float32Array(initFloats);
  for (let i = 0; i < 2; i++) {
    gl.bindBuffer(gl.ARRAY_BUFFER, vbos[i]);
    gl.bufferData(gl.ARRAY_BUFFER, verts.byteLength, gl.DYNAMIC_DRAW);
  }
  gl.useProgram(prog);
  const aPos = gl.getAttribLocation(prog, 'a_pos');
  gl.enableVertexAttribArray(aPos);
  gl.vertexAttribPointer(aPos, 2, gl.FLOAT, false, 0, 0);
  const uScale = gl.getUniformLocation(prog, 'u_scale');
  const uColor = gl.getUniformLocation(prog, 'u_color');
  gl.disable(gl.DEPTH_TEST);
  gl.disable(gl.CULL_FACE);
  gl.disable(gl.BLEND); // all channel curves are 100% opaque -> skip GPU read-modify-write blending
  return { prog, vbos, vboIdx: 0, aPos, uScale, uColor, verts, vboCaps: [initFloats, initFloats], draws: [] };
}

function ensureGlLayer(baseCanvas) {
  if (glLayer === false) return null;
  if (glLayer) {
    if (glLayer.lost) return null;
    return glLayer;
  }
  if (typeof WebGLRenderingContext === 'undefined' || !baseCanvas || !baseCanvas.parentNode || typeof document.createElement !== 'function') {
    glLayer = false;
    return null;
  }
  const glCanvas = document.createElement('canvas');
  glCanvas.className = 'wf-canvas wf-layer-gl';
  glCanvas.setAttribute('aria-hidden', 'true');
  const opts = { alpha: true, antialias: true, depth: false, stencil: false, preserveDrawingBuffer: false, powerPreference: 'high-performance' };
  const gl = glCanvas.getContext('webgl2', opts) || glCanvas.getContext('webgl', opts);
  if (!gl) {
    glLayer = false;
    return null;
  }
  const res = initGlResources(gl);
  if (!res) {
    glLayer = false;
    return null;
  }
  const ovCanvas = document.createElement('canvas');
  ovCanvas.className = 'wf-canvas wf-layer-ov';
  ovCanvas.setAttribute('aria-hidden', 'true');
  const ovCtx = ovCanvas.getContext('2d', { alpha: true });
  if (!ovCtx) {
    glLayer = false;
    return null;
  }
  baseCanvas.parentNode.append(glCanvas, ovCanvas);
  glLayer = { glCanvas, gl, ...res, ovCanvas, ovCtx, ovHasContent: false, lastBgKey: '', lost: false };
  glCanvas.addEventListener('webglcontextlost', (e) => {
    e.preventDefault();
    if (glLayer) { glLayer.lost = true; glLayer.lastBgKey = ''; }
  });
  glCanvas.addEventListener('webglcontextrestored', () => {
    if (!glLayer) return;
    const restored = initGlResources(glLayer.gl);
    if (restored) {
      Object.assign(glLayer, restored);
      glLayer.lost = false;
      glLayer.lastBgKey = '';
      scheduleDraw(true);
    }
  });
  return glLayer;
}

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

let fastStreamKey = null;
let fastStreamEntry = null;

function rememberResync(key, channelId, peerId = null) {
  if (!resyncSources.has(key) && resyncSources.size >= WF_MAX_STREAMS) resyncSources.delete(resyncSources.keys().next().value);
  resyncSources.set(key, { channelId, peerId });
}

function discardSource(chId, source) {
  fastStreamKey = null;
  fastStreamEntry = null;
  const key = waveformSourceKey(chId, source);
  parsers.delete(key);
  rememberResync(key, chId, source?.peerId || null);
}

function getSourceParser(chId, source) {
  const isPlainStream = !source || (!source.peerId && !source.remoteAddress);
  if (isPlainStream && fastStreamKey === chId && fastStreamEntry) return fastStreamEntry.parser;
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
  if (isPlainStream) { fastStreamKey = chId; fastStreamEntry = entry; }
  return entry.parser;
}

function resetAllParsers(requireBoundary = false) {
  fastStreamKey = null;
  fastStreamEntry = null;
  if (requireBoundary) {
    for (const [key, entry] of parsers) rememberResync(key, entry.channelId, entry.peerId);
  } else resyncSources.clear();
  parsers.clear();
}

function resetChannelParser(chId, peerId = null) {
  if (fastStreamKey === chId) { fastStreamKey = null; fastStreamEntry = null; }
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

function getEffectiveSampleRateHz() {
  if (timeBaseMode === 'fixed') {
    return Number.isFinite(fixedSampleRateHz) && fixedSampleRateHz > 0 ? fixedSampleRateHz : NaN;
  }
  if (timeBaseMode === 'estimated') {
    if (ring.count > 1) {
      const firstTs = ring.timestamps[ring.ringIndex(0)];
      const lastTs = ring.timestamps[ring.ringIndex(ring.count - 1)];
      const totalSpanMs = lastTs - firstTs;
      if (Number.isFinite(totalSpanMs) && totalSpanMs > 0) {
        return ((ring.count - 1) * 1000) / totalSpanMs;
      }
    }
    return NaN;
  }
  return NaN;
}

function isUniformTimeBase(rateHz = getEffectiveSampleRateHz()) {
  return timeBaseMode !== 'timestamp' && Number.isFinite(rateHz) && rateHz > 0;
}

function csvTimeFormatter() {
  const rateHz = getEffectiveSampleRateHz();
  if (!isUniformTimeBase(rateHz)) return null;
  return (seq) => ((seq * 1000) / rateHz).toFixed(4);
}

function fmtFreq(freqHz) {
  if (!Number.isFinite(freqHz) || freqHz <= 0) return '—';
  if (freqHz >= 1e6) {
    const mhz = freqHz / 1e6;
    return `${mhz >= 100 ? mhz.toFixed(1) : mhz.toFixed(2)} MHz`;
  }
  if (freqHz >= 1000) {
    const khz = freqHz / 1000;
    return `${khz >= 100 ? khz.toFixed(1) : khz.toFixed(2)} kHz`;
  }
  return `${freqHz >= 100 ? freqHz.toFixed(1) : freqHz.toFixed(2)} Hz`;
}

function fmtDeltaTime(dtMs) {
  if (!Number.isFinite(dtMs)) return '—';
  const abs = Math.abs(dtMs);
  if (abs === 0) return '0.00 ms';
  if (abs >= 1000) return `${(dtMs / 1000).toFixed(3)} s`;
  if (abs >= 100) return `${dtMs.toFixed(1)} ms`;
  if (abs >= 10) return `${dtMs.toFixed(2)} ms`;
  if (abs >= 1) return `${dtMs.toFixed(3)} ms`;
  if (abs >= 0.001) {
    const us = dtMs * 1000;
    return `${Math.abs(us) >= 100 ? us.toFixed(1) : us.toFixed(2)} µs`;
  }
  return `${(dtMs * 1e6).toFixed(1)} ns`;
}

function fmtCursorDeltaTime(dtMs) {
  if (!Number.isFinite(dtMs)) return '—';
  const abs = Math.abs(dtMs);
  if (abs === 0) return '0.00 ms';
  if (abs >= 1000) return `${(dtMs / 1000).toFixed(3)} s`;
  if (abs >= 100) return `${dtMs.toFixed(1)} ms`;
  if (abs >= 10) return `${dtMs.toFixed(2)} ms`;
  if (abs >= 1) return `${dtMs.toFixed(3)} ms`;
  if (abs >= 0.001) {
    const us = dtMs * 1000;
    const usTxt = Math.abs(us - Math.round(us)) < 0.05
      ? String(Math.round(us))
      : (Math.abs(us) >= 100 ? us.toFixed(1) : us.toFixed(2));
    return `${dtMs.toFixed(3)} ms (${usTxt} µs)`;
  }
  return `${(dtMs * 1e6).toFixed(1)} ns`;
}

function fmtAxisTime(relMs, spanMs) {
  if (!Number.isFinite(relMs)) return '—';
  const clean = Object.is(relMs, -0) || Math.abs(relMs) < 1e-9 ? 0 : relMs;
  const abs = Math.abs(clean);
  if (spanMs >= 10000) return `${(clean / 1000).toFixed(2)}s`;
  if (spanMs >= 1000) return `${(clean / 1000).toFixed(3)}s`;
  if (spanMs >= 50) return `${Math.round(clean)}ms`;
  if (spanMs >= 5) return `${clean.toFixed(1)}ms`;
  if (spanMs >= 1) return `${clean.toFixed(2)}ms`;
  if (spanMs >= 0.1) return abs < 10 ? `${(clean * 1000).toFixed(0)}µs` : `${clean.toFixed(3)}ms`;
  if (spanMs >= 0.005) return abs < 10 ? `${(clean * 1000).toFixed(1)}µs` : `${clean.toFixed(4)}ms`;
  return abs < 10 ? `${(clean * 1000).toFixed(2)}µs` : `${clean.toFixed(5)}ms`;
}

function refreshCanvasSize() {
  const canvas = $('wf-canvas');
  if (!canvas) return;
  cachedCanvasW = canvas.clientWidth;
  cachedCanvasH = canvas.clientHeight;
}

function runScheduledFrame() {
  rafId = 0;
  if (!dirty || !isWaveformVisible()) return;
  dirty = false;
  lastDrawMs = typeof performance !== 'undefined' ? performance.now() : Date.now();
  if (liveDrawTimer) { clearTimeout(liveDrawTimer); liveDrawTimer = 0; }
  if (toolbarDirty) {
    toolbarDirty = false;
    domDirty = true;
    updateToolbarDom();
  }
  try {
    drawCanvas();
    canvasError = '';
  } catch {
    canvasError = '波形画布暂不可用，请检查浏览器 Canvas 支持';
    domDirty = true;
  }
  const now = typeof performance !== 'undefined' ? performance.now() : Date.now();
  const activeCount = ring._maxActiveCh;
  const shouldUpdateDom = domDirty || lastDomMs === 0 || (now - lastDomMs >= DOM_THROTTLE_MS)
    || (activeCount > 0 && !legendBuiltMask);
  if (shouldUpdateDom) {
    domDirty = false;
    lastDomMs = now;
    if (domFlushTimer) { clearTimeout(domFlushTimer); domFlushTimer = 0; }
    renderTimeline();
    renderCursorReadout();
    renderLegend();
  } else if (!domFlushTimer) {
    domFlushTimer = setTimeout(() => {
      domFlushTimer = 0;
      if (!isWaveformVisible()) return;
      lastDomMs = typeof performance !== 'undefined' ? performance.now() : Date.now();
      renderTimeline();
      renderCursorReadout();
      renderLegend();
    }, DOM_THROTTLE_MS);
    if (domFlushTimer && typeof domFlushTimer.unref === 'function') domFlushTimer.unref();
  }
}

function scheduleDraw(forceDom = true) {
  dirty = true;
  if (forceDom) domDirty = true;
  if (!isWaveformVisible() || rafId || typeof requestAnimationFrame !== 'function') return;
  // On high-refresh-rate monitors (120/144/165/240 Hz), pace passive live-stream redraws
  // to a silky 60 FPS so the main thread & GPU stay mostly idle for instant clicks and tab switches.
  // Interactive actions (forceDom === true: drag/zoom/hover/tab switch) render on the very next VSync.
  if (!forceDom && lastDrawMs > 0) {
    const now = typeof performance !== 'undefined' ? performance.now() : Date.now();
    const wait = LIVE_DRAW_INTERVAL_MS - (now - lastDrawMs);
    if (wait > 1.5) {
      if (!liveDrawTimer) {
        liveDrawTimer = setTimeout(() => {
          liveDrawTimer = 0;
          if (dirty && isWaveformVisible() && !rafId) {
            rafId = requestAnimationFrame(runScheduledFrame);
          }
        }, wait);
        if (liveDrawTimer && typeof liveDrawTimer.unref === 'function') liveDrawTimer.unref();
      }
      return;
    }
  }
  if (liveDrawTimer) { clearTimeout(liveDrawTimer); liveDrawTimer = 0; }
  rafId = requestAnimationFrame(runScheduledFrame);
}

function renderToolbar() {
  ensureListeningContext();
  toolbarDirty = true;
  scheduleDraw(true);
}

function readThemePalette() {
  if (cachedPalette) return cachedPalette;
  const st = typeof getComputedStyle === 'function'
    ? getComputedStyle(document.documentElement)
    : null;
  const get = (k, fallback) => (st && st.getPropertyValue(k).trim()) || fallback;
  const dark = document.documentElement.getAttribute('data-theme') === 'dark'
    || (!document.documentElement.getAttribute('data-theme')
      && typeof matchMedia === 'function' && matchMedia('(prefers-color-scheme: dark)').matches);
  cachedPalette = {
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
  return cachedPalette;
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
  for (let i = 0; i < activeChs.length; i++) {
    const c = activeChs[i];
    if (!ring.visible[c]) continue;
    const raw = ring.rangeMinMax(c, start, end);
    if (raw.lo > raw.hi) continue;
    const b = transformBounds(c, raw.lo, raw.hi);
    if (Number.isFinite(b.lo) && b.lo < lo) lo = b.lo;
    if (Number.isFinite(b.hi) && b.hi > hi) hi = b.hi;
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
    const rateHz = getEffectiveSampleRateHz();
    if (isUniformTimeBase(rateHz)) {
      const win = Math.max(20, Math.min(ring.capacity, Math.round(windowPoints)));
      const fullSpanPts = Math.max(1, win - 1);
      const fullWinMs = (fullSpanPts * 1000) / rateHz;
      spanMs = count > 1 ? ((count - 1) * 1000) / rateHz : fullWinMs;
      xDivMs = xTicks > 0 ? fullWinMs / xTicks : NaN;
      sampleRateHz = rateHz;
      latestTs = ((ring.totalSamples - 1) * 1000) / rateHz;
      startTs = ((ring.oldestSeq() + start) * 1000) / rateHz;
    } else {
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
  const dSeq = cursorSeq2 - cursorSeq1;
  const rateHz = getEffectiveSampleRateHz();
  let ts1;
  let ts2;
  let dtMs;
  let freqHz;
  if (isUniformTimeBase(rateHz)) {
    ts1 = (cursorSeq1 * 1000) / rateHz;
    ts2 = (cursorSeq2 * 1000) / rateHz;
    dtMs = (dSeq * 1000) / rateHz;
    freqHz = dSeq !== 0 ? rateHz / Math.abs(dSeq) : NaN;
  } else {
    ts1 = ring.timestamps[r1];
    ts2 = ring.timestamps[r2];
    dtMs = Number.isFinite(ts1) && Number.isFinite(ts2) ? ts2 - ts1 : NaN;
    freqHz = Number.isFinite(dtMs) && Math.abs(dtMs) > 1e-9 ? 1000 / Math.abs(dtMs) : NaN;
  }
  return { seq1: cursorSeq1, seq2: cursorSeq2, idx1, idx2, r1, r2, ts1, ts2, dtMs, freqHz, dSeq };
}

function ensureGlVertCapacity(layer, neededFloats) {
  if (neededFloats <= layer.verts.length) return;
  let nextCap = layer.verts.length;
  while (nextCap < neededFloats) nextCap <<= 1;
  const next = new Float32Array(nextCap);
  next.set(layer.verts);
  layer.verts = next;
}

// Appends channel c's GPU triangles contiguously at offset `vStart` in `layer.verts` and returns new offset.
// All visible channels are uploaded in ONE single `STREAM_DRAW` bufferData call (zero D3D11/ANGLE stalls!).
function appendSeriesWebGL(layer, vStart, c, start, visibleCount, padL, padT, plotW, plotH, span, yMin, yMax) {
  if (visibleCount <= 0) return vStart;
  ring.ensureBlocks(c);
  const arr = ring.series[c];
  const cap = ring.capacity;
  const wrapped = ring.count >= cap;
  const writeIdx = ring.writeIndex;
  const pref = channelPrefs[c];
  const gain = pref ? pref.gain : 1;
  const offset = pref ? pref.offset : 0;
  const noTransform = gain === 1 && offset === 0;
  const ySpan = yMax - yMin;
  const fastY = Number.isFinite(ySpan) && ySpan > 0 && Number.isFinite(gain) && Number.isFinite(offset);
  const invSpanPlotH = fastY ? plotH / ySpan : 0;
  const yBot = padT + plotH;
  const halfW = 0.9; // crisp 1.8 px stroke matching Canvas2D

  let v = vStart;

  if (visibleCount > plotW * 2) {
    const cols = Math.max(1, Math.floor(plotW));
    ensureGlVertCapacity(layer, vStart + (cols + 4) * 12);
    const verts = layer.verts;
    const b1Min = ring._b1Min[c];
    const b1Max = ring._b1Max[c];
    const b1Flags = ring._b1Flags[c];
    const b2Min = ring._b2Min[c];
    const b2Max = ring._b2Max[c];
    const b2Flags = ring._b2Flags[c];
    const samplesPerCol = visibleCount / cols;
    const useL2 = samplesPerCol >= BLK2_SIZE;

    let prevValid = false;
    let prevMinY = 0;
    let prevMaxY = 0;
    let runActive = false;
    let runX0 = 0;
    let runX1 = 0;
    let runY0 = 0;
    let runY1 = 0;

    for (let col = 0; col < cols; col++) {
      const k0 = (col * samplesPerCol) | 0;
      let k1 = ((col + 1) * samplesPerCol) | 0;
      if (k1 > visibleCount) k1 = visibleCount;
      if (k1 <= k0) continue;

      const log0 = start + k0;
      const colLen = k1 - k0;
      let p0 = wrapped ? (writeIdx + log0) : log0;
      if (p0 >= cap) p0 -= cap;
      const split = p0 + colLen > cap;

      let rawLo = Infinity;
      let rawHi = -Infinity;
      for (let seg = 0; seg < (split ? 2 : 1); seg++) {
        let p = seg === 0 ? p0 : 0;
        const s1 = seg === 0 ? (split ? cap : p0 + colLen) : (p0 + colLen - cap);
        const headEnd = ((p + BLK1_MASK) & ~BLK1_MASK);
        const hLim = headEnd < s1 ? headEnd : s1;
        while (p < hLim) {
          const val = arr[p++];
          if (val === val) { if (val < rawLo) rawLo = val; if (val > rawHi) rawHi = val; }
        }
        if (p < s1) {
          const b1End = s1 >>> BLK1_SHIFT;
          let b1 = p >>> BLK1_SHIFT;
          if (b1 < b1End) {
            if (!useL2) {
              while (b1 < b1End) {
                if (b1Flags[b1] & 1) {
                  const mn = b1Min[b1]; const mx = b1Max[b1];
                  if (mn < rawLo) rawLo = mn;
                  if (mx > rawHi) rawHi = mx;
                }
                b1++;
              }
            } else {
              const b1ToL2Raw = (b1 + 15) & ~15;
              const b1ToL2 = b1ToL2Raw < b1End ? b1ToL2Raw : b1End;
              while (b1 < b1ToL2) {
                if (b1Flags[b1] & 1) {
                  const mn = b1Min[b1]; const mx = b1Max[b1];
                  if (mn < rawLo) rawLo = mn;
                  if (mx > rawHi) rawHi = mx;
                }
                b1++;
              }
              if (b1 < b1End) {
                const b2End = b1End >>> 4;
                let b2 = b1 >>> 4;
                while (b2 < b2End) {
                  if (b2Flags[b2] & 1) {
                    const mn = b2Min[b2]; const mx = b2Max[b2];
                    if (mn < rawLo) rawLo = mn;
                    if (mx > rawHi) rawHi = mx;
                  }
                  b2++;
                }
                b1 = b2 << 4;
                while (b1 < b1End) {
                  if (b1Flags[b1] & 1) {
                    const mn = b1Min[b1]; const mx = b1Max[b1];
                    if (mn < rawLo) rawLo = mn;
                    if (mx > rawHi) rawHi = mx;
                  }
                  b1++;
                }
              }
            }
            p = b1End << BLK1_SHIFT;
          }
          while (p < s1) {
            const val = arr[p++];
            if (val === val) { if (val < rawLo) rawLo = val; if (val > rawHi) rawHi = val; }
          }
        }
      }

      if (rawLo > rawHi) {
        if (runActive) {
          verts[v++] = runX0; verts[v++] = runY0;
          verts[v++] = runX1; verts[v++] = runY0;
          verts[v++] = runX0; verts[v++] = runY1;
          verts[v++] = runX1; verts[v++] = runY0;
          verts[v++] = runX1; verts[v++] = runY1;
          verts[v++] = runX0; verts[v++] = runY1;
          runActive = false;
        }
        prevValid = false;
        continue;
      }

      let yA, yB;
      if (fastY) {
        const vLo = noTransform ? rawLo : rawLo * gain + offset;
        const vHi = noTransform ? rawHi : rawHi * gain + offset;
        yA = vLo <= yMin ? yBot : vLo >= yMax ? padT : padT + (yMax - vLo) * invSpanPlotH;
        yB = vHi <= yMin ? yBot : vHi >= yMax ? padT : padT + (yMax - vHi) * invSpanPlotH;
      } else {
        const vLo = transformValue(c, rawLo);
        const vHi = transformValue(c, rawHi);
        yA = padT + (1 - waveformYRatio(vLo, yMin, yMax)) * plotH;
        yB = padT + (1 - waveformYRatio(vHi, yMin, yMax)) * plotH;
      }
      const minY = yA < yB ? yA : yB;
      const maxY = yA > yB ? yA : yB;
      let top = minY;
      let bot = maxY;
      if (prevValid) {
        if (minY > prevMaxY) top = prevMaxY;
        else if (maxY < prevMinY) bot = prevMinY;
      }
      prevValid = true;
      prevMinY = minY;
      prevMaxY = maxY;

      const x0 = padL + col + 0.5 - halfW;
      const x1 = padL + col + 0.5 + halfW;
      const y0 = top - halfW;
      const y1 = bot + halfW;

      if (runActive && Math.abs(y0 - runY0) < 0.15 && Math.abs(y1 - runY1) < 0.15) {
        runX1 = x1;
      } else {
        if (runActive) {
          verts[v++] = runX0; verts[v++] = runY0;
          verts[v++] = runX1; verts[v++] = runY0;
          verts[v++] = runX0; verts[v++] = runY1;
          verts[v++] = runX1; verts[v++] = runY0;
          verts[v++] = runX1; verts[v++] = runY1;
          verts[v++] = runX0; verts[v++] = runY1;
        }
        runActive = true;
        runX0 = x0;
        runX1 = x1;
        runY0 = y0;
        runY1 = y1;
      }
    }
    if (runActive) {
      verts[v++] = runX0; verts[v++] = runY0;
      verts[v++] = runX1; verts[v++] = runY0;
      verts[v++] = runX0; verts[v++] = runY1;
      verts[v++] = runX1; verts[v++] = runY0;
      verts[v++] = runX1; verts[v++] = runY1;
      verts[v++] = runX0; verts[v++] = runY1;
    }
  } else {
    ensureGlVertCapacity(layer, vStart + (visibleCount + 2) * 12);
    const verts = layer.verts;
    const xStep = plotW / span;
    let hasPrev = false;
    let prevX = 0;
    let prevY = 0;
    let prevConnected = false;

    for (let k = 0; k < visibleCount; k++) {
      let r = wrapped ? (writeIdx + start + k) : (start + k);
      if (r >= cap) r -= cap;
      const raw = arr[r];
      if (raw !== raw) {
        if (hasPrev && !prevConnected) {
          verts[v++] = prevX - 1.1; verts[v++] = prevY - 1.1;
          verts[v++] = prevX + 1.1; verts[v++] = prevY - 1.1;
          verts[v++] = prevX - 1.1; verts[v++] = prevY + 1.1;
          verts[v++] = prevX + 1.1; verts[v++] = prevY - 1.1;
          verts[v++] = prevX + 1.1; verts[v++] = prevY + 1.1;
          verts[v++] = prevX - 1.1; verts[v++] = prevY + 1.1;
        }
        hasPrev = false;
        prevConnected = false;
        continue;
      }
      let y;
      if (fastY) {
        const val = noTransform ? raw : raw * gain + offset;
        y = val <= yMin ? yBot : val >= yMax ? padT : padT + (yMax - val) * invSpanPlotH;
      } else {
        const val = transformValue(c, raw);
        if (!Number.isFinite(val)) { hasPrev = false; prevConnected = false; continue; }
        y = padT + (1 - waveformYRatio(val, yMin, yMax)) * plotH;
      }
      const x = padL + k * xStep;
      if (hasPrev) {
        const dx = x - prevX;
        const dy = y - prevY;
        const segLen = Math.hypot(dx, dy);
        if (segLen > 1e-4) {
          const inv = halfW / segLen;
          const nx = -dy * inv;
          const ny = dx * inv;
          verts[v++] = prevX + nx; verts[v++] = prevY + ny;
          verts[v++] = prevX - nx; verts[v++] = prevY - ny;
          verts[v++] = x + nx;     verts[v++] = y + ny;
          verts[v++] = x + nx;     verts[v++] = y + ny;
          verts[v++] = prevX - nx; verts[v++] = prevY - ny;
          verts[v++] = x - nx;     verts[v++] = y - ny;
          prevConnected = true;
        }
      } else {
        prevConnected = false;
      }
      prevX = x;
      prevY = y;
      hasPrev = true;
    }
    if (hasPrev && !prevConnected) {
      verts[v++] = prevX - 1.1; verts[v++] = prevY - 1.1;
      verts[v++] = prevX + 1.1; verts[v++] = prevY - 1.1;
      verts[v++] = prevX - 1.1; verts[v++] = prevY + 1.1;
      verts[v++] = prevX + 1.1; verts[v++] = prevY - 1.1;
      verts[v++] = prevX + 1.1; verts[v++] = prevY + 1.1;
      verts[v++] = prevX - 1.1; verts[v++] = prevY + 1.1;
    }
  }
  return v;
}

function drawSeriesCurve(ctx, c, start, visibleCount, padL, padT, plotW, plotH, span, yMin, yMax) {
  if (visibleCount <= 0) return;
  ring.ensureBlocks(c);
  const arr = ring.series[c];
  const cap = ring.capacity;
  const wrapped = ring.count >= cap;
  const writeIdx = ring.writeIndex;
  const pref = channelPrefs[c];
  const gain = pref ? pref.gain : 1;
  const offset = pref ? pref.offset : 0;
  const noTransform = gain === 1 && offset === 0;
  const ySpan = yMax - yMin;
  const fastY = Number.isFinite(ySpan) && ySpan > 0 && Number.isFinite(gain) && Number.isFinite(offset);
  const invSpanPlotH = fastY ? plotH / ySpan : 0;
  const yBot = padT + plotH;

  ctx.strokeStyle = channelColor(c);
  ctx.lineWidth = 1.8;

  // 大窗口（如 50000–100000 点）按像素列使用两级 Min-Max 块金字塔降采样：
  // 零闭包、零取模、零尖峰丢失，含 NaN 的参差多通道同样走 O(1) 金字塔绝不回退暴力扫描。
  if (visibleCount > plotW * 2) {
    ctx.lineJoin = 'bevel';
    ctx.beginPath();
    const cols = Math.max(1, Math.floor(plotW));
    const b1Min = ring._b1Min[c];
    const b1Max = ring._b1Max[c];
    const b1Flags = ring._b1Flags[c];
    const b2Min = ring._b2Min[c];
    const b2Max = ring._b2Max[c];
    const b2Flags = ring._b2Flags[c];
    const samplesPerCol = visibleCount / cols;

    let penDown = false;
    let lastEmitY = NaN;
    let runStartY = NaN;
    let runPendingX = NaN;
    let runPendingY = NaN;
    let hasPendingRun = false;

    for (let col = 0; col < cols; col++) {
      const k0 = (col * samplesPerCol) | 0;
      let k1 = ((col + 1) * samplesPerCol) | 0;
      if (k1 > visibleCount) k1 = visibleCount;
      if (k1 <= k0) continue;

      const x = padL + col + 0.5;
      const log0 = start + k0;
      const colLen = k1 - k0;
      let p0 = wrapped ? (writeIdx + log0) : log0;
      if (p0 >= cap) p0 -= cap;
      const split = p0 + colLen > cap;

      let rawLo = Infinity;
      let rawHi = -Infinity;

      for (let seg = 0; seg < (split ? 2 : 1); seg++) {
        let p = seg === 0 ? p0 : 0;
        const s1 = seg === 0 ? (split ? cap : p0 + colLen) : (p0 + colLen - cap);
        const headEnd = ((p + BLK1_MASK) & ~BLK1_MASK);
        const hLim = headEnd < s1 ? headEnd : s1;
        while (p < hLim) {
          const v = arr[p++];
          if (v === v) { if (v < rawLo) rawLo = v; if (v > rawHi) rawHi = v; }
        }
        if (p < s1) {
          const b1End = s1 >>> BLK1_SHIFT;
          let b1 = p >>> BLK1_SHIFT;
          if (b1 < b1End) {
            const b1ToL2Raw = (b1 + 15) & ~15;
            const b1ToL2 = b1ToL2Raw < b1End ? b1ToL2Raw : b1End;
            while (b1 < b1ToL2) {
              if (b1Flags[b1] & 1) {
                const mn = b1Min[b1]; const mx = b1Max[b1];
                if (mn < rawLo) rawLo = mn;
                if (mx > rawHi) rawHi = mx;
              }
              b1++;
            }
            if (b1 < b1End) {
              const b2End = b1End >>> 4;
              let b2 = b1 >>> 4;
              while (b2 < b2End) {
                if (b2Flags[b2] & 1) {
                  const mn = b2Min[b2]; const mx = b2Max[b2];
                  if (mn < rawLo) rawLo = mn;
                  if (mx > rawHi) rawHi = mx;
                }
                b2++;
              }
              b1 = b2 << 4;
              while (b1 < b1End) {
                if (b1Flags[b1] & 1) {
                  const mn = b1Min[b1]; const mx = b1Max[b1];
                  if (mn < rawLo) rawLo = mn;
                  if (mx > rawHi) rawHi = mx;
                }
                b1++;
              }
            }
            p = b1End << BLK1_SHIFT;
          }
          while (p < s1) {
            const v = arr[p++];
            if (v === v) { if (v < rawLo) rawLo = v; if (v > rawHi) rawHi = v; }
          }
        }
      }

      if (rawLo <= rawHi) {
        let yA, yB;
        if (fastY) {
          const vLo = noTransform ? rawLo : rawLo * gain + offset;
          const vHi = noTransform ? rawHi : rawHi * gain + offset;
          yA = vLo <= yMin ? yBot : vLo >= yMax ? padT : padT + (yMax - vLo) * invSpanPlotH;
          yB = vHi <= yMin ? yBot : vHi >= yMax ? padT : padT + (yMax - vHi) * invSpanPlotH;
        } else {
          const vLo = transformValue(c, rawLo);
          const vHi = transformValue(c, rawHi);
          yA = padT + (1 - waveformYRatio(vLo, yMin, yMax)) * plotH;
          yB = padT + (1 - waveformYRatio(vHi, yMin, yMax)) * plotH;
        }
        const minY = yA < yB ? yA : yB;
        const maxY = yA > yB ? yA : yB;

        if (maxY - minY < 0.35) {
          const midY = (minY + maxY) * 0.5;
          if (!penDown) {
            ctx.moveTo(x, midY);
            penDown = true;
            lastEmitY = midY;
            runStartY = midY;
            hasPendingRun = false;
          } else if (Math.abs(midY - runStartY) < 0.08 && Math.abs(midY - lastEmitY) < 0.08) {
            runPendingX = x;
            runPendingY = midY;
            hasPendingRun = true;
          } else {
            if (hasPendingRun) { ctx.lineTo(runPendingX, runPendingY); hasPendingRun = false; }
            ctx.lineTo(x, midY);
            lastEmitY = midY;
            runStartY = midY;
          }
        } else {
          if (hasPendingRun) { ctx.lineTo(runPendingX, runPendingY); lastEmitY = runPendingY; hasPendingRun = false; }
          if (!penDown) {
            ctx.moveTo(x, minY);
            ctx.lineTo(x, maxY);
            penDown = true;
            lastEmitY = maxY;
          } else if (lastEmitY <= (minY + maxY) * 0.5) {
            ctx.lineTo(x, minY);
            ctx.lineTo(x, maxY);
            lastEmitY = maxY;
          } else {
            ctx.lineTo(x, maxY);
            ctx.lineTo(x, minY);
            lastEmitY = minY;
          }
          runStartY = NaN;
        }
      } else {
        if (hasPendingRun) { ctx.lineTo(runPendingX, runPendingY); lastEmitY = runPendingY; hasPendingRun = false; }
        runStartY = NaN;
        penDown = false;
      }
    }
    if (hasPendingRun) ctx.lineTo(runPendingX, runPendingY);
    ctx.stroke();
    return;
  }

  ctx.lineJoin = 'round';
  ctx.beginPath();
  const xStep = plotW / span;
  let penDown = false;
  for (let k = 0; k < visibleCount; k++) {
    const r = wrapped ? (writeIdx + start + k) % cap : (start + k);
    const raw = arr[r];
    if (raw !== raw) { penDown = false; continue; }
    let y;
    if (fastY) {
      const v = noTransform ? raw : raw * gain + offset;
      y = v <= yMin ? yBot : v >= yMax ? padT : padT + (yMax - v) * invSpanPlotH;
    } else {
      const v = transformValue(c, raw);
      if (!Number.isFinite(v)) { penDown = false; continue; }
      y = padT + (1 - waveformYRatio(v, yMin, yMax)) * plotH;
    }
    const x = padL + k * xStep;
    if (!penDown) { ctx.moveTo(x, y); penDown = true; }
    else ctx.lineTo(x, y);
  }
  ctx.stroke();
}

function drawOverlayLayer(oCtx, activeChs, start, visibleCount, xStep, baseSeq, padL, padR, padT, plotW, plotH, yMin, yMax, pal, cStats) {
  if (cStats) {
    const cx1 = padL + (cStats.idx1 - start) * xStep;
    const cx2 = padL + (cStats.idx2 - start) * xStep;
    const leftX = Math.max(padL, Math.min(cx1, cx2));
    const rightX = Math.min(padL + plotW, Math.max(cx1, cx2));
    if (rightX > leftX) {
      oCtx.fillStyle = pal.cursorBand;
      oCtx.fillRect(leftX, padT, rightX - leftX, plotH);
    }
    const drawVLine = (cx, rIdx, color, tag) => {
      if (!Number.isFinite(cx) || cx < padL - 1 || cx > padL + plotW + 1) return;
      oCtx.save();
      oCtx.setLineDash([5, 3]);
      oCtx.strokeStyle = color;
      oCtx.lineWidth = 1.5;
      oCtx.beginPath();
      oCtx.moveTo(cx, padT);
      oCtx.lineTo(cx, padT + plotH);
      oCtx.stroke();
      oCtx.restore();

      for (const c of activeChs) {
        if (!ring.visible[c]) continue;
        const v = transformValue(c, ring.series[c][rIdx]);
        if (!Number.isFinite(v)) continue;
        const py = padT + (1 - waveformYRatio(v, yMin, yMax)) * plotH;
        if (py >= padT && py <= padT + plotH) {
          oCtx.fillStyle = channelColor(c);
          oCtx.strokeStyle = pal.bg;
          oCtx.lineWidth = 1.5;
          oCtx.beginPath();
          oCtx.arc(cx, py, 4, 0, Math.PI * 2);
          oCtx.fill();
          oCtx.stroke();
        }
      }

      const tagW = 24;
      const tagH = 16;
      const tx = Math.max(padL + 2, Math.min(padL + plotW - tagW - 2, cx - tagW / 2));
      oCtx.fillStyle = color;
      oCtx.beginPath();
      oCtx.roundRect ? oCtx.roundRect(tx, padT + 2, tagW, tagH, 4) : oCtx.rect(tx, padT + 2, tagW, tagH);
      oCtx.fill();
      oCtx.fillStyle = '#ffffff';
      oCtx.font = 'bold 10px "Cascadia Mono", Consolas, monospace';
      oCtx.textAlign = 'center';
      oCtx.textBaseline = 'middle';
      oCtx.fillText(tag, tx + tagW / 2, padT + 2 + tagH / 2);
    };
    drawVLine(cx1, cStats.r1, pal.cursor1, 'V1');
    drawVLine(cx2, cStats.r2, pal.cursor2, 'V2');
  }

  if (crosshair
      && crosshair.x >= padL && crosshair.x <= padL + plotW
      && crosshair.y >= padT && crosshair.y <= padT + plotH
      && visibleCount > 0) {
    const k = Math.max(0, Math.min(visibleCount - 1, Math.round((crosshair.x - padL) / xStep)));
    const snapX = padL + k * xStep;
    const rIdx = ring.ringIndex(start + k);
    const seqNo = baseSeq + k;
    const rateHz = getEffectiveSampleRateHz();
    const hoverTimeTxt = isUniformTimeBase(rateHz)
      ? fmtAxisTime(((seqNo - (ring.totalSamples - 1)) * 1000) / rateHz, (Math.max(1, visibleCount - 1) * 1000) / rateHz)
      : fmtTime(String(Math.round(ring.timestamps[rIdx]) * 1000));

    oCtx.save();
    oCtx.setLineDash([4, 4]);
    oCtx.strokeStyle = pal.muted;
    oCtx.lineWidth = 1;
    oCtx.beginPath();
    oCtx.moveTo(snapX, padT);
    oCtx.lineTo(snapX, padT + plotH);
    oCtx.moveTo(padL, crosshair.y);
    oCtx.lineTo(padL + plotW, crosshair.y);
    oCtx.stroke();
    oCtx.restore();

    const yRatioHover = 1 - (crosshair.y - padT) / plotH;
    const yValHover = interpolateWaveformRange(yMin, yMax, yRatioHover);
    if (Number.isFinite(yValHover)) {
      const yTxt = fmtCompact(yValHover);
      const pillW = padR - 6;
      const pillH = 18;
      const py = Math.max(padT, Math.min(padT + plotH - pillH, crosshair.y - pillH / 2));
      oCtx.fillStyle = pal.accent;
      oCtx.beginPath();
      oCtx.roundRect ? oCtx.roundRect(padL + plotW + 3, py, pillW, pillH, 4) : oCtx.rect(padL + plotW + 3, py, pillW, pillH);
      oCtx.fill();
      oCtx.fillStyle = '#ffffff';
      oCtx.font = '10.5px "Cascadia Mono", Consolas, monospace';
      oCtx.textAlign = 'left';
      oCtx.textBaseline = 'middle';
      oCtx.fillText(yTxt, padL + plotW + 7, py + pillH / 2);
    }

    if (!dragging || dragging.kind === 'none') {
      const rows = [`#${seqNo}  ${hoverTimeTxt}`];
      for (const c of activeChs) {
        if (!ring.visible[c]) continue;
        const v = transformValue(c, ring.series[c][rIdx]);
        if (!Number.isFinite(v)) continue;
        const py = padT + (1 - waveformYRatio(v, yMin, yMax)) * plotH;
        if (py >= padT && py <= padT + plotH) {
          oCtx.fillStyle = channelColor(c);
          oCtx.beginPath();
          oCtx.arc(snapX, py, 3.5, 0, Math.PI * 2);
          oCtx.fill();
        }
        rows.push({ color: channelColor(c), text: `${channelDisplayName(c)}: ${fmtVal(v)}` });
      }

      oCtx.font = '11px "Cascadia Mono", Consolas, monospace';
      let boxW = oCtx.measureText(rows[0]).width + 20;
      for (let i = 1; i < rows.length; i++) {
        boxW = Math.max(boxW, oCtx.measureText(rows[i].text).width + 30);
      }
      const lineH = 16;
      const boxH = 12 + rows.length * lineH;
      let bx = snapX + 14;
      if (bx + boxW > padL + plotW) bx = snapX - boxW - 14;
      bx = Math.max(padL + 4, bx);
      const by = Math.max(padT + 4, Math.min(padT + plotH - boxH - 4, crosshair.y - boxH / 2));

      oCtx.fillStyle = pal.tooltipBg;
      oCtx.strokeStyle = pal.axis;
      oCtx.lineWidth = 1;
      oCtx.beginPath();
      oCtx.roundRect ? oCtx.roundRect(bx, by, boxW, boxH, 8) : oCtx.rect(bx, by, boxW, boxH);
      oCtx.fill();
      oCtx.stroke();

      oCtx.textAlign = 'left';
      oCtx.textBaseline = 'middle';
      oCtx.fillStyle = pal.muted;
      oCtx.fillText(rows[0], bx + 9, by + 6 + lineH * 0.5);
      for (let i = 1; i < rows.length; i++) {
        const cy = by + 6 + lineH * (i + 0.5);
        oCtx.fillStyle = rows[i].color;
        oCtx.fillRect(bx + 9, cy - 4, 8, 8);
        oCtx.fillStyle = pal.text;
        oCtx.fillText(rows[i].text, bx + 22, cy);
      }
    }
  }
}

function drawCanvas() {
  const canvas = $('wf-canvas');
  if (!canvas || typeof canvas.getContext !== 'function') return;
  const ctx = canvas.getContext('2d', { alpha: false });
  if (!ctx) throw new Error('Canvas 2D unavailable');

  const dimension = (v, fallback, minimum) => Number.isFinite(v) && v > 0 ? Math.min(16384, Math.max(minimum, v)) : fallback;
  if (!(cachedCanvasW > 0 && cachedCanvasH > 0)) refreshCanvasSize();
  const w = dimension(cachedCanvasW || canvas.clientWidth, 640, 240);
  const h = dimension(cachedCanvasH || canvas.clientHeight, 360, 180);
  const rawDpr = typeof window !== 'undefined' ? window.devicePixelRatio : 1;
  const requestedDpr = Number.isFinite(rawDpr) ? Math.min(3, Math.max(1, rawDpr)) : 1;
  const dpr = Math.min(requestedDpr, 8192 / w, 8192 / h, Math.sqrt(16777216 / (w * h)));
  const bw = Math.max(1, Math.floor(w * dpr));
  const bh = Math.max(1, Math.floor(h * dpr));
  const layer = ensureGlLayer(canvas);
  const useWebGL = !!layer;

  if (canvas.width !== bw || canvas.height !== bh) {
    canvas.width = bw;
    canvas.height = bh;
    if (layer) layer.lastBgKey = '';
  }

  const pal = readThemePalette();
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
  const visibleCount = end - start;
  const xStep = plotW / span;
  const rateHz = getEffectiveSampleRateHz();
  const useUniformRate = isUniformTimeBase(rateHz);
  const useTimeAxis = xMode === 'time' && Number.isFinite(metrics.spanMs) && metrics.spanMs > 0 && visibleCount > 1;
  const baseSeq = ring.oldestSeq() + start;
  const newestSeq = ring.totalSamples - 1;
  const isEmpty = ring.count === 0 || !activeChs.length;

  const yLabels = new Array(yTicks + 1);
  for (let i = 0; i <= yTicks; i++) {
    yLabels[i] = fmtCompact(interpolateWaveformRange(yMin, yMax, 1 - i / yTicks));
  }
  const nowFrameMs = typeof performance !== 'undefined' ? performance.now() : Date.now();
  const xModeSig = `${xMode}|${timeBaseMode}|${useUniformRate ? rateHz.toFixed(3) : ''}|${span}|${panOffset}|${paused ? 1 : 0}|${isEmpty ? 1 : 0}|${visibleCount < windowPoints ? visibleCount : ''}`;
  const reuseXLabels = useWebGL && !paused && panOffset === 0 && cachedXLabels
    && cachedXLabelsMode === xModeSig && (nowFrameMs - lastXAxisMs < XAXIS_THROTTLE_MS);
  let xLabels;
  if (reuseXLabels) {
    xLabels = cachedXLabels;
  } else {
    xLabels = new Array(xTicks + 1);
    const axisSpanMs = useUniformRate ? (span * 1000) / rateHz : metrics.spanMs;
    for (let i = 0; i <= xTicks; i++) {
      const ratio = i / xTicks;
      if (useTimeAxis) {
        if (useUniformRate) {
          const exactSeq = baseSeq + ratio * span;
          const relMs = ((exactSeq - newestSeq) * 1000) / rateHz;
          xLabels[i] = fmtAxisTime(relMs, axisSpanMs);
        } else {
          const k = Math.min(visibleCount - 1, Math.max(0, Math.round(ratio * span)));
          const t = ring.timestamps[ring.ringIndex(start + k)];
          const relMs = Number.isFinite(t) && Number.isFinite(metrics.latestTs) ? t - metrics.latestTs : 0;
          xLabels[i] = fmtAxisTime(relMs, metrics.spanMs);
        }
      } else {
        xLabels[i] = `#${Math.max(0, Math.round(baseSeq + ratio * span))}`;
      }
    }
    cachedXLabels = xLabels;
    cachedXLabelsMode = xModeSig;
    lastXAxisMs = nowFrameMs;
  }

  const hoverKey = hoverZone === 'yAxis' || dragging?.kind === 'yAxis' ? 'y'
    : (hoverZone === 'xAxis' || dragging?.kind === 'xAxis' ? 'x' : '');
  const zeroY = (yMin < 0 && yMax > 0) ? waveformYRatio(0, yMin, yMax) : null;
  const zeroPx = (zeroY !== null && zeroY > 0.02 && zeroY < 0.98) ? (Math.round(padT + (1 - zeroY) * plotH) + 0.5) : -1;
  const bgKey = useWebGL
    ? `${bw}|${bh}|${dpr}|${pal.bg}|${pal.grid}|${pal.axis}|${hoverKey}|${isEmpty ? 1 : 0}|${zeroPx}|${yLabels.join(',')}|${xLabels.join(',')}`
    : '';

  if (!useWebGL || layer.lastBgKey !== bgKey) {
    if (useWebGL) layer.lastBgKey = bgKey;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.fillStyle = pal.bg;
    ctx.fillRect(0, 0, w, h);

    if (hoverKey === 'y') {
      ctx.fillStyle = pal.axisHover;
      ctx.fillRect(padL + plotW, padT, padR - 2, plotH);
    } else if (hoverKey === 'x') {
      ctx.fillStyle = pal.axisHover;
      ctx.fillRect(padL, padT + plotH, plotW, padB - 2);
    }

    ctx.font = '11px "Cascadia Mono", Consolas, monospace';
    ctx.lineWidth = 1;

    ctx.save();
    ctx.setLineDash([2, 3]);
    ctx.strokeStyle = pal.grid;
    ctx.beginPath();
    for (let i = 1; i < yTicks; i++) {
      const y = Math.round(padT + (i / yTicks) * plotH) + 0.5;
      ctx.moveTo(padL, y);
      ctx.lineTo(padL + plotW, y);
    }
    for (let i = 1; i < xTicks; i++) {
      const x = Math.round(padL + (i / xTicks) * plotW) + 0.5;
      ctx.moveTo(x, padT);
      ctx.lineTo(x, padT + plotH);
    }
    ctx.stroke();
    ctx.restore();

    ctx.strokeStyle = pal.axis;
    ctx.beginPath();
    for (let i = 0; i <= yTicks; i++) {
      const y = Math.round(padT + (i / yTicks) * plotH) + 0.5;
      if (i === 0 || i === yTicks) {
        ctx.moveTo(padL, y);
        ctx.lineTo(padL + plotW, y);
      }
      ctx.moveTo(padL + plotW, y);
      ctx.lineTo(padL + plotW + 4, y);
    }
    for (let i = 0; i <= xTicks; i++) {
      const x = Math.round(padL + (i / xTicks) * plotW) + 0.5;
      if (i === 0 || i === xTicks) {
        ctx.moveTo(x, padT);
        ctx.lineTo(x, padT + plotH);
      }
      ctx.moveTo(x, padT + plotH);
      ctx.lineTo(x, padT + plotH + 4);
    }
    ctx.stroke();

    ctx.fillStyle = hoverZone === 'yAxis' ? pal.text : pal.muted;
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    for (let i = 0; i <= yTicks; i++) {
      const y = Math.round(padT + (i / yTicks) * plotH) + 0.5;
      ctx.fillText(yLabels[i], padL + plotW + 7, y);
    }

    ctx.fillStyle = hoverZone === 'xAxis' ? pal.text : pal.muted;
    ctx.textBaseline = 'top';
    for (let i = 0; i <= xTicks; i++) {
      const x = Math.round(padL + (i / xTicks) * plotW) + 0.5;
      ctx.textAlign = i === xTicks ? 'right' : i === 0 ? 'left' : 'center';
      ctx.fillText(xLabels[i], x, padT + plotH + 7);
    }

    if (zeroPx >= 0) {
      ctx.strokeStyle = pal.axis;
      ctx.lineWidth = 1.1;
      ctx.beginPath();
      ctx.moveTo(padL, zeroPx);
      ctx.lineTo(padL + plotW, zeroPx);
      ctx.stroke();
    }

    if (isEmpty) {
      ctx.fillStyle = pal.muted;
      ctx.font = '13px system-ui, "Microsoft YaHei UI", sans-serif';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText('等待实时波形数据…（支持 VOFA+ FireWater / JustFloat / 自定义 Hex 帧）', padL + plotW / 2, padT + plotH / 2);
    }
  }

  if (useWebGL) {
    const { glCanvas, gl, ovCanvas, ovCtx } = layer;
    if (glCanvas.width !== bw || glCanvas.height !== bh) {
      glCanvas.width = bw;
      glCanvas.height = bh;
    }
    gl.viewport(0, 0, bw, bh);
    gl.disable(gl.SCISSOR_TEST);
    gl.clearColor(0, 0, 0, 0);
    gl.clear(gl.COLOR_BUFFER_BIT);
    if (!isEmpty && visibleCount > 0) {
      const scX = Math.max(0, Math.floor(padL * dpr));
      const scW = Math.max(1, Math.ceil(plotW * dpr));
      const scH = Math.max(1, Math.ceil(plotH * dpr));
      const scY = Math.max(0, bh - Math.ceil((padT + plotH) * dpr));
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(scX, scY, scW, scH);
      gl.useProgram(layer.prog);
      const slot = layer.vboIdx ^ 1;
      layer.vboIdx = slot;
      gl.bindBuffer(gl.ARRAY_BUFFER, layer.vbos[slot]);
      gl.vertexAttribPointer(layer.aPos, 2, gl.FLOAT, false, 0, 0);
      gl.uniform2f(layer.uScale, 2 / w, -2 / h);
      const draws = layer.draws;
      draws.length = 0;
      let totalFloats = 0;
      for (let i = 0; i < activeChs.length; i++) {
        const c = activeChs[i];
        if (!ring.visible[c]) continue;
        const startF = totalFloats;
        totalFloats = appendSeriesWebGL(layer, startF, c, start, visibleCount, padL, padT, plotW, plotH, span, yMin, yMax);
        if (totalFloats > startF) {
          draws.push(c, startF >> 1, (totalFloats - startF) >> 1);
        }
      }
      if (totalFloats > 0) {
        if (layer.verts.length > layer.vboCaps[slot]) {
          gl.bufferData(gl.ARRAY_BUFFER, layer.verts.byteLength, gl.DYNAMIC_DRAW);
          layer.vboCaps[slot] = layer.verts.length;
        }
        // Single upload into the idle ping-pong VBO: zero buffer reallocation & zero D3D11 stall!
        gl.bufferSubData(gl.ARRAY_BUFFER, 0, layer.verts.subarray(0, totalFloats));
        for (let d = 0; d < draws.length; d += 3) {
          const rgba = hexToRgba(channelColor(draws[d]));
          gl.uniform4f(layer.uColor, rgba[0], rgba[1], rgba[2], rgba[3]);
          gl.drawArrays(gl.TRIANGLES, draws[d + 1], draws[d + 2]);
        }
      }
      gl.disable(gl.SCISSOR_TEST);
    }

    const cStats = isEmpty ? null : getCursorStats();
    const hasHover = !isEmpty && !!(crosshair
      && crosshair.x >= padL && crosshair.x <= padL + plotW
      && crosshair.y >= padT && crosshair.y <= padT + plotH
      && visibleCount > 0);
    if (cStats || hasHover) {
      if (ovCanvas.width !== bw || ovCanvas.height !== bh) {
        ovCanvas.width = bw;
        ovCanvas.height = bh;
      }
      ovCtx.setTransform(dpr, 0, 0, dpr, 0, 0);
      ovCtx.clearRect(0, 0, w, h);
      drawOverlayLayer(ovCtx, activeChs, start, visibleCount, xStep, baseSeq, padL, padR, padT, plotW, plotH, yMin, yMax, pal, cStats);
      layer.ovHasContent = true;
    } else if (layer.ovHasContent) {
      if (ovCanvas.width === bw && ovCanvas.height === bh) {
        ovCtx.setTransform(1, 0, 0, 1, 0, 0);
        ovCtx.clearRect(0, 0, bw, bh);
      }
      layer.ovHasContent = false;
    }
    return;
  }

  if (isEmpty) return;

  // Canvas2D fallback (Node tests / software environments without WebGL):
  // Y is clamped to [padT, padT+plotH] and X is within [padL, padL+plotW], so no expensive ctx.clip() needed.
  const cStats = getCursorStats();
  for (let i = 0; i < activeChs.length; i++) {
    const c = activeChs[i];
    if (!ring.visible[c]) continue;
    drawSeriesCurve(ctx, c, start, visibleCount, padL, padT, plotW, plotH, span, yMin, yMax);
  }
  if (cStats || (crosshair && crosshair.x >= padL && crosshair.x <= padL + plotW && crosshair.y >= padT && crosshair.y <= padT + plotH && visibleCount > 0)) {
    drawOverlayLayer(ctx, activeChs, start, visibleCount, xStep, baseSeq, padL, padR, padT, plotW, plotH, yMin, yMax, pal, cStats);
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
      parts.push(`${timeBaseMode === 'fixed' ? '' : '~'}${fmtFreq(metrics.sampleRateHz)}`);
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
  const dtTxt = Number.isFinite(stats.dtMs) ? fmtCursorDeltaTime(stats.dtMs) : '—';
  const freqTxt = fmtFreq(stats.freqHz);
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
  return { li, card, dot, eyeBtn, nameNode, curNode, minNode, maxNode, vppNode, scaleNode, cursorNode, lastColor: color };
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
    if (it.lastColor !== color) {
      it.lastColor = color;
      it.curNode.style.color = color;
      it.dot.style.backgroundColor = color;
      it.card.style.borderLeftColor = color;
    }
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

function captureQuickTuneTarget() {
  if (quickTuneChannelId && !channelById(quickTuneChannelId)) quickTuneChannelId = '';
  if (quickTuneChannelId) {
    return { channelId: quickTuneChannelId, peerId: selectedPeer(quickTuneChannelId), custom: true };
  }
  return { ...captureSendTarget(), custom: false };
}

export function waveformSendTargetLabel(target = captureQuickTuneTarget()) {
  const ch = channelById(target.channelId);
  if (!ch) {
    return target.custom
      ? '发送至指定通道：未选择'
      : '发送至当前选中通道：未选择（监听设置不改变发送目标）';
  }
  const peer = ch.type === 'tcpServer' ? ` · 对端 ${target.peerId || '未选择'}`
    : ch.type === 'udp' ? ` · ${ch.settings?.remoteAddress || '未设远端'}:${ch.settings?.remotePort || '—'}` : '';
  if (target.custom) return `发送至指定通道：${channelName(ch)}${peer}`;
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
  if ($('wf-timebase')) $('wf-timebase').value = timeBaseMode;
  if ($('wf-fs-wrap')) $('wf-fs-wrap').hidden = timeBaseMode !== 'fixed';
  if ($('wf-fs')) {
    if (document.activeElement !== $('wf-fs') && !sampleRateError) {
      $('wf-fs').value = String(fixedSampleRateHz);
    }
    markField($('wf-fs'), sampleRateError && timeBaseMode === 'fixed');
  }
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
  const txChSel = $('wf-tx-channel');
  if (txChSel) {
    if (quickTuneChannelId && !channelById(quickTuneChannelId)) quickTuneChannelId = '';
    const curSelected = channelById(S.selectedChannelId);
    const followLabel = curSelected ? `跟随当前 (${channelName(curSelected)})` : '跟随当前通道';
    const opts = [option('', followLabel)];
    for (const c of channels()) {
      const running = runtime(c.id)?.state === 'running';
      opts.push(option(c.id, `${running ? '● ' : ''}${channelName(c)}`));
    }
    txChSel.replaceChildren(...opts);
    txChSel.value = quickTuneChannelId;
    txChSel.disabled = locked;
  }
  const tuneTarget = captureQuickTuneTarget();
  const targetTxt = waveformSendTargetLabel(tuneTarget);
  if ($('wf-tx-send')) {
    $('wf-tx-send').disabled = locked;
    $('wf-tx-send').title = targetTxt;
  }
  syncTuneEncodingUi();
  if ($('wf-tx-target')) $('wf-tx-target').textContent = targetTxt;
  if ($('wf-tx-target-brief')) {
    const ch = channelById(tuneTarget.channelId);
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
    title: `${waveformSendTargetLabel(captureQuickTuneTarget())}\n${s.data}`,
    onclick: async () => {
      const note = $('wf-tx-note');
      const target = captureQuickTuneTarget();
      const label = waveformSendTargetLabel(target);
      const epoch = S.projectEpoch;
      const instanceId = S.instanceId;
      const result = await sendMultiSlot(s.slot, s.page, target.custom ? target : null);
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
  const prevCount = ring.count;
  const prevTsMs = prevCount > 0 ? ring.timestamps[ring.ringIndex(prevCount - 1)] : NaN;
  const count = getSourceParser(channelId, source).feedRing(bytes, ring, timestampMs, !paused);
  if (paused || !count) return 0;
  if (count > 1 && Number.isFinite(timestampMs) && Number.isFinite(prevTsMs)) {
    const batchSpanMs = timestampMs - prevTsMs;
    if (batchSpanMs > 0 && batchSpanMs <= 2000) {
      const stored = Math.min(count, ring.count);
      const baseIdx = ring.count - stored;
      const startStep = count - stored;
      const stepMs = batchSpanMs / count;
      for (let i = 0; i < stored; i++) {
        ring.timestamps[ring.ringIndex(baseIdx + i)] = prevTsMs + (startStep + i + 1) * stepMs;
      }
    }
  }
  scheduleDraw(false);
  return count;
}

export function getWaveformSnapshot() {
  ensureListeningContext();
  const active = ring.activeChannels();
  const cStats = getCursorStats();
  return {
    protocol, paused, windowPoints, panOffset, autoScale,
    capacity: ring.capacity, decimals, xMode, cursorMode, tuneExpanded,
    timeBaseMode, fixedSampleRateHz, effectiveSampleRateHz: getEffectiveSampleRateHz(),
    cursors: cStats ? { seq1: cStats.seq1, seq2: cStats.seq2, dSeq: cStats.dSeq, dtMs: cStats.dtMs, freqHz: cStats.freqHz } : null,
    listenChannelId, quickTuneChannelId, effectiveChannelId: effectiveChannelId(), streamCount: parsers.size, resyncCount: resyncSources.size,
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
    csv: ring.toCsv(channelDisplayName, transformValue, csvTimeFormatter()),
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
  cachedXLabels = null;
  renderToolbar();
  return true;
}

export function setWaveformTimeBase(nextMode, sampleRateHz = null) {
  if (nextMode !== 'timestamp' && nextMode !== 'fixed' && nextMode !== 'estimated') return false;
  if (sampleRateHz !== null) {
    const fs = Number(sampleRateHz);
    if (!Number.isFinite(fs) || fs <= 0 || fs > 1e9) return false;
    fixedSampleRateHz = fs;
  }
  sampleRateError = false;
  timeBaseMode = nextMode;
  cachedXLabels = null;
  renderToolbar();
  return true;
}

export function setWaveformSampleRate(hz) {
  const fs = Number(hz);
  if (!Number.isFinite(fs) || fs <= 0 || fs > 1e9) {
    sampleRateError = true;
    renderToolbar();
    return false;
  }
  fixedSampleRateHz = fs;
  sampleRateError = false;
  cachedXLabels = null;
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

export function measureWaveformRiseTime(channelIndex = null) {
  if (ring.count < 2) {
    toast('数据点不足，无法测量 10%→90% 上升时间');
    return { ok: false, reason: '数据点不足' };
  }
  const { start, end } = visibleSlice();
  const count = end - start;
  if (count < 2) {
    toast('当前窗口点数不足');
    return { ok: false, reason: '窗口点数不足' };
  }
  const active = ring.activeChannels();
  const candidates = Number.isInteger(channelIndex)
    ? (active.includes(channelIndex) ? [channelIndex] : [])
    : active.filter((c) => ring.visible[c]);
  if (!candidates.length) {
    toast('没有可见通道可测量');
    return { ok: false, reason: '无可见通道' };
  }

  let best = null;
  const edgeSamples = Math.max(1, Math.min(8, Math.floor(count * 0.1)));
  for (const ch of candidates) {
    const vals = new Float64Array(count);
    let yMin = Infinity;
    let yMax = -Infinity;
    for (let k = 0; k < count; k++) {
      const v = transformValue(ch, ring.series[ch][ring.ringIndex(start + k)]);
      vals[k] = v;
      if (Number.isFinite(v)) {
        if (v < yMin) yMin = v;
        if (v > yMax) yMax = v;
      }
    }
    const fullRange = yMax - yMin;
    if (!Number.isFinite(fullRange) || fullRange <= 1e-12) continue;

    let headSum = 0; let headN = 0;
    for (let k = 0; k < edgeSamples; k++) if (Number.isFinite(vals[k])) { headSum += vals[k]; headN++; }
    let tailSum = 0; let tailN = 0;
    for (let k = count - edgeSamples; k < count; k++) if (Number.isFinite(vals[k])) { tailSum += vals[k]; tailN++; }
    if (!headN || !tailN) continue;
    const y0 = headSum / headN;
    const y1 = tailSum / tailN;
    const delta = y1 - y0;
    if (Math.abs(delta) < fullRange * 0.2) continue;

    const rising = delta > 0;
    const lvl10 = y0 + delta * 0.1;
    const lvl90 = y0 + delta * 0.9;
    const crossed10 = (v) => (rising ? v >= lvl10 : v <= lvl10);
    const crossed90 = (v) => (rising ? v >= lvl90 : v <= lvl90);

    let k90 = -1;
    for (let k = 0; k < count; k++) {
      if (Number.isFinite(vals[k]) && crossed90(vals[k])) { k90 = k; break; }
    }
    if (k90 <= 0) continue;
    let k10 = 0;
    for (let k = k90; k >= 0; k--) {
      if (Number.isFinite(vals[k]) && !crossed10(vals[k])) { k10 = Math.min(k90, k + 1); break; }
    }
    const dN = k90 - k10;
    if (dN <= 0) continue;
    const dy = vals[k90] - vals[k10];
    const score = (dN >= 2 ? 1e6 : 0) + Math.abs(delta) / fullRange * 100 + Math.min(dN, 50);
    if (!best || score > best.score) {
      best = { ch, k10, k90, dN, dy, rising, score };
    }
  }

  if (!best) {
    toast('当前窗口未检测到明显的 10%→90% 阶跃沿');
    return { ok: false, reason: '未检测到阶跃沿' };
  }

  const oldest = ring.oldestSeq();
  cursorMode = 'dual';
  cursorSeq1 = oldest + start + best.k10;
  cursorSeq2 = oldest + start + best.k90;
  cursorRatio1 = count > 1 ? best.k10 / (count - 1) : 0.3;
  cursorRatio2 = count > 1 ? best.k90 / (count - 1) : 0.7;
  cursorPinnedExplicit = true;
  renderToolbar();
  const stats = getCursorStats();
  const edgeLabel = best.rising ? '上升沿' : '下降沿';
  const dtTxt = stats && Number.isFinite(stats.dtMs) ? fmtCursorDeltaTime(stats.dtMs) : '—';
  toast(`已定位 ${channelDisplayName(best.ch)} 10%→90% ${edgeLabel}：ΔN=${best.dN}，Δt=${dtTxt}，ΔY=${fmtVal(best.dy)}`);
  return {
    ok: true,
    channelIndex: best.ch,
    rising: best.rising,
    seq1: cursorSeq1,
    seq2: cursorSeq2,
    dSeq: best.dN,
    dtMs: stats ? stats.dtMs : NaN,
    freqHz: stats ? stats.freqHz : NaN,
    dy: best.dy,
  };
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

export function setWaveformQuickTuneChannel(channelId = '') {
  if (typeof channelId !== 'string' || (channelId && !channelById(channelId))) { toast('快捷调参发送通道不存在'); return false; }
  if (quickTuneChannelId !== channelId) { quickTuneChannelId = channelId; }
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
  lastDomMs = 0;
  domDirty = true;
  if (domFlushTimer) { clearTimeout(domFlushTimer); domFlushTimer = 0; }
  observedListenChannelId = effectiveChannelId();
  resetAllParsers();
  scheduleDraw(true);
}

export function exportWaveformCsv() {
  const csv = ring.toCsv(channelDisplayName, transformValue, csvTimeFormatter());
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
  const target = captureQuickTuneTarget();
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
  $('wf-timebase')?.addEventListener('change', (e) => setWaveformTimeBase(e.target.value));
  const applySampleRateInput = (e) => {
    const raw = String(e.target?.value ?? '').trim();
    if (!raw) {
      sampleRateError = true;
      renderToolbar();
      return;
    }
    setWaveformSampleRate(raw);
  };
  $('wf-fs')?.addEventListener('input', applySampleRateInput);
  $('wf-fs')?.addEventListener('change', applySampleRateInput);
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
  $('wf-cursor-rise')?.addEventListener('click', () => measureWaveformRiseTime());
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
  $('wf-tx-channel')?.addEventListener('change', (e) => setWaveformQuickTuneChannel(e.target.value));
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
      window.addEventListener('resize', () => { refreshCanvasSize(); scheduleDraw(true); });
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
      new ResizeObserver((entries) => {
        const cr = entries && entries[0] && entries[0].contentRect;
        if (cr && cr.width > 0 && cr.height > 0) {
          cachedCanvasW = cr.width;
          cachedCanvasH = cr.height;
        }
        if (isWaveformVisible()) scheduleDraw(true);
      }).observe(canvas);
    }
  }

  on('data', (ev) => {
    if (!ev || ev.direction !== 'rx' || typeof ev.data !== 'string' || ev.channelId !== effectiveChannelId()) return;
    let bytes;
    try { bytes = eventBytes(ev); }
    catch { discardSource(ev.channelId, ev); return; }
    let tsMs = Date.now();
    if (typeof ev.timestampUs === 'string' && /^\d{1,20}$/.test(ev.timestampUs)) {
      const fastNum = ev.timestampUs.length <= 16 ? Number(ev.timestampUs) : NaN;
      const value = fastNum <= 9007199254740991
        ? fastNum / 1000
        : (() => {
            const us = BigInt(ev.timestampUs);
            return Number(us / 1000n) + Number(us % 1000n) / 1000;
          })();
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
      quickTuneChannelId = '';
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
  on('viewChanged', (v) => {
    if (v === 'waveform') {
      lastDrawMs = 0; // draw immediately on next VSync without forced sync layout inside click
      scheduleDraw(true);
    } else {
      if (rafId && typeof cancelAnimationFrame === 'function') { cancelAnimationFrame(rafId); rafId = 0; }
      if (liveDrawTimer) { clearTimeout(liveDrawTimer); liveDrawTimer = 0; }
      if (domFlushTimer) { clearTimeout(domFlushTimer); domFlushTimer = 0; }
    }
  });
  on('themeChanged', () => {
    cachedPalette = null;
    if (glLayer) glLayer.lastBgKey = '';
    if (isWaveformVisible()) scheduleDraw(true);
  });
  on('sync', (next) => { if (next !== 'ready') resetAllParsers(true); renderToolbar(); });
  document.addEventListener('visibilitychange', () => { if (!document.hidden && isWaveformVisible()) { refreshCanvasSize(); scheduleDraw(true); } });

  renderToolbar();
}
