# 开发与验证记录

## 0.9.0 · CAN/CANFD 完整功能套件（分组/0ms 全速发送、实时落盘、总线负载图、错误历史、波特率自动识别、双通道中继）

2026-12-07 在 Windows 11 x64（MinGW-w64 GCC 13.1.0、CMake 4.2.2、Node.js `v24.16.0`）上完成与 `ZQWL-USB-CANFD-Tool V1.3.8` 功能对标的最终软件版本 `v0.9.0`（保留 `v0.8.4` 随包 `drivers/zlgcan.dll` 动态加载及全部既有功能；不含官方警告高风险的固件升级页）。

| 功能与验证项 | 实际实现与验证结果 |
|---|---|
| 后端高精发送调度（`CanTxScheduler`） | 新增 `POST /api/v1/channels/:id/can/tx-task/{start,stop}` 与 SSE `can.txTask`，支持单帧（含 `0 ms` 全速发送与循环次数/-1 持续发送、帧 ID/数据段逐帧递增）及**分组批量发送**（最多 200 条、独立勾选、子通道/帧格式/协议/BRS/DLC/Hex/行间延时、轮周期 `0 ms`~`3600000 ms`、工程持久化及 JSON 导入/导出）。 |
| 原生流式实时落盘（`CanDiskLogger`） | 新增 `POST /api/v1/channels/:id/can/capture/{start,stop}`、`SSE can.capture` 与 `FileDialogPicker::pickSaveFile` 原生保存弹窗，支持 UTF-8 BOM CSV 与对齐 TXT 实时写入及按 MB 自动分卷（`_part002`…）。 |
| 总线负载图、错误历史与双通道中继 | 新增可折叠多子通道 0–100% Canvas 负载趋势图（`#can-load-panel`）、10,000 条错误帧历史弹窗与 CSV 导出（`#dlg-can-errors`，含一键总线复位；同时注明 `zlgcan.dll` 下底层部分固件 TEC/REC 常报 `0` 的行为差异）及双通道中继选择器（`disabled` / `ch0ToCh1` / `ch1ToCh0` / `bidirectional`）。 |
| 波特率自动识别向导（`CanBaudDetector`） | 新增 `POST /api/v1/channels/:id/can/detect-baud/{start,stop}` 与 `SSE can.detect`，支持快捷模式（15 组仲裁 + 11 组数据常用预设）与全范围 BRP（`1..1024`，自定义采样点与 SJW）扫描、暂停/停止及识别结果一键回填应用。 |
| C++ / Node / 安全审计回归 | Release 全目标编译 0 警告；CTest **12/12 套件通过**（其中 `test_engine_canfd` **6/6 用例、117 项检查，0 失败**）；Node.js 前端回归 **136/136 通过**（`test_web` 21 + `test_file_send` 63 + `test_waveform` 33 + `test_send_workflow` 15 + `test_canfd` 4，0 失败）；`node --check` 覆盖 24 个 JS 脚本全过；CSP/XSS 静态检查 0 违规；`objdump -p` 确认 `EmbeddedDebugTerminal.exe` 仅静态依赖 Windows 系统 DLL（含 `ADVAPI32.dll`、`bcrypt.dll`、`IPHLPAPI.DLL`、`KERNEL32.dll`、`api-ms-win-crt-*`、`ole32.dll`、`SETUPAPI.dll`、`SHELL32.dll`、`USER32.dll`、`WS2_32.dll`），无 `zlgcan.dll` 或 MinGW 运行时静态绑定；随包 `drivers/zlgcan.dll` SHA-256 校验一致（`A7265C680E57471F4E577E4482CF0DDE8AC82E53575C23B45FBFE0A8ED1695AA`）。注：`tools/test_browser.mjs` 已通过 `node --check` 语法校验，因本环境未安装外部 `playwright-core` 依赖，本次未执行真实浏览器 E2E。 |
| 真实硬件验收清单（`FD-100K` 等实机） | 1) 单台无对端节点时请在发送区或子通道模式选用 `自发自收（环回）` 验证闭环收发、负载曲线与实时 CSV/TXT 落盘；2) 连接对端设备并正确接入 `CANH`/`CANL` 与 `120 Ω` 终端电阻时再切回 `正常发送`，观察 `错误历史` 与一键 `复位`；3) 若待测总线未知波特率，打开 `波特率识别` 点击开始，确认识别并一键回填。 |

便携交付目录与校验留档：`release/EmbeddedDebugTerminal-0.9.0-win64/`、`release/EmbeddedDebugTerminal-0.9.0-win64.zip`、`release/SHA256SUMS-0.9.0.txt`、`release/PACKAGE_VERIFICATION-0.9.0.json`。

## 0.8.1 · 去除顶部冗余通道下拉、压缩发送区布局、一键收起与高密度日志视口

2026-12-04 在 Windows 11 x64（MinGW-w64 GCC 13.1.0、CMake 4.2.2、Ninja 1.13.2、Node.js `v24.16.0`、Google Chrome `158.0.8127.108`）上完成终端工具栏与底部发送栏高密度空间优化及全量自动化回归。

| 优化项 | 实际实现与验证结果 |
|---|---|
| 去除顶部冗余通道下拉 | 移除原 `#filter-channel` 通道下拉框，在多通道（≥ 2）时替换为单键切换胶囊 `#btn-all-channels`（「全部通道」）；点击左侧通道卡片即刻直切单通道接收与发送视图，点击「全部通道」可随时切换回混排视图。 |
| 压缩发送栏并支持一键收起 | 合并原两行发送选项头为单行紧凑 `.cmp-top`（模式切换 + 编码/换行/校验/预设/内联循环 + 字节计数 + `#btn-cmp-fold` 收起按钮），单行省略展示 Hex 预览与状态结果，紧缩多条/文件发送面板行距与分页按钮宽度，同步收紧日志表头与行高（`27 px` 行高）。在 `1280×720` 下单条发送栏高 `≤ 145 px`，点击「收起」后折叠至 `≤ 56 px` 并使 `#msglist` 可视高度直接扩大 `≥ 55 px`；在 `1440×900` 下多条发送栏高 `≤ 290 px`，`640×720` 与 `640×360`（200% 等效）横向溢出 `0 px`。 |
| 全量自动化回归与视觉核查 | C++ CTest **10/10 套件通过**（250 用例、11,603 项检查，0 失败）；Node 前端全量回归 **132/132 通过**（`test_web` 21 + `test_file_send` 63 + `test_waveform` 33 + `test_send_workflow` 15，0 失败）；真实 Chrome E2E `tools/test_browser.mjs` **19/19 步骤通过**（报告位于 `build-release/browser-verification-0.8.1/results.json`，0 页面异常、0 非预期控制台报错、0 CSP 违规、0 外部网络请求），人工复核 `rtt-terminal-dark.png`、`multisend-light.png` 与 `reflow-200-dark.png` 排版清晰、无遮挡错位。 |

便携交付目录与校验留档：`release/EmbeddedDebugTerminal-0.8.1-win64/`、`release/EmbeddedDebugTerminal-0.8.1-win64.zip`、`release/SHA256SUMS-0.8.1.txt`、`release/PACKAGE_VERIFICATION-0.8.1.json`。

## 0.8.0 · 左侧通道一键直切接收视图与 J-Link RTT 日志等级五色高亮

2026-12-04 在 Windows 11 x64（MinGW-w64 GCC 13.1.0、CMake 4.2.2、Ninja 1.13.2、Node.js `v24.16.0`、Google Chrome `158.0.8127.108`）上按用户需求与《项目开发流程规范文档》完成左侧通道交互直切优化、J-Link RTT 接收日志按前缀等级五色区分高亮及全量软件自动化回归。

