# 本机 API 契约 v1

本文细化 [开发与架构说明](ARCHITECTURE.md) 的 HTTP、认证与事件部分，是 `web/` 页面和 `src/native/webserver/` 的共同依据。两者冲突时以 ARCHITECTURE.md 为准并修正本文。路径相对于 `http://127.0.0.1:<端口>/api/v1`。

## 1. 通用规则

- JSON 一律 UTF-8。64 位整数（`eventId`、`projectRevision`、`savedRevision`、`projectGeneration`、计数器）和微秒时间（以 `Us` 结尾的字段，UTC Unix 微秒）都是十进制字符串；页面用 `BigInt` 或精确字符串比较，不经 `Number` 往返。端口、字节数（不超过 1 MiB）、站号、地址、功能码等小整数用 JSON 数字。
- `Host` 必须等于 `127.0.0.1:<端口>`，否则 `403 forbidden_host`。
- `POST`、`PUT`、`DELETE`（含兑换和签票）必须带 `Origin: http://127.0.0.1:<端口>`；任何请求带了别的 `Origin` 都返回 `403 forbidden_origin`。服务不发送 CORS 头。
- 除 `POST /session/exchange` 和 `GET /events` 外都要 `Authorization: Bearer <token>`：缺失或无效为 `401 unauthorized`，过期为 `401 session_expired`。
- 有请求体时须 `Content-Type: application/json`，内容是一个 JSON 对象，编码后不超过 1 MiB（`413 payload_too_large`）。未知字段、缺少必填字段、类型不符（如 `"115200"`，或用 `1.0` 表示整数）都是 `400`。`open`、`close` 的请求体可为空。
- 配置变更带 `expectedRevision`（字符串）。不等于当前修订时返回 `409 revision_conflict`，错误对象附当前 `projectRevision`。只有配置提交使 `projectRevision` 加 1；收发、打开、关闭、引脚控制和保存文件不改变它。
- 打开、关闭、串口引脚控制、发送、Modbus 请求和工程读写创建操作对象。处理器最多等待 250 ms：期间到达终态返回 `200 {"operation": …}`，否则返回 `202 {"operation": …}`，只表示已入队，不表示成功。

### 错误

```json
{ "error": { "code": "revision_conflict", "message": "工程已被修改（当前修订 5），请刷新后重试", "timestampUs": "1718000000000000", "channelId": null, "field": null, "projectRevision": "5" } }
```

`code`、`message`、`timestampUs`、`channelId`、`field` 总是存在；`field` 是出错的请求字段路径（如 `settings.stopBits`、`presets[2].data`），没有时为 `null`。附加成员只按下表出现。`message` 为中文，不含凭据。

| HTTP | `code` | 场景 |
|---|---|---|
| 400 | `invalid_request` | JSON 语法、Content-Type、缺少或多余字段、类型不符 |
| 400 | `invalid_field` | 字段值或组合不合法（`field` 给出路径） |
| 400 | `invalid_data` | Hex/Base64 不能解码，或非 UDP 通道的发送内容为空 |
| 400 | `confirmation_required` | Modbus 写请求缺少 `"confirmed": true` |
| 401 | `unauthorized`、`session_expired` | Bearer 缺失或无效、已过期 |
| 401 | `invalid_code`、`invalid_ticket` | 启动码或票据无效、已用、过期 |
| 403 | `forbidden_host`、`forbidden_origin` | Host 或 Origin 不符 |
| 404 | `not_found` | 路由、通道、操作不存在；操作结果已过期 |
| 409 | `revision_conflict` | 修订不符（附 `projectRevision`） |
| 409 | `invalid_state` | 通道状态不允许（附 `state`） |
| 409 | `busy` | 通道正在打开或关闭；已有工程对话框或工程读写 |
| 409 | `modbus_busy` | 该通道有未终结的 Modbus 交易 |
| 409 | `peer_not_connected` | `peerId` 未连接或已断开 |
| 409 | `no_remote` | UDP 未设远端，只收不发 |
| 409 | `resync_required` | 签票时实例不符或游标不可续接（附 `reason`） |
| 409 | `shutting_down` | 服务正在退出 |
| 413 | `payload_too_large` | 请求体、解码后数据或 UDP 数据报超限 |
| 429 | `quota_exceeded` | 通道、待处理操作或事件流达到上限 |
| 500 | `internal_error` | 未预期的内部错误 |
| 501 | `unsupported` | 首版未提供的能力 |

## 2. 启动与会话

1. 程序启动和每次从通知区域打开时，用系统安全随机源生成 32 字节启动码（base64url，无填充，43 个字符），60 秒内有效、只能兑换一次，并用默认浏览器打开 `http://127.0.0.1:<端口>/#<启动码>`。未兑换的启动码最多保留 8 个。
2. 页面读取 `location.hash` 后立即用 `history.replaceState` 去掉片段，再调用 `POST /session/exchange`，请求体 `{"code": "<启动码>"}`。
   - 成功：`200 {"token": "…", "instanceId": "9f…（32 位小写 hex）", "expiresAtUs": "…"}`。
   - 启动码无效、已用或过期：`401 invalid_code`。
3. 页面把整个对象存进当前标签的 `sessionStorage`（键 `edt.session`），之后每个请求带 `Authorization: Bearer <token>`。没有片段时沿用已存会话；两者都没有时显示“请从通知区域图标打开调试页面”。
4. 会话自签发起 8 小时有效，不续期；同时最多 16 个会话，超出时撤销最早的一个。程序退出即全部失效，重启后旧会话一律 `401`。
5. 页面遇到任何 `401` 都停止事件流、禁用所有操作，并提示“会话已过期，请从通知区域重新打开”。

