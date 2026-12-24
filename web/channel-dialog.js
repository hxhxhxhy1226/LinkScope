// channel-dialog.js: 两步式添加/编辑通道 (docs/API.md §4, §5).
// Step 1 selects from the 5 backend-supported channel types; Step 2 configures parameters.
// Editing an existing channel or pre-filling a port jumps straight to Step 2.
import { $, el, svgEl, option, intField, toast } from './util.js';
import { api, seg, errorText } from './api.js';
import { S, emit, select, isLocked } from './state.js';
import { TYPE_TEXT, TYPE_DESC, TYPE_ICON_SHAPES } from './labels.js';
import { openDialog, closeDialog } from './dialogs.js';
import {
  CAN_ARB_BAUDS, CAN_DATA_BAUDS, CAN_DEVICE_TYPES,
  findCanDeviceType, defaultCanSubChannel, defaultCanFdSettings, fmtBaudLabel,
} from './can-common.js';

const TYPES = ['serial', 'jlinkRtt', 'tcpClient', 'tcpServer', 'udp', 'canFd'];
const BAUD_PRESETS = new Set(['1200', '2400', '4800', '9600', '19200', '38400', '57600', '115200', '230400', '460800', '921600', '1000000', '1500000', '2000000', '3000000', '4000000', '6000000', '12000000']);
const RTT_SPEED_PRESETS = new Set(['100', '500', '1000', '2000', '4000', '8000', '12000', '20000', '50000']);
const CUSTOM_FIELDS = {
  'ch-baud': { presets: BAUD_PRESETS, input: 'ch-baud-custom' },
  'ch-rtt-speed': { presets: RTT_SPEED_PRESETS, input: 'ch-rtt-speed-custom' },
};
const LAST_RTT_STORAGE_KEY = 'linkscope.lastJLinkRtt';

function loadLastRttConfig() {
  try {
    if (typeof localStorage !== 'undefined') {
      const raw = localStorage.getItem(LAST_RTT_STORAGE_KEY);
      if (raw) {
        const parsed = JSON.parse(raw);
        if (parsed && typeof parsed === 'object') return parsed;
      }
    }
  } catch {
    // ignore storage errors and fall back to backend snapshot preference
  }
  return S.lastJLinkRtt && typeof S.lastJLinkRtt === 'object' ? S.lastJLinkRtt : null;
}

function saveLastRttConfig(settings) {
  if (!settings || typeof settings !== 'object') return;
  const prev = loadLastRttConfig() || {};
  const mode = settings.mode === 'bridge' ? 'bridge' : 'usb';
  const next = {
    mode,
    usb: prev.usb && typeof prev.usb === 'object' ? { ...prev.usb } : {},
    bridge: prev.bridge && typeof prev.bridge === 'object' ? { ...prev.bridge } : {},
  };
  if (mode === 'usb') {
    next.usb = {
      device: String(settings.device || ''),
      interface: String(settings.interface || 'SWD'),
      speedKHz: Number(settings.speedKHz) || 4000,
      serialNumber: String(settings.serialNumber || ''),
      rttAddress: String(settings.rttAddress || ''),
      connectTimeoutMs: Number(settings.connectTimeoutMs) || 10000,
    };
  } else {
    next.bridge = {
      host: String(settings.host || '127.0.0.1'),
      port: Number(settings.port) || 19021,
      rttAddress: String(settings.rttAddress || ''),
      connectTimeoutMs: Number(settings.connectTimeoutMs) || 3000,
    };
  }
  S.lastJLinkRtt = next;
  try {
    if (typeof localStorage === 'undefined') return;
    localStorage.setItem(LAST_RTT_STORAGE_KEY, JSON.stringify(next));
  } catch {
    // ignore storage quota / privacy mode errors
  }
}
const FIELDS = {
  serial: { portName: 'ch-port', baudRate: 'ch-baud', dataBits: 'ch-databits', parity: 'ch-parity', stopBits: 'ch-stopbits', flowControl: 'ch-flow' },
  tcpClient: { host: 'ch-host', port: 'ch-tport', connectTimeoutMs: 'ch-ctimeout' },
  tcpServer: { localAddress: 'ch-saddr', localPort: 'ch-sport' },
  udp: { localAddress: 'ch-uaddr', localPort: 'ch-uport', remoteAddress: 'ch-raddr', remotePort: 'ch-rport' },
  'rtt-usb': { device: 'ch-rtt-device', interface: 'ch-rtt-interface', speedKHz: 'ch-rtt-speed', serialNumber: 'ch-rtt-serial', rttAddress: 'ch-rtt-addr', connectTimeoutMs: 'ch-rtt-usb-timeout' },
  'rtt-bridge': { host: 'ch-rtt-host', port: 'ch-rtt-port', rttAddress: 'ch-rtt-bridge-addr', connectTimeoutMs: 'ch-rtt-bridge-timeout' },
};
const COMMON = { displayName: 'ch-name', type: 'ch-type' };
const DEFAULTS = {
  serial: { portName: '', baudRate: 115200, dataBits: 8, parity: 'none', stopBits: 1, flowControl: 'none' },
  tcpClient: { host: '', port: '', connectTimeoutMs: 3000 },
  tcpServer: { localAddress: '127.0.0.1', localPort: '' },
  udp: { localAddress: '127.0.0.1', localPort: '', remoteAddress: '', remotePort: '' },
  'rtt-usb': { device: '', interface: 'SWD', speedKHz: 4000, serialNumber: '', rttAddress: '', connectTimeoutMs: 10000 },
  'rtt-bridge': { host: '127.0.0.1', port: 19021, rttAddress: '', connectTimeoutMs: 3000 },
};
const OCTET = '(25[0-5]|2[0-4]\\d|1\\d\\d|[1-9]?\\d)';
const IPV4 = new RegExp(`^${OCTET}(\\.${OCTET}){3}$`);
const isIp = (s) => IPV4.test(s) || (s.includes(':') && /^[0-9A-Fa-f:.]+$/.test(s));
const isHost = (s) => isIp(s) || (s.length > 0 && s.length <= 253 && !s.endsWith('.') &&
  s.split('.').every((label) => /^[A-Za-z0-9_](?:[A-Za-z0-9_-]{0,61}[A-Za-z0-9_])?$/.test(label)));

function isValidRttAddress(raw) {
  const m = /^0[xX]([0-9A-Fa-f]{1,8})(?: 0[xX]([0-9A-Fa-f]{1,8}))?$/.exec(raw);
  if (!m) return false;
  if (m[2] !== undefined && /^0+$/.test(m[2])) return false;
  return true;
}

let editing = null; // channel being edited; null while adding
let saving = false;
let dialogVersion = 0;
let step = 1;
let canDraft = defaultCanFdSettings();
let activeCanSub = 0;
let pendingSerialCanSwitch = null;
const typeCards = new Map();

