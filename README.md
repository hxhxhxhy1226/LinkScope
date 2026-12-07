<div align="center">

<img src="docs/assets/logo.svg" width="128" height="128" alt="LinkScope 图标">

# LinkScope 嵌入式调试助手

**让串口、RTT、网络与波形联调同屏合一，让繁琐切换更少。**

Windows C++17 原生服务独占底层硬件通信，系统浏览器提供零外部依赖的离线工作台。<br>
点击左侧通道即刻直切接收页面，RTT 日志五色分级高亮，收发每一字节真实可核。

![version](https://img.shields.io/badge/version-0.9.0-0969da)
![Windows](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0969da)
![Backend](https://img.shields.io/badge/C%2B%2B17-Native%20Win32-1a7f37)
![Channels](https://img.shields.io/badge/Serial%20%C2%B7%20RTT-TCP%20%C2%B7%20UDP%20%C2%B7%20Modbus%20%C2%B7%20CANFD-0969da)
![Waveform](https://img.shields.io/badge/VOFA%2B-实时波形-1a7f37)
![Stars](https://img.shields.io/github/stars/hxhxhxhy1226/-?style=flat&color=0969da)

[下载源码 ZIP](../../archive/refs/heads/main.zip) · [快速开始](#快速开始) · [功能亮点](#功能亮点) · [使用指南](docs/GETTING_STARTED.md) · [开发与验证](docs/VERIFICATION.md)

</div>

---

## 功能亮点

LinkScope 面向**嵌入式固件开发与现场多协议联调**，由 Windows C++17 原生服务与离线 Web 工作台协同工作。你在浏览器统一管理多路通信通道、帧校验、批量下发与实时波形，原生服务独占设备句柄并保证收发字节透明可核。

| 功能 | 你可以直接得到 |
|---|---|
| **左侧通道一键直切** | 点击左侧通道栏图标或卡片，直接联动切换当前通道与终端接收视图，去除顶部冗余通道下拉框，并保留「全部通道」一键混排按钮。 |
| **高密度视口与可折叠发送栏** | 单行工具头合并循环设置、单行 Hex 预览与多条双列紧凑布局，并支持发送区一键「收起/展开」，把更大纵向空间留给收发数据显示。 |
| **J-Link RTT 五色日志** | 支持 USB 探针直连（自动定位本机 `JLink.exe`、自动启动内核、支持控制块地址/区间）与 Telnet 桥接；接收文本自动按 `I/`（蓝）、`D/`（绿）、`W/`（橙黄）、`E/`（红）及其他前缀（紫）分级着色。 |
| **串口与网络全通道** | SetupAPI 串口枚举、自定义波特率、运行态 `DTR / RTS` 实时引脚控制（硬件流控自动保护 RTS）；TCP 客户端、多客户端服务端（指定对端收发）及严格保留包边界的 UDP 数据报。 |
| **全模式校验与循环发送** | `Hex`、`文本 UTF-8`、`Base64` 全模式可选 `CRLF / LF / CR` 换行，支持 `Sum8`、`XOR8`、`CRC16-Modbus`、`CRC16-CCITT` 自动追加及跳过帧头 `0–4 B`；支持完结后延时单条循环与 `Alt+↑/↓` 历史回溯。 |
| **多条分页与文件分包** | 双列 10 槽位 × 20 页多条面板，支持勾选序列循环、`0–9` / `Alt+0–9` 快捷键触发、JSON 导入导出与工程同步；支持最大 `16 MiB` 本地文件按 `64–4096 B` 惰性分包下发与确认字节进度追踪。 |
| **VOFA+ 兼容实时波形** | 内置 `FireWater`（CSV/KV 文本）、`JustFloat`（IEEE-754 float32 LE）与 `CustomFrame`（自定义帧头/类型/缩放/校验）三引擎，支持 16 通道 × 5000 点历史、缩放平移、十字准星、CSV 导出与底部快捷调参。 |
| **Modbus 主站与帧解析** | 支持 RTU / TCP 八种常用功能码组帧预览、分段应答匹配、写操作二次确认，精准区分正常应答、异常码、超时、迟到帧与 CRC/MBAP 错帧。 |
| **CAN / CANFD 全功能工作台 (ZQWL USB-CANFD)** | 支持 `native` USB-CDC 免 DLL 协议与内置可选 `drivers/zlgcan.dll` (x64)；覆盖设备扫描、1/2/4 通道参数/启停/复位/硬件滤波、10 列监控与 6 维过滤、方向隔离同 ID 合并、60 MHz 计算器与 ZLG 字符串反解、0 ms 全速及分组发送调度、原生流式 CSV/TXT 实时存盘（支持按 MB 自动分卷）、多通道总线负载率实时曲线、10,000 条总线错误统计日志、波特率自动识别向导及双通道中继转发。 |
| **工程原子保存与安全边界** | 仅监听本机 `127.0.0.1`，一次性启动码兑换会话，离线零 CDN 外链；工程配置支持 NTFS 原子保存，关闭或刷新页面不误关设备、不静默重发任何字节。 |

<div align="center">
  <img src="docs/assets/preview-terminal.png" width="96%" alt="LinkScope 终端与 RTT 五色日志界面预览">
</div>

---

## 快速开始

### 1. 直接运行便携版

完整解压 `EmbeddedDebugTerminal-0.9.0-win64.zip`（保持 `EmbeddedDebugTerminal.exe`、`web/`、`drivers/` 与 `licenses/` 相对目录不变），双击运行 `EmbeddedDebugTerminal.exe` 即可自动在默认浏览器打开调试工作台；右下角系统托盘图标支持随时重新打开页面或安全退出服务。运行时无需安装 Qt、Electron、Node.js 或额外运行库。

### 2. 从源码构建与验证

环境要求：Windows 10/11 x64、C++17 编译器（已验证 MinGW-w64 GCC 13.1.0）、CMake ≥ 3.20、Ninja。第三方头文件库及许可证已随仓库内置于 `third_party/`，构建全程无需联网下载依赖。

```powershell
# 1. 配置与编译 Release 目标
cmake -S . -B build-release -G Ninja -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --parallel 4 --target all edt_dev_server

# 2. 运行 C++ 全量单元与集成测试（12 套套件）
ctest --test-dir build-release --output-on-failure --no-tests=error --parallel 3

# 3. 运行前端行为与工作流单测（仅开发验证使用 Node.js）
node --test tests/test_web.mjs tests/test_file_send.mjs tests/test_waveform.mjs tests/test_send_workflow.mjs tests/test_canfd.mjs

# 4. 安装便携目录并生成发布压缩包
cmake --install build-release --prefix release/EmbeddedDebugTerminal-0.9.0-win64
cpack --config build-release/CPackConfig.cmake -G ZIP -B build-release/cpack-out
```

---

## 目录排布

```text
LinkScope/
├── CMakeLists.txt          # CMake 构建、静态资源清单生成与便携安装包规则
├── README.md               # 项目概览与快速上手指南
├── src/native/
│   ├── app/                # Windows 程序入口、单实例托盘宿主、原生文件对话框与图标资源
│   ├── core/               # 核心状态机、会话鉴权、事件总线、通道生命周期与异步操作跟踪
│   ├── hal/                # Win32 串口（含 DTR/RTS 控制）、J-Link RTT 与 Winsock TCP/UDP
│   ├── protocol/           # Modbus RTU/TCP 编解码与事务匹配状态机
│   ├── project/            # 工程文档严格校验与 NTFS 原子文件持久化
│   └── webserver/          # 127.0.0.1 REST API、SSE 实时事件流与白名单离线静态服务
├── web/                    # 零依赖离线前端工作台（终端、RTT 着色、多条/文件发送、Modbus、VOFA+ 波形）
├── tests/                  # C++ 核心/协议/生命周期测试套件与前端行为回归测试
├── tools/                  # 本地开发调试服务、图标生成脚本与浏览器端到端验收脚本
├── third_party/            # 内置固定版本头文件依赖（cpp-httplib、nlohmann/json）及 MIT 许可证
└── docs/                   # 完整使用指南、架构设计、API 契约、研发规范与验证记录
```

---

## 文档导航

- [使用指南](docs/GETTING_STARTED.md)：通道配置、串口 DTR/RTS、J-Link RTT、校验循环、多条/文件发送、实时波形与工程读写说明。
- [架构说明](docs/ARCHITECTURE.md)：前后端分层职责、线程与状态机边界、发送互斥模型与设计约束。
- [本机 API 契约](docs/API.md)：启动码兑换、HTTP/SSE 接口定义、通道控制、Modbus 交易与错误码规范。
- [研发流程规范](docs/DEVELOPMENT_PROCESS.md)：需求评审、编码红线、全量回归矩阵与语义化版本发布校验标准。
- [开发与验证记录](docs/VERIFICATION.md)：各版本自动化测试结果、对比度与端到端实测数据及待现场硬件复测项。
- [第三方依赖核验](docs/DEPENDENCY_VERIFICATION.md)：内置开源头文件库的上游版本与 SHA-256 校验记录。