凭据（启动码、token、ticket）不写入工程文件、持久日志或错误文本。

## 3. 快照

`GET /snapshot` 返回当前完整状态。页面刷新后先取快照、再从快照的 `eventId` 续订事件；刷新不会打开通道或重发请求。

```json
{
  "instanceId": "9f2c…",
  "eventId": "1520",
  "history": { "firstEventId": "1", "lastEventId": "1520" },
  "projectGeneration": "1",
  "projectRevision": "7",
  "savedRevision": "5",
  "dirty": true,
  "projectFile": { "name": "bench.json", "path": "D:\\work\\bench.json" },
  "project": { "schemaVersion": 1, "projectId": "bench-01", "projectName": "台架调试", "channels": [], "presets": [], "filters": [], "parsers": [], "uiState": {} },
  "channels": [],
  "operations": [],
  "capabilities": {},
  "limits": {},
  "session": { "expiresAtUs": "…" },
  "server": { "name": "EmbeddedDebugTerminal", "version": "0.9.0" },
  "serverTimeUs": "…"
}
```

- `eventId` 是已分配的最大事件序号，没有事件时为 `"0"`；历史为空时 `firstEventId` 等于 `eventId` 加 1。
- `projectGeneration` 为运行态十进制字符串，启动初值为 `"0"`，每次成功执行 `POST /projects/load` 时递增 1；`PUT /projects/settings` 与 `POST /projects/save` 不改变它，**且不写入工程 JSON 文件**。区别于 `projectRevision` / `savedRevision`，用于页面在事件缺口或同文件重载（同 `projectId`）后识别工程整体替换。
- 程序启动时是空工程：`projectId` 为 `proj-` 加 8 位 hex，`projectName` 为空，修订 `"1"`，`savedRevision` 和 `projectFile` 为 `null`，`dirty` 为 `false`。
- `dirty` 表示当前修订与最近一次加载或保存的修订不同。
- `project` 是工程文件格式的配置（见 ARCHITECTURE.md “工程文件”），不含运行状态（默认空 `multiSend` 省略该键）。
- `operations` 列出全部未终结的操作。
- `channels` 与 `project.channels` 同序，每项是该通道的运行状态：

```json
{ "id": "ch-1a2b3c4d", "state": "running", "stateReason": null,
  "endpoint": { "localAddress": "0.0.0.0", "localPort": 5020, "remoteAddress": null, "remotePort": null },
  "modemLines": null,
  "peers": [ { "peerId": "p-3", "remoteAddress": "127.0.0.1", "remotePort": 50112, "connectedAtUs": "…" } ],
  "counters": { "rxBytes": "0", "txBytes": "0", "rxEvents": "0", "txEvents": "0" },
  "modbusBusy": false }
```

| 字段 | 说明 |
|---|---|
| `state` | `stopped`、`opening`、`running`、`error`、`closing` |
| `stateReason` | `{"code","message"}` 或 `null`。`error` 总有原因；TCP 客户端对端正常断开后为 `stopped` 加 `connection_closed`；用户关闭后为 `null` |
| `endpoint` | 网络通道在 `running`、`closing` 时给出端点。tcpServer 给出实际监听端口，tcpClient 和桥接 RTT 给出解析后的远端，UDP 的远端为配置值或 `null`。串口和 USB 直连 RTT 为 `null` |
| `modemLines` | 仅运行态串口给出 `{"dtr": true|false|null, "rts": true|false|null, "rtsControllable": bool}`；非串口或非 `running` 状态为 `null`。新开串口初始 `dtr=true`，无/软流控 `rts=true, rtsControllable=true`，硬件流控 `rts=false, rtsControllable=false`。控制进行中或结果未知的单个引脚置为 `null` |
| `peers` | 仅 tcpServer 有，其他类型为空数组。`running` 时可为空，页面显示“无客户端” |
| `counters` | 本实例累计的字节数和事件数（TX 只计本地确认写出的字节）。重开通道不清零，加载工程后归零 |
| `modbusBusy` | 该通道有未终结的 Modbus 操作 |

`capabilities` 描述当前版本提供的能力，页面据此显示或禁用入口：

```json
{ "channelTypes": ["serial", "tcpClient", "tcpServer", "udp", "jlinkRtt", "canFd"],
  "rawSend": { "serial": true, "tcpClient": true, "tcpServer": true, "udp": true, "jlinkRtt": true, "canFd": false },
  "modbusRequests": { "serial": "rtu", "tcpClient": "tcp", "tcpServer": null, "udp": null, "jlinkRtt": null, "canFd": null },
  "modbusObserve": { "serial": "rtu", "tcpClient": "tcp", "tcpServer": "tcp", "udp": null, "jlinkRtt": null, "canFd": null },
  "projectFiles": true,
  "broadcast": false, "slaveSimulation": false, "loopSend": true, "periodicPoll": false,
  "autoReconnect": false, "scriptedWrite": false, "can": true, "jlinkRtt": true,
  "waveform": true, "diskCapture": true }
```

> `loopSend: true`、`waveform: true` 表示页面已提供原始单条/多条定时循环与实时波形示波器；`periodicPoll: false` 仍表示不提供 Modbus 自动周期轮询，不应与原始指令循环混为一谈。

`limits` 给出服务端限额，页面不得自行放宽：

```json
{ "maxJsonBodyBytes": 1048576, "maxSendBytes": 1048576, "maxUdpDatagramBytes": 65507,
  "maxChannels": 32, "historyEvents": 4096, "historyBytes": 16777216, "clientLagBytes": 2097152,
  "viewRows": 2000, "maxTcpPeers": 16, "maxEventStreams": 8, "maxPendingOperations": 64,
  "maxQueuedPerChannel": 16, "operationRetentionMs": 600000 }
```