// J-Link 目标芯片选择器状态（仿官方 Target Device Settings）
const JDEV_QUICK_MANUS = ['ST', 'GigaDevice', 'NXP', 'Nordic Semi', 'ArteryTek', 'Geehy', 'TI', 'Renesas', 'Infineon', 'Microchip'];
const JDEV_CLIENT_FALLBACK = [
  { manufacturer: 'ST', name: 'STM32F103C8', core: 'Cortex-M3', flashKB: 64, ramKB: 20 },
  { manufacturer: 'ST', name: 'STM32F103CB', core: 'Cortex-M3', flashKB: 128, ramKB: 20 },
  { manufacturer: 'ST', name: 'STM32F103RC', core: 'Cortex-M3', flashKB: 256, ramKB: 48 },
  { manufacturer: 'ST', name: 'STM32F103ZE', core: 'Cortex-M3', flashKB: 512, ramKB: 64 },
  { manufacturer: 'ST', name: 'STM32F401CC', core: 'Cortex-M4', flashKB: 256, ramKB: 64 },
  { manufacturer: 'ST', name: 'STM32F407VG', core: 'Cortex-M4', flashKB: 1024, ramKB: 128 },
  { manufacturer: 'ST', name: 'STM32F407ZG', core: 'Cortex-M4', flashKB: 1024, ramKB: 128 },
  { manufacturer: 'ST', name: 'STM32F411CE', core: 'Cortex-M4', flashKB: 512, ramKB: 128 },
  { manufacturer: 'ST', name: 'STM32F429IG', core: 'Cortex-M4', flashKB: 1024, ramKB: 192 },
  { manufacturer: 'ST', name: 'STM32G070RB', core: 'Cortex-M0+', flashKB: 128, ramKB: 36 },
  { manufacturer: 'ST', name: 'STM32G431CB', core: 'Cortex-M4', flashKB: 128, ramKB: 32 },
  { manufacturer: 'ST', name: 'STM32G474RE', core: 'Cortex-M4', flashKB: 512, ramKB: 128 },
  { manufacturer: 'ST', name: 'STM32H743VI', core: 'Cortex-M7', flashKB: 2048, ramKB: 512 },
  { manufacturer: 'ST', name: 'STM32H750VB', core: 'Cortex-M7', flashKB: 128, ramKB: 512 },
  { manufacturer: 'ST', name: 'STM32L476RG', core: 'Cortex-M4', flashKB: 1024, ramKB: 96 },
  { manufacturer: 'ST', name: 'STM32U575VI', core: 'Cortex-M33', flashKB: 2048, ramKB: 768 },
  { manufacturer: 'GigaDevice', name: 'GD32F103C8', core: 'Cortex-M3', flashKB: 64, ramKB: 20 },
  { manufacturer: 'GigaDevice', name: 'GD32F303RC', core: 'Cortex-M4', flashKB: 256, ramKB: 48 },
  { manufacturer: 'GigaDevice', name: 'GD32F407VG', core: 'Cortex-M4', flashKB: 1024, ramKB: 192 },
  { manufacturer: 'ArteryTek', name: 'AT32F403ACGT7', core: 'Cortex-M4', flashKB: 1024, ramKB: 96 },
  { manufacturer: 'Geehy', name: 'APM32F103CB', core: 'Cortex-M3', flashKB: 128, ramKB: 20 },
  { manufacturer: 'Nordic Semi', name: 'nRF52832_xxAA', core: 'Cortex-M4', flashKB: 512, ramKB: 64 },
  { manufacturer: 'Nordic Semi', name: 'nRF52840_xxAA', core: 'Cortex-M4', flashKB: 1024, ramKB: 256 },
  { manufacturer: 'NXP', name: 'MIMXRT1062xxx6A', core: 'Cortex-M7', flashKB: 0, ramKB: 1024 },
  { manufacturer: 'Raspberry Pi', name: 'RP2040_M0_0', core: 'Cortex-M0+', flashKB: 2048, ramKB: 264 },
];
let jdevSelected = null;
let jdevRowsData = [];
let jdevSelectedIdx = -1;
let jdevReqSeq = 0;
let jdevDebounce = 0;
let jdevFacetsLoaded = false;

const type = () => $('ch-type').value;
const fieldGroup = () => (type() === 'jlinkRtt' ? `rtt-${$('ch-rtt-mode').value}` : type());

function syncTypeCards() {
  const cur = type();
  for (const [t, card] of typeCards) {
    const active = t === cur;
    card.classList.toggle('sel', active);
    card.setAttribute('aria-pressed', String(active));
  }
}

function updateDialogTitle() {
  const label = TYPE_TEXT[type()] || type();
  $('chdlg-title').textContent = editing ? '编辑通道' : (step === 1 ? '添加通道' : `配置 ${label}`);
  const sub = $('chdlg-sub');
  if (sub) {
    sub.textContent = editing
      ? '修改通道连接参数（通道处于停止态时生效）'
      : (step === 1 ? '选择一种通讯接口类型' : '填写连接参数，稍后可随时修改');
  }
}

function setStep(nextStep) {
  step = nextStep;
  const s1 = $('ch-step1');
  const s2 = $('ch-step2');
  const stepsBar = $('ch-steps');
  const ind1 = $('ch-step-ind-1');
  const ind2 = $('ch-step-ind-2');
  const backBtn = $('ch-back');
  const nextBtn = $('ch-next');
  const saveBtn = $('ch-save');
  if (s1) s1.hidden = step !== 1;
  if (s2) s2.hidden = step !== 2;
  if (stepsBar) stepsBar.hidden = !!editing;
  if (ind1) {
    ind1.classList.toggle('on', step === 1);
    ind1.classList.toggle('done', step === 2);
  }
  if (ind2) ind2.classList.toggle('on', step === 2);
  if (backBtn) backBtn.hidden = !!editing || step !== 2;
  if (nextBtn) nextBtn.hidden = !!editing || step !== 1;
  if (saveBtn) {
    saveBtn.hidden = !editing && step !== 2;
    saveBtn.textContent = editing ? '保存' : '添加通道';
  }
  updateDialogTitle();
}

function cloneCanSettings(raw) {
  const base = defaultCanFdSettings();
  if (!raw || typeof raw !== 'object') return base;
  const count = [1, 2, 4].includes(Number(raw.channelCount)) ? Number(raw.channelCount) : 1;
  const spec = findCanDeviceType(raw.deviceType);
  const channels = [];
  for (let i = 0; i < count; i++) {
    const src = Array.isArray(raw.channels) ? raw.channels[i] : null;
    const def = defaultCanSubChannel(spec ? spec.supportsCanFd : true);
    channels.push({
      ...def,
      ...(src || {}),
      arbTiming: { ...def.arbTiming, ...((src && src.arbTiming) || {}) },
      dataTiming: { ...def.dataTiming, ...((src && src.dataTiming) || {}) },
      filters: Array.isArray(src && src.filters) ? src.filters.map((f) => ({ ...f })) : [],
    });
  }
  const copy = {
    driverMode: raw.driverMode === 'zlgcan' ? 'zlgcan' : 'native',
    portName: raw.portName || '',
    deviceType: Number(raw.deviceType || 42),
    deviceIndex: Number(raw.deviceIndex || 0),
    channelCount: count,
    saveToFlash: !!raw.saveToFlash,
    channels,
  };
  if (raw.groupSend && typeof raw.groupSend === 'object') {
    copy.groupSend = JSON.parse(JSON.stringify(raw.groupSend));
  }
  return copy;
}

function populateCanDeviceTypeSelect() {
  const sel = $('ch-can-devtype');
  if (!sel || sel.children.length === CAN_DEVICE_TYPES.length) return;
  sel.replaceChildren(...CAN_DEVICE_TYPES.map((d) => option(String(d.value), d.label)));
}

function resizeCanDraftChannels(nextCount, forceProto = false) {
  const count = [1, 2, 4].includes(Number(nextCount)) ? Number(nextCount) : 1;
  const spec = findCanDeviceType(canDraft.deviceType);
  const fdOk = spec ? spec.supportsCanFd : true;
  canDraft.channelCount = count;
  while (canDraft.channels.length < count) {
    canDraft.channels.push(defaultCanSubChannel(fdOk));
  }
  if (canDraft.channels.length > count) {
    canDraft.channels.length = count;
  }
  if (forceProto && !fdOk) {
    for (const c of canDraft.channels) c.protocol = 'can';
  }
  if (activeCanSub >= count) activeCanSub = 0;
}

function saveCurrentCanSubFromDom() {
  const cur = canDraft.channels[activeCanSub];
  if (!cur || !$('ch-can-sub-proto')) return;
  const readNum = (id, fallback) => {
    const node = $(id);
    if (!node) return fallback;
    const v = Number(node.value);
    return Number.isFinite(v) ? v : fallback;
  };
  cur.enabled = $('ch-can-sub-en') ? !!$('ch-can-sub-en').checked : true;
  cur.protocol = $('ch-can-sub-proto').value === 'can' ? 'can' : 'canfd';
  cur.canfdStandard = $('ch-can-sub-std').value === 'nonIso' ? 'nonIso' : 'iso';
  cur.workMode = $('ch-can-sub-work').value === 'listenOnly' ? 'listenOnly' : 'normal';
  cur.resistanceEnabled = $('ch-can-sub-res') ? !!$('ch-can-sub-res').checked : false;
  cur.arbBaud = readNum('ch-can-sub-arb', cur.arbBaud);
  cur.dataBaud = readNum('ch-can-sub-data', cur.dataBaud);
  cur.customBaud = $('ch-can-sub-custom') ? !!$('ch-can-sub-custom').checked : false;
  cur.arbTiming = {
    brp: readNum('ch-can-sub-abr', cur.arbTiming.brp),
    tseg1: readNum('ch-can-sub-at1', cur.arbTiming.tseg1),
    tseg2: readNum('ch-can-sub-at2', cur.arbTiming.tseg2),
    sjw: readNum('ch-can-sub-asjw', cur.arbTiming.sjw),
  };
  cur.dataTiming = {
    brp: readNum('ch-can-sub-dbr', cur.dataTiming.brp),
    tseg1: readNum('ch-can-sub-dt1', cur.dataTiming.tseg1),
    tseg2: readNum('ch-can-sub-dt2', cur.dataTiming.tseg2),
    sjw: readNum('ch-can-sub-dsjw', cur.dataTiming.sjw),
  };
  cur.customBaudString = ($('ch-can-sub-zlgstr')?.value || '').trim();
  if ($('ch-can-sub-flten')) cur.filterEnabled = !!$('ch-can-sub-flten').checked;
}

