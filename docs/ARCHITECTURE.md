# 开发与架构说明

**v0.9.0 功能与架构说明，保留首版基础契约。** 当前目录提供 C++17 原生源码、离线页面、固定版本依赖、CMake 构建和测试。本文说明实现边界，不承诺未经实测的性能或设备兼容性；实际版本验证证据及真实硬件/干净机未实测项以 [验证记录](VERIFICATION.md) 为准。

## v0.9.0 范围

产品运行于 Windows 10/11。用户在系统默认浏览器中操作；本机 C++17 服务独占设备 I/O、Modbus 交易和工程文件。REST 用来发命令，SSE（服务器发送事件）用来观察状态与数据。运行时不依赖 Qt、Electron、WebView、Node.js 或 npm；界面不是设备状态的事实来源。

| 通道 | 原始收发 | Modbus 角色 |
|---|---|---|
| 串口 | 手动收发字节流 | RTU 主站手动请求、匹配应答；可只观察不发送 |
| J-Link RTT（0.2.0） | USB 探针或已有 RTT Telnet 服务，通道 0 上行日志和下行输入 | 原始终端 |
| TCP 客户端 | 向已连接的对端收发字节流 | TCP 客户端手动请求，按连接匹配应答 |
| TCP 服务端 | 监听和接入分开；手动发送须选择一个已连接对端 | 可按连接解析观察到的报文，不模拟从站、不自动应答 |
| UDP | 每次收发一个数据报，记录端点 | 仅原始数据，不解释为 Modbus TCP |
| CAN / CANFD（0.9.0） | ZQWL USB-CDC 原生协议与可选动态加载 `drivers/zlgcan.dll`，支持 1/2/4 通道 | 专用 CAN/CANFD 帧工作台，不支持原始字节或 Modbus 解析 |

当前版本含原始终端、J-Link RTT、数据筛选、手动 Modbus、CAN / CANFD 全功能工作台（分组/0 ms 调度、实时 CSV/TXT 写盘、负载曲线、错误统计、波特率识别与双通道中继）、工程读写和 Windows 通知区域入口；`EmbeddedDebugTerminal.exe` 不静态链接任何第三方 CAN 动态库，仅在选用 `zlgcan` 模式时于运行时动态加载同目录 `drivers/zlgcan.dll`。Modbus 周期交易、设备自动重连和固件升级仍在本次范围之外。使用入口与操作边界见 [使用说明](GETTING_STARTED.md)。

## 架构与目录

```mermaid
flowchart LR
    Browser[系统默认浏览器] <-->|HTML / REST / SSE| HTTP[127.0.0.1 随机端口]
    HTTP <--> Service[C++17 服务与业务层]
    Service <--> Serial[Win32 串口]
    Service <--> RTT[J-Link Commander / 已有 RTT 服务]
    Service <--> Network[Winsock TCP / UDP]
    Service <--> Files[本机工程文件]
```

当前交付目录和职责：

| 位置 | 职责 |
|---|---|
| [原生入口](../src/native/app/)、[Web 服务](../src/native/webserver/) | Windows 入口与通知区域、静态资源、认证、REST/SSE。HTTP 线程不持锁等待设备或文件对话框。 |
| [引擎](../src/native/core/)、[HAL](../src/native/hal/) | 通道配置、状态、事件序列和 worker；Win32 串口与 Winsock 运行实例持有句柄、缓冲及取消信号。 |
| [协议](../src/native/protocol/)、[工程](../src/native/project/) | 与 UI 无关的 Modbus 编解码/匹配；工程校验、加载、原子保存。 |
| [离线页面](../web/)、[依赖](../third_party/)、[测试](../tests/) | 浏览器状态、发送与波形；固定版本依赖、许可证、契约和集成测试。 |
| [zqwl_canfd](../src/native/protocol/zqwl_canfd.h)、[engine_can_adv](../src/native/core/engine_can_adv.cpp)、[can.js](../web/can.js) | ZQWL V1.05 协议编解码与 60 MHz 定时计算、后端全速/分组调度/实时写盘/波特率识别，以及 CAN 工作台控制器。 |
| [checksum.js](../web/checksum.js)、[sendbar.js](../web/sendbar.js)、[ops.js](../web/ops.js) | 统一字节流水线、页面共享发送 owner/在途门禁、终态等待与工程请求队列。 |
| [multisend.js](../web/multisend.js)、[file-send.js](../web/file-send.js)、[waveform.js](../web/waveform.js) | 多条草稿与自动序列、惰性 Blob 分片、按来源隔离的有界解析与绘制。 |

默认 [CMake 配置](../CMakeLists.txt) 不查找或链接 Qt。旧 Qt 原型若保留，只作历史对照，不计入当前应用交付。

<a id="ui"></a>

## 页面约定：苹果风格，保留 Windows 操作习惯

