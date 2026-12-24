<div align="center">

<img src="docs/assets/logo.svg" width="128" height="128" alt="LinkScope 图标">

# LinkScope 嵌入式调试助手

**让串口、RTT、网络与波形联调同屏合一，让繁琐切换更少。**

Windows C++17 原生服务独占底层硬件通信，系统浏览器提供零外部依赖的离线工作台。<br>
点击左侧通道即刻直切接收页面，RTT 日志五色分级高亮，收发每一字节真实可核。

![version](https://img.shields.io/badge/version-0.9.8-0969da)
![Windows](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0969da)
![Backend](https://img.shields.io/badge/C%2B%2B17-Native%20Win32-1a7f37)
![License](https://img.shields.io/badge/License-MIT-1a7f37)
![Channels](https://img.shields.io/badge/Serial%20%C2%B7%20RTT-TCP%20%C2%B7%20UDP%20%C2%B7%20Modbus%20%C2%B7%20CANFD-0969da)
![Waveform](https://img.shields.io/badge/VOFA%2B-实时波形-1a7f37)
![Stars](https://img.shields.io/github/stars/hxhxhxhy1226/LinkScope?style=flat&color=0969da)

[下载免编译便携版 (Releases)](../../releases/latest) · [下载源码 ZIP](../../archive/refs/heads/main.zip) · [快速开始](#快速开始) · [功能亮点](#功能亮点) · [使用指南](docs/GETTING_STARTED.md)

</div>

---

## 功能亮点

LinkScope 面向**嵌入式固件开发与现场多协议联调**，由 Windows C++17 原生服务与离线 Web 工作台协同工作。你在浏览器统一管理多路通信通道、帧校验、批量下发与实时波形，原生服务独占设备句柄并保证收发字节透明可核。

| 功能 | 你可以直接得到 |
|---|---|
| **左侧通道一键直切** | 点击左侧通道栏图标或卡片，直接联动切换当前通道与终端接收视图，去除顶部冗余通道下拉框，并保留「全部通道」一键混排按钮。 |
| **高密度视口与可折叠发送栏** | 单行工具头合并循环设置、单行 Hex 预览与多条双列紧凑布局，并支持发送区一键「收起/展开」，把更大纵向空间留给收发数据显示。 |
| **J-Link RTT 五色日志与芯片库** | 支持 USB 探针直连（自动定位本机 `JLink.exe`、自动启动内核、内置常见芯片库并支持从 `JLink_x64.dll` 检索全量芯片型号）与 Telnet 桥接；接收文本自动按 `I/`（蓝）、`D/`（绿）、`W/`（橙黄）、`E/`（红）及其他前缀（紫）分级着色。 |
| **串口与网络全通道** | SetupAPI 串口枚举、1200–12M 常用预设及任意自定义波特率（软件无硬上限，严格回读核对驱动配置）、流式跨包 UTF-8 零乱码解码与波特率自适应防拆包、运行态 `DTR / RTS` 实时引脚控制；TCP 客户端、多客户端服务端（指定对端收发）及严格保留包边界的 UDP 数据报。 |
| **全模式校验与循环发送** | `Hex`、`文本 UTF-8`、`Base64` 全模式可选 `CRLF / LF / CR` 换行，支持 `Sum8`、`XOR8`、`CRC16-Modbus`、`CRC16-CCITT` 自动追加及跳过帧头 `0–4 B`；支持完结后延时单条循环与 `Alt+↑/↓` 历史回溯。 |
| **多条分页与文件分包** | 双列 10 槽位 × 20 页多条面板，支持勾选序列循环、`0–9` / `Alt+0–9` 快捷键触发、JSON 导入导出与工程同步；支持最大 `16 MiB` 本地文件按 `64–4096 B` 惰性分包下发与确认字节进度追踪。 |
| **VOFA+ 兼容实时波形** | 内置 `FireWater`（CSV/KV 文本）、`JustFloat`（IEEE-754 float32 LE）与 `CustomFrame`（自定义帧头/类型/缩放/校验）三引擎，支持 16 通道 × 5000 点历史、双游标测量、缩放平移、CSV 导出与底部快捷调参。 |
| **Modbus 主站与帧解析** | 支持 RTU / TCP 八种常用功能码组帧预览、分段应答匹配、写操作二次确认，精准区分正常应答、异常码、超时、迟到帧与 CRC/MBAP 错帧。 |
| **CAN / CANFD 全功能工作台 (ZQWL USB-CANFD)** | 支持 `native` USB-CDC 免 DLL 协议与内置可选 `drivers/zlgcan.dll` (x64)；覆盖设备扫描、1/2/4 通道参数/启停/复位/硬件滤波、10 列监控与 6 维过滤、方向隔离同 ID 合并、60 MHz 计算器与 ZLG 字符串反解、0 ms 全速及分组发送调度、原生流式 CSV/TXT 实时存盘（支持按 MB 自动分卷）、多通道总线负载率实时曲线、10,000 条总线错误统计日志、波特率自动识别向导及双通道中继转发。 |
| **工程原子保存、安全边界与更新提醒** | 仅监听本机 `127.0.0.1`，一次性启动码兑换会话，页面零外部 CDN；内置原生 WinHTTP 后台更新提醒（仅查 GitHub Releases 版本号，可一键关闭或忽略指定版本，离线自动静默跳过），下载新版单文件 EXE 双击即可平滑切换旧实例；工程配置支持 NTFS 原子保存，关闭或刷新页面不误关设备、不静默重发任何字节。 |

<div align="center">
  <img src="docs/assets/preview-terminal.png" width="96%" alt="LinkScope 终端与 RTT 五色日志界面预览">
</div>

---

## 快速开始

### 方式一：下载单文件免解压版（推荐，下载即双击运行）

1. 前往 [GitHub Releases](../../releases/latest) 直接下载单文件可执行程序 `LinkScope-*-win64.exe`（约 **1.8 MB**，已内置 gzip 压缩的离线 Web 工作台与可选 `zlgcan.dll`，无需解压任何附加文件夹）。
2. 双击 `LinkScope-*-win64.exe` 即可自动在系统默认浏览器打开调试工作台；右下角托盘图标支持随时重新打开页面或安全退出。
3. 如需附带开源许可证与说明文档的归档包，也可在同一发布页下载精简便携包 `EmbeddedDebugTerminal-*-win64.zip`（约 **1.0 MB**）。

> **跨机零运行库依赖**：主程序静态链接 C++ 运行库，仅依赖 Windows 10/11 系统自带 DLL，无需安装 Qt、Electron、Node.js、MinGW 或 VC++ 运行库。  
> 仅当使用 **CANFD 的可选 `zlgcan.dll` 驱动模式** 时需系统包含 Microsoft Visual C++ 2015–2022 x64 运行库（默认 `native` USB-CDC 协议无需该运行库）；仅当使用 **J-Link RTT USB 直连** 时需本机安装 SEGGER J-Link 软件包。

### 方式二：克隆源码后一键构建并运行（适配任意 Windows 开发机）

项目所有第三方头文件依赖均已内置于 `third_party/`，**全程离线、零联网下载**，自动兼容 **Visual Studio 2019/2022/2026 (MSVC)** 与 **MinGW-w64 (MSYS2 / WinLibs / Scoop / Chocolatey)**。

```powershell
# 1. 克隆仓库
git clone https://github.com/hxhxhxhy1226/LinkScope.git
cd LinkScope

# 2. 双击或运行 start.bat：自动检测本机编译器与 CMake，首次编译后立即启动软件
.\start.bat
```

常用快捷命令：

```powershell
# 环境自检（检查编译器、CMake、浏览器、J-Link，缺项自动给出安装命令）
.\start.bat --doctor

# 指定使用 Visual Studio (MSVC) 或 MinGW-w64 强制清理重编译并启动
.\start.bat --rebuild --msvc
.\start.bat --rebuild --mingw

# 运行全量 C++（12 套 CTest）与前端（5 套 Node）回归测试
.\start.bat --test

# 构建、测试并打包可跨机分发的便携 ZIP + SHA-256 校验清单（含 DLL 依赖审计）
.\start.bat --package
```

若本机尚未安装任何 C++ 编译器，可直接按 `.\start.bat --doctor` 提示用 `winget` 安装其一（无需手动配环境变量，Visual Studio 内置 CMake 也会被自动发现）：

```powershell
# 方案 A（推荐）：安装 Visual Studio 2022 C++ 生成工具（含 MSVC 与 CMake）
winget install Microsoft.VisualStudio.2022.BuildTools --override "--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"

# 方案 B（轻量）：安装 WinLibs MinGW-w64 + CMake + Ninja
winget install Kitware.CMake
winget install BrechtSanders.WinLibs.POSIX.UCRT
```

### 方式三：使用标准 CMake Presets（VS Code / CLion / Visual Studio / CLI）

仓库内置 [`CMakePresets.json`](CMakePresets.json)，支持直接在 IDE 打开或命令行调用：

```powershell
# Visual Studio 2022 (MSVC x64)
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release

# MinGW-w64 + Ninja
cmake --preset mingw-ninja-release
cmake --build --preset mingw-ninja-release
ctest --preset mingw-ninja-release

# MinGW-w64（无 Ninja，使用 MinGW Makefiles）
cmake --preset mingw-make-release
cmake --build --preset mingw-make-release
ctest --preset mingw-make-release
```

---

## 目录排布

```text
LinkScope/
├── start.bat               # Windows 一键启动/构建入口（自动检测工具链）
├── CMakeLists.txt          # CMake 构建、跨工具链静态链接与便携安装包规则
├── CMakePresets.json       # 标准 CMake 预设（MSVC / MinGW Ninja / MinGW Make）
├── LICENSE                 # MIT 开源许可证
├── README.md               # 项目概览与快速上手指南
├── scripts/                # 跨机环境检测、构建、测试与打包脚本（doctor/build/test/package）
├── .github/workflows/      # GitHub Actions 双工具链 CI 与标签自动发布便携包流水线
├── src/native/
│   ├── app/                # Windows 程序入口、单实例托盘宿主、原生文件对话框与图标资源
│   ├── core/               # 核心状态机、会话鉴权、事件总线、通道生命周期与异步操作跟踪
│   ├── hal/                # Win32 串口（含 DTR/RTS 控制）、J-Link RTT、Winsock TCP/UDP 与 CANFD
│   ├── protocol/           # Modbus RTU/TCP 与 ZQWL CANFD 编解码及状态机
│   ├── project/            # 工程文档严格校验与 NTFS 原子文件持久化
│   └── webserver/          # 127.0.0.1 REST API、SSE 实时事件流与白名单离线静态服务
├── web/                    # 零依赖离线前端工作台（终端、RTT 着色、多条/文件发送、Modbus、VOFA+ 波形、CANFD）
├── tests/                  # C++ 核心/协议/生命周期测试套件与前端行为回归测试
├── tools/                  # 本地开发调试服务、CANFD 硬件探针、图标生成与浏览器端到端验收脚本
├── third_party/            # 内置固定版本头文件依赖（cpp-httplib、nlohmann/json）、可选 zlgcan.dll 及许可证
└── docs/                   # 完整使用指南、架构设计、API 契约、研发规范与验证记录
```

---

## 文档导航

- [使用指南](docs/GETTING_STARTED.md)：通道配置、串口 DTR/RTS、J-Link RTT、校验循环、多条/文件发送、实时波形与工程读写说明。
- [架构说明](docs/ARCHITECTURE.md)：前后端分层职责、线程与状态机边界、发送互斥模型与设计约束。
- [本机 API 契约](docs/API.md)：启动码兑换、HTTP/SSE 接口定义、通道控制、Modbus 交易与错误码规范。
- [研发流程规范](docs/DEVELOPMENT_PROCESS.md)：需求评审、小步原子提交规范、编码红线、全量回归矩阵与语义化版本发布校验标准。
- [开发与验证记录](docs/VERIFICATION.md)：各版本自动化测试结果、对比度与端到端实测数据及待现场硬件复测项。
- [第三方依赖核验](docs/DEPENDENCY_VERIFICATION.md)：内置开源头文件库的上游版本与 SHA-256 校验记录。