function syncCanFormConstraints() {
  const drv = $('ch-can-driver')?.value || 'native';
  canDraft.driverMode = drv;
  const portNode = $('ch-can-port');
  if (portNode) {
    portNode.placeholder = drv === 'native' ? '例如 COM5（原生模式必填）' : '可选，例如 COM5';
  }
  const protoSel = $('ch-can-sub-proto');
  const stdSel = $('ch-can-sub-std');
  const workSel = $('ch-can-sub-work');
  const dataSel = $('ch-can-sub-data');
  const customChk = $('ch-can-sub-custom');
  const timingWrap = $('ch-can-sub-timing');
  if (!protoSel || !stdSel || !workSel || !dataSel || !customChk) return;

  const isNative = drv === 'native';
  for (const o of stdSel.children) {
    if (o.value === 'nonIso') o.disabled = false;
  }
  for (const o of workSel.children) {
    if (o.value === 'listenOnly') o.disabled = isNative;
  }
  if (isNative) {
    if (workSel.value === 'listenOnly') workSel.value = 'normal';
  }
  const isCanFd = protoSel.value === 'canfd';
  stdSel.disabled = !isCanFd;
  dataSel.disabled = !isCanFd;

  if (activeCanSub === 3) {
    customChk.checked = false;
    customChk.disabled = true;
  } else {
    customChk.disabled = false;
  }
  if (timingWrap) timingWrap.hidden = !customChk.checked;
}

function renderCanSubSection() {
  const tabs = $('ch-can-sub-tabs');
  const body = $('ch-can-sub-body');
  if (!tabs || !body) return;
  const count = canDraft.channelCount;
  tabs.hidden = count <= 1;
  tabs.replaceChildren(...Array.from({ length: count }, (_, i) => el('button', {
    type: 'button',
    class: 'small pill-toggle',
    role: 'tab',
    'aria-selected': String(i === activeCanSub),
    'aria-pressed': String(i === activeCanSub),
    text: `CAN${i}`,
    onclick: () => {
      saveCurrentCanSubFromDom();
      activeCanSub = i;
      renderCanSubSection();
      clearError();
    },
  })));

  const sub = canDraft.channels[activeCanSub] || defaultCanSubChannel(true);
  const fld = (forId, label, ctl, cls = 'fld') => el('div', { class: cls },
    el('label', { for: forId, class: 'fl', text: label }), ctl);

  const protoSel = el('select', {
    id: 'ch-can-sub-proto',
    value: sub.protocol,
    onchange: () => { syncCanFormConstraints(); saveCurrentCanSubFromDom(); },
  }, option('canfd', 'CANFD', sub.protocol === 'canfd'), option('can', '经典 CAN', sub.protocol === 'can'));

  const stdSel = el('select', {
    id: 'ch-can-sub-std',
    value: sub.canfdStandard,
    onchange: () => saveCurrentCanSubFromDom(),
  }, option('iso', 'ISO CANFD', sub.canfdStandard === 'iso'), option('nonIso', 'Non-ISO CANFD', sub.canfdStandard === 'nonIso'));

  const workSel = el('select', {
    id: 'ch-can-sub-work',
    value: sub.workMode,
    onchange: () => saveCurrentCanSubFromDom(),
  }, option('normal', '正常模式', sub.workMode === 'normal'), option('listenOnly', '只听模式（需 zlgcan）', sub.workMode === 'listenOnly'));

  const arbSel = el('select', {
    id: 'ch-can-sub-arb',
    class: 'mono',
    value: String(sub.arbBaud),
    onchange: () => saveCurrentCanSubFromDom(),
  }, ...CAN_ARB_BAUDS.map((b) => option(String(b), fmtBaudLabel(b), Number(sub.arbBaud) === b)));

  const dataSel = el('select', {
    id: 'ch-can-sub-data',
    class: 'mono',
    value: String(sub.dataBaud),
    onchange: () => saveCurrentCanSubFromDom(),
  }, ...CAN_DATA_BAUDS.map((b) => option(String(b), fmtBaudLabel(b), Number(sub.dataBaud) === b)));

  const enChk = el('input', { type: 'checkbox', id: 'ch-can-sub-en', onchange: () => saveCurrentCanSubFromDom() });
  enChk.checked = sub.enabled !== false;
  const resChk = el('input', { type: 'checkbox', id: 'ch-can-sub-res', onchange: () => saveCurrentCanSubFromDom() });
  resChk.checked = !!sub.resistanceEnabled;

  const customChk = el('input', {
    type: 'checkbox',
    id: 'ch-can-sub-custom',
    onchange: () => { syncCanFormConstraints(); saveCurrentCanSubFromDom(); },
  });
  customChk.checked = !!sub.customBaud && activeCanSub !== 3;

  const calcBtn = el('button', {
    type: 'button',
    id: 'ch-can-sub-calc',
    class: 'small btn-plain',
    text: '60 MHz 计算器…',
    onclick: () => emit('openCanCalculator', {
      arbBaud: Number(arbSel.value) || 500000,
      dataBaud: Number(dataSel.value) || 2000000,
      onApply: (arbTiming, dataTiming, customBaudString) => {
        if ($('ch-can-sub-custom') && activeCanSub !== 3) $('ch-can-sub-custom').checked = true;
        if (arbTiming) {
          if ($('ch-can-sub-abr')) $('ch-can-sub-abr').value = String(arbTiming.brp);
          if ($('ch-can-sub-at1')) $('ch-can-sub-at1').value = String(arbTiming.tseg1);
          if ($('ch-can-sub-at2')) $('ch-can-sub-at2').value = String(arbTiming.tseg2);
          if ($('ch-can-sub-asjw')) $('ch-can-sub-asjw').value = String(arbTiming.sjw);
        }
        if (dataTiming) {
          if ($('ch-can-sub-dbr')) $('ch-can-sub-dbr').value = String(dataTiming.brp);
          if ($('ch-can-sub-dt1')) $('ch-can-sub-dt1').value = String(dataTiming.tseg1);
          if ($('ch-can-sub-dt2')) $('ch-can-sub-dt2').value = String(dataTiming.tseg2);
          if ($('ch-can-sub-dsjw')) $('ch-can-sub-dsjw').value = String(dataTiming.sjw);
        }
        if (customBaudString && $('ch-can-sub-zlgstr')) $('ch-can-sub-zlgstr').value = customBaudString;
        syncCanFormConstraints();
        saveCurrentCanSubFromDom();
      },
    }),
  });

  const numIn = (id, min, max, val) => el('input', {
    id, type: 'number', min, max, value: String(val), class: 'mono', oninput: () => saveCurrentCanSubFromDom(),
  });

  const timingBox = el('div', { id: 'ch-can-sub-timing', class: 'form-grid cfg-grid wide', hidden: !customChk.checked },
    fld('ch-can-sub-abr', '仲裁 BRP (1–1024)', numIn('ch-can-sub-abr', 1, 1024, sub.arbTiming.brp)),
    fld('ch-can-sub-at1', '仲裁 TSEG1 (1–16)', numIn('ch-can-sub-at1', 1, 16, sub.arbTiming.tseg1)),
    fld('ch-can-sub-at2', '仲裁 TSEG2 (1–8)', numIn('ch-can-sub-at2', 1, 8, sub.arbTiming.tseg2)),
    fld('ch-can-sub-asjw', '仲裁 SJW (1–4)', numIn('ch-can-sub-asjw', 1, 4, sub.arbTiming.sjw)),
    fld('ch-can-sub-dbr', '数据 BRP (1–1024)', numIn('ch-can-sub-dbr', 1, 1024, sub.dataTiming.brp)),
    fld('ch-can-sub-dt1', '数据 TSEG1 (1–16)', numIn('ch-can-sub-dt1', 1, 16, sub.dataTiming.tseg1)),
    fld('ch-can-sub-dt2', '数据 TSEG2 (1–8)', numIn('ch-can-sub-dt2', 1, 8, sub.dataTiming.tseg2)),
    fld('ch-can-sub-dsjw', '数据 SJW (1–4)', numIn('ch-can-sub-dsjw', 1, 4, sub.dataTiming.sjw)),
    fld('ch-can-sub-zlgstr', 'ZLG 自定义波特率字符串（可选）', el('div', { class: 'with-btn' },
      el('input', {
        id: 'ch-can-sub-zlgstr', class: 'mono', value: sub.customBaudString || '',
        placeholder: '(60,03800E05,01800803)', oninput: () => saveCurrentCanSubFromDom(),
      }),
      el('button', {
        type: 'button',
        id: 'ch-can-sub-parse',
        class: 'small btn-plain',
        text: '反解填入',
        onclick: async () => {
          const raw = ($('ch-can-sub-zlgstr')?.value || '').trim();
          if (!raw) { toast('请先输入自定义波特率字符串'); return; }
          try {
            const { data } = await api('POST', '/can/calc-baud', { customBaudString: raw });
            if (activeCanSub !== 3 && $('ch-can-sub-custom')) $('ch-can-sub-custom').checked = true;
            if (data.arbTiming) {
              if ($('ch-can-sub-abr')) $('ch-can-sub-abr').value = String(data.arbTiming.brp);
              if ($('ch-can-sub-at1')) $('ch-can-sub-at1').value = String(data.arbTiming.tseg1);
              if ($('ch-can-sub-at2')) $('ch-can-sub-at2').value = String(data.arbTiming.tseg2);
              if ($('ch-can-sub-asjw')) $('ch-can-sub-asjw').value = String(data.arbTiming.sjw);
            }
            if (data.dataTiming) {
              if ($('ch-can-sub-dbr')) $('ch-can-sub-dbr').value = String(data.dataTiming.brp);
              if ($('ch-can-sub-dt1')) $('ch-can-sub-dt1').value = String(data.dataTiming.tseg1);
              if ($('ch-can-sub-dt2')) $('ch-can-sub-dt2').value = String(data.dataTiming.tseg2);
              if ($('ch-can-sub-dsjw')) $('ch-can-sub-dsjw').value = String(data.dataTiming.sjw);
            }
            if (data.customBaudString && $('ch-can-sub-zlgstr')) $('ch-can-sub-zlgstr').value = data.customBaudString;
            syncCanFormConstraints();
            saveCurrentCanSubFromDom();
            toast('已反解并填入位定时参数');
          } catch (err) {
            showError('settings.customBaudString', errorText(err), 'canFd');
          }
        },
      })), 'fld wide'));

  const fltChk = el('input', {
    type: 'checkbox',
    id: 'ch-can-sub-flten',
    onchange: () => saveCurrentCanSubFromDom(),
  });
  fltChk.checked = !!sub.filterEnabled;
  const activeFltCount = Array.isArray(sub.filters) ? sub.filters.filter((r) => r && r.enabled).length : 0;
  const fltBtn = el('button', {
    type: 'button',
    id: 'ch-can-sub-fltbtn',
    class: 'small btn-plain',
    text: `滤波设置（${activeFltCount} 组）`,
    onclick: () => emit('openCanFiltersDraft', {
      subIndex: activeCanSub,
      filterEnabled: !!(($('ch-can-sub-flten')?.checked) ?? sub.filterEnabled),
      filters: Array.isArray(sub.filters) ? sub.filters : [],
      onSave: (en, rules) => {
        sub.filterEnabled = !!en;
        sub.filters = Array.isArray(rules) ? rules : [];
        renderCanSubSection();
      },
    }),
  });

  body.replaceChildren(
    fld('ch-can-sub-proto', '协议模式', protoSel),
    fld('ch-can-sub-std', 'CANFD 标准', stdSel),
    fld('ch-can-sub-work', '工作模式', workSel),
    el('div', { class: 'fld can-flash-fld' },
      el('span', { class: 'fl', text: '通道控制与终端电阻' }),
      el('label', { class: 'check' }, enChk, '启动时激活 CAN', String(activeCanSub)),
      el('label', { class: 'check' }, resChk, '内置 120 Ω 终端电阻')),
    fld('ch-can-sub-arb', '仲裁域波特率', arbSel),
    fld('ch-can-sub-data', '数据域波特率', dataSel),
    el('div', { class: 'fld wide can-custom-row' },
      el('label', { class: 'check' }, fltChk, `启用 CAN${activeCanSub} 硬件滤波（14 组掩码）`),
      fltBtn),
    el('div', { class: 'fld wide can-custom-row' },
      el('label', { class: 'check' }, customChk, activeCanSub === 3 ? 'CAN3 仅支持常用波特率' : '启用自定义位定时 (60 MHz)'),
      calcBtn),
    timingBox,
  );
  syncCanFormConstraints();
}