| 优化项 | 实际实现与验证结果 |
|---|---|
| 点击左侧通道直接切换终端接收视图 | 点击左侧通道栏任意通道卡片/图标（`.chan.ch-card`）时，在选中当前通道的同时立即将终端顶部通道筛选（`#filter-channel`）同步切换至该通道并刷新报文列表（即便当前已选中该通道但用户曾临时切到「全部通道」，再次点击左侧卡片也会立即切回单通道接收视图；在「分析」或「设置」页点击左侧通道自动切回「终端」视图，在「协议」或「波形」页点击则保持当前页并切换目标通道；同时处理 `POST /channels` HTTP 201 早于 SSE `project.updated` 到达时的延迟同步）。保留顶部「全部通道」下拉项以兼容多通道混排观察。 |
| J-Link RTT 接收日志等级五色区分 | 针对 `jlinkRtt` 通道的 `RX` 文本视图（`自动` 与 `文本` 模式），自动识别行首（含可选前导空白、时间戳括号 `[12.34]`、`[I/TAG]` 及格式化 ANSI CSI 转义前缀）日志等级并分级着色：`I/` → 蓝色（亮 `#0068bd` `5.653:1` / 暗 `#48bfff` `8.250:1`）、`D/` → 绿色（亮 `#147a38` `5.425:1` / 暗 `#3ad16a` `8.523:1`）、`W/` → 橙黄色（亮 `#9e4d00` `5.974:1` / 暗 `#ffb02e` `9.329:1`）、`E/` → 红色（亮 `#c4231c` `5.826:1` / 暗 `#ff6259` `5.794:1`）、其他前缀 → 紫色（亮 `#7b35b5` `6.957:1` / 暗 `#c78aff` `6.901:1`）。单包内跨多行不同等级日志自动按行合并渲染，切换 `Hex` 模式自动还原字节视图，非 RTT 通道与 `TX` 行不受影响。 |
| 全量自动化回归与视觉核查 | C++ CTest **10/10 套件通过**（250 用例、11,603 项检查，0 失败）；Node 前端全量回归 **131/131 通过**（`test_web` 20 + `test_file_send` 63 + `test_waveform` 33 + `test_send_workflow` 15，0 失败）；真实 Chrome E2E `tools/test_browser.mjs` **19/19 步骤通过**（报告位于 `build-release/browser-verification-0.8.0/results.json`，0 页面异常、0 非预期控制台报错、0 CSP 违规、0 外部网络请求），人工复核 `rtt-terminal-dark.png` 与 `rtt-terminal-light.png` 五色显示清晰、无遮挡错位。真实硬件未验收边界与 0.7.0 一致（见下节）。 |

便携交付目录与校验留档：`release/EmbeddedDebugTerminal-0.8.0-win64/`、`release/EmbeddedDebugTerminal-0.8.0-win64.zip`、`release/SHA256SUMS-0.8.0.txt`、`release/PACKAGE_VERIFICATION-0.8.0.json`。

## 0.7.0 · 全模式帧尾校验、串口 DTR/RTS 控制、多条发送、文件分包与 VOFA+ 波形示波器

2026-12-04 在 Windows 11 x64（MinGW-w64 GCC 13.1.0、CMake 4.2.2、Ninja 1.13.2、Node.js `v24.16.0`、Google Chrome `158.0.8127.108`）上按批准计划与《项目开发流程规范文档》完成 v0.7.0 全部软件功能、竞态加固、原生控制 helper 接线及全量软件自动化回归。

### 自动化测试结果（2026-12-04 最终构建）

- **原生 Release 全量构建**：`cmake --build build-release --parallel 4 --target all edt_dev_server`，零警告、零错误。
- **C++ CTest 全量回归**：**10/10 套件通过，250 个用例、11,603 项检查，0 失败**（总耗时 8.74 s，详细日志见 `build-release/Testing/Temporary/LastTest.log`）。
- **前端 Node 全量回归**：`node --test tests/test_web.mjs tests/test_file_send.mjs tests/test_waveform.mjs tests/test_send_workflow.mjs`，**130/130 用例通过，0 失败 / 0 取消 / 0 跳过**（总耗时 0.91 s）；全部 `web/*.js` `node --check` 与 `git diff --check` 零错误。
- **真实 Chrome 端到端回归**：`tools/test_browser.mjs`（报告位于 `build-release/browser-verification-0.7.0-final/results.json`），**19/19 步骤通过**；`pageErrors = 0`、`consoleErrors = 0`（预期负向 API 测试的 501/409 状态除外）、`cspViolations = 0`、`actualExternalNetworkRequests = 0`、`serialPortsOpened = 0`。

| 自动化套件 | 用例数 | 检查 / 断言 | 核心验证覆盖 |
|---|---:|---:|---|
| `test_core` | 64 | 1314 | 认证、一次性码/票据、会话到期、事件历史/配额、操作终态、字节编码、随机数、时间 |
| `test_api` | 17 | 4922 | HTTP/SSE 认证、Host/Origin、CSP/白名单、`/channels/{id}/lines` 严格类型/硬件 RTS 门禁/异步 `serialLines` 操作、`multiSend` 与 `projectGeneration` 契约 |
| `test_lifecycle` | 13 | 1725 | DTR/RTS 逐引脚未知、普通失败/异常不回滚、close/device_lost/control_timeout 竞态、write→lines→write 串行、排队取消且 `bytesWritten=null`、全确认但非 live 时 `result.modemLines=null` |
| `test_net` | 20 | 384 | Winsock 回环 TCP/UDP、多对端、EOF/reset、取消与句柄卫生 |
| `test_serial` | 16 | 424 | SetupAPI 枚举、非法参数与未打开串口门禁、窄函数指针 fake 注入覆盖 `runSerialLineControl` 立即/异步成功、ResetEvent/issue/wait 错误、stop/timeout、CancelIoEx 完成与未完成、`ERROR_IO_INCOMPLETE`、完成优先竞态、卡死禁止复用及迟到完成内存存活 |
| `test_modbus` | 44 | 563 | 8 功能码编解码、CRC/MBAP、半帧/粘帧/残帧与异常边界 |
| `test_modbus_txn` | 26 | 261 | 正常/异常/超时/迟到/重复/归属不明与旧请求隔离 |
| `test_engine_modbus` | 11 | 797 | 真实 Engine ADU 实发、分段应答、互斥、未知写入与取消 |
| `test_project` | 31 | 969 | 旧版 v1 逐字节 roundtrip 兼容、`multiSend` 内部 null/伪装整数/100–101 emoji/65536–65537 UTF-8 字节/非法 UTF-8/空非默认模型拦截及无损拒绝保存 |
| `test_engine_project` | 8 | 244 | 工程加载/保存异步边界与 `projectGeneration` `0→1→2` 递增（settings/save 不变） |
| `tests/test_web.mjs` | 19 | — | 基础字节/预设/Modbus 预览与确认/两步式弹窗/RTT/终端流式解码/v0.7 流水线与模块冒烟 |
| `tests/test_file_send.mjs` | 63 | — | 16 MiB O(1) 惰性 `Blob.slice`、7 档包长、UDP 上限、读/发/延时中途停止、部分/未知/非法写入数零重发、epoch/选择/重入隔离 |
| `tests/test_waveform.mjs` | 33 | — | FireWater/JustFloat/CustomFrame 有界流式解析、跨包 1B 拆包、>64 KiB 批次不截断、5000×16 环/CSV、TCP/UDP 来源 LRU 隔离、暂停/gap 边界、Canvas 极值容错与真实 `text()` 响应快捷调参 |
| `tests/test_send_workflow.mjs` | 15 | — | 真实模块集成回归：4.1 迟到 202 跨代际/换实例/同代际 `snapshotSerial` 只读 `reconcile` 与 GET 重试；4.2 排队 multi PUT 防盲覆盖外部更新；4.3 旧 multi ACK 冲突保留草稿、后续改名不丢草稿、取消/采用/确认覆盖分支；4.4 数字快捷键非数字/IME/Dead/NumLock 关/修饰键/弹窗/抽屉守卫；1 MiB 含转义上限与 fatal UTF-8 导入 |