| 场景 | 设计与交互要求 |
|---|---|
| 页面层级 | 左栏为终端、Modbus、波形、数据分析、设置；中栏选通道；终端主区从上到下是连接状态、报文、发送栏，发送区分单条/多条/文件。工具栏只突出当前主操作。窄窗折叠导航和通道选择，保留设备名、状态和发送入口；长 Hex 行只在报文区横向滚动。 |
| 视觉语言 | 参考 Apple 的侧栏、分组表单和工具栏层级，而不仿制 macOS 窗口。用 8 px 间距基准、约 10 px 分组圆角、细分隔线；浅色用灰底白面板，深色用深灰分层，蓝色强调当前操作。默认跟随系统亮/暗和减少动态效果设置；不靠模糊或透明来区分数据。 |
| 字体与资源 | 控件用 `system-ui, "Segoe UI", "Microsoft YaHei UI", sans-serif`；字节、偏移和时间用等宽字体（Windows 回退 `Consolas, monospace`）。字体和图标在离线状态可用，不依赖苹果专属字体、远程资源或仿制的红黄绿窗口按钮。文件选择和通知区域用 Windows 原生行为。 |
| 可操作状态 | 通道栏常设统一的“添加通道”入口（覆盖串口、J-Link RTT、TCP 与 UDP），空列表同时提供“刷新串口”。占用、拔出显示原因和下一步。通信能力未实现、会话过期、事件同步中、通道未就绪或缺少对端时禁发并说明原因。`Running` 的 TCP 监听器仍可能“无客户端”。只有收到相应结果，才分别显示“本地已写 N 字节”“匹配到设备响应”。 |
| 终端与分析 | 展示时间、通道/对端、RX/TX、长度和原始字节；可按通道/方向筛选，用 Hex 或 UTF-8 查看。无效 UTF-8 只在文本视图替代显示，不改原始字节。视图/DOM 最多留 2000 行；旧行滚出、用户清屏与事件缺口分别提示。暂停滚动、清屏或筛选不停止采集，不清除设备数据。 |
| 可访问性 | 状态同时用文字和图标，不以红绿区分成败。亮/暗主题下正文对比度至少 4.5:1，关键控件边界和焦点指示至少 3:1。`Tab` 可到达通道、发送和对话框操作，`Esc` 关闭弹层并归还焦点；浏览器缩放 200% 仍可完成打开、发送和关闭。 |