## 4. 串口枚举

`GET /serial-ports` 返回 `{"ports": [{"portName": "COM3", "friendlyName": "USB-SERIAL CH340 (COM3)"}]}`，按编号排序，没有串口时为空数组。来源是 SetupAPI 与注册表 `HARDWARE\DEVICEMAP\SERIALCOMM` 的合并结果。枚举不打开端口，所以列出的端口仍可能被占用。

## 5. 通道配置

通道定义：

```json
{ "displayName": "主控板 RS-485", "type": "serial",
  "settings": { "portName": "COM3", "baudRate": 115200, "dataBits": 8, "parity": "none", "stopBits": 1, "flowControl": "none" },
  "expectedRevision": "7" }
```

| `type` | `settings` |
|---|---|
| `serial` | `portName`（`COM1`–`COM9999`）、`baudRate`（1–2147483647）、`dataBits`（5–8）、`parity`（none/odd/even/mark/space）、`stopBits`（数字 1、1.5、2）、`flowControl`（none/hardware/software）。5 数据位配 2 停止位、6–8 数据位配 1.5 停止位会被拒绝 |
| `tcpClient` | `host`（主机名或 IP，≤253 字符）、`port`（1–65535）、`connectTimeoutMs`（1–60000） |
| `tcpServer` | `localAddress`（IP 字面量，如 `127.0.0.1`、`0.0.0.0`、`::`）、`localPort`（0–65535，0 为系统分配） |
| `udp` | `localAddress`、`localPort`，以及成对出现的 `remoteAddress`（主机名或 IP）和 `remotePort`（1–65535）。不设远端时只收不发 |
| `jlinkRtt`，USB | `mode: "usb"`、`device`（1–128 个字符，以英文字母或数字开头，其余允许英文字母、数字及 `_.+-`）、`interface`（`SWD` 或 `JTAG`）、`speedKHz`（1–100000）、`connectTimeoutMs`（1–60000）。可选 `serialNumber` 为 1–10 位十进制字符串，数值 1–4294967295；可选 `rttAddress` 为 `0x<1-8位Hex>` 控制块地址或 `0x<起始地址> 0x<非零长度>` 搜索区间 |
| `jlinkRtt`，已有服务 | `mode: "bridge"`、`host`、`port`、`connectTimeoutMs`。后三项规范与 `tcpClient` 一致，可选 `rttAddress` 规范同 USB 模式。页面预填 `127.0.0.1`、`19021`、`3000` |

- RTT 接入模式各自校验字段。除 USB 模式的探针序列号、RTT 控制块地址（`rttAddress`）和 UDP 远端外，表中各模式的字段均为必填。`displayName` 最多 200 个字符，可为空。校验失败返回 `400 invalid_field`，`field` 如 `settings.device`。
- `POST /channels`：创建通道，返回 `201 {"channel": {"id","displayName","type","settings"}, "projectRevision"}`。ID 为 `ch-` 加 8 位 hex，初始状态 `stopped`。超过 32 个通道返回 `429 quota_exceeded`。
- `PUT /channels/{id}`：整体替换定义（可以改类型），只允许 `stopped`，否则 `409 invalid_state`。返回 `200 {"channel", "projectRevision"}`。新定义与已绑定的解析不相容时返回 `400 invalid_field`，须先解除绑定。内容不变也算一次提交。
- `DELETE /channels/{id}?expectedRevision=7`：只允许 `stopped`。返回 `200 {"projectRevision"}`。绑定该通道的预设和筛选改为不绑定，该通道的解析被删除，选中该通道的 `uiState` 被清空。
- 路径中的 ID 用 `encodeURIComponent` 编码。每次提交都产生一条 `project.updated` 事件。

## 6. 打开与关闭

`POST /channels/{id}/open` 和 `POST /channels/{id}/close` 不改变修订，也不需要 `expectedRevision`。

| 当前状态 | open | close |
|---|---|---|
| `stopped` | 进入 `opening`，返回 open 操作 | 直接成功，`result` 为 `{"alreadyStopped": true}` |
| `opening` | `409 busy` | 取消打开（open 操作为 `cancelled`），经 `closing` 回到 `stopped` |
| `running` | `409 invalid_state` | 经 `closing` 到 `stopped`；未完成的发送和交易为 `cancelled` |
| `error` | `409 invalid_state`，须先关闭 | 清理后到 `stopped`，`result` 为 `{"alreadyStopped": false}` |
| `closing` | `409 busy` | `409 busy` |

- 打开失败：通道进入 `error`，open 操作为 `failed`，两者原因相同。打开成功：`result` 为 `{"endpoint": …}`。
- tcpClient 只有连接建立后才是 `running`。对端正常断开（EOF）时通道回到 `stopped` 并带原因 `connection_closed`；连接错误时进入 `error`。服务不自动重连。
- RTT 桥接沿用 tcpClient 的打开与关闭语义，自动剥离 SEGGER RTT Telnet 握手横幅后直接读写通道 0 的原始字节；若该端口已被其他客户端连接，返回 `rtt_busy`。USB 打开要求成功连接目标并接入该 Commander 的 RTT 端口。缺少已安装的 Commander 返回 `jlink_not_found`，目标连接失败返回 `rtt_connect_failed`，等待超时返回 `connect_timeout`。运行时丢失 USB 会话返回 `device_lost`。工程加载后由用户手动打开。
- 关闭超时：close 操作为 `failed`（`close_timeout`），通道进入 `error`，操作系统可能仍在使用的内存不提前释放。再次关闭只清理状态。
- 原因代码：`port_not_found`、`port_busy`、`unsupported_settings`（驱动不支持该参数，不会自动改参数）、`access_denied`、`device_lost`、`control_timeout`（串口引脚控制 I/O 未能有界结束）、`jlink_not_found`、`rtt_connect_failed`、`rtt_busy`、`host_not_found`、`connect_timeout`、`connection_refused`、`network_unreachable`、`connection_closed`、`connection_reset`、`address_in_use`、`address_not_available`、`io_error`（附系统说明）、`close_timeout`。