### 真实浏览器端到端与视觉/对比度核查（Chrome 158.0.8127.108）

| 验证维度 | 实际结果 |
|---|---|
| 全模式换行 + 自动校验 | Hex 模式下启用 CRLF + Sum8 跳 2 B，实发 `AA 55 C9 01 01`，独立 TCP 对端逐字节实收 `AA 55 C9 01 01 CB 0D 0A`；空输入禁发不追加字节。 |
| 多条发送、快捷键与 JSON 往返 | 2 页多条单发/勾选序列/循环运行期间控件只读/停止停发/修改顶部帧尾自动停发；主键盘数字与输入聚焦下 `Alt+1` 正常触发，`End` 非数字键不发；实际浏览器下载 `exported-multisend.json` 核对 `edt.multiSend.v1` schema 后重新上传导入并刷新页面验证回放一致；工程保存落盘并重新加载验证全部通道停止、计数归零、多条配置完整恢复。 |
| 文件分包与中途停止 | 300 B / 128 B 完整发送与独立 TCP 对端逐字节一致；1024 B / 64 B / 45 ms 中途停止后对端实收精确整包前缀，确认字节数准确且无后续补包。 |
| VOFA+ 波形、Canvas 与来源隔离 | FireWater（忽略日志行、识别 `temp`/`pwm`、暂停不采样、滚轮缩放、拖拽平移、十字准星、图例实时更新）、JustFloat（11 B 拆包、错位尾/NaN 丢弃并自愈）、CustomFrame（非法帧头中文报错、`scale=0` 精确输出 `0`、坏校验丢弃、实际下载 CSV 文件核对内容）；Canvas 实测绘制多色像素且切换深/浅主题背景像素同步重绘；固定监听 TCP 通道同时选中 UDP 通道时快捷调参仅发往 UDP 对端；双 UDP 端口交错分片推流无跨来源污染。 |
| 对比度、窄窗与人工看图 | WCAG 约定色对实测最小值：亮色正文 `≥13.396:1`、辅助字 `≥5.720:1`、主按钮 `5.338:1`、控件/焦点 `≥4.065:1`；暗色正文 `≥11.991:1`、辅助字 `≥5.895:1`、主按钮 `4.995:1`、控件/焦点 `≥4.147:1`；`prefers-reduced-motion: reduce` 过渡 `0s`。多条、文件、CustomFrame 与波形面板在 `640×720` 与 `640×360`（200% 等效内容几何）下 `scrollWidth ≤ innerWidth`（横向溢出 `0 px`）。已人工查阅 `terminal-light.png`、`multisend-light.png`、`filesend-light.png`、`waveform-light.png`、`waveform-dark.png`、`multisend-narrow.png`、`waveform-narrow.png`、`reflow-200-dark.png`，无遮挡错位。 |

### v0.7.0 仍未验收项（人工 / 真实硬件缺口）

> 以下项目在当前自动化环境中未实测，**明确记为未验收**；历史 0.6.0 CH340 压测记录不能用来替代 v0.7.0 新增引脚控制、文件分包或波形功能的真机验收。

| 项目 | 当前状态与待补测条件 |
|---|---|
| 真实串口 DTR / RTS 电气电平与 RTS/CTS 硬件流控 | **未验收**（本轮未打开物理串口，避免 DTR 误复位外部设备；须在代表性 USB 转串口适配器上实测电平变化、流控保护与部分失败表现） |
| USB 串口热拔插与驱动阻塞恢复 | **未验收**（须在真实硬件上验证运行态/引脚控制中途热拔插 `device_lost` 及关闭释放） |
| 真实 J-Link 探针 + 目标板 RTT 通道 0 | **未验收**（浏览器回归使用本机 TCP 桥接回环，未连接实体 J-Link 与 MCU） |
| Windows 原生文件对话框与通知区域托盘交互 | **未验收**（浏览器回归使用固定路径 test picker，未自动化人工操作原生对话框、托盘菜单重开/退出及 Explorer 重启恢复） |
| 无开发环境的 Windows 10/11 普通用户离线机器 | **未验收**（已通过 `objdump -p` 与逐文件校验核实仅依赖 Windows 系统 DLL，仍须在干净离线机上实跑） |
| 浏览器原生 200% 缩放 UI 与边缘/其他浏览器、MSVC 独立构建 | **未验收**（自动化仅覆盖 Chrome `640×360` 等效内容几何及 MinGW-w64 GCC 13.1.0 构建） |
| 真实高频推流下的持续 60 FPS 与原版 VOFA+ 互操作实测 | **未验收**（本版仅验证有界流式解析、可见时 RAF 合帧与协议算法向量，不承诺任意设备稳定 60 FPS） |

便携交付目录与校验留档：`release/EmbeddedDebugTerminal-0.7.0-win64/`、`release/EmbeddedDebugTerminal-0.7.0-win64.zip`、`release/SHA256SUMS-0.7.0.txt`、`release/PACKAGE_VERIFICATION-0.7.0.json`。

## 0.6.0 · LinkScope 全高紧凑终端重构（侧栏收纳状态卡 · 释放串口数据视口）

2026-12-03 在 Windows 11 x64 上按新版紧凑原型 `嵌入式调试助手UI (3).html` 与《项目开发流程规范文档》完成布局精简重构，解决主区顶部横幅与统计条占用串口数据空间的问题，并通过全量自动化回归（CTest **10/10**、前端单测 **15/15**、官方 Chrome E2E **18/18**）及外接 `USB-SERIAL CH340 (COM12)` 大数据量压测与视口几何核验。

| 验证路径 | 实际结果 |
|---|---|
| 侧栏当前通道卡与无横幅全高终端 | 1) 将原主区顶部的通道状态、编辑/删除/导出操作、2×2 实时迷你统计（接收字节、发送字节、实时 `帧/分`、错误帧高亮）及带电源图标的「建立连接 / 断开连接」主按钮整体收纳至左侧 236 px 通道栏底部的 `.cur-card`（无通道时自动隐藏以保持空态清爽），工程卡精简为紧凑双行；2) 桌面端终端页完全隐藏顶部页头（`pagebarDisplayOnTerminal = "none"`），将通道圆点、简称与参数胶囊（`.term-id`）内嵌至单行终端工具栏最左侧；3) 协议、分析与设置页改用 30 px 单行轻量细页头（`.pagebar`），协议页右侧帧记录面板改为全高自适应内滚（`.frame-panel`），分析页 SVG 吞吐趋势图增高至 `220 px`。 |
| 串口数据可视高度实测与自动换行保持 | 在 `1440×900` 视口实测：终端报文区顶部起点从旧版约 `280 px` 上移至 **`98 px`**，日志可视高度提升至 **`576 px`（增加约 `182 px` / `+46%`，同屏单行容量达 16+ 行）**；同时完整保留默认开启的到边界自动换行（`#btn-wrap`）与 `> 4096 B` 超长流多行切分，`clientWidth = 1096 px`、`scrollWidth = 1096 px`（**横向溢出 `0 px`**）。窄窗（`≤ 760 px`）与 `200%` 缩放等效视口（`640×360`）下细页头自动保留抽屉菜单与快捷连接入口，Tab 焦点闭环与键盘可达性零回归。 |
| CH340（COM12）硬件压测与全量回归 | 外接 `USB-SERIAL CH340 (COM12)`（TX–RX 短接）复测 **6/6 全通**（报告位于 `build-release/ch340-stress-0.6.0/ch340-stress-report.json`）：五档波特率（`9600`–`1000000` bps）100% 逐字节一致；`921600 bps` 下 `4 KiB`（`84 ms`）、`16 KiB`（`251 ms`）、`64 KiB`（`856 ms`，`74.8 KiB/s`）及 200 帧连续 UTF-8 突发压测零丢包、零线路错误、渲染帧延迟 `2.2 ms`；全量 8 张 `ui-060-*.png` 截图人工核对无遮挡无错位，0 CSP 违规、0 外部网络请求。 |