function showType() {
  for (const t of TYPES) $(`fs-${t}`).hidden = t !== type();
  $('ch-rtt-usb').hidden = $('ch-rtt-mode').value !== 'usb';
  $('ch-rtt-bridge').hidden = $('ch-rtt-mode').value !== 'bridge';
  syncCustomInputs();
  if (type() === 'canFd') syncCanFormConstraints();
  syncTypeCards();
  updateDialogTitle();
}

function syncCustomInputs() {
  for (const [selId, cfg] of Object.entries(CUSTOM_FIELDS)) {
    const customNode = $(cfg.input);
    if (customNode) customNode.hidden = $(selId).value !== 'custom';
  }
}

function setSelectOrCustom(selId, raw) {
  const cfg = CUSTOM_FIELDS[selId];
  const val = raw == null ? '' : String(raw);
  const customNode = $(cfg.input);
  if (cfg.presets.has(val)) {
    $(selId).value = val;
    if (customNode) customNode.value = '';
  } else {
    $(selId).value = 'custom';
    if (customNode) customNode.value = val;
  }
}

function fill(ch, opts) {
  $('ch-type').value = ch ? ch.type : opts.type || 'serial';
  const lastRtt = !ch ? loadLastRttConfig() : null;
  $('ch-rtt-mode').value = ch && ch.type === 'jlinkRtt'
    ? ch.settings.mode
    : (lastRtt?.mode === 'bridge' ? 'bridge' : 'usb');
  for (const [t, fields] of Object.entries(FIELDS)) {
    let saved = {};
    if (ch && fieldGroup() === t) saved = ch.settings;
    else if (!ch && t === 'rtt-usb' && lastRtt?.usb) saved = lastRtt.usb;
    else if (!ch && t === 'rtt-bridge' && lastRtt?.bridge) saved = lastRtt.bridge;
    const s = { ...DEFAULTS[t], ...saved };
    if (t === 'serial' && opts.portName) s.portName = opts.portName;
    for (const [k, id] of Object.entries(fields)) {
      const node = $(id);
      if (!node) continue;
      if (CUSTOM_FIELDS[id]) setSelectOrCustom(id, s[k]);
      else node.value = s[k] == null ? '' : String(s[k]);
    }
  }
  $('ch-name').value = ch ? ch.displayName || '' : '';

  populateCanDeviceTypeSelect();
  canDraft = ch && ch.type === 'canFd' ? cloneCanSettings(ch.settings) : defaultCanFdSettings();
  if (!ch && opts.portName) canDraft.portName = opts.portName;
  if (!ch && opts.deviceType) canDraft.deviceType = Number(opts.deviceType);
  if (!ch && opts.deviceIndex != null) canDraft.deviceIndex = Number(opts.deviceIndex);
  if (!ch && opts.channelCount) resizeCanDraftChannels(Number(opts.channelCount), true);
  if ($('ch-can-driver')) $('ch-can-driver').value = canDraft.driverMode;
  if ($('ch-can-port')) $('ch-can-port').value = canDraft.portName;
  if ($('ch-can-devtype')) $('ch-can-devtype').value = String(canDraft.deviceType);
  if ($('ch-can-chcount')) $('ch-can-chcount').value = String(canDraft.channelCount);
  if ($('ch-can-devidx')) $('ch-can-devidx').value = String(canDraft.deviceIndex);
  if ($('ch-can-flash')) $('ch-can-flash').checked = !!canDraft.saveToFlash;
  activeCanSub = 0;
  renderCanSubSection();
}