### 6.1 串口引脚控制（DTR / RTS）

`POST /channels/{id}/lines` 不改变工程修订，不需要 `expectedRevision`。

```json
{ "dtr": false, "rts": true }
```

- 请求体必须为 JSON 对象，仅允许 `dtr`、`rts` 两个字段且至少提供其一，值必须为 JSON 布尔值；未知字段、空对象或非布尔类型返回 `400 invalid_request`。
- 通道不存在返回 `404 not_found`；非串口通道返回 `501 unsupported`；通道非 `running` 状态返回 `409 invalid_state`。
- 串口启用 RTS/CTS 硬件流控（`rtsControllable=false`）时，任何包含 `rts` 的请求（含 `{dtr, rts}` 组合请求）在触碰 DTR 之前即整笔返回 `400 invalid_field`（`field: "rts"`），绝不手动覆盖 RTS。
- 沿用异步操作契约：返回 `200 {"operation": …}` 或 `202 {"operation": …}`，操作 `kind` 为 `serialLines`，与同一通道的打开、写入、关闭由通道 worker 串行执行；**所有 `serialLines` 操作的 `bytesWritten` 恒为 `null`**（无论成功、失败或排队后取消）。
- 执行语义：
  - 组合请求按先 DTR 后 RTS 分项执行，并在两项之间重新检查当前通道是否仍为同一运行实例；关闭或设备丢失会阻止第二项，但不会回滚已确认的 DTR。
  - 开始控制某一引脚前先将该引脚状态置为 `null` 并发布 `channel.lines`，仅在 HAL 确认后恢复为目标布尔值；普通错误或异常后受影响引脚保持 `null`（未知）。
  - 全部请求引脚均已确认、但完成期间通道已关闭或替换时，操作仍可返回 `succeeded`，但 `result.modemLines` 为 `null`，不发布过时的运行态引脚值；`failed` / `cancelled` 的 `result` 均为 `null`。
  - 遇到 `device_lost` 或不可恢复的 `control_timeout` 时，若仍属当前 `running` 实例则转入既有 `Error` 与清理流程；用户关闭中断返回 `cancelled`（若未决取消超时则关闭返回 `close_timeout` 并保留未决 `OVERLAPPED` / 事件 / 句柄不释放）。
- `modemLines` 表示本地驱动控制 API 的确认结果，不构成电气电平测量证明。

## 7. 原始发送

`POST /channels/{id}/send`

```json
{ "encoding": "hex", "data": "00 FF 41 0D 0A", "peerId": "p-3" }
```

- `encoding`：`hex`（字节之间可有空白，每个字节必须两位）或 `base64`（标准字母表、带填充、无空白）。文本由页面编成 UTF-8 后以 `base64` 发送，默认不加换行。
- `peerId` 只用于 tcpServer 且必填；其他类型带了 `peerId` 返回 `400 invalid_field`。
- 按以下顺序检查，前一项失败就不再往下：
  1. 通道存在，否则 `404 not_found`。
  2. 通道为 `running`，否则 `409 invalid_state`。
  3. 数据能解码，否则 `400 invalid_data`，写出 0 字节。
  4. 解码后不超过 1 MiB，UDP 不超过 65507 字节，否则 `413 payload_too_large`。
  5. 非 UDP 通道内容不能为空，否则 `400 invalid_data`（UDP 允许零长度数据报）。
  6. tcpServer 的 `peerId` 格式不对为 `400 invalid_field`，未连接为 `409 peer_not_connected`。
  7. UDP 必须设了远端，否则 `409 no_remote`。
  8. 该通道没有未终结的 Modbus 交易，否则 `409 modbus_busy`。
  9. 待处理操作未满，否则 `429 quota_exceeded`。
- 同一通道的发送和 Modbus 请求按受理顺序串行写出。原始发送不创建 Modbus 交易，但发出的字节若构成 Modbus 请求，之后的同形应答会被标为迟到（见第 8 节）。
- 操作 `kind` 为 `send`。终态的 `bytesWritten` 是本地确认写出的字节数；部分写入如实报告，不补发。`result` 为 `{"requestedBytes", "bytesWritten", "peerId"?, "remoteAddress"?, "remotePort"?}`。
- 写出的字节另有一条 `tx` 数据事件，带 `operationId`。本地写成功不代表设备收到；页面只显示“本地已写 N 字节”。

## 8. Modbus 请求

`POST /channels/{id}/modbus/requests` 是创建 Modbus 交易的唯一入口。

```json
{ "unitId": 1, "functionCode": 3, "address": 0, "quantity": 2, "timeoutMs": 1000 }
```

| 功能码 | 字段 | 范围 |
|---|---|---|
| 1、2 | `quantity` | 1–2000 |
| 3、4 | `quantity` | 1–125 |
| 5 | `value` | `true`/`false`，或 65280/0（即 FF00/0000） |
| 6 | `value` | 0–65535 |
| 15 | `values` | 布尔数组，1–1968 项 |
| 16 | `values` | 整数数组，1–123 项，每项 0–65535 |