可运行目录为 `release/EmbeddedDebugTerminal-0.6.0-win64/`，便携包为 `release/EmbeddedDebugTerminal-0.6.0-win64.zip`。

## 0.5.0 · LinkScope 原型级矢量 UI、终端到边界自动换行、J-Link RTT 驱动加固与 CH340 大数据压测

2026-12-03 在 Windows 11 x64 上按《项目开发流程规范文档》完成参考 HTML 原型视觉与矢量图标全面对齐、终端默认**到边界自动换行**与超长连续流（> 4096 B）多行切分渲染、SEGGER J-Link RTT 驱动与协议深度加固、全量自动化回归（C++ CTest **10 套 / 230 个用例 / 8,269 项检查 0 失败**、Node 前端行为单测 **15/15**、官方 Chrome E2E **18/18**）以及外接 `USB-SERIAL CH340 (COM12)`（TX–RX 短接）的大数据量发送与突发压力实测。

| 验证路径 | 实际结果 |
|---|---|
| LinkScope 参考原型与矢量图标重构 | 对齐参考原型视觉体系：统一采用 Lucide 几何 24×24 纯 `createElementNS` 矢量线框图标（剔除粗糙 Unicode 符号，严格零外链、零 `innerHTML`）、60 px 窄图标栏 + 236 px 通道卡片栏、Aurora 三色径向渐变横幅、柔和填充连接/断开按钮（`.btn-green` / `.btn-red`）、苹果风 `.sw` 拨动开关（协议解析绑定）、下拉框内置矢量箭头、两步式 Centered Sheet 通道弹窗与 60 秒 SVG 实时吞吐量面积曲线。全量 8 张 `1440×900` 亮/暗视图截图复核无错位，0 CSP 违规、0 外部网络请求。 |
| 终端到边界自动换行与超长流分行渲染 | 五列终端表格默认开启 `#btn-wrap`（`自动换行`，`aria-pressed="true"`），`.row .bytes` 采用 `white-space: pre-wrap; overflow-wrap: anywhere`，彻底消除横向滚动条；复现用户 `COM12 · 115200 8N1` 下 58 B 与 244 B 报文场景，实测 `clientWidth = 1092 px`、`scrollWidth = 1092 px`（**横向溢出 `0 px`**，行高自动扩展为 `63 px` / `189 px`），尾部字节无需左右拖动即可完整显示；点击 `自动换行` 可随时切换回 `.msglist.nowrap` 单行横向滚动模式（`overflowPx = 4525 px`）。单次超过 `4096 B` 的连续流突发自动按 `4096 B` 连续切分多行（上限 32 片 / 128 KiB），零尾部截断。 |
| J-Link RTT 驱动与协议层深度优化 | 1) **多源受信查找**：`src/native/hal/rtt.cpp` 按 `HKLM`/`HKCU`（64 位与 `WOW6432` 视图）及官方 `%ProgramW6432%`/`%ProgramFiles%`/`%ProgramFiles(x86)%\SEGGER\JLink*`（按版本号倒序优先新版）自动定位 `JLink.exe`，严禁读取 `PATH`/当前目录；2) **自动启动内核与控制块定位**：连接后自动下发 `exec SetRestartOnClose = 0`、可选 `exec SetRTTAddr` / `exec SetRTTSearchRanges`（前后端均支持 `0x<地址>` 或 `0x<起始> 0x<长度>` 严格校验）及 `g`（Go，防止连接后 MCU 停机导致无 RTT 输出）；3) **协议净化与占用检测**：USB 与桥接双模式内置 `RttProtocolFilter`，静默剥离 SEGGER PC 端 `Real time terminal output ... Process:` 握手横幅而不污染目标原始字节，桥接配置 `rttAddress` 时自动下发 `$$SEGGER_TELNET_ConfigStr=...$$`，识别多客户端冲突并映射为 `rtt_busy`；4) **本机 J-Link V8.74 实测**：在未插物理 J-Link 探针环境下实调本机 `C:\Program Files\SEGGER\JLink_V874\JLink.exe`，准确返回中文诊断 `未检测到 USB 连接的 J-Link 探针…` 并干净回收作业对象；实际物理 J-Link 探针与目标 MCU 板卡留待用户接入硬件时复核。 |
| CH340（COM12）多波特率、大数据发送与 200 帧并发压测 | 外接 `USB-SERIAL CH340 (COM12)`（TX–RX 短接）浏览器端到端实测 **6/6 全通**（报告位于 `build-release/ch340-stress-0.5.0/ch340-stress-report.json`）：1) `9600` / `115200` / `460800` / `921600` / `1000000` bps 五档波特率含 `0x00/0xFF/0x7F/0x80/0xFE` 边界字节与中文 UTF-8 混合帧 **100% 逐字节精确回环**；2) `921600 bps` 大数据量单次发送实测：**`4,096 B`（`83 ms`，`48.2 KiB/s`）、`16,384 B`（`247 ms`，`64.8 KiB/s`）、`65,536 B / 64 KiB`（`857 ms`，`74.7 KiB/s`）全部 `txBytes === rxBytes` 100% 零丢包、零线路错误（`lineErrors = 0`）**；3) **200 帧连续高频 UTF-8 中文日志突发压测**（共 `16,400 B`，中途执行暂停滚动与恢复滚动交互）：100% 字节无损、零 `U+FFFD` 乱码、DOM 行数受控（`421 ≤ 2000`）、横向溢出 `0 px`、渲染帧延迟 `rafLatencyMs = 1.8 ms`。 |
| 全量自动化回归与 WCAG AA 对比度 | CTest 10/10（230 用例、8,269 项检查）、`tests/test_web.mjs` 15/15、官方 `tools/test_browser.mjs` 18/18 全部通过（报告位于 `build-release/browser-verification-0.5.0/results.json`）。实测对比度：亮色正文 `≥13.396:1`、辅助字 `≥5.720:1`、主按钮 `5.338:1`、控件/焦点 `≥4.065:1`；暗色正文 `≥11.991:1`、辅助字 `≥5.895:1`、主按钮 `4.995:1`、控件/焦点 `≥4.147:1`；`prefers-reduced-motion: reduce` 过渡时长 `0s`。 |

可运行目录为 `release/EmbeddedDebugTerminal-0.5.0-win64/`，便携包为 `release/EmbeddedDebugTerminal-0.5.0-win64.zip`。

## 0.4.0 · LinkScope 工作台 UI 全面重构、4 KiB 流式读缓冲优化与 CH340 深度硬件测试

2026-12-03 在 Windows 11 x64 上按《项目开发流程规范文档》完成 LinkScope 视觉与交互全面升级、串口 HAL `4 KiB` 读缓冲延迟优化、全量自动化回归（C++ CTest 10/10、前端单测 15/15、官方 Chrome E2E 18/18）以及基于外接 `USB-SERIAL CH340 (COM12)`（TX–RX 短接）的 **9 维度 76 项深度硬件测试**与 **Chrome 真机 UI 联调验收（4/4）**。

