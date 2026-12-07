// can-common.js: ZQWL USB-CANFD shared constants, validation, frame formatting & export helpers.
// Zero DOM dependencies so it can be unit-tested cleanly and shared across channel-dialog & can views.
import { parseHex, toHex } from './util.js';

export const CAN_ARB_BAUDS = [
  1000000, 800000, 500000, 400000, 250000, 200000, 125000, 100000,
  50000, 40000, 25000, 20000, 15000, 10000, 5000,
];

export const CAN_DATA_BAUDS = [
  5000000, 4000000, 2000000, 1000000, 800000, 500000,
  400000, 250000, 200000, 125000, 100000,
];

export const CAN_DEVICE_TYPES = [
  { value: 42, code: 'UCANFD-100', label: 'UCANFD-100（单通道 CANFD）', channelCount: 1, supportsCanFd: true },
  { value: 41, code: 'UCANFD-200', label: 'UCANFD-200（双通道 CANFD）', channelCount: 2, supportsCanFd: true },
  { value: 201, code: 'UCANFD-400', label: 'UCANFD-400（四通道 CANFD）', channelCount: 4, supportsCanFd: true },
  { value: 3, code: 'UCAN-101', label: 'UCAN-101（单通道 CAN）', channelCount: 1, supportsCanFd: false },
  { value: 4, code: 'UCAN-201', label: 'UCAN-201（双通道 CAN）', channelCount: 2, supportsCanFd: false },
  { value: 200, code: 'UCAN-401', label: 'UCAN-401（四通道 CAN）', channelCount: 4, supportsCanFd: false },
  { value: 43, code: 'ZCANFD-MINI', label: 'ZCANFD-MINI（单通道 CANFD）', channelCount: 1, supportsCanFd: true },
];

export const CAN_DLC_LIST = [0, 1, 2, 3, 4, 5, 6, 7, 8];
export const CANFD_DLC_LIST = [0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64];

export const BUS_STATE_META = {
  normal: ['正常', 'good'],
  warning: ['警告', 'warn'],
  passive: ['错误被动', 'warn'],
  busOff: ['总线关闭', 'bad'],
};

export const TX_MODE_TEXT = {
  normal: '正常发送',
  singleShot: '单次发送',
  selfTest: '自发自收',
  singleSelfTest: '单次自发自收',
};

export const CAN_LOAD_COLORS = ['#007aff', '#16a34a', '#d97706', '#9333ea'];

export const CAN_REPEATER_OPTIONS = [
  { value: 'disabled', label: '中继：关' },
  { value: 'ch0ToCh1', label: 'CAN0 → CAN1' },
  { value: 'ch1ToCh0', label: 'CAN1 → CAN0' },
  { value: 'bidirectional', label: 'CAN0 ↔ CAN1' },
];

export function defaultCanGroupItem(sub = 0, supportsCanFd = true) {
  return {
    enabled: true,
    channelIndex: Number(sub) || 0,
    id: 0x100,
    extended: false,
    remote: false,
    canfd: !!supportsCanFd,
    brs: !!supportsCanFd,
    dlc: 8,
    dataHex: '01 02 03 04 05 06 07 08',
    delayMs: 100,
  };
}

export function defaultCanGroupSend(supportsCanFd = true) {
  return {
    periodMs: 1000,
    repeatCount: 1,
    txMode: 0,
    items: [defaultCanGroupItem(0, supportsCanFd)],
  };
}