- 必填 `unitId`、`functionCode`、`address`（0–65535，地址加数量不超过 65536）以及上表对应字段；不适用于该功能码的字段出现即为 `400 invalid_field`。
- 可选：`timeoutMs`（1–60000，默认 1000）、`maxResponseMs`（设备最大应答时间，1–60000 或 `null`）、`preview`（默认 `false`）、`confirmed`（默认 `false`）。
- 串口使用 RTU：站号 1–247（0 为广播，首版禁用），通道须为 8 数据位，否则 `400 invalid_field`。TCP 客户端使用 Modbus TCP，Unit ID 0–255，事务 ID 由后端分配。tcpServer、UDP 和 RTT 返回 `501 unsupported`。
- 预览只组帧，不发送，不要求通道运行，也不需要 `confirmed`：

```json
{ "preview": { "transport": "rtu", "adu": "01 03 00 00 00 02 C4 0B", "pdu": "03 00 00 00 02",
               "transactionId": null, "transactionIdPlaceholder": false, "summary": "单元 1 · 03 读保持寄存器 · 请求 · 地址 0 数量 2" } }
```

  TCP 预览的 ADU 中事务 ID 填 `00 00`，`transactionIdPlaceholder` 为 `true`；实际值只在发出后的帧记录里出现。
- 写功能码（5、6、15、16）必须带 `"confirmed": true`，否则 `400 confirmation_required`。页面在发送前请用户确认通道、站号、地址和数值。
- 非预览请求要求通道为 `running`（`409 invalid_state`），且该通道没有未终结的交易（`409 modbus_busy`）。之后的检查与第 7 节相同。
- 交易先登记再写出；`timeoutMs` 从 ADU 完整写出时起算。超时结果为“未收到匹配应答”，服务不自动重试。
- 超时、部分写入、以歧义结束的请求，以及原始发送发出的请求都会被记下（每个通道最多 16 个，TCP 记事务 ID，最多 1024 个）。之后收到的同形应答标为迟到；同时符合新请求和旧请求的应答使新交易以 `ambiguous_response` 失败。带 `maxResponseMs` 时，早于该时间写出的旧请求不再视为应答来源。关闭后重开通道或 TCP 重新连接会清除这些记录。没有隔离依据时，同形应答不会被当作新请求的应答。
- 操作 `kind` 为 `modbus`；`bytesWritten` 为本地写出的 ADU 字节数。成功时：

```json
{ "transport": "rtu", "unitId": 1, "functionCode": 3, "address": 0, "quantity": 2, "transactionId": null,
  "requestAdu": "01 03 00 00 00 02 C4 0B", "responseAdu": "01 03 04 00 0A 00 14 DA 3E",
  "registers": [10, 20], "elapsedUs": "15230" }
```

  功能码 1、2 给出 `bits`（布尔数组），5、6 给出 `echo: {"address", "value"}`，15、16 给出 `echo: {"address", "quantity"}`。TCP 的 `transactionId` 是数字。
- 失败时 `error.code` 为：
  - `modbus_exception`：附 `exceptionCode` 和 `exceptionName`（如 2、“非法数据地址”），`result` 含请求和应答 ADU。异常应答不是成功。
  - `timeout`：未收到匹配应答。
  - `ambiguous_response`：应答无法确定归属。
  - 写出错误：`write_timeout`、`device_lost`、`connection_reset` 等。
- 因用户关闭通道或程序退出而结束的交易为 `cancelled`；已写出的字节仍如实计入 `bytesWritten`。

## 9. 操作

`GET /operations/{id}` 返回 `200 {"operation": …}`；未知或已过期返回 `404 not_found`。

```json
{ "id": "op-12", "kind": "send", "channelId": "ch-1a2b3c4d", "state": "succeeded",
  "createdAtUs": "…", "updatedAtUs": "…", "bytesWritten": 5,
  "result": { "requestedBytes": 5, "bytesWritten": 5 }, "error": null }
```

- `kind`：`open`、`close`、`serialLines`、`send`、`modbus`、`projectLoad`、`projectSave`。工程操作的 `channelId` 为 `null`。
- `state`：`queued` → `running` → `succeeded`、`failed` 或 `cancelled`，每个操作只进入一次终态。用户关闭通道、程序退出、取消文件对话框得到 `cancelled`；I/O 或校验失败得到 `failed`。
- `bytesWritten`：`send` 和 `modbus` 到达终态时给出；未结束或无法确定时为 `null`；`serialLines` 及其他类型总是 `null`。
- `error`：`{"code", "message", …附加}` 或 `null`。`result`：成功时的结果，部分失败（如 Modbus 异常）也可能带结果，否则为 `null`。
- 终态结果保留 10 分钟，最多 4096 条，超出时最早的先删除。全局未终结操作最多 64 个，每个通道排队最多 16 个，超出返回 `429 quota_exceeded`。
- 事件缺口或实例变化后查不到的操作，页面显示“结果未知”，不自动重发。

## 10. 事件流

### 签票与开流

1. `POST /events-ticket`，请求体 `{"instanceId": "…", "afterEventId": "1520"}`，返回 `200 {"ticket": "…", "expiresAtUs": "…"}`。票据 15 秒内有效、只能用一次，绑定当前会话、实例和游标。
2. 签票失败：
   - `409 resync_required`，`reason` 为 `instance_changed`（后端已重启）、`history_evicted`（游标之后的事件已移出历史）或 `invalid_cursor`（游标大于当前序号）。
   - 已有 8 个事件流时 `429 quota_exceeded`。
3. 开流：`new EventSource('/api/v1/events?ticket=' + encodeURIComponent(ticket))`。票据无效、已用或过期时返回 `401 invalid_ticket`。Bearer 永不放进 URL。
4. 服务端先补发游标之后的全部事件，追上后发 `ready`，然后实时推送。页面在收到 `ready` 前禁用发送。
5. `onerror`：立即 `close()`，显示“同步中”，用最后处理的序号重新签票（退避 1、2、5 秒，最长 10 秒）。签票遇到 `409`，或收到 `resync_required` 控制事件时，插入“事件缺口”提示，重新取快照，用快照的序号签票。15 秒没有任何消息（含心跳）也按断线处理。

