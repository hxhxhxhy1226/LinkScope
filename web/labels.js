// labels.js: page wording & crisp vector icon shapes (docs/API.md §10 status table, §13).
// Every status is shown as an icon plus text; icons are decorative (aria-hidden) and
// never the sole visual cue.
import { fmtBaudShort, findCanDeviceType } from './can-common.js';

export const STATE_TEXT = { stopped: '未连接', opening: '正在连接', running: '已连接', error: '连接异常', closing: '正在断开' };
export const STATE_ICON = { stopped: '○', opening: '◔', running: '●', error: '!', closing: '◕' };
export const TYPE_TEXT = {
  serial: '串口',
  jlinkRtt: 'J-Link RTT',
  tcpClient: 'TCP 客户端',
  tcpServer: 'TCP 服务器',
  udp: 'UDP',
  canFd: 'CAN / CANFD',
};
export const TYPE_DESC = {
  serial: 'UART / RS485 物理串口',
  jlinkRtt: '调试器实时传输 · 通道 0',
  tcpClient: '主动连接远程服务器',
  tcpServer: '本机监听多客户端连接',
  udp: '无连接数据报 · 保留边界',
  canFd: 'ZQWL USB-CANFD 1/2/4 通道',
};

// Exact LinkScope / Lucide 24x24 vector icon geometries
export const TYPE_ICON_SHAPES = {
  serial: [
    ['rect', { x: 3, y: 7, width: 18, height: 10, rx: 2.5 }],
    ['path', { d: 'M7 11h.01M11 11h.01M15 11h.01M7 14h10' }],
  ],
  jlinkRtt: [
    ['rect', { x: 5, y: 5, width: 14, height: 14, rx: 3 }],
    ['path', { d: 'M9 2v3M15 2v3M9 19v3M15 19v3M2 9h3M2 15h3M19 9h3M19 15h3' }],
  ],
  tcpClient: [
    ['rect', { x: 2, y: 9, width: 14, height: 9, rx: 2.5 }],
    ['path', { d: 'M16 12h3l3-3v6h-3' }],
  ],
  tcpServer: [
    ['rect', { x: 8, y: 2, width: 14, height: 11, rx: 2.5 }],
    ['path', { d: 'M8 8H5l-3 3V5h3' }],
  ],
  udp: [
    ['circle', { cx: 12, cy: 12, r: 9.5 }],
    ['path', { d: 'M2.5 12h19M12 2.5a15 15 0 0 1 0 19M12 2.5a15 15 0 0 0 0 19' }],
  ],
  canFd: [
    ['path', { d: 'M3 8h18M3 16h18M7 8v8M17 8v8' }],
    ['rect', { x: 4.5, y: 4.5, width: 5, height: 3.5, rx: 1 }],
    ['rect', { x: 14.5, y: 16, width: 5, height: 3.5, rx: 1 }],
  ],
};

export const UI_ICON_SHAPES = {
  arrowDown: [['path', { d: 'M12 5v14M19 12l-7 7-7-7' }]],
  arrowUp: [['path', { d: 'M12 19V5M5 12l7-7 7 7' }]],
  diamond: [['path', { d: 'M12 3l9 9-9 9-9-9 9-9z' }]],
  power: [
    ['path', { d: 'M18.36 6.64a9 9 0 1 1-12.72 0' }],
    ['line', { x1: 12, y1: 2, x2: 12, y2: 12 }],
  ],
  pause: [
    ['rect', { x: 6, y: 4, width: 4, height: 16, rx: 1 }],
    ['rect', { x: 14, y: 4, width: 4, height: 16, rx: 1 }],
  ],
  play: [['polygon', { points: '6 4 20 12 6 20 6 4' }]],
};

export const PARITY_TEXT = { none: '无校验', odd: '奇校验', even: '偶校验', mark: '标记', space: '空格' };
export const FLOW_TEXT = { none: '无流控', hardware: 'RTS/CTS', software: 'XON/XOFF' };

export const DISABLED = {
  unsupported: '首版不支持',
  expired: '会话已过期',
  nosession: '未打开会话',
  syncing: '同步中',
  notRunning: '通道未运行',
  needPeer: '请选择对端',
  noRemote: '未设置远端，只能接收',
  modbusBusy: 'Modbus 交易进行中',
  shutdown: '服务已退出',
  noChannel: '请先选择通道',
};