export function normalizeCanGroupSend(raw, channelCount = 1, supportsCanFd = true) {
  const count = [1, 2, 4].includes(Number(channelCount)) ? Number(channelCount) : 1;
  const src = raw && typeof raw === 'object' ? raw : {};
  const periodNum = Number(src.periodMs);
  const repeatNum = Number(src.repeatCount);
  const modeNum = Number(src.txMode);
  const periodMs = Number.isInteger(periodNum) && periodNum >= 0 && periodNum <= 3600000 ? periodNum : 1000;
  const repeatCount = Number.isInteger(repeatNum) && (repeatNum === -1 || (repeatNum >= 1 && repeatNum <= 10000000)) ? repeatNum : 1;
  const txMode = Number.isInteger(modeNum) && modeNum >= 0 && modeNum <= 3 ? modeNum : 0;

  const rawItems = Array.isArray(src.items) ? src.items.slice(0, 200) : [];
  const items = rawItems.map((it, idx) => {
    const r = it && typeof it === 'object' ? it : {};
    const ch = Number.isInteger(Number(r.channelIndex)) && Number(r.channelIndex) >= 0 && Number(r.channelIndex) < count
      ? Number(r.channelIndex)
      : 0;
    const extended = !!r.extended;
    const maxId = extended ? 0x1FFFFFFF : 0x7FF;
    const rawId = Number(r.id);
    const id = Number.isInteger(rawId) && rawId >= 0 && rawId <= maxId ? rawId : (0x100 + idx) & maxId;
    const canfd = supportsCanFd && !!r.canfd;
    const remote = !canfd && !!r.remote;
    const brs = canfd && !!r.brs;
    const rawDlc = Number(r.dlc);
    let dlc = Number.isInteger(rawDlc) ? rawDlc : 8;
    if (remote) dlc = Math.max(0, Math.min(8, dlc));
    else if (canfd) dlc = CANFD_DLC_LIST.includes(dlc) ? dlc : normalizeCanFdDlc(dlc);
    else dlc = Math.max(0, Math.min(8, dlc));
    const prep = prepareCanData(r.dataHex || '', dlc, remote);
    const delayNum = Number(r.delayMs);
    const delayMs = Number.isInteger(delayNum) && delayNum >= 0 && delayNum <= 60000 ? delayNum : 100;
    return {
      enabled: r.enabled !== false,
      channelIndex: ch,
      id,
      extended,
      remote,
      canfd,
      brs,
      dlc,
      dataHex: prep.error ? toHex(new Uint8Array(remote ? 0 : dlc)) : prep.hex,
      delayMs,
    };
  });
  return { periodMs, repeatCount, txMode, items };
}

export function findCanDeviceType(deviceType) {
  const n = Number(deviceType);
  return CAN_DEVICE_TYPES.find((d) => d.value === n) || null;
}

export function defaultCanSubChannel(supportsCanFd = true) {
  return {
    enabled: true,
    protocol: supportsCanFd ? 'canfd' : 'can',
    canfdStandard: 'iso',
    workMode: 'normal',
    arbBaud: 500000,
    dataBaud: 2000000,
    customBaud: false,
    arbTiming: { brp: 6, tseg1: 14, tseg2: 5, sjw: 1 },
    dataTiming: { brp: 3, tseg1: 6, tseg2: 3, sjw: 1 },
    customBaudString: '',
    resistanceEnabled: false,
    filterEnabled: false,
    filters: [],
  };
}

export function defaultCanFdSettings() {
  return {
    driverMode: 'native',
    portName: '',
    deviceType: 42,
    deviceIndex: 0,
    channelCount: 1,
    saveToFlash: false,
    channels: [defaultCanSubChannel(true)],
  };
}

export function fmtBaudShort(bps) {
  const n = Number(bps);
  if (!Number.isFinite(n) || n <= 0) return '—';
  if (n >= 1000000 && n % 1000000 === 0) return `${n / 1000000}M`;
  if (n >= 1000 && n % 1000 === 0) return `${n / 1000}k`;
  return String(n);
}

export function fmtBaudLabel(bps) {
  const n = Number(bps);
  if (!Number.isFinite(n) || n <= 0) return '—';
  if (n >= 1000000 && n % 1000000 === 0) return `${n / 1000000} Mbps`;
  if (n >= 1000) return `${Number((n / 1000).toFixed(3))} kbps`;
  return `${n} bps`;
}

export function fmtCanId(id, extended) {
  const v = (Number(id) || 0) >>> 0;
  return `0x${v.toString(16).toUpperCase().padStart(extended ? 8 : 3, '0')}`;
}

export function parseCanHexId(text, extended) {
  const raw = String(text ?? '').trim();
  if (!raw) return { error: '请输入帧 ID（十六进制）' };
  const stripped = raw.startsWith('0x') || raw.startsWith('0X') ? raw.slice(2) : raw;
  if (!/^[0-9A-Fa-f]{1,8}$/.test(stripped)) return { error: '帧 ID 须为 1–8 位十六进制数字' };
  const value = parseInt(stripped, 16);
  const max = extended ? 0x1FFFFFFF : 0x7FF;
  if (!Number.isSafeInteger(value) || value < 0 || value > max) {
    return { error: extended ? '扩展帧 ID 范围为 0x0–0x1FFFFFFF' : '标准帧 ID 范围为 0x0–0x7FF' };
  }
  return { value };
}

export function normalizeCanFdDlc(len) {
  const n = Number(len) || 0;
  if (n <= 8) return Math.max(0, n);
  if (n <= 12) return 12;
  if (n <= 16) return 16;
  if (n <= 20) return 20;
  if (n <= 24) return 24;
  if (n <= 32) return 32;
  if (n <= 48) return 48;
  return 64;
}