### 帧格式

- 有序号的事件：`id:` 行加一行 `data:`（JSON），没有 `event:` 行，页面用 `onmessage` 接收。JSON 都带 `eventId`、`type`、`timestampUs`。序号从 1 开始连续分配，页面按序号去重；视图筛选不影响游标。
- 控制事件没有序号：`event: <名称>` 加一行 `data:`，页面用 `addEventListener` 接收。

| 控制事件 | `data` | 说明 |
|---|---|---|
| `ready` | `{"instanceId", "eventId"}` | 补发完成 |
| `heartbeat` | `{"serverTimeUs"}` | 空闲时约每 5 秒一次 |
| `resync_required` | `{"reason"}` | `history_evicted` 或 `client_too_slow`，发出后关闭该流 |
| `session_expired` | `{}` | 会话到期，发出后关闭该流 |
| `shutdown` | `{}` | 服务退出，发出后关闭该流 |

- 服务端开流后先发 `: ok` 注释以刷新响应头，不发 `retry` 字段。
- 服务端不为客户端单独排队：每个流从共享历史按游标读取。追上实时后，若该流落后超过 2 MiB，就发 `client_too_slow` 并断开；慢客户端只影响自己的流，不阻塞设备读取。

### 事件类型

| `type` | 其余字段 |
|---|---|
| `data` | `channelId`、`direction`（`rx`/`tx`）、`byteCount`、`data`（base64）、`operationId`（仅 tx）。tcpServer 另有 `peerId`、`remoteAddress`、`remotePort`；UDP 另有 `remoteAddress`、`remotePort`（rx 为来源，tx 为目的）和 `truncated`（仅 rx）。零长度数据报的 `byteCount` 为 0 |
| `channel.state` | `channelId`、`state`、`previousState`、`stateReason`、`endpoint`、`modemLines` |
| `channel.lines` | `channelId`、`modemLines`（仅运行态串口引脚变化/置未知时产生） |
| `peer.connected` | `channelId`、`peer`（同快照 `peers` 的一项） |
| `peer.disconnected` | `channelId`、`peerId`、`reason`（`{"code","message"}`） |
| `peer.rejected` | `channelId`、`remoteAddress`、`remotePort`、`reason`（已有 16 个对端时新连接被立即关闭） |
| `line.error` | `channelId`、`errors`（`framing`、`parity`、`overrun`、`rxOverflow`、`break` 中的若干项） |
| `operation` | `operation`（同第 9 节）；创建时和每次状态变化各一条 |
| `modbus.frame` | 见下文 |
| `project.updated` | `cause`（`channel.created`、`channel.updated`、`channel.deleted`、`settings`、`load`）、`channelId`（通道类原因才有）、`projectGeneration`、`projectRevision`、`savedRevision`、`dirty`、`projectFile`、`project`、`channels`（全部运行状态） |
| `project.saved` | `projectRevision`、`savedRevision`、`dirty`、`projectFile` |

一次读取不等于一帧：`data` 事件按到达的块记录原始字节，Modbus 分帧另由 `modbus.frame` 报告。

`modbus.frame` 字段：`channelId`、`peerId`（tcpServer）、`direction`、`transport`、`status`、`role`（`request`/`response`/`undetermined`）、`bytes`（空格分隔的大写 Hex）、`reason`（中文或 `null`）、`operationId` 和 `transactionId`（与交易相关时）、`unitId`、`functionCode`、`fields`（`address`、`quantity`、`value`、`byteCount`、`registers`、`exceptionCode` 中可得的部分）、`summary`。

| `status` | 页面文字 |
|---|---|
| `ok` | 已解析 |
| `matched` | 已匹配 |
| `unmatched` | 未匹配 |
| `late` | 迟到应答 |
| `duplicate` | 重复应答 |
| `ambiguous` | 归属不明 |
| `observed` | 已观察 |
| `crc_error` | CRC 错误 |
| `malformed` | 格式错误 |
| `unparsed` | 无法成帧 |
| `stale` | 残帧超时 |

- 通道绑定了解析时报告该通道的全部帧（tcpServer 按连接分别分帧）。未绑定时只报告本服务发出的请求、交易等待期间收到的帧，以及迟到、重复和归属不明的应答。
- `role` 为 `undetermined` 时页面显示“请求/响应未判定”。坏帧只作为帧记录报告，不会让通道进入 `error`。

## 11. 工程设置与文件

### 设置

`PUT /projects/settings` 带 `expectedRevision`，以及 `projectName`、`presets`、`filters`、`parsers`、`multiSend`、`uiState` 中至少一项。给出的字段整体替换旧值。返回 `200 {"projectRevision"}`，并产生 `project.updated`（`cause` 为 `settings`）。该接口仅更新后端内存工程，须随后调用 `POST /projects/save` 才会原子落盘。通道运行时也可以修改；页面只在保存工程前写入 `uiState`。

```json
{ "expectedRevision": "7",
  "presets": [ { "id": "pre-1", "name": "握手", "encoding": "hex", "data": "00 FF 41 0D 0A", "channelId": "ch-1a2b3c4d" } ],
  "filters": [ { "id": "flt-1", "name": "只看接收", "direction": "rx" } ],
  "parsers": [ { "id": "par-1", "channelId": "ch-1a2b3c4d", "protocol": "modbusRtu" } ],
  "multiSend": { "hexMode": true, "appendNewline": false, "appendChecksum": true, "numpadShortcut": false,
                 "periodMs": 1000, "activePage": 0,
                 "pages": [ [ { "enabled": true, "name": "查状态", "data": "AA 55 C9 01 01" } ] ] },
  "uiState": { "selectedChannelId": "ch-1a2b3c4d" } }
```