// Settings for the chosen type, or throws {field, error}.
function collect(t) {
  const f = FIELDS[t];
  const s = {};
  const get = (k) => {
    const id = f[k];
    if (!id || !$(id)) return '';
    const cfg = CUSTOM_FIELDS[id];
    if (cfg && $(id).value === 'custom') return $(cfg.input).value.trim();
    return $(id).value.trim();
  };
  const fail = (k, error) => { throw { field: `settings.${k}`, error }; };
  const int = (k, min, max, label) => {
    const r = intField(get(k), min, max, label);
    if (r.error) fail(k, r.error);
    s[k] = r.value;
  };
  if (t === 'serial') {
    s.portName = get('portName').toUpperCase();
    if (!/^COM[1-9]\d{0,3}$/.test(s.portName)) fail('portName', '端口须为 COM1–COM9999，例如 COM3');
    int('baudRate', 1, 2147483647, '波特率');
    s.dataBits = Number(get('dataBits'));
    s.parity = get('parity');
    s.stopBits = Number(get('stopBits'));
    s.flowControl = get('flowControl');
    if (s.dataBits === 5 && s.stopBits === 2) fail('stopBits', '5 数据位不能配 2 停止位');
    if (s.dataBits > 5 && s.stopBits === 1.5) fail('stopBits', '6–8 数据位不能配 1.5 停止位');
  } else if (t === 'rtt-usb') {
    s.mode = 'usb';
    s.device = get('device');
    if (!/^[A-Za-z0-9][A-Za-z0-9_.+-]{0,127}$/.test(s.device)) fail('device', '请填写 J-Link 支持的目标芯片型号，如 STM32F407VG');
    s.interface = get('interface');
    if (!['SWD', 'JTAG'].includes(s.interface)) fail('interface', '请选择 SWD 或 JTAG');
    int('speedKHz', 1, 100000, '接口速度（kHz）');
    int('connectTimeoutMs', 1, 60000, '连接超时（毫秒）');
    const serial = get('serialNumber');
    if (serial) {
      if (!/^\d{1,10}$/.test(serial) || Number(serial) < 1 || Number(serial) > 4294967295) fail('serialNumber', '探针序列号须为 1–4294967295 范围内的十进制数字');
      s.serialNumber = serial;
    }
    const rttAddr = get('rttAddress').replace(/\s+/g, ' ');
    if (rttAddr) {
      if (!isValidRttAddress(rttAddr)) fail('rttAddress', '控制块地址须以 0x 开头，例如 0x20000400 或搜索区间 0x24000000 0x80000');
      s.rttAddress = rttAddr;
    }
  } else if (t === 'tcpClient' || t === 'rtt-bridge') {
    if (t === 'rtt-bridge') s.mode = 'bridge';
    s.host = get('host');
    if (!isHost(s.host)) fail('host', '主机须为合法的主机名或 IP，最多 253 个字符');
    int('port', 1, 65535, '端口');
    int('connectTimeoutMs', 1, 60000, '连接超时（毫秒）');
    if (t === 'rtt-bridge') {
      const rttAddr = get('rttAddress').replace(/\s+/g, ' ');
      if (rttAddr) {
        if (!isValidRttAddress(rttAddr)) fail('rttAddress', '控制块地址须以 0x 开头，例如 0x20000400 或搜索区间 0x24000000 0x80000');
        s.rttAddress = rttAddr;
      }
    }
  } else if (t === 'tcpServer' || t === 'udp') {
    s.localAddress = get('localAddress');
    if (!isIp(s.localAddress)) fail('localAddress', '本地地址须为 IP，如 127.0.0.1、0.0.0.0 或 ::');
    int('localPort', 0, 65535, '本地端口');
    if (t === 'udp' && (get('remoteAddress') || get('remotePort'))) {
      s.remoteAddress = get('remoteAddress');
      if (!s.remoteAddress) fail('remoteAddress', '远端地址和远端端口须同时填写');
      if (!isHost(s.remoteAddress)) fail('remoteAddress', '远端地址须为合法的主机名或 IP，最多 253 个字符');
      if (!get('remotePort')) fail('remotePort', '远端地址和远端端口须同时填写');
      int('remotePort', 1, 65535, '远端端口');
    }
  } else if (t === 'canFd') {
    saveCurrentCanSubFromDom();
    const driverMode = $('ch-can-driver').value === 'zlgcan' ? 'zlgcan' : 'native';
    const portName = $('ch-can-port').value.trim().toUpperCase();
    if (driverMode === 'native' && !portName) {
      throw { field: 'settings.portName', error: '原生串口协议模式必须填写 USB-CDC 串口号（例如 COM5）' };
    }
    if (portName && !/^COM[1-9]\d{0,3}$/.test(portName)) {
      throw { field: 'settings.portName', error: '端口须为 COM1–COM9999，例如 COM5' };
    }
    const devType = intField($('ch-can-devtype').value, 1, 1000, '设备型号');
    if (devType.error) throw { field: 'settings.deviceType', error: devType.error };
    const devIdx = intField($('ch-can-devidx').value, 0, 15, '设备索引');
    if (devIdx.error) throw { field: 'settings.deviceIndex', error: devIdx.error };
    const chCount = Number($('ch-can-chcount').value);
    if (![1, 2, 4].includes(chCount)) throw { field: 'settings.channelCount', error: '通道数只能为 1、2 或 4' };
    resizeCanDraftChannels(chCount);
    const channels = [];
    for (let i = 0; i < chCount; i++) {
      const src = canDraft.channels[i] || defaultCanSubChannel(true);
      const prefix = `settings.channels[${i}]`;
      if (driverMode === 'native') {
        if (src.workMode === 'listenOnly') throw { field: `${prefix}.workMode`, error: `CAN${i}：原生串口协议模式不支持只听模式` };
      }
      if (src.customBaud && i === 3) {
        throw { field: `${prefix}.customBaud`, error: 'CAN3 仅支持常用波特率，不支持自定义波特率' };
      }
      const checkTiming = (tm, tag, label) => {
        const brp = intField(tm.brp, 1, 1024, `${label} BRP`);
        if (brp.error) throw { field: `${prefix}.${tag}.brp`, error: brp.error };
        const t1 = intField(tm.tseg1, 1, 16, `${label} TSEG1`);
        if (t1.error) throw { field: `${prefix}.${tag}.tseg1`, error: t1.error };
        const t2 = intField(tm.tseg2, 1, 8, `${label} TSEG2`);
        if (t2.error) throw { field: `${prefix}.${tag}.tseg2`, error: t2.error };
        const sjw = intField(tm.sjw, 1, 4, `${label} SJW`);
        if (sjw.error) throw { field: `${prefix}.${tag}.sjw`, error: sjw.error };
        if (t2.value < sjw.value) throw { field: `${prefix}.${tag}.tseg2`, error: `${label} TSEG2 不能小于 SJW` };
        return { brp: brp.value, tseg1: t1.value, tseg2: t2.value, sjw: sjw.value };
      };
      const subOut = {
        enabled: src.enabled !== false,
        protocol: src.protocol === 'can' ? 'can' : 'canfd',
        canfdStandard: src.canfdStandard === 'nonIso' ? 'nonIso' : 'iso',
        workMode: src.workMode === 'listenOnly' ? 'listenOnly' : 'normal',
        arbBaud: Number(src.arbBaud) || 500000,
        dataBaud: Number(src.dataBaud) || 2000000,
        customBaud: !!src.customBaud,
        arbTiming: checkTiming(src.arbTiming, 'arbTiming', `CAN${i} 仲裁域`),
        dataTiming: checkTiming(src.dataTiming, 'dataTiming', `CAN${i} 数据域`),
        customBaudString: String(src.customBaudString || ''),
        resistanceEnabled: !!src.resistanceEnabled,
        filterEnabled: !!src.filterEnabled,
        filters: Array.isArray(src.filters) ? src.filters.map((r) => ({ ...r })) : [],
      };
      channels.push(subOut);
    }
    s.driverMode = driverMode;
    s.portName = portName;
    s.deviceType = devType.value;
    s.deviceIndex = devIdx.value;
    s.channelCount = chCount;
    s.saveToFlash = !!$('ch-can-flash')?.checked;
    s.channels = channels;
    if (canDraft.groupSend && typeof canDraft.groupSend === 'object') {
      s.groupSend = canDraft.groupSend;
    }
  }
  return s;
}

const tokens = (c) => (c.getAttribute('aria-describedby') || '').split(/\s+/).filter((x) => x && x !== 'ch-error');