参考 [Apple 人机界面指南](https://developer.apple.com/design/human-interface-guidelines/)的层级与交互原则，以及 [WCAG 2.2](https://www.w3.org/TR/WCAG22/) 的对比度与键盘要求；上表的间距、圆角是本产品建议值。

## HTTP、认证与事件契约

### 启动与会话

1. 服务只在 `127.0.0.1` 的系统分配端口监听。启动或从通知区域重开时，用系统安全随机源生成至少 192 位的一次性启动码，以 URL fragment `/#<code>` 打开默认浏览器。页面先移除 fragment，再向 `POST /api/v1/session/exchange` 兑换会话。
2. Bearer 仅存当前标签的 `sessionStorage`，通过 `Authorization` 请求头发送。SSE 单独使用绑定会话、实例和续接游标的单次 ticket。建议有效期：启动码 60 秒、ticket 15 秒、会话自签发起 8 小时；过期不可续用，退出即失效。凭据不得写入工程、持久日志或报错文本。
3. 刷新标签只取快照并恢复订阅，不自动打开通道或重发请求。关闭标签不退出服务；会话到期清理订阅、禁发并提示从通知区域重开。服务退出时拒绝新操作，取消待处理 I/O、释放通道后退出；后端重启必须产生新 `instanceId`，旧凭据和游标不可用。

### 路由

以下为接口概览，路径相对于 `/api/v1`；严格字段与当前能力以 [API 说明](API.md) 和快照为准。不支持的能力须按真实状态拒绝，不能只改变页面状态。

| 方法与路径 | 输入与结果 |
|---|---|
| `POST /session/exchange` | 用 `{ "code": "..." }` 换 Bearer 和到期时间。 |
| `GET /snapshot`、`GET /serial-ports` | 前者返回同一时刻的 `instanceId`、`eventId`、`projectRevision`、运行态 `projectGeneration`、工程配置、通道状态/对端及能力；后者用 SetupAPI 枚举 COM 名称和显示名，未发现设备返回空列表。 |
| `POST /channels`、`PUT /channels/{id}`、`DELETE /channels/{id}` | 新建返回 `201` 和稳定的通道 ID，初态 `Stopped`。替换/删除仅允许停止态。配置变更须带 `expectedRevision`（DELETE 用查询参数）。 |
| `POST /channels/{id}/open`、`POST /channels/{id}/close` | 变更真实资源状态；通过操作结果和通道事件观察结束原因。 |
| `POST /channels/{id}/lines` | 运行态串口引脚控制，至少一项 `dtr` / `rts` 布尔值；操作 kind 为 `serialLines`，通过终态及 `channel.lines` 确认，单个电平可为 `null`。 |
| `POST /channels/{id}/send` | 原始发送：`encoding` 为 `hex` 或 `base64`，`data` 是待解码内容；TCP 服务端须给 `peerId`。在最终结果中报告本地实际写入数，不创建 Modbus 交易。 |
| `POST /channels/{id}/modbus/requests` | 手动交易：传 `unitId`、`functionCode`、`address` 和相应数量/值，由后端校验、组帧、发送、匹配。一次操作只走此入口，不再调用原始发送。 |
| `GET /operations/{id}` | 返回 `queued/running/succeeded/failed/cancelled`、结果或错误，数据写操作附 `bytesWritten`（无法确定时为 `null`）。可据 `operationId` 查询事件断流时的结果。 |
| `POST /events-ticket`、`GET /events?ticket=...` | 前者验证 Bearer 和续接游标，后者只消费一次 ticket 并输出 SSE。 |
| `PUT /projects/settings` | 按 `expectedRevision` 更新工程名、预设、筛选、解析绑定、界面设置或 `multiSend`，不借此替换通道或打开设备。 |
| `POST /projects/load`、`POST /projects/save` | 带 `expectedRevision`，使用 Win32 原生文件选择，不接收页面传入的文件路径。取消与失败分开报告。 |

配置提交时核对 `expectedRevision`；成功只递增一次 `projectRevision`，收发、打开、关闭和单纯保存文件均不递增。耗时操作只有实际入队才返回 `202` 和 `operationId`，**不是执行成功**；已同步完成则返回实际结果。每个操作只进一次终态，终态结果建议在本实例保留 10 分钟，队列满须拒绝新任务而非丢弃未结束任务。实例重启或结果过期显示“结果未知”，不自动重发。

错误形如 `{ "error": { "code": "...", "message": "...", "timestampUs": "...", "channelId": null } }`。输入无效 `400`，凭据无效/过期 `401`，Host/Origin 不符 `403`，资源不存在 `404`，状态/版本/游标冲突 `409`，体积超限 `413`，配额超限 `429`，能力未实现 `501`。64 位序号与微秒时间均用十进制字符串，不经 JavaScript `Number` 往返。

通道新增请求：

```json
{
  "displayName": "设备串口",
  "type": "serial",
  "settings": { "portName": "COM3", "baudRate": 115200, "dataBits": 8, "parity": "none", "stopBits": 1, "flowControl": "none" },
  "expectedRevision": "1"
}
```

### SSE 一致性

1. 一个实例内的状态、数据和错误由同一序列器按提交顺序分配连续 `eventId`；快照的状态与游标取自同一提交边界。数据事件含 `channelId`、`direction`（`rx/tx`）、`timestampUs`（UTC Unix 微秒）、`byteCount` 和 `data`（原始字节的 Base64）；网络事件带相应对端。显示时间不决定顺序，超时用单调时钟。
2. 页面先取快照，再向 `POST /events-ticket` 传 `instanceId` 和 `afterEventId`（首次为快照游标，重连为最后已处理 ID）。凭据有效但实例不符或历史已淘汰，由这个 **POST** 返回 `409 resync_required`。开流只重放该游标之后的事件，再无缝转实时；按实例和 ID 去重，界面筛选不改变游标。
3. 若签票到开流之间历史又被淘汰，在 SSE 中发不占序号的 `resync_required` 控制事件并关闭；心跳也不占序号。签票返回上述 `409` 或收到该控制事件，都须标记缺口、重取快照并从新游标签票，不能声称丢失的字节已补回。标准 `EventSource` 的 `onerror` 读不到 HTTP 状态码；断线时显式 `close()`，标记“同步中”，用新 ticket 恢复，不能复用旧 ticket 或在 URL 放 Bearer。
4. 重放到当前边界时发不占序号的 `ready` 控制事件；此前不允许发送。活动连接关闭或会话到期即清理订阅。慢客户端只断开自己的流，不得阻塞设备读取或命令响应。

### 本机访问安全

每个请求核对 `Host` 为本次启动的 `127.0.0.1:实际端口`；变更请求（含兑换）须有完整同源 `Origin`。除兑换及凭单开流外，所有 API 都验证 Bearer。静态资源采用固定白名单并设置仅限本源的 CSP、`nosniff`、`no-referrer` 和 `no-store`；设备文本只作为文本显示。用户配置的数据通道可连接设备网络，不得因此把控制 API 暴露到局域网。

HTTP JSON 请求体上限为 **1 MiB（编码后，含 JSON 字段）**，原始发送解码后也不得超过 1 MiB；两道限制都检查，不能承诺一个请求能装下整整 1 MiB 的原始 Hex/Base64 数据。UDP 另受单个数据报上限约束。通道最多 32 个；SSE 历史 4096 条或 16 MiB（任一先到），每客户端事件队列 2 MiB，连接数和操作队列设上限。达到限制显式拒绝或断流，不静默丢弃或无限缓存。

## 通道、I/O 与生命周期

### 通道配置

| 类型 | 配置与就绪条件 |
|---|---|
| `serial` | `portName` 为 COM 端口名，正整数波特率，5–8 数据位；校验 `none/odd/even/mark/space`，停止位 `1/1.5/2`，流控 `none/hardware/software`（无、RTS/CTS、XON/XOFF）。排除 5 数据位配 2 停止位、6–8 配 1.5 停止位。Win32 使用 `\\.\COM10` 形式独占打开并应用配置；驱动不支持时报告原因，不静默改参数。 |
| `tcpClient` | 主机名/IP、远端端口 1–65535、有限连接超时；连接建立才是 `Running`，有序断开与出错均要告知用户。 |
| `tcpServer` | 本机地址、端口 0–65535（0 表示系统分配，快照回报实际端口）。监听成功即 `Running`；每次接入分配独立 `peerId`，对端退出只清理该连接，旧 ID 不可指向新连接。 |
| `udp` | 本地地址和端口（0 表示系统分配）；远端地址与端口须同时给出或同时留空。绑定成功即可接收；未填远端时只收不发，不猜测“最后来源”作为目的地。 |
| `jlinkRtt` | USB 模式记录芯片、SWD/JTAG、速度、连接超时及可选探针序列号。桥接模式记录 RTT 主机、端口和连接超时。两种模式都使用终端的 RX/TX 事件、筛选、计数和预设。 |

RTT 使用 SEGGER RTT Telnet 的通道 0。USB 模式从 SEGGER 的系统安装信息定位 `JLink.exe`，通过隐藏的 Commander 进程连接指定目标，再接入该进程的本机 RTT 端口。进程的控制输入和诊断输出各自走管道。通道负责在取消、超时、关闭或产品退出时释放它启动的进程。桥接模式直接连接已经启动的 RTT 服务，服务进程由原调试工具管理。两种模式的发送结果都以本机 RTT 连接实际写入的字节为准。

离线配置只校验类型、范围和组合，保存不要求设备在线。状态路径：`Stopped → Opening → Running`；打开失败或运行中设备丢失为 `Error`；主动关闭/取消为 `Closing → Stopped`。TCP 客户端正常收到 EOF 后清理回 `Stopped`，不是 UDP 的空报文。`Error` 须经关闭清理才可编辑或重开；重复关闭已停止通道不报设备故障。并发重复打开或关闭期间发送须拒绝，不得建第二个句柄。无效协议帧不把物理通道置为 `Error`。

### 字节、并发与退出

- Hex 输入允许字节间空白，每字节须两位十六进制；奇数位、非 Hex 或非法 Base64 报错且不写字节。文本按 UTF-8 编码；三种输入编码均可选帧尾换行，非空有效 payload 先追加校验再追加换行，空 payload 不附加任何帧尾。TX 计数只计本地 I/O 已确认的字节，部分写入报告实际数，结果不明不自动补发。
- 串口使用 Win32 OVERLAPPED I/O。每个运行实例独占句柄；处理 `WriteFile` 同步完成、`ERROR_IO_PENDING`、部分写入及超时。同一通道/连接串行提交逻辑发送，不让两条命令的字节交错。关闭先阻止新 I/O、发停止信号并 `CancelIoEx`，等待未决 I/O 完结、线程退出，最后释放缓冲、句柄与事件；等待超时报错，不提前释放仍被系统使用的内存。不持全局锁等待线程，也不在读线程中等待自身退出。
- 串口 `ReadFile` 和 TCP `recv` 的一次返回都不等于一帧。TCP 按连接、方向维护解析缓冲，关闭后不复用；服务端不隐式群发。UDP 保留每个数据报边界（包括零字节报文）和来源 IP/端口；报文过大或接收截断须标记，不能分割后声称原报文已发送/收全。所有传输都不以本地写成功推断设备收到或执行。

### 串口引脚控制与关闭竞争

[engine_lines.cpp](../src/native/core/engine_lines.cpp) 将 `Lines` 与打开、写入、关闭放在同一通道 worker 串行执行；控制期间释放引擎全局锁，句柄不能在该 worker 控制返回前被销毁。[serial.cpp](../src/native/hal/serial.cpp) 通过 [serial_control_internal.h](../src/native/hal/serial_control_internal.h) 的 `SerialControlState` 与有界等待 `DeviceIoControl` + `OVERLAPPED`（1 s 等待 + `CancelIoEx` + 1 s 取消等待）调用 `IOCTL_SERIAL_SET_DTR` / `IOCTL_SERIAL_CLR_DTR` 和对应 RTS IOCTL，**不是最终使用同步 EscapeCommFunction**。生产路径固定绑定 `nativeSerialControlApi()`，不提供任何 HTTP 或工程开关注入假实现；窄函数指针接口仅用于原生单元测试覆盖异步/取消/卡死分支。关闭可请求 `CancelIoEx`；取消请求不等于驱动已结束，未决控制的 event/OVERLAPPED/句柄共享存储不得提前复用或释放，`write()` 与 `shutdown()` 共用同一 `control.stuck` 状态。

- 请求只允许 `dtr`、`rts`，至少一项且必须是布尔值；仅运行态串口支持。RTS/CTS 流控在受理与 worker 执行处都门禁；含 RTS 的组合请求须在触碰 DTR 前整笔拒绝。
- `modemLines` 在非串口或非运行态为 `null`；运行态含 `dtr: bool|null`、`rts: bool|null`、`rtsControllable`。电平来自已应用的驱动控制，不是电气回读；硬件流控的 RTS 由驱动管理。开始控制某个引脚前先将其置为 `null` 并发事件，成功后只确认该引脚，失败/不确定时不沿用旧电平伪造已确认状态。
- 组合请求先 DTR 再 RTS，二者间重新检查当前运行实例与关闭/丢失状态。第一个成功不因第二个失败而回滚，也不推断另一引脚。若所有请求的控制都已完成，可保持操作成功，但关闭/替换已发生时结果 `modemLines` 为 `null`，不回写过时的运行态。
- `device_lost` 或未结束的控制超时可使通道进入错误态；关闭/取消只阻止未开始的控制。操作终态与 `channel.lines` / `channel.state` 如实反映确认、部分状态或未知结果，绝不自动重复引脚写操作。真实适配器、电气效果与热拔插仍按 [验证记录](VERIFICATION.md) 补测。

## 前端发送与波形增强（v0.7.0）

### 字节流水线与发送 owner

[checksum.js](../web/checksum.js) 将 Hex / Base64 解码或 UTF-8 编码后的非空 payload 作为基础字节：跳过指定帧头后计算校验 → 追加校验 → 追加 CRLF / LF / CR。Sum8 / XOR8 追加 1B；CRC16-Modbus（初值 `FFFF`、多项式 `A001`）低字节先，CRC16-CCITT-FALSE（初值 `FFFF`、多项式 `1021`）高字节先。单条 UI 的跳头为 0–4B；参与数据必须比跳头长，计算不包括本次追加校验与换行。解码出空数据时不附加任何帧尾，公共原始 UDP 仍允许显式 0B 数据报，多条/文件/调参空内容则拒绝。

[sendbar.js](../web/sendbar.js) 的 `evaluateTargetBytes` / `sendRawBytes` 是同一页面所有原始发送入口的公共门禁：会话/事件就绪、通道能力与运行态、TCP peer、UDP 远端、Modbus 互斥、单次/UDP/编码后请求体上限均复用，不因发送面板不同而绕过。

- `createSendTask` 建立唯一自动 owner，捕获通道/peer 与工程代际；各自动序列另固化字节/设置快照，自动请求传 `task`。owner 从任务开始到停止覆盖写入和指令/包间延时，手动/快捷调参不能趁延时插入，也不能另启第二个自动任务；须显式先停止。
- 在途门禁按每笔提交分配独立 token/lease（绑定提交时的 `projectEpoch`、`instanceId` 与本地 `snapshotSerial`）。停止 owner 只取消未来提交，已接受写入仍等终态；工程/实例切换时只释放旧上下文占用，迟到回执不再注册 waiter、不会释放新请求的 token 或写入新工程结果；同代际 POST 期间若发生快照重同步（`snapshotSerial` 递增），注册 waiter 后自动触发只读 `reconcile(false)` 查询结果（绝不重发 POST）。自动序列始终等待上一笔终态后再延时，不按固定墙钟并发排队。
- 单条循环/多条间隔为 10–3600000 ms；文件包间隔为 0–5000 ms。通道/peer/工程改变、会话或事件同步异常、不可写和 Modbus 忙会使未来提交失效。目标、内容与配置不会被迁移到后来选择的通道。
- 成功需要完整且已知的本地确认写数；部分写入、失败或未知结果停止后续序列，不重发 POST。事件恢复可只读查询/重查操作结果，不是写重试。本地 I/O 结果不证明设备收到或执行。

### 多条草稿与工程代际

[multisend.js](../web/multisend.js) 每页显示双列 0–9 槽位，最多 20 页。自动批量/循环预先校验所选范围的全部非空勾选项，然后固化按页/槽位排序的有限队列；运行时条目、选项、分页、周期、导入只读，单发/数字快捷键不能绕过 owner。帧尾开关读取顶部当前选择；初次启用可选 CRLF/Sum8，但后续选择“无”不被隐藏 fallback 覆盖。普通数字仅在终端非输入/非可编辑焦点使用；Alt+数字在终端/波形使用，避开 Shift/Ctrl/Meta、重复/输入法合成/已处理按键、打开的抽屉/对话框和不可发送状态。

导入 wrapper 为 `schema: "edt.multiSend.v1"` + `multiSend`，或直接配置对象；严格拒绝未知字段、非法类型、无效 Unicode、页/槽位/活动页越界。UTF-8 文件采用 fatal 解码，文件读取上限 2 MiB；备注最多 100 个 Unicode 字符、数据最多 65536 UTF-8 字节。每次完整 `multiSend` 设置请求仍按 **JSON 序列化后的 UTF-8 字节数**限制为 1 MiB，包含字段、最大修订号预算和控制字符转义；单条上限不等于所有 200 条可同时用满。已有大工程可规范化显示/导出，不意味着后续设置 PUT 必定可容纳。

400 ms 防抖只更新工程内存，未同步草稿只在当前页面，刷新不持久化；须先同步/保存或导出副本。保存/加载入口先检查并同步草稿；只有原生保存操作才落盘。[ops.js](../web/ops.js) 串行排队同页设置和工程请求，冻结草稿，在实际提交时取最新已确认修订；HTTP 确认合并已验证 patch，迟到 SSE/快照不能倒退已确认配置。修订冲突或外部条目更新置独立 `syncBlocked` 状态并触发只读重同步，排队中或迟到 ACK 的旧 multi PUT 均不得覆盖较新外部配置或清除冲突草稿，随后无关的工程名修改事件亦保留本地草稿；仅在用户显式确认替换（即使旧 `syncedSeq` 已推进也会实际发出 PUT）或选择“使用工程条目”后才解除阻塞。

[state.js](../web/state.js) 的本地 `projectEpoch` 结合 `instanceId` 隔离排队更改、导入读取、自动任务、波形历史及迟到回执。原生 [engine_project.cpp](../src/native/core/engine_project.cpp) 在每次成功加载时递增运行态 `projectGeneration`，并经快照/工程事件传给页面；即使加载同一 `projectId` 或加载事件落在缺口中，也可识别工程替换。二者是**运行态代际标识，不写入工程文件，也不改变文件 `schemaVersion`**；普通设置修订不等于新工程代际。

### 文件惰性分包

[file-send.js](../web/file-send.js) 选择时只持有不可变 File/Blob 与 metadata；每包按 `Blob.slice(offset, end).arrayBuffer()` 懒读取，上一包终态后才读取下一包，不整文件读入也不预建 chunk 数组。文件非空且最大 16 MiB，七档包长为 64 / 128 / 256 / 512 / 1024 / 2048 / 4096 B，UDP 再受单报上限限制；只发原始文件字节，不追加帧尾或实现文件协议。

任务使用文件、目标、包长和延时快照，以及选择/context/project/backend 代际；先推进代际并脱离旧 run 再停止旧 task，防止 `sendBusy` 同步重入或旧 finally 清理新任务。停止只阻止未来包，已接受结果仍等待；已知部分写数累计到确认下限，`bytesWritten` 为 null/undefined 或不合法时标记未知贡献并停后续，即使终态写“成功”也不猜完整包长。选择、进度与读取缓冲不写工程；重新开始不是断点续传。

### 有界波形与时间语义

[waveform.js](../web/waveform.js) 只处理所选监听通道的 RX 数据，按 `(channelId, peerId)` 或 `(channelId, UDP 地址/端口)` 分离残帧，普通串口/客户端流使用通道键。最多 128 个 parser 来源（LRU），另有同样有界的待重同步标记；淘汰、截断或事件缺口可丢弃未完帧，不宣称补回未知字节。多来源的有效输出按到达顺序进入当前监听历史，不是物理同步采样。

| 解析器 | 验证与有界状态 |
|---|---|
| FireWater | 支持 CSV、前缀和 key/value 文本；严格完整有限数值、每行最多 16 项。残行原始缓冲 8 KiB，完整 LF 行到达才解码；超长行一直丢到 LF，不把截断后缀当新行。 |
| JustFloat | 1–16 个有限 float32 LE + `00 00 80 7F`；数据长度须为 4B 倍数。最多 68B 合法帧缓冲及滚动尾标记，过长/错长/NaN/Inf 整帧丢弃，不从过长帧截尾伪造采样。 |
| CustomFrame | 帧头 1–32B、整帧 1–256B、1–8 字段、校验跳过 0–32B；类型/偏移/有限缩放（含 0）及校验范围严格检查，非法配置不沿用旧规则。KMP 搜头与固定帧/回放缓冲，坏帧有界重搜；校验或数值失败不输出点。 |

通道停止/peer 断开清相关 parser；gap、同步变化和快照恢复释放残片并等待协议边界；监听、协议/自定义配置、加载工程或后端替换清相应历史。暂停/继续边界调用 `discardPartial()` 丢残帧；暂停期间仍消费字节维持分帧同步，仅丢弃采样输出，不停止后端接收。清空同时清环和 parser。

历史用固定容量 Float64Array 环（最多 5000 点 × 16 数值通道），逐点写入不会随历史长度扩容；解析输出、图例/绘图仍有临时分配，不能声称零 GC。CSV 仅导出保留窗口，缺值为空；`sample_index` 是自清空以来的点序号，`timestamp_ms` 是完成帧的 RX 事件 UTC Unix 微秒换算到毫秒，无有效事件时间才回退本机时间。同一 RX 事件完成多个帧时共用该时间；横轴按点序号，不是设备逐样本时钟或均匀采样率。

Canvas 只在页面可见且 dirty 时用 requestAnimationFrame 合帧，隐藏时仍可解析/入环；Canvas 尺寸和像素面积也有上限。Y 轴有限范围与绘图数值校验避免把 NaN/Infinity 当坐标，但不承诺所有负载下 60 FPS 或“零问题”。底部调参/多条快捷按钮始终通过公共 sender 发往**当前选中通道与选中 peer**，固定监听目标不会改变发送目标；目标提示必须可见，auto owner 占用时先停再发。

## 协议和工程文件

<a id="modbus-wire"></a>

### Modbus

下表和界面以十六进制显示功能码，数量用十进制。接口的 `unitId/functionCode/address` 用 JSON 整数，例如 `"functionCode": 16` 表示 `0x10`。读用 `quantity`，写单个用 `value`，写多个用 `values` 数组（线圈用布尔、寄存器用 0–65535 整数），数量取数组长度。输入为线上的 **0 起始地址** `0…65535`，不直接把手册里的 `40001` 当作寄存器偏移；起始地址加数量不得超过 65536。地址、寄存器和 TCP 头的多字节字段均高字节先发，RTU 的 CRC 例外。

| 功能码 | 合法请求 | 正常响应应核对 |
|---|---|---|
| `01/02` 读线圈/离散输入 | 数量 1–2000 | 字节数为 `ceil(数量/8)`，第一个点在最低位 |
| `03/04` 读保持/输入寄存器 | 数量 1–125 | 字节数为 `2 × 数量`，数据长度相符 |
| `05/06` 写单线圈/寄存器 | `05` 仅 `FF00` 或 `0000`；`06` 为一个 16 位无符号值 | 地址和值逐字回显 |
| `0F` 写多线圈 | 数量 1–1968；按低位先打包，字节数为 `ceil(数量/8)`，末尾未用位填 0 | 回显起始地址和数量 |
| `10` 写多寄存器 | 数量 1–123；字节数为 `2 × 数量`，与实际值个数一致 | 回显起始地址和数量 |

- **RTU 边界：** ADU 最长 256 字节；CRC-16/MODBUS 初值 `FFFF`、反射多项式 `A001`，结果低字节先发。RTU 用 8 数据位；互通基线为 `8E1`，规范的无校验配置为 `8N2`。不高于 19200 bit/s 时按实际字符时间判定帧内间隔 `t1.5` 和帧间静默 `t3.5`；更高时推荐 750 µs 和 1.75 ms。Windows/USB 成批交付不等于线上的逐字节时间：结合候选长度、CRC 和可获得的时序拆帧，无法确定就保留原始数据，不使用 UI 刷新间隔定帧。
- **TCP 边界：** MBAP 的 `protocolId=0`，`length` 包含 Unit ID 和 PDU，合法范围 2–254，整帧为 `6 + length` 字节（最多 260），不带 RTU CRC。按连接缓冲半帧，循环取出连在一起的完整帧；畸形长度或残帧超时须报告并有界清理，不吞掉其他连接的数据。
- **主动交易：** RTU 每条物理通道只允许一笔在途，主动单播站号 1–247；0 是写广播、无应答，本稿建议首版构造器禁发广播。TCP 的 Unit ID 是一字节，不套用 RTU 单播限制；后端在同一连接内分配未在途的 Transaction ID。先登记待匹配请求再写入，按通道/连接实例、TCP Transaction ID（如适用）、Unit ID、功能码和上表字段匹配；异常响应为原功能码置最高位并带一个异常码，不算成功。
- **发送互斥与迟到响应：** 主动交易从受理到终态，同一 RTU 通道或 TCP 连接拒绝原始 `/send`（`409`），不能趁等待应答插入字节。从原始模式切回、或前笔交易超时后，不把未归属应答配给新请求。RTU 读应答不回显起始地址，单个 `t3.5` 静默也不能排除迟到；无设备最大应答时间等可靠隔离依据时，同形应答只能标“未匹配”。TCP 的超时 ID 不得在同一连接上立即复用。
- **结果：** 预览不发送；写线圈/寄存器须让用户确认通道、站号、地址和数值。TCP 预览中的 Transaction ID 若未分配须标为占位，日志显示实发值。交易超时标明“未收到匹配应答”，不自动重试；CRC 错、迟到、重复或不匹配的报文保留原字节并标原因。被动观察且角色不明时标“请求/响应未判定”。

**线级对照（测试输入与期望，不是真机记录）：** 站号 1，从地址 0 读两个保持寄存器。

| 场景 | 完整字节（Hex） | 期望结果 |
|---|---|---|
| RTU 请求 | `01 03 00 00 00 02 C4 0B` | 后两字节是 CRC；仅构造不产生 TX |
| RTU 正常应答 | `01 03 04 00 0A 00 14 DA 3E` | 匹配后显示寄存器值 10、20 |
| RTU 异常应答 | `01 83 02 C0 F1` | 同一请求的异常分支：异常码 `02`（非法数据地址），不显示成功 |
| TCP 请求 | `00 01 00 00 00 06 01 03 00 00 00 02` | 示例 Transaction ID 为 1，MBAP 长度 6 |
| TCP 正常应答 | `00 01 00 00 00 07 01 03 04 00 0A 00 14` | 同一连接、同一 ID，长度 7；分段或与下一帧相连均能解析 |

协议依据：[Modbus 官方规范目录](https://www.modbus.org/modbus-specifications)中的 Application Protocol V1.1b3、Serial Line V1.02 和 TCP/IP Implementation Guide V1.0b。串口参数组合参照 [Microsoft 的 DCB 说明](https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-dcb)。

### 工程文件

文件为 UTF-8 JSON，只保存可复用配置。最小合法 v1 工程：

```json
{
  "schemaVersion": 1,
  "projectId": "bench-01",
  "projectName": "台架调试",
  "channels": [],
  "presets": [],
  "filters": [],
  "parsers": [],
  "uiState": {}
}
```

- 通道保存 `id/displayName/type/settings`，不保存 `Running`、句柄、凭据、事件游标、原始报文或交易结果。`presets` 为手动发送预设（`id/name/encoding/data`），`filters` 为方向筛选（`id/name/direction`，方向为 `rx/tx/both`）；两者可选 `channelId`。`parsers` 按 `id/channelId/protocol` 绑定 `modbusRtu` 或 `modbusTcp`，须与通道类型相容。`uiState` 可记录 `selectedChannelId`，空对象亦合法。
- v0.7.0 的 `multiSend` 是可选顶层配置，含 Hex/附加帧尾/快捷键开关、周期、活动页与页/槽位；槽位含 `enabled/name/data`。默认空配置省略该键，旧 v1 工程仍可加载，文件 `schemaVersion` 保持 1。文件发送 Blob/进度、波形采样及运行态 `projectGeneration` / `projectEpoch` 不入盘；多条 JSON 导出的 `edt.multiSend.v1` 是独立条目格式，不是工程文件版本。
- `projectId` 和实体 ID 为非空字符串，各集合内 ID 唯一，所有通道引用须有效。删除通道前解除预设/筛选/解析引用，删除时清空对应选中项。除兼容旧 v1 缺 `projectName` 时补空字符串外，不静默修复错误；拒绝未知版本、非法组合、重复 ID 和失效引用，报出字段路径（如 `channels[0].settings.stopBits`）。
- **加载：** 先读入临时模型并全量校验，提交时再核对版本和通道状态。有非 `Stopped` 通道或未决设备操作时拒绝覆盖；成功一次性替换配置、递增修订号，通道一律从停止态开始。取消、失败、版本冲突均保留原工程，不打开设备。
- **保存：** 对一致的配置修订生成同目录临时文件，`FlushFileBuffers` 并关闭后，首次保存用同卷原子改名，覆盖用 Windows 原子替换，不先删除旧文件。目标文件系统不支持原子操作则拒绝，不退化为直接覆盖。取消或写入失败须保留旧文件并清理临时文件；保存期间如配置又有变更，仍提示有未保存修改。浏览器下载副本不能作为原生保存通过的证据。

<a id="acceptance"></a>

## 构建与分阶段验收

基础构建历史记录：固定随库提供 cpp-httplib 0.24.0、nlohmann/json 3.12.0 和各自 MIT 许可证；默认构建不联网、不查 Qt。2026-12-02 的基础版本曾在 Windows 11 x64 使用 MinGW-w64 GCC 13.1.0、CMake 4.2.2、Ninja 1.13.2 从新目录构建并运行测试；这不是 v0.7.0 新功能全部验收的结论，最新证据以 [验证记录](VERIFICATION.md) 为准。以下命令要求相应工具已在 `PATH`：

```powershell
cmake -S . -B build-native -G Ninja -DCMAKE_CXX_COMPILER=g++
cmake --build build-native --parallel
ctest --test-dir build-native --output-on-failure --no-tests=error
```

目标可执行文件为 `build-native/EmbeddedDebugTerminal.exe`（Ninja 单配置）；页面应从安装位置定位，不依赖启动时的工作目录。`node --check web/app.js` 仅是可选的开发期语法检查，不能替代浏览器验收，Node.js 不随产品要求安装。

**阶段证据以 [验证记录](VERIFICATION.md) 为准。** 每次验收记录版本、Windows/浏览器及设备或虚拟对端、输入、预期、实际、证据和结论。无法实测的项目写“未验收”，不以 UI 截图代替对端字节，也不以文档样例代替测试结果。基础版本的构建、HTTP/SSE、回环网络与受控 Modbus 对端记录不替代 v0.7.0 回归；真实串口引脚电气效果/热拔插、J-Link 目标板及无开发环境干净机普通用户运行仍须独立实测。

| 阶段 | 验收动作 | 通过证据 |
|---|---|---|
| 1 · 可运行基线 | 从干净构建目录离线构建并运行实际存在的测试；从默认浏览器启动、兑换一次性码、打开快照 | 版本、构建/测试输出、可执行文件与离线页面；无测试的空套件不算通过 |
| 2 · 串口闭环 | 虚拟串口对用 `115200 8N1` 做原始双向测试，发送含 `00 FF 41 0D 0A` 的已知序列；测端口占用、关闭与写入竞争、反复开关。发布前用真实串口复测及拔插 | 两端独立收发记录逐字节一致；占用/拔出有可见原因；取消不死锁，关闭后另一进程能独占该端口 |
| 3 · TCP/UDP | TCP 客户端与独立对端双向核对字节，测连接超时和 EOF；服务端接入两对端，仅向选定对端发送，再断开重接；UDP 连发两报文，测未设远端及截断 | 客户端断开原因可见；服务端连接和解析不串流，旧 `peerId` 不复用；UDP 保留两条边界和来源，无法发送/截断有明确结果 |
| J-Link RTT | 从通道栏添加并打开 RTT，查看固件日志，在通道 0 双向核对字节。测试连接失败、取消、关闭，以及保存加载工程 | 自动化对端核对分段 UTF-8 日志和二进制输入。真机验收记录探针版本、芯片、接口，核对固件实收值，并复测关闭后可再次连接 |
| 4 · Modbus | 使用对照报文及八种功能码的上下界/越界样本；覆盖半帧、粘帧、错 CRC、错长度、异常码、错 ID、超时和迟到；等应答时尝试原始发送 | 正常交易与期望字节相符；非法输入或互斥冲突不写设备，异常/未匹配不报成功；刷新后无重复写入 |
| 5 · 本机 API 与事件 | 验证会话/票据到期或重用、Host/Origin、体积/配额边界、并发修订；在历史窗内外恢复，并让一个慢客户端积压 | 窗内续接的处理序号不漏不重，视图淘汰与窗外缺口分别可见；错误码可复现，慢客户端不阻塞设备读取或其他订阅，重启后旧凭据失效 |
| 6 · 工程与页面 | 工程首次保存、覆盖再读回；试非法引用、较高版本、取消和写入失败。页面在 1280×720、640 px 窄窗和 200% 缩放下走通打开/发送/关闭，输入超过 2000 行 | 配置往返一致，失败时旧文件/工程不变；附亮/暗截图与对比度测量值、纯键盘操作和焦点记录；行数有界，清屏不影响采集 |
| 7 · 桌面发布 | Windows 10/11 的无开发环境机器，普通用户离线启动；重开页面、关闭标签、从通知区域退出；记录真实设备和浏览器版本 | 安装或便携包附页面、必要运行库及许可证；无需 Qt/Node；标签关闭不重复开设备，程序退出后端口和句柄均释放 |

<a id="review"></a>

## 请审核的首版取舍

| 待拍板项 | 本稿建议及影响 |
|---|---|
| 主动调试角色 | 串口 RTU 主站、TCP 客户端均为手动单播交易；TCP 服务端只做原始收发/报文观察，UDP 只做数据报。广播发送、从站模拟不计入首版；若需要，须另订无应答/自动应答的验收条件。 |
| 数据留存 | 首版保留有界事件历史和 2000 行视图，工程只保存配置；不承诺长时无损抓包。若现场必须留档，需先定持续时长、吞吐和可接受的缺口。 |
| 使用与交付 | 苹果风格落在浏览器页面，不改 Windows 窗口、文件选择和托盘行为。请确认现场 Windows/默认浏览器版本、代表性串口适配器和 Modbus 对端，作为最终实测清单。 |