- 预设、筛选和解析的 ID 由页面生成，在各自列表内唯一，规则同通道 ID（非空，最多 128 个字符，无控制字符，无 `/`）。
- 预设：`encoding` 为 `hex`、`base64` 或 `text`，数据必须能解码，解码后不超过 1 MiB。
- 解析：`modbusRtu` 只能绑定 8 数据位的串口，`modbusTcp` 只能绑定 tcpClient 或 tcpServer；每个通道最多一个解析。
- 可选 `multiSend` 配置（保持工程 `schemaVersion: 1` 与旧版工程逐字节兼容）：
  - 顶层传 `"multiSend": null` 可清空为规范空配置；规范空配置序列化时省略 `"multiSend"` 键。
  - 内部字段必须严格匹配类型（不接受 `null` 代替缺省，不接受浮点/字符串/布尔伪装整数，拒绝未知字段）：`hexMode`（默认 `true`）、`appendNewline`（`false`）、`appendChecksum`（`false`）、`numpadShortcut`（`false`）、`periodMs`（整数 `10`–`3600000`，默认 `1000`）、`activePage`（整数 `0`–`19` 且须小于页数，默认 `0`）、`pages`（最多 20 页，每页 1–10 槽位；每槽含 `enabled` 布尔、`name` ≤100 个 Unicode 码点且合法 UTF-8、`data` ≤65536 个 UTF-8 字节且合法 UTF-8，允许保存编辑中的未完整 Hex 草稿，发送时再严格解码）。
  - `pages` 为空数组或省略时，仅允许其余字段全为默认值（`hexMode=true`、其余开关 `false`、`periodMs=1000`、`activePage=0`），否则返回 `400 invalid_field`，避免接受非默认配置后又因空配置省略掉。
  - 全量 `PUT /projects/settings` 请求体（含字段名、`expectedRevision` 与 JSON 转义字符）仍受全局 1 MiB（`maxJsonBodyBytes`）上限约束。
- 所有 `channelId` 引用必须指向存在的通道；可选引用可以省略或为 `null`。

### 加载

`POST /projects/load`，请求体 `{"expectedRevision": "7"}`。

1. 先检查修订、全部通道为 `stopped` 且没有未终结的通道操作（否则 `409 invalid_state`），以及没有其他工程对话框或读写（否则 `409 busy`）。
2. 通过后弹出系统“打开”对话框，返回 `202`，操作 `kind` 为 `projectLoad`。
3. 用户取消：`cancelled`。读取或校验失败：`failed`，`error.code` 为 `io_error`、`too_large`、`invalid_json` 或 `invalid_project`（带 `field`，如 `channels[0].settings.stopBits`）。
4. 文件先校验成临时模型；提交前再次核对修订和通道状态，不符时 `failed`（`revision_conflict` 或 `invalid_state`）。
5. 成功：一次性替换整个工程，运行态 `projectGeneration` 加 1，修订加 1，`savedRevision` 等于新修订，`dirty` 为 `false`，所有通道为 `stopped`、计数器归零，产生 `project.updated`（`cause` 为 `load`）。`result` 为 `{"projectFile", "projectRevision"}`。
6. 任何失败或取消都保留原工程不变。

### 保存

`POST /projects/save`，请求体 `{"expectedRevision": "7", "saveAs": false}`。

- 保存的是该修订时的配置。修订不符时返回 `409 revision_conflict`；已有工程对话框或读写时返回 `409 busy`。
- 没有当前文件或 `saveAs` 为 `true` 时弹出系统“保存”对话框（文件类型“工程文件 (*.json)”），否则直接写当前文件。操作 `kind` 为 `projectSave`，取消为 `cancelled`。
- 写入方式：同目录临时文件，`FlushFileBuffers`，新文件原子改名，已有文件原子替换。目标卷不是 NTFS 或 ReFS 时 `failed`（`unsupported_filesystem`），不写任何内容。任何失败都保留旧文件并删除临时文件。
- 成功：`savedRevision` 等于保存的修订，产生 `project.saved`，`result` 为 `{"projectFile", "savedRevision"}`。保存期间又有配置变更时 `dirty` 仍为 `true`。
- 页面从不提交文件路径。浏览器下载得到的副本不能当作本机保存成功的证据。

## 12. 页面资源

- `GET /` 返回 `index.html`。静态资源采用固定白名单：构建时 `web/` 目录下（不含子目录）的 `.html`、`.css`、`.js`、`.svg`、`.ico` 文件，其余路径返回 `404`。资源位置相对于程序安装位置，不依赖当前工作目录。
- 所有页面响应都带：

```text
Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; font-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'
X-Content-Type-Options: nosniff
Referrer-Policy: no-referrer
Cache-Control: no-store
Cross-Origin-Opener-Policy: same-origin
Cross-Origin-Resource-Policy: same-origin
```

- 内容类型：`.html` 为 `text/html; charset=utf-8`，`.css` 为 `text/css; charset=utf-8`，`.js` 为 `text/javascript; charset=utf-8`，`.svg` 为 `image/svg+xml`，`.ico` 为 `image/x-icon`。API 响应为 `application/json; charset=utf-8`（事件流为 `text/event-stream`），同样带 `nosniff`、`no-store` 和 `no-referrer`。
- 页面不能有内联脚本、内联 `<style>`、`style` 属性或 `on…` 事件属性；脚本可以设置 `element.style.x` 或切换类名。脚本用 `<script type="module">` 加载，不引用任何远程资源。
- 设备数据、设备名和错误消息一律用 `textContent` 显示，不当作 HTML。