function clearError() {
  $('ch-error').hidden = true;
  for (const c of $('form-channel').querySelectorAll('[aria-invalid]')) {
    c.removeAttribute('aria-invalid');
    const rest = tokens(c);
    if (rest.length) c.setAttribute('aria-describedby', rest.join(' ')); else c.removeAttribute('aria-describedby');
  }
}

const CAN_TOP_FIELD_IDS = {
  driverMode: 'ch-can-driver',
  portName: 'ch-can-port',
  deviceType: 'ch-can-devtype',
  deviceIndex: 'ch-can-devidx',
  channelCount: 'ch-can-chcount',
  saveToFlash: 'ch-can-flash',
};
const CAN_SUB_FIELD_IDS = {
  protocol: 'ch-can-sub-proto',
  canfdStandard: 'ch-can-sub-std',
  workMode: 'ch-can-sub-work',
  arbBaud: 'ch-can-sub-arb',
  dataBaud: 'ch-can-sub-data',
  customBaud: 'ch-can-sub-custom',
  resistanceEnabled: 'ch-can-sub-res',
  customBaudString: 'ch-can-sub-zlgstr',
  'arbTiming.brp': 'ch-can-sub-abr',
  'arbTiming.tseg1': 'ch-can-sub-at1',
  'arbTiming.tseg2': 'ch-can-sub-at2',
  'arbTiming.sjw': 'ch-can-sub-asjw',
  'dataTiming.brp': 'ch-can-sub-dbr',
  'dataTiming.tseg1': 'ch-can-sub-dt1',
  'dataTiming.tseg2': 'ch-can-sub-dt2',
  'dataTiming.sjw': 'ch-can-sub-dsjw',
};

function resolveErrorFieldId(field, t) {
  const key = field && field.startsWith('settings.') ? field.slice(9) : null;
  if (!key) return COMMON[field] || null;
  if (t === 'canFd') {
    const subMatch = /^channels\[(\d+)\]\.(.+)$/.exec(key);
    if (subMatch) {
      const idx = Number(subMatch[1]);
      if (idx >= 0 && idx < canDraft.channelCount && idx !== activeCanSub) {
        activeCanSub = idx;
        renderCanSubSection();
      }
      return CAN_SUB_FIELD_IDS[subMatch[2]] || null;
    }
    return CAN_TOP_FIELD_IDS[key] || null;
  }
  return key === 'mode' ? 'ch-rtt-mode' : (FIELDS[t] || {})[key] || null;
}

function showError(field, text, t) {
  if (step !== 2) setStep(2);
  const box = $('ch-error');
  let id = resolveErrorFieldId(field, t);
  if (id && CUSTOM_FIELDS[id] && $(id).value === 'custom') id = CUSTOM_FIELDS[id].input;
  const c = id ? $(id) : null;
  const label = c && c.labels && c.labels[0] ? c.labels[0].textContent.trim() : '';
  // The server names the field by its path ("settings.host：…"); show the form's label instead.
  if (label && text.startsWith(`${field}：`)) text = `${label}：${text.slice(field.length + 1)}`;
  box.textContent = `✕ ${text}`;
  box.hidden = false;
  if (!c) return;
  c.setAttribute('aria-invalid', 'true');
  c.setAttribute('aria-describedby', [...tokens(c), 'ch-error'].join(' '));
  c.focus();
}

async function refreshPorts() {
  const note = $('ch-port-note');
  const chips = $('ch-port-chips');
  const canHint = $('ch-port-can-hint');
  pendingSerialCanSwitch = null;
  if (canHint) canHint.hidden = true;
  note.textContent = '正在刷新串口…';
  try {
    const { data } = await api('GET', '/serial-ports');
    const ports = data.ports || [];
    if (chips) {
      chips.hidden = !ports.length;
      chips.replaceChildren(...ports.map((p) => el('button', {
        type: 'button',
        class: 'port-chip',
        title: p.friendlyName || p.portName,
        onclick: () => {
          $('ch-port').value = p.portName;
          clearError();
          if (canHint && $('ch-port-can-msg')) {
            if (p.isCanDevice) {
              pendingSerialCanSwitch = p;
              $('ch-port-can-msg').textContent = `${p.portName} 识别为 ${p.canModelCode || 'ZQWL'} CANFD 设备，建议作为 CAN / CANFD 通道添加：`;
              canHint.hidden = false;
            } else {
              pendingSerialCanSwitch = null;
              canHint.hidden = true;
            }
          }
        },
      }, el('span', { class: 'mono', text: p.portName }),
      p.isCanDevice ? el('span', { class: 'can-chip-tag', text: `CANFD · ${p.canModelCode || 'ZQWL'}` }) : null,
      p.friendlyName && p.friendlyName !== p.portName ? el('span', { class: 'chip-desc', text: p.friendlyName.replace(/\s*\(COM\d+\)\s*$/i, '') }) : null)));
    }
    const canCount = ports.filter((p) => p.isCanDevice).length;
    note.textContent = ports.length
      ? `发现 ${ports.length} 个串口${canCount ? `（含 ${canCount} 个 ZQWL CANFD 设备，已标出）` : ''}，点击可直接填入：`
      : '未发现串口：检查连接线和驱动后再刷新';
  } catch (e) {
    if (chips) chips.hidden = true;
    note.textContent = `✕ 刷新失败：${errorText(e)}`;
  }
}