| 验证路径 | 实际结果 |
|---|---|
| LinkScope 完整 UI 落地 | 实现 60 px 窄图标栏（渐变品牌徽标、悬停浮层提示、左指示条、底部外观切换）+ 236 px 通道栏（渐变通道类型图标、角标状态点、实时帧数、底部渐变工程卡片与统一 `+ 添加通道` 按钮）、Aurora 三色径向渐变横幅、终端 4 卡片迷你统计条（接收/发送字节、近 60 秒实时 `帧/分`、错误帧）、20 px 圆角五列终端面板与聚焦环 Composer 发送栏、`Ctrl+K` 快捷过滤、本地 `.log` 导出、Modbus 实时 CRC16/MBAP 帧预览框与帧导出、数据分析 60 秒真实吞吐量 SVG 面积曲线（纯 `createElementNS` DOM，零 `innerHTML`）、设置页四色强调色点选与 Centered Sheet 两步式弹窗、底部全局状态栏与 Toast 轻提示。 |
| 串口 HAL 4 KiB 缓冲与延迟优化 | 实测 `CH341SER.SYS` 在无 `≥4 ms` 静默的连续高速流下会填满 `ReadFile` 缓冲才返回；原 `16 KiB` 缓冲在 `115200 bps` 下导致约 `1.42 s` 交付延迟并触发终端 `4096 B` 单行截断。将 `src/native/hal/serial.cpp` 的 `kReadBufferBytes` 调整为 `4 KiB` 后，与终端 `MAX_ROW_BYTES = 4096` 完全对齐，`64 KiB` 连续流精确按 `16 × 4096 B` 分块交付，流式延迟降低 4 倍且终端零截断。 |
| CH340（COM12）9 维度深度硬件测试（76/76 通过） | 1) SetupAPI 正确枚举 `USB-SERIAL CH340 (COM12)`；2) **15 档波特率**（`1200/2400/4800/9600/19200/38400/57600/74880/115200/230400/460800/921600/1000000/1500000/2000000` bps，`8N1`）全部含 `0x00/0x11(XON)/0x13(XOFF)/0x1A/0x7F/0x80/0xFF` 的 29 B 二进制透明回环 100% 逐字节一致且单块交付、0 线路错误；3) **6 种帧格式**（`8N1`/`8E1`/`8O1`/`8N2`/`7E1`/`7O1` @ `115200`）128 B 全部单块无损；4) **防拆包突发**（`9600`/`115200`/`921600`/`1000000` 各 20×15 B）：**80/80 完整单块、`multiChunk=0`、`oneByteChunks=0`**；5) **64 KiB (65,536 B) 持续高速 PRNG 压测**：`115200 bps` `11.27 KiB/s`（`100.16%` 线速）、`921600 bps` `81.54 KiB/s`（`90.60%`）、`1000000 bps` `87.91 KiB/s`（`90.02%`）、`1500000 bps` `120.51 KiB/s`（`82.27%`）均 **65,536/65,536 B 零丢包零误码**（`chunks=16`，`lineErr=0`）；`2000000 bps` 无硬件流控下短包（29 B，`rtt=6.6 ms`）无损，64 KiB 满载全双工受限于 CH340 USB 1.1 片上硬件 FIFO（无 RTS/CTS 时收 65,515/65,536 B）；6) **150 B 中英+Emoji UTF-8 跨块回环**在 `9600`（`[32,32,32,32,22]`）/`115200`/`1000000` 下零损坏；7) **Engine Modbus RTU 硬件实测（`115200 8E1`）**：FC05（`17.17 ms`、`01 05 00 10 FF 00 8D FF`）与 FC06（`15.40 ms`、`01 06 00 20 12 34 85 77`）硬件回显精确匹配；FC03 在途期间原始发送返回 `409 modbus_busy` 且回显请求正确超时不误判；被动解析器准确标出坏 CRC 帧（`crc_error`）且物理串口保持 `running`；8) **`9600 bps` 16 KiB 写入中途 `CancelIoEx` 取消恢复**：`65 ms` 干净中止并返回 `stopping`（`confirmedWritten=0, known=1`），随后立即重开回环正常；9) **并发独占锁与 30 次快速开关压测**：重复打开报 `port_busy`；30 次 `open → 256 B 回环 → close` 全通且进程句柄 `104 → 104`（零泄漏），关闭后独立 `CreateFileW` 立即独占成功。 |
| 自动化回归、CH340 浏览器联调与 WCAG AA 对比度 | CTest 10/10 通过；`node --test tests/test_web.mjs` 15/15 通过（含 `fmtCount` 整数计数回归修复、Modbus 本地实时 CRC16/TCP 预览、SVG 曲线与错误计数）；独立 Chrome `158.0.8127.108` 官方回归 18/18 通过，0 页面异常、0 外部网络请求、0 CSP 违规；CH340 真机 Chrome 联调 4/4 通过（发现 `COM12` 芯片标签、Hex/UTF-8 实时回环、4 卡统计条与 `Ctrl+K` 过滤、Modbus FC06 真机确认回显匹配、60 秒 SVG 实时曲线及亮/暗主题与强调色截图人工复核无错位）。实测对比度：亮色正文 `≥13.396:1`、辅助字 `≥5.720:1`、主按钮 `5.338:1`、控件/焦点 `≥4.065:1`；暗色正文 `≥11.991:1`、辅助字 `≥5.895:1`、主按钮 `4.995:1`、控件/焦点 `≥4.147:1`；`prefers-reduced-motion: reduce` 过渡时长 `0s`。 |

可运行目录为 `release/EmbeddedDebugTerminal-0.4.0-win64/`，便携包为 `release/EmbeddedDebugTerminal-0.4.0-win64.zip`。

## 0.3.0 · 串口拆包修复、流式合包与工作台 UI 升级

2026-12-02 在 Windows 11 x64 上按《项目开发流程规范文档》完成后端串口读超时重构、前端全流式通道跨块 UTF-8 解码与短时合包优化、LinkScope 风格三栏工作台 UI 升级、全量自动化回归及真实 CH340（COM12）硬件回环验收。10 套 CTest 全部通过（229 个用例、8253 项检查，0 失败）；`node --test tests/test_web.mjs` 14/14 通过；独立 Google Chrome `158.0.8127.108` 浏览器全链路回归 18/18 通过。