// modbus.frame status -> [text, icon, tone]
export const FRAME_STATUS = {
  ok: ['已解析', '✓', 'good'],
  matched: ['正常应答', '✓', 'good'],
  unmatched: ['未匹配', '≠', 'warn'],
  late: ['迟到应答', '!', 'warn'],
  duplicate: ['重复应答', '!', 'warn'],
  ambiguous: ['归属不明', '?', 'warn'],
  observed: ['已观察', '·', 'plain'],
  crc_error: ['CRC 错误', '✕', 'bad'],
  malformed: ['格式错误', '✕', 'bad'],
  unparsed: ['无法成帧', '✕', 'bad'],
  stale: ['残帧超时', '✕', 'bad'],
};
export const ROLE_TEXT = { request: '请求', response: '响应', undetermined: '请求/响应未判定' };

export const FC_NAME = {
  1: '读线圈', 2: '读离散输入', 3: '读保持寄存器', 4: '读输入寄存器',
  5: '写单个线圈', 6: '写单个寄存器', 15: '写多个线圈', 16: '写多个寄存器',
};
export const EXCEPTION_NAME = {
  1: '非法功能', 2: '非法数据地址', 3: '非法数据值', 4: '从站设备故障', 5: '确认',
  6: '从站设备忙', 8: '存储奇偶性差错', 10: '网关路径不可用', 11: '网关目标设备响应失败',
};
export const fcHex = (fc) => Number(fc).toString(16).toUpperCase().padStart(2, '0');

export const LINE_ERROR_TEXT = {
  framing: '帧错误', parity: '奇偶校验错误', overrun: '硬件溢出', rxOverflow: '接收缓冲区溢出', break: '线路中断',
};

// Next step shown with an error reason (ARCHITECTURE.md #ui 可操作状态).
export const NEXT_STEP = {
  port_busy: '端口被其他程序占用：关闭占用它的程序，再关闭后重新打开。',
  port_not_found: '找不到该端口：检查连接，点“刷新串口”后编辑通道。',
  device_lost: '设备已断开：检查连接线与目标板供电，关闭后重新打开。',
  access_denied: '没有访问权限：确认端口未被占用后重试。',
  unsupported_settings: '驱动不支持该参数：编辑通道换用其他参数。',
  jlink_not_found: '请安装 SEGGER J-Link 软件包，或切换为“接入已有 RTT 服务”。',
  rtt_connect_failed: '请核对 J-Link USB 连接、目标供电（VTref）、芯片型号及 SWD/JTAG 接口。',
  rtt_busy: '已有其他 RTT 客户端连接此端口：先关闭 J-Link RTT Viewer 等占用程序，再关闭重试。',
  host_not_found: '找不到主机：检查主机名或 IP。',
  connect_timeout: '连接超时：确认设备在线、端口正确。',
  connection_refused: '连接被拒绝：确认对方端口正在监听。',
  network_unreachable: '网络不可达：检查网卡和路由。',
  connection_reset: '连接被重置：关闭后可重试。',
  address_in_use: '本地地址已被占用：换一个端口或关闭占用程序。',
  address_not_available: '本机没有该地址：编辑通道修改本地地址。',
  close_timeout: '关闭超时：再次点“关闭”清理状态。',
  zlg_dll_not_found: '未找到 64 位 zlgcan.dll：将 zlgcan.dll 放入程序目录 drivers 文件夹，或编辑通道改用原生串口协议模式。',
  zlg_dll_load_failed: 'zlgcan.dll 加载失败：确认其为 64 位版本且依赖完整，或切换原生串口协议模式。',
};

export const UNSUPPORTED_CAPS = [
  ['broadcast', '广播'], ['slaveSimulation', '从站模拟'],
  ['periodicPoll', '周期轮询'], ['autoReconnect', '自动重连'], ['scriptedWrite', '脚本写入'],
  ['can', 'CAN'], ['diskCapture', '写盘采集'],
];

export function hostPort(host, port) {
  const h = String(host ?? '');
  return `${h.includes(':') ? `[${h}]` : h}:${port}`;
}