async function scanCanDevices() {
  const note = $('ch-can-scan-note');
  const dllNote = $('ch-can-dll-note');
  const chips = $('ch-can-chips');
  if (!note) return;
  note.textContent = '正在扫描 ZQWL USB-CANFD 设备…';
  try {
    const { data } = await api('GET', '/can-devices');
    const devs = data.devices || [];
    const dll = data.zlgDll || {};
    if (dllNote) {
      dllNote.textContent = dll.available ? 'zlgcan.dll (x64) 已就绪' : '未检测到 zlgcan.dll（原生协议免 DLL 可直接使用）';
    }
    if (devs.length) {
      if (chips) {
        chips.hidden = false;
        chips.replaceChildren(...devs.map((d) => el('button', {
          type: 'button',
          class: 'port-chip',
          title: `${d.modelName || d.modelCode} (${d.portName})`,
          onclick: () => {
            if ($('ch-can-port')) $('ch-can-port').value = d.portName || '';
            if ($('ch-can-devtype')) $('ch-can-devtype').value = String(d.zlgDeviceType || 42);
            if ($('ch-can-chcount')) $('ch-can-chcount').value = String(d.channelCount || 1);
            if ($('ch-can-devidx')) $('ch-can-devidx').value = String(d.deviceIndex ?? 0);
            canDraft.deviceType = Number(d.zlgDeviceType || 42);
            canDraft.deviceIndex = Number(d.deviceIndex ?? 0);
            resizeCanDraftChannels(d.channelCount || 1, true);
            renderCanSubSection();
            clearError();
          },
        }, el('span', { class: 'mono', text: `${d.portName || `#${d.deviceIndex}`}` }),
        el('span', { class: 'chip-desc', text: `${d.modelCode || 'ZQWL'} · ${d.channelCount || 1}ch` }))));
      }
      note.textContent = `发现 ${devs.length} 台 ZQWL CAN 设备，点击自动填入参数：`;
      return;
    }
    // Fallback: offer regular serial ports so users can pick a port even before VID/PID match
    let portButtons = [];
    try {
      const sp = await api('GET', '/serial-ports');
      const ports = sp.data.ports || [];
      portButtons = ports.map((p) => el('button', {
        type: 'button',
        class: 'port-chip',
        title: p.friendlyName || p.portName,
        onclick: () => { if ($('ch-can-port')) $('ch-can-port').value = p.portName; clearError(); },
      }, el('span', { class: 'mono', text: p.portName }),
      p.friendlyName && p.friendlyName !== p.portName ? el('span', { class: 'chip-desc', text: p.friendlyName.replace(/\s*\(COM\d+\)\s*$/i, '') }) : null));
    } catch { /* ignore secondary port lookup errors */ }
    if (chips) {
      chips.hidden = !portButtons.length;
      chips.replaceChildren(...portButtons);
    }
    note.textContent = portButtons.length
      ? '未检测到 ZQWL PID 设备；以下为本机可用串口，可点击填入：'
      : '未发现 ZQWL CAN 设备或可用串口：确认连接线与驱动后可重试扫描或手动填写 COM 号';
  } catch (e) {
    if (chips) chips.hidden = true;
    note.textContent = `✕ 扫描失败：${errorText(e)}`;
  }
}

function advanceToStep2(focusField = 'ch-name') {
  clearError();
  setStep(2);
  showType();
  $(focusField).focus();
  if (type() === 'serial') refreshPorts();
  else if (type() === 'canFd') scanCanDevices();
}

function selectTypeFromCard(t) {
  $('ch-type').value = t;
  showType();
  clearError();
}

function buildTypeGrid() {
  const grid = $('ch-type-grid');
  if (!grid) return;
  typeCards.clear();
  const nodes = TYPES.map((t) => {
    const card = el('button', {
      type: 'button',
      class: 'type-card tcard',
      dataset: { type: t },
      'aria-pressed': 'false',
      onclick: () => selectTypeFromCard(t),
      ondblclick: () => { selectTypeFromCard(t); advanceToStep2(); },
    },
    el('span', { class: `tc-ico ch-type-ico ico-${t}` }, svgEl('0 0 24 24', TYPE_ICON_SHAPES[t])),
    el('b', { text: TYPE_TEXT[t] }),
    el('p', { text: TYPE_DESC[t] }));
    typeCards.set(t, card);
    return card;
  });
  grid.replaceChildren(...nodes);
}

async function submit(e) {
  e.preventDefault(); // never a native form submission (CSP form-action 'none')
  if (!editing && step === 1) {
    advanceToStep2();
    return;
  }
  if (saving) return;
  clearError();
  const t = type();
  const group = fieldGroup();
  let settings;
  try { settings = collect(group); } catch (x) { showError(x.field, x.error, group); return; }
  const body = { displayName: $('ch-name').value.trim(), type: t, settings, expectedRevision: S.projectRevision };
  const version = dialogVersion;
  saving = true;
  $('ch-save').setAttribute('aria-disabled', 'true');
  try {
    const { data } = editing ? await api('PUT', `/channels/${seg(editing.id)}`, body) : await api('POST', '/channels', body);
    if (version !== dialogVersion || isLocked()) return;
    if (t === 'jlinkRtt') saveLastRttConfig(settings);
    closeDialog($('dlg-channel'));
    if (data && data.channel) select(data.channel.id);
    if (!editing && t === 'jlinkRtt') emit('view', 'terminal');
    else if (!editing && t === 'canFd') emit('view', 'can');
    toast(editing ? `${TYPE_TEXT[t] || t} 通道已更新` : `${TYPE_TEXT[t] || t} 通道已添加`);
  } catch (err) {
    if (version === dialogVersion && $('dlg-channel').open && !isLocked()) showError(err.field, errorText(err), group);
  } finally {
    saving = false;
    $('ch-save').setAttribute('aria-disabled', 'false');
  }
}

// opts: {channel} to edit, or {type, portName} to prefill a new channel.
export function openChannelDialog(opts = {}) {
  dialogVersion++;
  editing = opts.channel || null;
  fill(editing, opts);
  showType();
  clearError();
  const directConfig = !!(editing || opts.type || opts.portName || !$('ch-step1'));
  setStep(directConfig ? 2 : 1);
  openDialog($('dlg-channel'));
  if (step === 1) {
    const activeCard = typeCards.get(type());
    if (activeCard) activeCard.focus();
  } else {
    const initial = opts.portName ? (type() === 'canFd' ? 'ch-can-devtype' : 'ch-baud') : 'ch-name';
    $(initial).focus();
    if (type() === 'serial') refreshPorts();
    else if (type() === 'canFd') scanCanDevices();
  }
}

// ---- J-Link 目标芯片选择器（仿官方 Target Device Settings，直接查询本机 JLink_x64.dll） ----
function fmtMemKb(kb) {
  if (!kb) return '—';
  if (kb >= 1024 && kb % 1024 === 0) return `${kb / 1024} MB`;
  return `${kb} KB`;
}

function renderJdevQuickChips(availableManus) {
  const box = $('jdev-quick-manus');
  if (!box) return;
  const cur = $('jdev-manu')?.value || '';
  const has = new Set(availableManus || []);
  const list = ['', ...JDEV_QUICK_MANUS.filter((m) => !availableManus?.length || has.has(m))];
  box.replaceChildren(...list.map((m) => el('button', {
    type: 'button',
    class: `jdev-chip${cur === m ? ' active' : ''}`,
    'aria-pressed': String(cur === m),
    onclick: () => {
      if ($('jdev-manu')) $('jdev-manu').value = m;
      syncJdevChipActive();
      queryJLinkDeviceCatalog();
    },
  }, m || '全部厂商')));
}

function syncJdevChipActive() {
  const box = $('jdev-quick-manus');
  if (!box) return;
  const cur = $('jdev-manu')?.value || '';
  for (const btn of box.children) {
    const label = btn.textContent === '全部厂商' ? '' : btn.textContent;
    const on = label === cur;
    btn.classList.toggle('active', on);
    btn.setAttribute('aria-pressed', String(on));
  }
}

function setJdevSelection(idx) {
  const tbody = $('jdev-rows');
  if (idx < 0 || idx >= jdevRowsData.length) {
    jdevSelectedIdx = -1;
    jdevSelected = null;
  } else {
    jdevSelectedIdx = idx;
    jdevSelected = jdevRowsData[idx];
  }
  if (tbody) {
    for (let i = 0; i < tbody.children.length; i++) {
      const tr = tbody.children[i];
      const on = i === jdevSelectedIdx;
      tr.classList.toggle('selected', on);
      tr.setAttribute('aria-selected', String(on));
      if (on && typeof tr.scrollIntoView === 'function') tr.scrollIntoView({ block: 'nearest' });
    }
  }
  const okBtn = $('jdev-ok');
  if (okBtn) okBtn.disabled = !jdevSelected;
  const info = $('jdev-selected-info');
  if (info) {
    if (jdevSelected) {
      info.hidden = false;
      info.textContent = `已选：${jdevSelected.manufacturer} · ${jdevSelected.name} · ${jdevSelected.core} · Flash ${fmtMemKb(jdevSelected.flashKB)} · RAM ${fmtMemKb(jdevSelected.ramKB)}`;
    } else {
      info.hidden = true;
      info.textContent = '';
    }
  }
}

function applyJdevSelection() {
  if (!jdevSelected) return;
  const input = $('ch-rtt-device');
  if (input) {
    input.value = jdevSelected.name;
    input.removeAttribute('aria-invalid');
  }
  clearError();
  closeDialog($('dlg-jlink-device'));
  if (input && typeof input.focus === 'function') input.focus();
}

function renderJdevTable(devices) {
  const tbody = $('jdev-rows');
  const empty = $('jdev-empty');
  if (!tbody) return;
  jdevRowsData = Array.isArray(devices) ? devices : [];
  if (empty) empty.hidden = jdevRowsData.length > 0;

  const curInput = ($('ch-rtt-device')?.value || '').trim().toUpperCase();
  let matchIdx = -1;
  const rows = jdevRowsData.map((d, idx) => {
    if (matchIdx < 0 && curInput && d.name.toUpperCase() === curInput) matchIdx = idx;
    return el('tr', {
      role: 'option',
      'aria-selected': 'false',
      onclick: () => setJdevSelection(idx),
      ondblclick: () => { setJdevSelection(idx); applyJdevSelection(); },
    },
    el('td', { text: d.manufacturer }),
    el('td', { class: 'mono', text: d.name }),
    el('td', { class: 'mono', text: d.core }),
    el('td', { class: 'num mono', text: fmtMemKb(d.flashKB) }),
    el('td', { class: 'num mono', text: fmtMemKb(d.ramKB) }));
  });
  tbody.replaceChildren(...rows);
  if (matchIdx >= 0) setJdevSelection(matchIdx);
  else if (jdevRowsData.length === 1) setJdevSelection(0);
  else setJdevSelection(-1);
}

function applyJdevCatalogResponse(data) {
  if (!jdevFacetsLoaded) {
    jdevFacetsLoaded = true;
    const manuSel = $('jdev-manu');
    if (manuSel && Array.isArray(data.manufacturers)) {
      const keep = manuSel.value;
      manuSel.replaceChildren(option('', '全部厂商'), ...data.manufacturers.map((m) => option(m, m)));
      manuSel.value = keep;
    }
    const coreSel = $('jdev-core');
    if (coreSel && Array.isArray(data.cores)) {
      const keep = coreSel.value;
      coreSel.replaceChildren(option('', '全部内核'), ...data.cores.map((c) => option(c, c)));
      coreSel.value = keep;
    }
    renderJdevQuickChips(data.manufacturers);
  }
  const srcNode = $('jdev-source');
  if (srcNode) {
    if (data.source === 'jlink_dll') {
      srcNode.textContent = `J-Link 官方芯片库 · ${Number(data.total || 0).toLocaleString('zh-CN')} 款`;
    } else if (data.source === 'client_fallback') {
      srcNode.textContent = `内置常用芯片 · ${Number(data.total || 0)} 款（重启新版程序可载入 J-Link 全量库）`;
    } else {
      srcNode.textContent = `内置常用芯片库 · ${Number(data.total || 0)} 款（未检测到 JLink_x64.dll）`;
    }
  }
  renderJdevTable(data.devices || []);
  const status = $('jdev-status');
  if (status) {
    const shown = (data.devices || []).length;
    const matched = Number(data.matched || 0);
    const total = Number(data.total || 0);
    status.textContent = matched > shown
      ? `显示前 ${shown} 款 / 共匹配 ${matched.toLocaleString('zh-CN')} 款（总库 ${total.toLocaleString('zh-CN')} 款），输入更多字符可精确缩小`
      : `匹配 ${matched.toLocaleString('zh-CN')} 款（总库 ${total.toLocaleString('zh-CN')} 款）`;
  }
}

function queryClientFallbackCatalog(manu, core, query) {
  const toks = query.toLowerCase().split(/\s+/).filter(Boolean);
  const matched = JDEV_CLIENT_FALLBACK.filter((d) => {
    if (manu && d.manufacturer !== manu) return false;
    if (core && d.core !== core) return false;
    if (!toks.length) return true;
    const hay = `${d.manufacturer} ${d.name} ${d.core}`.toLowerCase();
    return toks.every((t) => hay.includes(t));
  });
  return {
    source: 'client_fallback',
    total: JDEV_CLIENT_FALLBACK.length,
    matched: matched.length,
    manufacturers: [...new Set(JDEV_CLIENT_FALLBACK.map((d) => d.manufacturer))].sort(),
    cores: [...new Set(JDEV_CLIENT_FALLBACK.map((d) => d.core))].sort(),
    devices: matched,
  };
}

async function queryJLinkDeviceCatalog() {
  const seq = ++jdevReqSeq;
  const status = $('jdev-status');
  const manu = $('jdev-manu')?.value || '';
  const core = $('jdev-core')?.value || '';
  const query = ($('jdev-query')?.value || '').trim();
  if (status) status.textContent = '正在检索芯片库…';
  try {
    const { data } = await api('POST', '/jlink-devices/search', {
      manufacturer: manu,
      core,
      query,
      limit: 300,
    });
    if (seq !== jdevReqSeq) return;
    applyJdevCatalogResponse(data);
  } catch (e) {
    if (seq !== jdevReqSeq) return;
    if (e && e.status === 404) {
      applyJdevCatalogResponse(queryClientFallbackCatalog(manu, core, query));
      return;
    }
    if (status) status.textContent = `✕ 加载失败：${errorText(e)}`;
    renderJdevTable([]);
  }
}

function openJLinkDevicePicker() {
  const dlg = $('dlg-jlink-device');
  if (!dlg) return;
  const curVal = ($('ch-rtt-device')?.value || '').trim();
  if ($('jdev-query')) $('jdev-query').value = curVal;
  if (curVal) {
    if ($('jdev-manu')) $('jdev-manu').value = '';
    if ($('jdev-core')) $('jdev-core').value = '';
    syncJdevChipActive();
  }
  openDialog(dlg, $('ch-rtt-pick-device'));
  queryJLinkDeviceCatalog();
  if ($('jdev-query')) {
    $('jdev-query').focus();
    if (typeof $('jdev-query').select === 'function') $('jdev-query').select();
  }
}

function initJLinkDevicePicker() {
  const dlg = $('dlg-jlink-device');
  if (!dlg) return;
  $('ch-rtt-pick-device')?.addEventListener('click', openJLinkDevicePicker);
  $('jdev-close')?.addEventListener('click', () => closeDialog(dlg));
  $('jdev-cancel')?.addEventListener('click', () => closeDialog(dlg));
  $('jdev-ok')?.addEventListener('click', applyJdevSelection);
  $('jdev-manu')?.addEventListener('change', () => { syncJdevChipActive(); queryJLinkDeviceCatalog(); });
  $('jdev-core')?.addEventListener('change', () => queryJLinkDeviceCatalog());
  $('jdev-query')?.addEventListener('input', () => {
    clearTimeout(jdevDebounce);
    jdevDebounce = setTimeout(queryJLinkDeviceCatalog, 90);
  });
  dlg.addEventListener('keydown', (e) => {
    if (e.key === 'ArrowDown') {
      e.preventDefault();
      if (jdevRowsData.length) setJdevSelection(Math.min(jdevRowsData.length - 1, jdevSelectedIdx + 1));
    } else if (e.key === 'ArrowUp') {
      e.preventDefault();
      if (jdevRowsData.length) setJdevSelection(Math.max(0, jdevSelectedIdx <= 0 ? 0 : jdevSelectedIdx - 1));
    } else if (e.key === 'Enter' && jdevSelected) {
      e.preventDefault();
      applyJdevSelection();
    }
  });
}

export function initChannelDialog() {
  populateCanDeviceTypeSelect();
  buildTypeGrid();
  initJLinkDevicePicker();
  $('form-channel').addEventListener('submit', submit);
  $('ch-type').addEventListener('change', () => {
    showType();
    clearError();
    if (step === 2 && type() === 'serial') refreshPorts();
    else if (step === 2 && type() === 'canFd') scanCanDevices();
  });
  $('ch-rtt-mode').addEventListener('change', () => { showType(); clearError(); });
  $('ch-port-switch-can')?.addEventListener('click', () => {
    const p = pendingSerialCanSwitch;
    if (!p) return;
    $('ch-type').value = 'canFd';
    if ($('ch-can-port')) $('ch-can-port').value = p.portName || '';
    if ($('ch-can-devtype') && p.canDeviceType) $('ch-can-devtype').value = String(p.canDeviceType);
    if ($('ch-can-chcount') && p.canChannelCount) $('ch-can-chcount').value = String(p.canChannelCount);
    if ($('ch-can-devidx') && p.canDeviceIndex != null) $('ch-can-devidx').value = String(p.canDeviceIndex);
    canDraft.portName = p.portName || '';
    if (p.canDeviceType) canDraft.deviceType = Number(p.canDeviceType);
    if (p.canDeviceIndex != null) canDraft.deviceIndex = Number(p.canDeviceIndex);
    if (p.canChannelCount) resizeCanDraftChannels(p.canChannelCount, true);
    renderCanSubSection();
    showType();
    clearError();
    if ($('ch-port-can-hint')) $('ch-port-can-hint').hidden = true;
    scanCanDevices();
  });
  $('ch-scan-can')?.addEventListener('click', scanCanDevices);
  $('ch-can-driver')?.addEventListener('change', () => { syncCanFormConstraints(); clearError(); });
  $('ch-can-devtype')?.addEventListener('change', (e) => {
    canDraft.deviceType = Number(e.target.value || 42);
    const spec = findCanDeviceType(canDraft.deviceType);
    if (spec && $('ch-can-chcount')) {
      $('ch-can-chcount').value = String(spec.channelCount);
      resizeCanDraftChannels(spec.channelCount, true);
      renderCanSubSection();
    }
    clearError();
  });
  $('ch-can-chcount')?.addEventListener('change', (e) => {
    resizeCanDraftChannels(Number(e.target.value || 1), false);
    renderCanSubSection();
    clearError();
  });
  for (const [selId, cfg] of Object.entries(CUSTOM_FIELDS)) {
    $(selId).addEventListener('change', () => {
      syncCustomInputs();
      clearError();
      if ($(selId).value === 'custom' && $(cfg.input)) $(cfg.input).focus();
    });
  }
  $('ch-refresh-ports').addEventListener('click', refreshPorts);
  $('ch-cancel').addEventListener('click', () => closeDialog($('dlg-channel')));
  if ($('ch-close')) $('ch-close').addEventListener('click', () => closeDialog($('dlg-channel')));
  if ($('ch-next')) $('ch-next').addEventListener('click', () => advanceToStep2());
  if ($('ch-back')) {
    $('ch-back').addEventListener('click', () => {
      clearError();
      setStep(1);
      const activeCard = typeCards.get(type());
      if (activeCard) activeCard.focus();
    });
  }
}