| 验证路径 | 实际结果 |
|---|---|
| 串口“1 B + N-1 B”拆包根因修复（HAL + 前端） | 将 `src/native/hal/serial.cpp` 原 `COMMTIMEOUTS{MAXDWORD, MAXDWORD, 50, 0, 0}`（首字节到达立即返回导致拆成 `1 B + N-1 B`）重构为按波特率与字符位宽动态计算的 `computeSerialReadTimeouts`（`ReadIntervalTimeout = clamp(ceil(charTimeMs * 3.5), 4 ms, 20 ms)`，`ReadTotalTimeoutMultiplier = 0`，`ReadTotalTimeoutConstant = 45 ms`），保证 `onTick()` 仍 ≤ 45 ms 触发且 Modbus RTU 分帧/静默超时零回归；前端 `web/terminal.js` 将按 `(channelId, direction, peerId)` 隔离的流式 `TextDecoder` 扩展到全部流式通道（`serial` / `tcpClient` / `tcpServer` / `jlinkRtt`），并实现扣除串口线上传输耗时后的 `≤ 15 ms` 智能静默合包（上限 `4096 B`，提供“合包显示”开关，严格排除 UDP 数据报，方向交替、对端切换、事件、缺口、暂停及清屏强制断行）。 |
| 真实串口硬件回环（CH340 · COM12） | 外接 `USB-SERIAL CH340 (COM12)` 短接 TX–RX 实测通过：`9600`、`115200`、`921600`、`1000000` bps（`8N1`）四档速率下各连发 5 次 `the tatle is sb`（15 B），后端 `ReadFile` 分块均为 `[15, 15, 15, 15, 15]`，前端显示严格为 **5 行完整 `15 B` 接收（零拆包，不再出现 `1 B + 14 B`）**；四档速率下 `00 FF 41 0D 0A`（5 B）均为 1 行 `5 B` 且逐字节一致；58 字节中文 UTF-8（`嵌入式调试终端CH340中文UTF-8无损回环实测！`）在四档速率下（含 `9600 bps` 跨 `32 B + 26 B` 两次系统读取）均完整合并为 1 行 `58 B` 且零 `U+FFFD` 替代符乱码；`4096 B`（`0x00..0xFF × 16`）连续数据在四档速率下均 100% 逐字节无损回环（`115200`/`921600`/`1000000` bps 均为单行 `4096 B`）；运行期间重复打开同一端口返回 `port_busy`（`串口 COM12 已被其他程序占用`）；关闭通道后独立外部进程可立即独占打开 `COM12` 并逐字节回环 `00 FF 41 0D 0A`。 |
| LinkScope 风格三栏工作台与两步式弹窗 | 落地 62 px 极简活动栏（含渐变品牌标识、四视图导航高亮条及底部手动亮/暗主题切换，默认仍跟随系统主题）、248 px 通道卡片栏（左侧状态色条、彩色类型图标、脉冲状态点、`RX / TX` 迷你统计及底部虚线统一 `+ 添加通道` 入口，无独立“添加 RTT”按钮）、52 px 顶部状态栏（参数胶囊芯片与 `RX / TX` 实时计数）、两步式添加通道向导（Step 1 严格仅展示后端真实支持的 5 种通道卡片，Step 2 保留完整波特率/RTT 速率下拉 + `自定义…` 及可点击串口芯片标签，编辑通道直达参数页）、数据分析页 4 列 KPI 统计卡片与设置页双栏分组布局。 |
| 统一通道入口与 RTT / TCP 跨包中文终端 | 经两步式“添加通道”弹窗新建 `J-Link RTT` 并校验 USB/已有服务参数联动。本机 RTT 与 TCP 客户端测试对端将中文 UTF-8 多字节字符拆包投递，页面均无损解码且无 `U+FFFD` 替代符乱码，关键字搜索精确命中，对端逐字节实收 `00 FF 41 0D 0A`。 |
| USB 会话生命周期与 SEGGER 工具 | 原生测试子进程覆盖 Commander 打开、双向收发、诊断输出、意外断开、连接失败、取消、超时和进程回收。本机 J-Link Commander 8.74 缺少指定探针时返回 `rtt_connect_failed`，关闭后可重配。实际探针与目标板通道 0 仍待硬件联调。 |
| 全模块回归与 WCAG AA 对比度 | 覆盖空态串口扫描、RTT 编辑模式切换回显、UTF-8+CRLF 与 Base64 实发、`Ctrl+Enter` 发送、`Alt+↑/↓` 历史回溯、TCP 双对端与重连、UDP 边界与零字节数据报（0 ms 间隔绝不合包）、2050 报文淘汰/暂停/清屏、Modbus 主站读请求/异常/超时/迟到/写确认取消及确认实发、数据分析 KPI/保存筛选/协议解析拦截、预设填入不自动发送、手动与跟随系统双模式主题切换、640 px 窄窗抽屉 Tab 闭环、`200%` 等效视口（`640×360`）、离线零外部请求（CSP 零内联违规）及 6 通道工程原子保存加载往返。实测对比度：亮色正文 `≥15.027:1`、辅助字 `≥6.378:1`、主按钮 `6.702:1`、控件/焦点 `≥4.233:1`；暗色正文 `≥11.159:1`、辅助字 `≥6.104:1`、主按钮 `5.169:1`、控件/焦点 `≥4.437:1`；`prefers-reduced-motion: reduce` 过渡时长 `0s`。 |

可运行目录为 `release/EmbeddedDebugTerminal-0.3.0-win64/`，便携包为 `release/EmbeddedDebugTerminal-0.3.0-win64.zip`。

## 0.2.0 · J-Link RTT 统一入口与波特率交互基线

2026-12-02 交付统一“添加通道”J-Link RTT 入口、波特率下拉及初版串口回环验证。

## 0.1.0 · 原版验证记录

以下为 2026-12-02 首版交付时的测试、环境和文件校验记录。

## 环境与构建

| 项目 | 实际环境 |
|---|---|
| 工作区 | `E:\桌面\串口优化`；原目录没有 Git 元数据，不能提供提交号 |
| 操作系统 | Windows 11 家庭中文版 x64，版本 `10.0.22635`，Build 22635 |
| C++ 工具链 | MinGW-w64 GCC 13.1.0 |
| 构建工具 | CMake 4.2.2、Ninja 1.13.2 |
| 浏览器 | Google Chrome `158.0.8127.89`，独立后台实例 |
| 可选开发工具 | Node.js `v24.16.0`，现有 Playwright Core `1.65.0`，未安装额外依赖 |
| 构建目录 | 新建 `build-release/`，Release、x64，默认完整构建 |

从新目录执行 CMake 配置和默认完整构建，包含产品、静态资源、许可证和全部 C++ 测试。没有下载依赖，没有查找或链接 Qt。后续修复在同一目录重新完整构建和验证。

```powershell
cmake -S . -B build-release -G Ninja -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel 4
ctest --test-dir build-release --output-on-failure --no-tests=error --parallel 3
node --test tests/test_web.mjs
```

## 本次补完和修复

| 问题 | 最终行为与回归证据 |
|---|---|
| API 集成测试在第 548 行中途截断，默认完整构建失败 | 补完夹具和 15 个真实 HTTP/SSE 场景，完整构建可通过。 |
| 接收线程创建失败后仍可能显示通道运行中 | HAL 启动失败抛出；Engine 仅在接收线程成功启动后发布运行状态；失败、取消和资源清理由生命周期回归覆盖。 |
| Win32 同步 WriteFile 和无效串口位组合边界 | 同步完成使用实际返回字节数；不合法数据位/停止位组合在打开端口前拒绝。 |
| 未决写入取消超时/写入异常把未知总量当作零或确认下界 | 操作 `bytesWritten=null`，TX 计数和 TX 数据仅含已确认字节；不会自动补发。 |
| 原始发送量未知时可能缺少旧 Modbus 请求隔离 | 用写前分帧状态副本识别可能发出的请求，只登记迟到隔离；保留先前 TCP 半帧，避免重复登记，不虚构 TX。 |
| 应答在截止时间之后、下一计时回调之前到达仍判成功 | 按应答最后字节的单调时间判断；超时保持失败，该帧标迟到，及时到达但延迟处理的帧仍可匹配。 |
| 被动解析接受非法 05 单线圈值 | RTU/TCP 中除 `0000/FF00` 外的线圈值标格式错误并保留原字节。 |
| 关闭操作未遵守已公布配额 | 满队列返回 `429 quota_exceeded`；不创建超额操作、不丢已受理任务；程序退出仍可直接取消并释放。 |
| 绑定预设未选择对应通道 | 填入绑定预设时选中该通道，填入本身不发送。 |
| Modbus 预览和写确认的目标可能过时 | 输入、目标或工程变化后丢弃旧预览；乱序只保留最新结果；写确认后再次检查目标与配置。 |
| 会话结束后晚到响应留下永久等待、结果查询临时失败后无法恢复 | 锁定后不再登记 waiter；结果查询只重试 GET，发送命令不重试。 |
| 旧保存响应关闭重新打开的通道对话框；窄窗焦点可离开菜单 | 旧响应不覆盖新草稿；菜单增加 Tab 闭环、Esc 关闭和焦点恢复。 |
| README/架构开头仍称没有源码；没有便携安装规则 | 更新实际状态和使用说明；增加完整目录安装与 ZIP 打包规则。 |

## 自动化覆盖