## 13. 页面用语

| 通道状态 | 文字 |
|---|---|
| `stopped` | 未连接 |
| `opening` | 正在连接 |
| `running` | 已连接（tcpServer 没有对端时加“无客户端”） |
| `error` | 连接异常，并显示原因和“关闭后可重试” |
| `closing` | 正在断开 |

- 结果只在收到终态后显示，如“本地已写 N 字节”“匹配到设备响应”；`202` 只显示“已排队”。
- 发送按钮禁用时显示原因：“首版不支持”“会话已过期”“同步中”“通道未运行”“请选择对端”“未设置远端，只能接收”“Modbus 交易进行中”“自动发送任务进行中，请先停止”“上一笔发送尚未结束”。
- 文件分包发送进度仅累计合法的本地 `bytesWritten` 下限；若遇 `null`/缺失/非法计数，界面保留已知下限并标注存在未知结果、停止后续分包且绝不补发；点击“停止”只阻止未来分包，不撤回已受理写入。
- 波形示波器仅消费所选监听通道的 `rx` 事件，按 TCP `peerId` / UDP 来源地址端口隔离残帧（最多 128 个来源 LRU，FireWater 残行 8 KiB / JustFloat 68 B 候选 / CustomFrame ≤256 B，历史环 5000 点 × 16 通道）；暂停保持流边界同步但不入环，CSV 时间戳取自完成帧的 RX 事件 UTC 毫秒而非设备逐点采样时钟；底部快捷调参始终发往当前选中的发送通道/对端。
- 状态同时用文字和图标表示，不只靠红绿颜色区分。

## 14. CAN / CANFD 扩展接口（v0.9.0）

- **设备扫描与波特率计算**：
  - `GET /serial-ports` 在每条串口上附带 `isCanDevice`、`canModelCode`、`canChannelCount`、`canDeviceType`、`canDeviceIndex`。
  - `GET /can-devices` 返回已连接 ZQWL 设备列表及 `zlgDll`（`<exeDir>/drivers/zlgcan.dll` 探测状态）。
  - `POST /can/calc-baud` 支持按目标仲裁/数据波特率计算 60 MHz `BRP / TSEG1 / TSEG2 / SJW` 及 ZLG 16 进制寄存器字，也支持传 `{"customBaudString": "(60,XXXXXXXX,XXXXXXXX)"}` 反向解析。
- **通道控制与调度（`/channels/{id}/can/*`）**：
  - `POST /can/send`：发送单帧（`channelIndex`、`id`、`extended`、`remote`、`canfd`、`brs`、`txMode`、`dlc`、`dataHex`）。
  - `POST /can/subchannel`、`POST /can/control`、`POST /can/filters`、`POST /can/repeater`：实时修改子通道参数、启停/全启/全停/复位、下发 14 组硬件掩码滤波器、切换双通道中继模式。
  - `POST /can/tx-task/start` 与 `POST /can/tx-task/stop`：后端高精调度，支持 `mode: "single" | "group"`、`periodMs`（`0` 表示后端全速连发）、`repeatCount`（`-1` 持续或 `1..10000000`）、`idIncrement` / `dataIncrement` 及最多 200 条分组帧序列。
  - `POST /can/capture/start` 与 `POST /can/capture/stop`：原生 C++ 流式实时存盘（`csv` UTF-8 BOM 或 `txt` 等宽对齐，可选 `maxFileSizeMb` 按 `_part002` 自动分卷；未传 `path` 时弹出 Windows 原生保存对话框）。
  - `POST /can/detect-baud/start` 与 `POST /can/detect-baud/stop`：快速预设（15 仲裁 + 11 数据）或全范围 BRP 自动识别，结束后自动恢复原通道配置。
- **新增 SSE 事件**：`can.frame`、`can.status`（每秒上报 fps、总线负载%、TEC/REC、总线状态及 `txTask` / `capture` / `detect` 运行态）、`can.error`、`can.txTask`、`can.capture`、`can.detect`。

## 15. 软件更新检查接口（v0.9.8）

所有更新检查网络请求均由本机 C++ 后端通过 Windows 原生 `WinHTTP` 异步发起，浏览器页面始终保持严格同源（CSP `connect-src 'self'` 不变）。查询结果与偏好原子保存于 `%LOCALAPPDATA%\LinkScope\update_prefs.json`（缓存有效期 6 小时）。

- `GET /updates`：立即返回当前缓存的更新检查状态（不阻塞网络），字段含 `currentVersion`、`autoCheck`、`checking`、`status`（`idle | checking | up_to_date | update_available | error`）、`updateAvailable`、`ignoredVersion`、`dismissed`、`checkedAtUs`、`error` 及 `latest`（含严格校验为 `https://github.com/hxhxhxhy1226/LinkScope/` 前缀的 `releaseUrl`、`downloadUrl`、`downloadName`、`downloadSize` 与纯文本 `notes`）。
- `POST /updates/check`：请求体 `{}` 或 `{"force": true|false}`，触发后台异步检查并返回当前状态；`force: true` 忽略 6 小时缓存。当 GitHub REST API 触发限流（403/429）时自动降级为 `HEAD /releases/latest` 重定向解析。
- `PUT /updates/settings`：请求体 `{"autoCheck": true|false}`，持久化启动时自动检查开关。
- `POST /updates/dismiss`：请求体 `{"version": "X.Y.Z"}` 忽略指定版本提醒（传入 `""` 可恢复提醒）；后续发布更高版本时自动重新提醒。