const PARITY_LETTER = { none: 'N', odd: 'O', even: 'E', mark: 'M', space: 'S' };
export function channelSummary(ch) {
  const s = (ch && ch.settings) || {};
  switch (ch && ch.type) {
    case 'serial': return `${s.portName} · ${s.baudRate} · ${s.dataBits}${PARITY_LETTER[s.parity] || '?'}${s.stopBits}`;
    case 'jlinkRtt': return s.mode === 'bridge'
      ? `RTT 0 · ${hostPort(s.host, s.port)}${s.rttAddress ? ` · ${s.rttAddress}` : ''}`
      : `RTT 0 · ${s.device} · ${s.interface} ${s.speedKHz}kHz${s.rttAddress ? ` · ${s.rttAddress}` : ''}`;
    case 'tcpClient': return hostPort(s.host, s.port);
    case 'tcpServer': return `监听 ${hostPort(s.localAddress, s.localPort)}`;
    case 'udp': return `${hostPort(s.localAddress, s.localPort)} → ${s.remoteAddress ? hostPort(s.remoteAddress, s.remotePort) : '无远端'}`;
    case 'canFd': {
      const ch0 = Array.isArray(s.channels) ? s.channels[0] : null;
      const head = s.driverMode === 'zlgcan'
        ? `zlgcan #${s.deviceIndex ?? 0}`
        : (s.portName || 'CAN');
      const baud = ch0
        ? (ch0.protocol === 'canfd'
          ? `CANFD ${fmtBaudShort(ch0.arbBaud)}/${fmtBaudShort(ch0.dataBaud)}`
          : `CAN ${fmtBaudShort(ch0.arbBaud)}`)
        : 'CANFD';
      return `${head} · ${s.channelCount || 1}ch · ${baud}`;
    }
    default: return '';
  }
}
export function channelChips(ch) {
  const s = (ch && ch.settings) || {};
  switch (ch && ch.type) {
    case 'serial':
      return [
        `${s.baudRate || ''} · ${s.dataBits}${PARITY_LETTER[s.parity] || '?'}${s.stopBits}${s.flowControl && s.flowControl !== 'none' ? ` · ${FLOW_TEXT[s.flowControl]}` : ''}`,
      ].filter(Boolean);
    case 'jlinkRtt':
      return s.mode === 'bridge'
        ? [`RTT 0 · ${hostPort(s.host, s.port)}`, s.rttAddress || ''].filter(Boolean)
        : [`${s.device} · ${s.interface} ${s.speedKHz} kHz`, s.serialNumber ? `S/N ${s.serialNumber}` : '', s.rttAddress || ''].filter(Boolean);
    case 'tcpClient':
      return [hostPort(s.host, s.port)];
    case 'tcpServer':
      return [`监听 ${hostPort(s.localAddress, s.localPort)}`];
    case 'udp':
      return [`${hostPort(s.localAddress, s.localPort)} → ${s.remoteAddress ? hostPort(s.remoteAddress, s.remotePort) : '仅接收'}`];
    case 'canFd': {
      const spec = findCanDeviceType(s.deviceType);
      const ch0 = Array.isArray(s.channels) ? s.channels[0] : null;
      return [
        spec ? spec.code : `类型 ${s.deviceType}`,
        s.driverMode === 'zlgcan' ? `zlgcan #${s.deviceIndex ?? 0}` : (s.portName || ''),
        ch0 ? (ch0.protocol === 'canfd' ? `${fmtBaudShort(ch0.arbBaud)}/${fmtBaudShort(ch0.dataBaud)}` : fmtBaudShort(ch0.arbBaud)) : '',
      ].filter(Boolean);
    }
    default:
      return [];
  }
}
export function channelName(ch) {
  if (!ch) return '（未选择通道）';
  return ch.displayName || channelSummary(ch) || ch.id;
}

// State text for a channel runtime (API.md §13).
export function stateView(ch, rt) {
  const state = (rt && rt.state) || 'stopped';
  let text = STATE_TEXT[state] || state;
  if (state === 'running' && ch && ch.type === 'tcpServer') {
    const n = rt.peers ? rt.peers.length : 0;
    text += n ? ` · ${n} 个客户端` : ' · 无客户端';
  }
  return { state, icon: STATE_ICON[state] || '?', text };
}