最终 CTest 详细记录位于 `build-release/Testing/Temporary/LastTest.log`；每套测试都必须有真实执行的用例和检查，空套件会失败。

最终完整运行：**10 套、223 个用例、8045 项检查，0 失败**，CTest 总耗时 7.08 秒。前端行为回归 **9/9 通过**；17 个页面 JavaScript 模块和浏览器验收脚本语法检查通过。

| C++ 测试 | 用例 | 检查 |
|---|---:|---:|
| `test_core` | 64 | 1314 |
| `test_api` | 15 | 3642 |
| `test_lifecycle` | 4 | 91 |
| `test_net` | 16 | 338 |
| `test_serial` | 8 | 139 |
| `test_modbus` | 44 | 563 |
| `test_modbus_txn` | 26 | 261 |
| `test_engine_modbus` | 10 | 693 |
| `test_project` | 28 | 802 |
| `test_engine_project` | 8 | 202 |
| 合计 | 223 | 8045 |

| 测试 | 核对内容 |
|---|---|
| `test_core` | 认证、一次性码/票据、会话到期、事件历史/配额、操作终态、字节编码、随机数、时间。 |
| `test_api` | 实际本机 HTTP/SSE；Host/Origin、资源 CSP/白名单、JSON/UTF-8/重复字段/体积/配额、修订、双对端实收发、续接/缺口/慢流、到期和退出。 |
| `test_lifecycle` | 接收线程启动失败、打开取消、操作配额、未知写入量和只计确认字节。 |
| `test_net` | Winsock 回环 TCP 客户端/服务端、单对端发送、重接 ID、EOF/reset、连接取消、阻塞写入退出、UDP 边界/空报文/截断、循环开关和句柄数量。 |
| `test_serial` | SetupAPI 枚举；不存在/非法端口和配置；取消、重复关闭、失败打开后的句柄释放。不会打开枚举到的实际端口。 |
| `test_modbus` | 八种功能码、范围/地址跨度、CRC/MBAP、半帧/粘帧/残帧、非法长度和值、请求/响应角色。 |
| `test_modbus_txn` | 正常/异常/超时/迟到/重复/归属不明；RTU 旧请求污染、TCP ID 隔离、截止时间和未知写入量。 |
| `test_engine_modbus` | 独立测试传输线程，核对真实 Engine 实发 ADU、分段应答、互斥、部分/未知写入、原始请求隔离、取消和快照不重发。 |
| `test_project` | 项目全量校验、UTF-8/BOM、8 MiB 边界、首次保存/覆盖、锁文件/只读失败保留旧文件、临时文件清理。 |
| `test_engine_project` | 工程异步受理/提交边界：取消、非法文件、busy、修订/通道状态冲突、保存一致快照与并发修改仍 dirty、加载归零计数且不重开。 |
| `tests/test_web.mjs` | 9 项前端行为回归，覆盖预设目标、过时/乱序预览、写确认变更、对话框重开、会话竞态、只读结果恢复。 |

## 实际浏览器与独立网络对端

执行 `tools/test_browser.mjs`，控制全新 Chrome 后台实例，通过页面实际点击/输入调用原生开发服务器。网络对端使用独立 Node TCP/UDP socket；所有地址是 `127.0.0.1`。脚本阻断非本源请求，没有操作任何物理串口。开发服务器与产品复用同一原生库和构建后的 `web/`；工程文件选择由固定路径测试 picker 替代。

报告及截图位于 `build-release/browser-verification/`，`results.json` 含逐步预期/实际和对比度数值。最后执行 16 条链路通过：

| 链路 | 实际结果 |
|---|---|
| 启动码兑换、快照、事件 ready | 启动码从 fragment 移除；会话建立；首次发送前事件流就绪。 |
| TCP 服务端双客户端 | 对端 A 实收 `00 FF 41 0D 0A`，对端 B 实收 0 字节；两端返回总计 5 字节均计入 RX。 |
| 断开重接与非法 Hex | 重接不复用旧 `peerId`；`0 FF` 被禁发，TX 不增加。 |
| TCP 客户端 UTF-8 | `你好\u0000` 对端实收 `E4 BD A0 E5 A5 BD 00`，默认不追加换行；客户端实收 `00 FF 41 0D 0A`。 |
| 页面刷新与 EOF | 刷新后仍只有原连接、没有新增发送字节；对端 EOF 使通道停止并说明 `connection_closed`。 |
| UDP 数据报与来源 | 对端实收两个报文，长度 `[5, 0]`；页面接收 `[2, 1, 0]` 三报文，边界、零字节和来源端口保留。 |
| 2050 报文、暂停/筛选/清屏 | 2050 个独立数据报全部计数；视图最多 2000 行并提示淘汰；暂停、方向筛选和清屏期间采集继续。 |
| UDP 无远端与端口冲突 | 只收通道原始发送返回 `409 no_remote`；冲突打开报 `address_in_use`；关闭清理后通道可删除。 |
| Modbus TCP 实发与分段应答 | 预览不打开连接；实发请求与字节对照一致；5+8 字节分段应答匹配，寄存器为 `[10,20]`。 |
| Modbus 异常、超时、迟到、互斥 | 异常码 2 报非法数据地址；等应答期间原始发送返回 `409 modbus_busy`；迟到报文不改变超时结果；没有自动重试。 |
| 写请求确认取消 | 页面显示目标/值；取消后对端新增请求 0 个。 |
| 亮/暗与减少动态效果 | 两主题截图；核心正文/辅助字/主按钮及控件边界/焦点的测量均达到约定；减少动态效果时 transition 为 0。 |
| 640 px 菜单与焦点 | 22 次 Tab 均留在菜单；Esc 归还菜单按钮焦点；字段出错聚焦相应输入；无页面横向溢出。 |
| 200% 等效视口 | 在 640×360 CSS 视口走通打开→发送→独立对端实收→关闭，等效 1280×720 内容区在 200% 缩放下的重排几何。未操作浏览器原生缩放 UI。 |
| 工程保存和加载 | 原生代码实际写盘并读回 5 通道配置；只保存配置；加载后通道全部停止、计数归零，没有自动重开。 |
| 离线资源和页面异常 | 页面运行异常 0；外部资源请求 0；实际硬件串口打开 0。 |

测量最小值：亮色核心正文/辅助字 7.654:1，白字主按钮 5.963:1，控件/焦点 3.846:1；暗色核心正文/辅助字 6.960:1，白字主按钮 4.754:1，控件/焦点 4.269:1。数值覆盖基础字体、主按钮、输入/按钮边界及焦点的约定色对，不等同于所有系统/浏览器渲染状态的全面 WCAG 审计。

## 便携交付与依赖

CMake 安装和 CPack ZIP 均只交付产品 EXE、20 个离线页面资源、两份 MIT 许可证、README 和五份文档。开发服务器、测试程序和 Node/Playwright 不进入便携包。运行时资源从 EXE 所在位置查找，不依赖启动工作目录。

交付路径：`release/EmbeddedDebugTerminal-0.1.0-win64/` 和 `release/EmbeddedDebugTerminal-0.1.0-win64.zip`。产品 EXE 的 SHA-256：`f838e1e847f274b24ee7a6ca263f404c8587283f722169ab40bed2d0e2916412`。包内文件清单和校验值另见同目录 `SHA256SUMS.txt`。

`objdump -p` 核对产品为 `pei-x86-64`、Windows GUI。导入仅为 Windows 系统组件（含系统 UCRT API 集），没有 `libgcc`、`libstdc++`、`winpthread`、Qt 或 Node DLL。MSVC 分支静态运行库配置未在本次环境独立构建验证。

两个固定版本库及两份许可证已从上游标签取得原始字节，四份文件与本地逐字节/长度/SHA-256 相同，见 [第三方上游核对](DEPENDENCY_VERIFICATION.md)。