export function prepareCanData(dataHex, dlc, remote) {
  const len = Number(dlc) || 0;
  if (remote) {
    return { bytes: new Uint8Array(0), hex: '', error: null };
  }
  const parsed = parseHex(String(dataHex ?? ''));
  if (parsed.error) return { error: parsed.error };
  if (parsed.bytes.length > len) {
    return { error: `数据共 ${parsed.bytes.length} 字节，超出帧长度 ${len}` };
  }
  const padded = new Uint8Array(len);
  padded.set(parsed.bytes, 0);
  return { bytes: padded, hex: toHex(padded), error: null };
}

export function incrementCanId(id, extended) {
  const mask = extended ? 0x1FFFFFFF : 0x7FF;
  return (((Number(id) || 0) + 1) & mask) >>> 0;
}

export function incrementCanDataLe(bytes) {
  const out = new Uint8Array(bytes);
  const limit = Math.min(out.length, 8);
  for (let i = 0; i < limit; i++) {
    out[i] = (out[i] + 1) & 0xFF;
    if (out[i] !== 0) break;
  }
  return out;
}

export function canMergeKey(row) {
  return `${row.subChannel}|${row.direction}|${row.format}|${row.id}`;
}

export function canProtoLabel(row) {
  if (row.protocol === 'canfd') return row.brs ? 'CANFD+BRS' : 'CANFD';
  return 'CAN';
}

function csvCell(v) {
  const s = String(v ?? '');
  return /[",\r\n]/.test(s) ? `"${s.replaceAll('"', '""')}"` : s;
}

export function formatCanCsv(rows, merged = false) {
  const header = [
    merged ? '次数' : '序号', '时间', '方向', '通道', '帧ID',
    '帧类型', '帧格式', '协议类型', '长度', '数据(HEX)',
  ];
  const lines = [header.map(csvCell).join(',')];
  for (const r of rows) {
    lines.push([
      merged ? r.count : r.seq,
      r.timeText,
      r.direction === 'tx' ? 'TX' : 'RX',
      `CAN${r.subChannel}`,
      r.idHex,
      r.frameType === 'remote' ? '远程帧' : '数据帧',
      r.format === 'extended' ? '扩展帧' : '标准帧',
      canProtoLabel(r),
      r.dlc,
      r.dataHex || '',
    ].map(csvCell).join(','));
  }
  return `\uFEFF${lines.join('\r\n')}\r\n`;
}

export function formatCanTxt(rows, merged = false) {
  const header = `${(merged ? '次数' : '序号').padEnd(8)} ${'时间'.padEnd(13)} ${'方向'.padEnd(4)} ${'通道'.padEnd(5)} ${'帧ID'.padEnd(11)} ${'帧类型'.padEnd(6)} ${'帧格式'.padEnd(6)} ${'协议类型'.padEnd(10)} ${'长度'.padEnd(4)} 数据(HEX)`;
  const lines = [header];
  for (const r of rows) {
    const first = String(merged ? r.count : r.seq).padEnd(8);
    const t = String(r.timeText).padEnd(13);
    const dir = (r.direction === 'tx' ? 'TX' : 'RX').padEnd(4);
    const ch = `CAN${r.subChannel}`.padEnd(5);
    const id = String(r.idHex).padEnd(11);
    const ftype = (r.frameType === 'remote' ? '远程帧' : '数据帧').padEnd(4);
    const fmt = (r.format === 'extended' ? '扩展帧' : '标准帧').padEnd(4);
    const proto = canProtoLabel(r).padEnd(10);
    const dlc = String(r.dlc).padEnd(4);
    lines.push(`${first} ${t} ${dir} ${ch} ${id} ${ftype} ${fmt} ${proto} ${dlc} ${r.dataHex || ''}`);
  }
  return `${lines.join('\r\n')}\r\n`;
}

export function formatCanErrorCsv(rows) {
  const header = ['序号', '时间', '通道', '总线状态', 'TEC', 'REC', '说明'];
  const lines = [header.map(csvCell).join(',')];
  for (const r of rows) {
    lines.push([
      r.seq,
      r.timeText,
      `CAN${r.subChannel}`,
      (BUS_STATE_META[r.busState] && BUS_STATE_META[r.busState][0]) || r.busState || '',
      r.txErrorCount ?? 0,
      r.rxErrorCount ?? 0,
      r.detail || '',
    ].map(csvCell).join(','));
  }
  return `\uFEFF${lines.join('\r\n')}\r\n`;
}