## 仍未验收的项目

| 项目 | 缺少证据与下一次动作 |
|---|---|
| 虚拟串口双向闭环 | 本机枚举到的 COM3/4/5/6/43 均是蓝牙串口，未发现已配置的虚拟串口对。使用虚拟对和独立工具核对二进制、占用/竞争及关闭后另一进程可独占。 |
| 真实串口、USB 拔插、实际 Modbus 设备 | 未打开用户实际端口或发送设备命令；测试传输和回环不能证明驱动/设备现场兼容。须在代表性适配器和真实设备上复测。 |
| Windows 原生对话框和通知区域人工体验 | 相关代码存在并构建，但内置 Windows 自动化连接不可用。浏览器工程测试替换 picker，未证实对话框前置、托盘点击/重开/退出和 Explorer 重启体验。 |
| 无开发环境的普通用户离线机器 | 包内容、系统 DLL 导入及离线页面已核对；尚未在第二台无开发工具的 Windows 10/11 x64 机器运行。 |
| 其他浏览器/Windows 10/MSVC | 本次实际浏览器为 Chrome，系统为 Windows 11，工具链为 MinGW；Edge、Firefox、Windows 10 和 MSVC 独立构建未实测。 |
| 浏览器原生 200% 缩放 UI | 已完成等效 CSS 视口下的打开/发送/关闭和焦点验证；最终人工验收仍应在原生缩放 200% 下复走。 |

上述状态不会阻止交付可运行开发版本，但不能将其表述为全部硬件和现场发布验收完成。

---

## v0.9.7 真机串口自环（COM11 CH340）与单文件封装实测记录

- **测试时间与环境**：2026-12-24，Windows 11 x64，Visual Studio 2022 (MSVC) + MinGW-w64 GCC 13.1.0，Node.js v24.16.0，Google Chrome（CDP 无头端到端），实机硬件 `USB-SERIAL CH340 (COM11)`（`VID_1A86&PID_7523`，官方驱动 `CH341SER_A64 3.9.2024.9`，物理 TX↔RX 短接自环）。
- **双工具链全量自动化回归**：
  - MSVC Release：12/12 C++ CTest + 145/145 Node 单元/回归测试全部通过，零警告。
  - MinGW-w64 Release：12/12 C++ CTest + 145/145 Node 单元/回归测试全部通过，零警告。
- **COM11 CH340 真实 TX↔RX 波特率与吞吐实测**：
  - `1200 ~ 1,500,000` bps（含非标自定义波特率 `74880`、`250000`、`500000`）：全字节 `0x00..0xFF` + 中文/Emoji 逐字节 100% 一致，0 线路错误；`921600`（32 KiB，73.5 KiB/s）、`1,000,000`（32 KiB，77.2 KiB/s）、`1,500,000`（64 KiB，110.2 KiB/s）连续全双工自环 0 丢包、0 SSE 滞后重同步。
  - `2,000,000` bps（CH340 芯片标称上限）：4 KiB 突发自环 100% 逐字节一致（118.7 KiB/s）；64 KiB 满速全双工自环经裸 Win32 C++ 对照验证受 CH340 芯片内置小 FIFO + 无硬件流控限制。
  - `3,000,000` bps：短包（316 B）可通，超芯片规格；`4,000,000` / `6,000,000` bps 驱动返回错误码 31，LinkScope 准确报错 `unsupported_settings` 并可干净恢复重开。
  - 连续 10 轮 `1,500,000` bps 打开 → UTF-8 发送 → 关闭及运行态 DTR/RTS 切换全部通过。
- **流式 UTF-8 跨包与分包时机实测**：
  - 50,000 组对抗随机分片模糊测试与 WHATWG `TextDecoder` 0 偏差；覆盖 2/3/4 字节跨包拆分、4096 B 行边界拆分、流内 `EF BB BF`（`ignoreBOM: true`）、CH340 `9600` bps 32 B USB 包边界合包、短中文续字节行防误判为二进制以及清屏 DOM 同步修复。
  - Chrome 真实 DOM + COM11 实机分片发送 `跨包分片测试🚀🔥éüαβ`（每 2 字节间隔 25 ms），页面渲染零 `U+FFFD` 乱码。
- **单文件离线封装与体积验收**：
  - 全部 26 份 `web/` 文件（746.9 KiB → 205.0 KiB gzip）与 `zlgcan.dll`（105.0 KiB → 47.1 KiB gzip）内置打包进单一可执行文件。
  - `LinkScope-0.9.7-win64.exe`：**1,863,680 B（1.78 MiB）**，SHA-256 `308039bf17d0b5d5edd6a5eddf77f0766e8974928fddd041a76190c9b9e81af4`，`objdump -p` 确认仅依赖 9 个 Windows 系统 DLL。
  - `EmbeddedDebugTerminal-0.9.7-win64.zip`：**1,041,833 B（0.99 MiB）**，SHA-256 `69be5fb53d0777d38c7bb4eb3ff212af1e73c426f8e3b1753c7251cf1ae77a0a`。
  - 隔离中文+空格目录（无 `web/`、无 `drivers/`）启动验证：26 份静态资源 raw + gzip 逐字节一致，`zlgcan.dll` 自动按需释放并逐字节一致，Chrome 0 报错、0 外部网络请求。

---

## v0.9.8 内置更新提醒与旗舰单文件版验收记录

- **测试时间与环境**：2026-12-24，Windows 11 x64，Visual Studio 2022 (MSVC) + MinGW-w64 GCC 13.1.0，Node.js v24.16.0，Google Chrome（CDP 无头端到端）。
- **双工具链全量自动化回归**：
  - MSVC Release：12/12 C++ CTest + 146/146 Node 单元/回归测试全部通过，零警告。
  - MinGW-w64 Release：12/12 C++ CTest + 146/146 Node 单元/回归测试全部通过，零警告。
- **内置更新提醒与安全边界实测**：
  - `test_core` 覆盖 SemVer 2.0.0 比较、GitHub JSON 解析、单文件资产优选、恶意/伪造 URL 拦截、API 限流重定向 `Location` 降级解析、6 小时 TTL 缓存、`autoCheck` 持久化、忽略指定版本与更高版本自动恢复提醒。
  - `test_api` 覆盖 `/api/v1/updates*` 全部 4 个路由的认证/Host/Origin/严格字段校验，并验证 CSP（`connect-src 'self'`）严格未放宽。
  - 真机原生 `WinHTTP` 实测直连 `https://api.github.com/repos/hxhxhxhy1226/LinkScope/releases/latest` 成功解析最新正式版本与 `LinkScope-*-win64.exe` 下载地址，旧版本号 `0.9.6` 准确识别 `update_available`。
  - 隔离空白目录单文件运行 + Chrome CDP 端到端实测：27 份内置资源全量 `gzip` 下发，更新横幅、侧栏徽标、纯文本更新弹窗（`<img onerror>` 原样转义）、设置开关、`1280×720 / 640×720 / 640×360` 零横向溢出、0 页面报错、0 控制台报错、0 外部页面网络请求。
- **单文件交付与依赖审计**：
  - `LinkScope-0.9.8-win64.exe`：**1,931,264 B（1.84 MiB）**，SHA-256 `231c76f43f99fedd56c493070ce5d022c64c742904ea4216e0a4d80e8ef54bf8`，`objdump -p` 确认仅依赖 10 个 Windows 系统 DLL（含 `WINHTTP.dll`，无外部运行库）。
  - `EmbeddedDebugTerminal-0.9.8-win64.zip`：**1,075,660 B（1.03 MiB）**，SHA-256 `c86d3d88b5f9e16857f2bfc74462d47acaac9509939cfeebb9a9840ceb4e731d`。
