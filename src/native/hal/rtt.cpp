// SEGGER RTT Terminal channel 0. An existing session exposes a byte stream (normally
// localhost:19021). For standalone USB the installed Commander owns the probe and an
// ephemeral RTT socket. Its command input/output never shares the target data path.
//
// Reliability hardening for real hardware:
//  * Discovers JLink.exe across HKLM/HKCU (64-bit & WOW6432) and official Program Files
//    SEGGER\JLink* folders (newest version first), never untrusted PATH/CWD.
//  * Issues `exec SetRestartOnClose = 0`, optional `SetRTTAddr` / `SetRTTSearchRanges`,
//    and `g` (Go: start CPU if halted, no-op if already running) so firmware executes RTT.
//  * Classifies Commander startup diagnostics (missing USB probe, unknown chip name,
//    VTref=0V target unpowered, SWD/JTAG handshake failure) into actionable messages.
//  * Filters SEGGER's PC-side RTT Telnet greeting banner cleanly without touching raw
//    MCU bytes, and translates SEGGER's "ERROR: Connection refused - There already is an
//    active connection." into a clear `rtt_busy` channel error.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/clock.h"
#include "core/strings.h"
#include "hal/rtt_internal.h"

namespace edt::hal {
namespace {

class Handle {
 public:
  Handle() = default;
  explicit Handle(HANDLE h) : h_(h) {}
  ~Handle() { reset(); }
  Handle(const Handle&) = delete;
  Handle& operator=(const Handle&) = delete;
  HANDLE get() const { return h_; }
  void reset(HANDLE h = nullptr) {
    if (h_) CloseHandle(h_);
    h_ = h;
  }

 private:
  HANDLE h_ = nullptr;
};

Error osError(const char* what, DWORD code = GetLastError()) {
  return {"io_error", std::string(what) + "：" + str::systemMessage(code)};
}

Error connectionError() {
  return {"rtt_connect_failed", "J-Link 未能建立目标连接，请核对探针、目标供电、芯片型号和调试接口。IDE 已连接时可选择已有 RTT 会话"};
}

Error missingCommander() {
  return {"jlink_not_found", "未找到已安装的 J-Link Commander，请安装或修复 SEGGER J-Link Software and Documentation Pack"};
}

int msLeft(int64_t deadlineUs) {
  return static_cast<int>(std::max<int64_t>(0, (deadlineUs - clock::monotonicUs() + 999) / 1000));
}

bool containsIgnoreCase(std::string_view haystack, std::string_view needle) {
  if (needle.empty() || haystack.size() < needle.size()) return false;
  auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                        [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
  return it != haystack.end();
}

bool fileExists(const std::filesystem::path& p) {
  if (p.empty() || !p.is_absolute()) return false;
  const DWORD attr = GetFileAttributesW(p.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring envDir(const wchar_t* name) {
  wchar_t buf[32768]{};
  const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
  if (n == 0 || n >= std::size(buf)) return {};
  return std::wstring(buf, n);
}

// Trusted SEGGER installation lookup:
//  1) HKLM\SOFTWARE\SEGGER\J-Link (64-bit & 32-bit views)
//  2) HKCU\SOFTWARE\SEGGER\J-Link (per-user installer fallback)
//  3) Official %ProgramW6432%\SEGGER\JLink* and %ProgramFiles(x86)%\SEGGER\JLink* (newest first)
// Project files, PATH and the working directory are strictly ignored.
std::wstring registeredCommander() {
  for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
    for (const DWORD view : {RRF_SUBKEY_WOW6464KEY, RRF_SUBKEY_WOW6432KEY}) {
      wchar_t dir[32768]{};
      DWORD bytes = sizeof dir;
      if (RegGetValueW(root, L"SOFTWARE\\SEGGER\\J-Link", L"InstallPath", RRF_RT_REG_SZ | view,
                       nullptr, dir, &bytes) != ERROR_SUCCESS)
        continue;
      const std::filesystem::path exe = std::filesystem::path(dir) / L"JLink.exe";
      if (fileExists(exe)) return exe.native();
    }
  }
  for (const wchar_t* envName : {L"ProgramW6432", L"ProgramFiles", L"ProgramFiles(x86)"}) {
    const std::wstring base = envDir(envName);
    if (base.empty()) continue;
    const std::filesystem::path seggerDir = std::filesystem::path(base) / L"SEGGER";
    std::error_code ec;
    if (!seggerDir.is_absolute() || !std::filesystem::is_directory(seggerDir, ec)) continue;
    std::vector<std::filesystem::path> candidates;
    for (const auto& entry : std::filesystem::directory_iterator(seggerDir, ec)) {
      if (ec || !entry.is_directory(ec)) continue;
      const std::wstring folder = entry.path().filename().wstring();
      if (folder.rfind(L"JLink", 0) == 0 || folder.rfind(L"J-Link", 0) == 0) {
        candidates.push_back(entry.path());
      }
    }
    std::sort(candidates.begin(), candidates.end(), std::greater<std::filesystem::path>());
    for (const auto& dir : candidates) {
      const std::filesystem::path exe = dir / L"JLink.exe";
      if (fileExists(exe)) return exe.native();
    }
  }
  return {};
}

// A port selected by Winsock can be won by another process when we release it for
// Commander. Consequently allocation is only a hint. The established connection's
// server-side 4-tuple and owner PID are checked before starting I/O.
std::optional<Error> allocatePort(uint16_t& port) {
  if (!initNetworking()) return Error{"io_error", "无法初始化 J-Link RTT 的本机网络连接"};
  const SOCKET sock = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_NO_HANDLE_INHERIT);
  if (sock == INVALID_SOCKET) return osError("无法分配 RTT 端口", WSAGetLastError());
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int len = sizeof addr;
  const int rc = bind(sock, reinterpret_cast<sockaddr*>(&addr), len) == 0
                     ? getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len) : SOCKET_ERROR;
  const int err = rc == 0 ? 0 : WSAGetLastError();
  closesocket(sock);
  if (err) return osError("无法分配 RTT 端口", err);
  port = ntohs(addr.sin_port);
  return std::nullopt;
}

// nullopt while the kernel hasn't published the row yet, false on a foreign owner.
std::optional<bool> isCommanderConnection(DWORD pid, uint16_t serverPort, uint16_t clientPort) {
  DWORD size = 0;
  if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != ERROR_INSUFFICIENT_BUFFER)
    return false;
  std::vector<unsigned char> buf(size);
  const DWORD result = GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
  if (result == ERROR_INSUFFICIENT_BUFFER) return std::nullopt;  // table grew, query again
  if (result != NO_ERROR) return false;
  const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
  const DWORD loopback = htonl(INADDR_LOOPBACK);
  for (DWORD i = 0; i < table->dwNumEntries; ++i) {
    const auto& row = table->table[i];
    if (row.dwLocalAddr == loopback && row.dwRemoteAddr == loopback &&
        row.dwLocalPort == htons(serverPort) && row.dwRemotePort == htons(clientPort) &&
        row.dwState == MIB_TCP_STATE_ESTAB) return row.dwOwningPid == pid;
  }
  return std::nullopt;
}

bool makePipe(Handle& read, Handle& write, bool childReads) {
  SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
  HANDLE r = nullptr, w = nullptr;
  if (!CreatePipe(&r, &w, &sa, 0)) return false;
  read.reset(r);
  write.reset(w);
  return SetHandleInformation(childReads ? w : r, HANDLE_FLAG_INHERIT, 0) != FALSE;
}

struct ProcessAttributes {
  LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
  std::vector<unsigned char> storage;
  ~ProcessAttributes() { if (list) DeleteProcThreadAttributeList(list); }
  bool init() {
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
    if (!bytes) return false;
    storage.resize(bytes);
    auto* p = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(p, 2, 0, &bytes)) return false;
    list = p;
    return true;
  }
  bool set(DWORD_PTR key, HANDLE* handles, size_t count) {
    return UpdateProcThreadAttribute(list, 0, key, handles, count * sizeof(HANDLE), nullptr, nullptr) != FALSE;
  }
};

// Trusted executable and validated, single-token target settings. No shell, project
// command strings or temporary scripts. stdin carries only our fixed control commands.
std::wstring arguments(const std::wstring& exe, const project::JLinkRttSettings& s, uint16_t port) {
  std::wstring args = L"\"" + exe + L"\" -NoGui 1 -ExitOnError 1 -Device " + str::widen(s.device) +
                      L" -If " + str::widen(s.targetInterface) + L" -Speed " + std::to_wstring(s.speedKHz);
  if (s.targetInterface == "JTAG") args += L" -JTAGConf -1,-1";
  if (!s.serialNumber.empty()) args += L" -SelectEmuBySN " + str::widen(s.serialNumber);
  return args + L" -RTTTelnetPort " + std::to_wstring(port) + L" -AutoConnect 1";
}

// Build validated stdin commands for J-Link Commander:
//  1) Disable restart on close so disconnecting does not reset the target
//  2) Apply optional RTT control block address or search range
//  3) Issue `g` (Go: start CPU if halted; safe no-op if CPU is already running)
//  4) Issue `?` to force stdout flush of "Available commands are:"
std::string buildCommanderStdin(const project::JLinkRttSettings& s) {
  std::string cmds = "exec SetRestartOnClose = 0\r\n";
  if (!s.rttAddress.empty()) {
    if (s.rttAddress.find(' ') == std::string::npos) {
      cmds += "exec SetRTTAddr = " + s.rttAddress + "\r\n";
    } else {
      cmds += "exec SetRTTSearchRanges = " + s.rttAddress + "\r\n";
    }
  }
  cmds += "g\r\n?\r\n";
  return cmds;
}

Error classifyCommanderFailure(std::string_view diag, const project::JLinkRttSettings& s) {
  if (containsIgnoreCase(diag, "cannot connect to j-link") ||
      containsIgnoreCase(diag, "no j-link") ||
      containsIgnoreCase(diag, "failed to open dll")) {
    return {"rtt_connect_failed",
            "未检测到 USB 连接的 J-Link 探针，请检查 USB 线缆、驱动或探针序列号；若 IDE 已占用探针，可切换为“接入已有 RTT 服务”"};
  }
  if (containsIgnoreCase(diag, "unknown device") || containsIgnoreCase(diag, "unspecified device")) {
    return {"rtt_connect_failed",
            "J-Link 不识别目标芯片型号“" + s.device + "”，请核对完整芯片名称（如 STM32F407VG、STM32G474RE）"};
  }
  if (containsIgnoreCase(diag, "vtref=0.000") || containsIgnoreCase(diag, "target voltage too low")) {
    return {"rtt_connect_failed", "目标板参考电压过低（VTref = 0V），请检查目标板供电及调试接口 VTref 连接"};
  }
  if (containsIgnoreCase(diag, "cannot connect to target") ||
      containsIgnoreCase(diag, "could not connect to target") ||
      containsIgnoreCase(diag, "failed to attach")) {
    return {"rtt_connect_failed",
            "已识别 J-Link 探针，但无法建立目标芯片 " + s.targetInterface + " 连接，请检查 SWD/JTAG 接线、供电、复位状态或降低接口速度"};
  }
  return connectionError();
}

class Commander {
 public:
  ~Commander() { close(120, false); }

  std::optional<Error> launch(const std::wstring& exe, const project::JLinkRttSettings& s, uint16_t port) {
    if (exe.empty()) return missingCommander();
    Handle childInput, childOutput;
    if (!makePipe(childInput, input_, true) || !makePipe(output_, childOutput, false))
      return osError("无法建立 J-Link Commander 控制管道");

    job_.reset(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job_.get() || !SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits))
      return osError("无法创建 J-Link 会话的作业对象");
    ProcessAttributes attributes;
    HANDLE pipes[] = {childInput.get(), childOutput.get()};
    HANDLE job = job_.get();
    // Windows attaches the child to the job atomically at creation. Even a host crash
    // during launch releases the probe. Only the listed pipe ends are inherited.
    if (!attributes.init() || !attributes.set(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pipes, 2) ||
        !attributes.set(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, 1))
      return osError("无法配置 J-Link Commander 的进程句柄");
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = childInput.get();
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = childOutput.get();
    si.lpAttributeList = attributes.list;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = arguments(exe, s, port);
    const auto dir = std::filesystem::path(exe).parent_path();
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                        nullptr, dir.c_str(), &si.StartupInfo, &pi)) {
      const DWORD e = GetLastError();
      if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return missingCommander();
      return osError("启动 J-Link Commander 失败", e);
    }
    CloseHandle(pi.hThread);
    process_.reset(pi.hProcess);
    pid_ = pi.dwProcessId;
    childInput.reset();
    childOutput.reset();

    // Commander processes stdin only after -AutoConnect, and -ExitOnError exits on a
    // failed target connect. Its redirected stdout is block-buffered. The help listing
    // reliably flushes its heading even while the process stays in interactive mode.
    const std::string commands = buildCommanderStdin(s);
    DWORD n = 0;
    if (!WriteFile(input_.get(), commands.data(), static_cast<DWORD>(commands.size()), &n, nullptr) ||
        n != commands.size())
      return connectionError();
    return std::nullopt;
  }

  HANDLE process() const { return process_.get(); }
  DWORD pid() const { return pid_; }
  const std::string& diagnostics() const { return diag_; }
  void stopJob() { job_.reset(); }

  // A byte budget per call keeps cancellation bounded even on verbose driver output.
  // Startup diagnostics are confined to this pipe and never enter the target log.
  void drain(bool* ready = nullptr) {
    constexpr std::string_view marker("Available commands are:");
    constexpr size_t kMaxDiagBytes = 8192;
    char chunk[4096];
    for (int i = 0; i < 8; ++i) {
      DWORD available = 0, n = 0;
      if (!PeekNamedPipe(output_.get(), nullptr, 0, nullptr, &available, nullptr) || !available ||
          !ReadFile(output_.get(), chunk, std::min<DWORD>(sizeof chunk, available), &n, nullptr) || !n) break;
      if (diag_.size() < kMaxDiagBytes) {
        diag_.append(chunk, std::min<size_t>(n, kMaxDiagBytes - diag_.size()));
      }
      if (!ready || *ready) continue;
      tail_.append(chunk, n);
      *ready = tail_.find(marker) != std::string::npos;
      if (tail_.size() >= marker.size()) tail_.erase(0, tail_.size() - (marker.size() - 1));
    }
  }

  // First request a clean exit so the driver can disconnect. If opening was cancelled
  // or a driver is stuck, closing the last job handle also kills descendants.
  bool close(int waitMs, bool graceful) {
    bool done = true;
    if (process_.get()) {
      const int64_t deadline = clock::monotonicUs() + int64_t{waitMs} * 1000;
      if (graceful && WaitForSingleObject(process_.get(), 0) == WAIT_TIMEOUT) {
        constexpr char exit[] = "exit\r\n";
        DWORD n;
        WriteFile(input_.get(), exit, sizeof exit - 1, &n, nullptr);
        input_.reset();
        // Drain pending diagnostics while waiting, so a full stdout pipe cannot keep
        // Commander from reaching its exit command.
        const int64_t grace = std::min<int64_t>(deadline, clock::monotonicUs() + 300'000);
        do { drain(); } while (WaitForSingleObject(process_.get(), 10) == WAIT_TIMEOUT && msLeft(grace) > 0);
      }
      job_.reset();
      done = WaitForSingleObject(process_.get(), msLeft(deadline)) == WAIT_OBJECT_0;
      process_.reset();
    }
    job_.reset();
    input_.reset();
    output_.reset();
    return done;
  }

 private:
  Handle job_, process_, input_, output_;
  DWORD pid_ = 0;
  std::string tail_;
  std::string diag_;
};

// Filters SEGGER J-Link's PC-side RTT Telnet greeting banner and active-session
// rejection message without delaying or altering non-SEGGER / raw MCU bytes.
class RttProtocolFilter {
 public:
  static constexpr std::string_view kSeggerStart = "SEGGER ";
  static constexpr std::string_view kBusyStart = "ERROR: Connection refused - There already is an active connection";
  static constexpr size_t kMaxBannerBytes = 512;
  static constexpr int64_t kBannerWindowUs = 180'000;  // 180 ms max header wait

  enum class Action { None, Emit, BusyRejected };

  struct Outcome {
    Action action = Action::None;
    std::string payload;
    bool seggerBannerStripped = false;
  };

  bool isPassThrough() const { return state_ == State::PassThrough; }

  Outcome feed(const uint8_t* data, size_t len, int64_t us) {
    Outcome out;
    if (len == 0) return out;
    if (state_ == State::PassThrough) {
      out.action = Action::Emit;
      out.payload.assign(reinterpret_cast<const char*>(data), len);
      return out;
    }
    if (state_ == State::Rejected) return out;

    if (state_ == State::SkipOptionalBlankLf) {
      size_t offset = 0;
      if (us - startUs_ <= kBannerWindowUs) {
        if (data[0] == '\r') {
          if (len == 1) {
            state_ = State::SkipSingleLf;
            return out;
          }
          if (data[1] == '\n') offset = 2;
        } else if (data[0] == '\n') {
          offset = 1;
        }
      }
      state_ = State::PassThrough;
      if (offset < len) {
        out.action = Action::Emit;
        out.payload.assign(reinterpret_cast<const char*>(data + offset), len - offset);
      }
      return out;
    }

    if (state_ == State::SkipSingleLf) {
      size_t offset = 0;
      if (us - startUs_ <= kBannerWindowUs && data[0] == '\n') {
        offset = 1;
      } else {
        out.payload.push_back('\r');
      }
      state_ = State::PassThrough;
      if (offset < len) {
        out.payload.append(reinterpret_cast<const char*>(data + offset), len - offset);
      }
      if (!out.payload.empty()) out.action = Action::Emit;
      return out;
    }

    if (startUs_ == 0) startUs_ = us;
    buf_.append(reinterpret_cast<const char*>(data), len);

    const bool maybeSegger = prefixMatches(buf_, kSeggerStart);
    const bool maybeBusy = prefixMatches(buf_, kBusyStart);
    if (!maybeSegger && !maybeBusy) {
      return flushToPassThrough();
    }

    if (maybeBusy) {
      if (buf_.size() >= kBusyStart.size()) {
        state_ = State::Rejected;
        buf_.clear();
        out.action = Action::BusyRejected;
        return out;
      }
      if (us - startUs_ > kBannerWindowUs) return flushToPassThrough();
      return out;
    }

    // maybeSegger: look for "Real time terminal output" + "Process: ...\n"
    const size_t markerPos = buf_.find("Real time terminal output");
    if (markerPos != std::string::npos) {
      const size_t procPos = buf_.find("Process: ", markerPos);
      if (procPos != std::string::npos) {
        const size_t lfPos = buf_.find('\n', procPos);
        if (lfPos != std::string::npos) {
          out.seggerBannerStripped = true;
          size_t endPos = lfPos + 1;
          if (endPos == buf_.size()) {
            state_ = State::SkipOptionalBlankLf;
            buf_.clear();
            return out;
          }
          if (buf_[endPos] == '\r') {
            if (endPos + 1 == buf_.size()) {
              state_ = State::SkipSingleLf;
              buf_.clear();
              return out;
            }
            if (buf_[endPos + 1] == '\n') endPos += 2;
          } else if (buf_[endPos] == '\n') {
            endPos += 1;
          }
          state_ = State::PassThrough;
          if (endPos < buf_.size()) {
            out.action = Action::Emit;
            out.payload = buf_.substr(endPos);
          }
          buf_.clear();
          return out;
        }
      }
    }

    if (buf_.size() > kMaxBannerBytes || us - startUs_ > kBannerWindowUs) {
      return flushToPassThrough();
    }
    return out;
  }

  Outcome onTick(int64_t us) {
    if (state_ == State::Inspect && !buf_.empty() && us - startUs_ > kBannerWindowUs) {
      return flushToPassThrough();
    }
    if (state_ == State::SkipSingleLf && us - startUs_ > kBannerWindowUs) {
      state_ = State::PassThrough;
      Outcome out;
      out.action = Action::Emit;
      out.payload = "\r";
      return out;
    }
    if (state_ == State::SkipOptionalBlankLf && us - startUs_ > kBannerWindowUs) {
      state_ = State::PassThrough;
    }
    return {};
  }

  Outcome flushOnEof() {
    if (state_ == State::Inspect && !buf_.empty()) return flushToPassThrough();
    if (state_ == State::SkipSingleLf) {
      state_ = State::PassThrough;
      Outcome out;
      out.action = Action::Emit;
      out.payload = "\r";
      return out;
    }
    state_ = State::PassThrough;
    return {};
  }

 private:
  enum class State { Inspect, SkipOptionalBlankLf, SkipSingleLf, PassThrough, Rejected };

  static bool prefixMatches(std::string_view buf, std::string_view prefix) {
    const size_t n = std::min(buf.size(), prefix.size());
    return buf.substr(0, n) == prefix.substr(0, n);
  }

  Outcome flushToPassThrough() {
    state_ = State::PassThrough;
    Outcome out;
    if (!buf_.empty()) {
      out.action = Action::Emit;
      out.payload = std::move(buf_);
      buf_.clear();
    }
    return out;
  }

  State state_ = State::Inspect;
  int64_t startUs_ = 0;
  std::string buf_;
};

std::string buildTelnetConfigStr(const std::string& rttAddress) {
  if (rttAddress.empty()) return {};
  if (rttAddress.find(' ') == std::string::npos) {
    return "$$SEGGER_TELNET_ConfigStr=SetRTTAddr;" + rttAddress + "$$";
  }
  return "$$SEGGER_TELNET_ConfigStr=SetRTTSearchRanges;" + rttAddress + "$$";
}

Error busyRttError() {
  return {"rtt_busy", "RTT 端口拒绝连接：已有其他 RTT 客户端（如 J-Link RTT Viewer / Ozone）占用该会话，请关闭占用程序后重试"};
}

// Bridge mode RTT transport: wraps TcpClientTransport with SEGGER Telnet banner
// stripping, active-connection conflict detection, and optional Telnet RTT config.
class BridgeRttTransport final : public Transport, private Sink {
 public:
  explicit BridgeRttTransport(const project::JLinkRttSettings& s)
      : settings_(s),
        stream_(makeTcpClientTransport({s.host, s.port, s.connectTimeoutMs})) {}
  ~BridgeRttTransport() override { shutdown(2000); }

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override {
    return stream_->open(cancel, endpoint);
  }
  void start(Sink* sink) override {
    sink_ = sink;
    stream_->start(this);
  }
  WriteResult write(uint64_t peerId, const uint8_t* data, size_t len) override {
    if (rejected_.load()) {
      WriteResult r;
      r.error = busyRttError();
      return r;
    }
    return stream_->write(peerId, data, len);
  }
  void requestStop() override {
    stopRequested_.store(true);
    if (stream_) stream_->requestStop();
  }
  bool shutdown(int timeoutMs) override {
    stopRequested_.store(true);
    return stream_ ? stream_->shutdown(timeoutMs) : true;
  }

 private:
  void sendBridgeConfigIfNeeded(bool bannerStripped) {
    if (!bannerStripped || configSent_ || settings_.rttAddress.empty()) return;
    configSent_ = true;
    const std::string cfg = buildTelnetConfigStr(settings_.rttAddress);
    if (!cfg.empty()) {
      stream_->write(0, reinterpret_cast<const uint8_t*>(cfg.data()), cfg.size());
    }
  }

  void applyOutcome(const RxInfo& info, const RttProtocolFilter::Outcome& out, int64_t us) {
    sendBridgeConfigIfNeeded(out.seggerBannerStripped);
    if (out.action == RttProtocolFilter::Action::Emit && !out.payload.empty()) {
      sink_->onReceive(info, reinterpret_cast<const uint8_t*>(out.payload.data()), out.payload.size(), us);
    } else if (out.action == RttProtocolFilter::Action::BusyRejected) {
      rejected_.store(true);
      if (!stopRequested_.load() && !stopReported_.exchange(true)) {
        sink_->onStopped(false, busyRttError(), us);
      }
    }
  }

  void onReceive(const RxInfo& info, const uint8_t* data, size_t len, int64_t us) override {
    if (filter_.isPassThrough()) {
      if (len > 0) sink_->onReceive(info, data, len, us);
      return;
    }
    applyOutcome(info, filter_.feed(data, len, us), us);
  }
  void onTick(int64_t us) override {
    if (!filter_.isPassThrough()) applyOutcome(RxInfo{}, filter_.onTick(us), us);
    sink_->onTick(us);
  }
  void onStopped(bool orderly, const Error& reason, int64_t us) override {
    if (orderly) {
      const auto flushed = filter_.flushOnEof();
      if (flushed.action == RttProtocolFilter::Action::Emit && !flushed.payload.empty()) {
        sink_->onReceive(RxInfo{}, reinterpret_cast<const uint8_t*>(flushed.payload.data()), flushed.payload.size(), us);
      }
    }
    if (!stopRequested_.load() && !stopReported_.exchange(true)) {
      if (rejected_.load()) sink_->onStopped(false, busyRttError(), us);
      else sink_->onStopped(orderly, reason, us);
    }
  }
  void onPeerConnected(const Peer&, int64_t) override {}
  void onPeerDisconnected(uint64_t, const Error&, int64_t) override {}
  void onPeerRejected(const Peer&, const Error&, int64_t) override {}
  void onLineError(const std::vector<std::string>&, int64_t) override {}

  project::JLinkRttSettings settings_;
  std::unique_ptr<Transport> stream_;
  Sink* sink_ = nullptr;
  RttProtocolFilter filter_;
  bool configSent_ = false;
  std::atomic<bool> stopRequested_{false};
  std::atomic<bool> stopReported_{false};
  std::atomic<bool> rejected_{false};
};

class UsbRttTransport final : public Transport, private Sink {
 public:
  UsbRttTransport(const project::JLinkRttSettings& s, std::wstring exe) : settings_(s), exe_(std::move(exe)) {}
  ~UsbRttTransport() override { shutdown(2000); }

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override {
    if (cancel.load()) return Error{"cancelled", "已取消"};
    const int64_t deadline = clock::monotonicUs() + int64_t{settings_.connectTimeoutMs} * 1000;
    uint16_t port = 0;
    if (auto err = allocatePort(port)) return err;
    // Locals release all resources on every early return, including allocation failure.
    auto child = std::make_unique<Commander>();
    if (auto err = child->launch(exe_, settings_, port)) return err;
    bool ready = false, connected = false;
    std::unique_ptr<Transport> stream;
    Endpoint peer;
    while (!cancel.load() && msLeft(deadline) > 0) {
      child->drain(&ready);
      if (WaitForSingleObject(child->process(), 0) == WAIT_OBJECT_0) {
        child->drain(&ready);  // capture final diagnostic lines flushed right before exit
        return classifyCommanderFailure(child->diagnostics(), settings_);
      }
      if (ready && !connected) {
        stream = makeTcpClientTransport({"127.0.0.1", port, static_cast<uint32_t>(std::max(1, std::min(80, msLeft(deadline))))});
        if (auto err = stream->open(cancel, peer)) {
          if (err->code != "connect_timeout" && err->code != "connection_refused") return err;
        } else {
          connected = true;
        }
      }
      if (connected) {
        const auto owned = isCommanderConnection(child->pid(), port, peer.localPort);
        if (owned) {
          if (!*owned) return Error{"rtt_connect_failed", "本机 RTT 端口不属于当前 J-Link 会话，请重新打开通道"};
          commander_ = std::move(child);
          stream_ = std::move(stream);
          endpoint = {};  // USB has no user-facing network endpoint
          return std::nullopt;
        }
      }
      WaitForSingleObject(child->process(), std::min(20, msLeft(deadline)));
    }
    child->close(120, false);
    if (cancel.load()) return Error{"cancelled", "已取消"};
    return Error{"connect_timeout", "连接 J-Link 或等待 RTT 端口超时，请核对目标供电、芯片和接口，或增加连接超时"};
  }

  void start(Sink* sink) override {
    sink_ = sink;
    stream_->start(this);
  }
  WriteResult write(uint64_t peerId, const uint8_t* data, size_t len) override {
    return stream_->write(peerId, data, len);
  }
  void requestStop() override {
    stopRequested_.store(true);
    if (stream_) stream_->requestStop();
  }

  bool shutdown(int timeoutMs) override {
    stopRequested_.store(true);
    const int64_t deadline = clock::monotonicUs() + int64_t{std::max(0, timeoutMs)} * 1000;
    if (stream_) streamOk_ = stream_->shutdown(msLeft(deadline));
    if (commander_) {
      if (streamOk_) {
        processOk_ = commander_->close(msLeft(deadline), true);
        commander_.reset();
      } else {
        // A stuck callback might still use the pipe. The engine retains this instance
        // in that case. End the child without releasing its handles under the callback.
        commander_->stopJob();
      }
    }
    return streamOk_ && processOk_;
  }

 private:
  void applyOutcome(const RxInfo& info, const RttProtocolFilter::Outcome& out, int64_t us) {
    if (out.action == RttProtocolFilter::Action::Emit && !out.payload.empty()) {
      sink_->onReceive(info, reinterpret_cast<const uint8_t*>(out.payload.data()), out.payload.size(), us);
    } else if (out.action == RttProtocolFilter::Action::BusyRejected) {
      if (!stopRequested_.load() && !stopReported_.exchange(true)) {
        sink_->onStopped(false, busyRttError(), us);
      }
    }
  }

  // All callbacks run on the TCP reader. Commander stderr/stdout can contain driver
  // diagnostics at any time. Drain them on the reader tick without emitting RX data.
  void onReceive(const RxInfo& info, const uint8_t* data, size_t len, int64_t us) override {
    if (filter_.isPassThrough()) {
      if (len > 0) sink_->onReceive(info, data, len, us);
      return;
    }
    applyOutcome(info, filter_.feed(data, len, us), us);
  }
  void onTick(int64_t us) override {
    commander_->drain();
    if (!filter_.isPassThrough()) applyOutcome(RxInfo{}, filter_.onTick(us), us);
    sink_->onTick(us);
  }
  void onStopped(bool, const Error& reason, int64_t us) override {
    const auto flushed = filter_.flushOnEof();
    if (flushed.action == RttProtocolFilter::Action::Emit && !flushed.payload.empty()) {
      sink_->onReceive(RxInfo{}, reinterpret_cast<const uint8_t*>(flushed.payload.data()), flushed.payload.size(), us);
    }
    if (!stopRequested_.load() && !stopReported_.exchange(true)) {
      sink_->onStopped(false, {"device_lost", "J-Link RTT 会话已中断，请检查探针和目标板。" + reason.message}, us);
    }
  }
  // A client byte stream has no incoming peers or serial line status.
  void onPeerConnected(const Peer&, int64_t) override {}
  void onPeerDisconnected(uint64_t, const Error&, int64_t) override {}
  void onPeerRejected(const Peer&, const Error&, int64_t) override {}
  void onLineError(const std::vector<std::string>&, int64_t) override {}

  project::JLinkRttSettings settings_;
  std::wstring exe_;
  std::unique_ptr<Commander> commander_;
  std::unique_ptr<Transport> stream_;
  Sink* sink_ = nullptr;
  RttProtocolFilter filter_;
  std::atomic<bool> stopRequested_{false};
  std::atomic<bool> stopReported_{false};
  bool streamOk_ = true, processOk_ = true;
};

}  // namespace

std::unique_ptr<Transport> detail::makeUsbRttTransport(const project::JLinkRttSettings& s, const std::wstring& path) {
  return std::make_unique<UsbRttTransport>(s, path);
}

std::wstring detail::findInstalledJLinkCommander() {
  return registeredCommander();
}

std::unique_ptr<Transport> makeJLinkRttTransport(const project::JLinkRttSettings& s) {
  if (s.mode == "bridge") return std::make_unique<BridgeRttTransport>(s);
  return detail::makeUsbRttTransport(s, registeredCommander());
}

namespace {

struct JLinkAreaInfo {
  uint32_t Addr;
  uint32_t Size;
};

struct JLinkRawDeviceInfo {
  uint32_t SizeOfStruct;
  const char* sName;
  uint32_t CoreId;
  uint32_t FlashAddr;
  uint32_t RAMAddr;
  char EndianMode;
  uint32_t FlashSize;
  uint32_t RAMSize;
  const char* sManu;
  JLinkAreaInfo aFlashArea[32];
  JLinkAreaInfo aRAMArea[32];
  uint32_t Core;
};

using FnDeviceGetInfo = int(__cdecl*)(int DevIndex, JLinkRawDeviceInfo* pDeviceInfo);

bool isValidSingleTokenDevice(std::string_view s) {
  if (s.empty() || s.size() > 128) return false;
  const unsigned char first = static_cast<unsigned char>(s[0]);
  if (!std::isalnum(first)) return false;
  for (const char ch : s) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (!std::isalnum(u) && ch != '_' && ch != '.' && ch != '+' && ch != '-') return false;
  }
  return true;
}

std::string coreNameForId(uint32_t core, const std::unordered_map<uint32_t, std::string>& dynamicNames) {
  switch (core) {
    case 0x010000FFu: return "Cortex-M1";
    case 0x030000FFu: return "Cortex-M3";
    case 0x060000FFu: return "Cortex-M0/M0+";
    case 0x060100FFu: return "Cortex-M23";
    case 0x0E0000FFu: return "Cortex-M4";
    case 0x0E0100FFu: return "Cortex-M7";
    case 0x0E0200FFu: return "Cortex-M33";
    case 0x0E0300FFu: return "Cortex-M55";
    case 0x0E0400FFu: return "STAR-MC1";
    case 0x0E0500FFu: return "Cortex-M85";
    case 0x0E0600FFu: return "Cortex-M52";
    case 0x0E0700FFu: return "STAR-MC3";
    case 0x0C0000FFu: return "Cortex-R4";
    case 0x0C0100FFu: return "Cortex-R5";
    case 0x0C0300FFu: return "Cortex-R7";
    case 0x0C0200FFu: return "Cortex-R8";
    case 0x1404FFFFu: return "Cortex-R52";
    case 0x0F0000FFu: return "Cortex-A5";
    case 0x080800FFu: return "Cortex-A7";
    case 0x080000FFu: return "Cortex-A8";
    case 0x080900FFu: return "Cortex-A9";
    case 0x080A00FFu: return "Cortex-A12";
    case 0x080B00FFu: return "Cortex-A15";
    case 0x080C00FFu: return "Cortex-A17";
    case 0x1406FFFFu: return "Cortex-A32";
    case 0x1403FFFFu: return "Cortex-A35";
    case 0x1400FFFFu: return "Cortex-A53";
    case 0x1405FFFFu: return "Cortex-A55";
    case 0x1401FFFFu: return "Cortex-A57";
    case 0x1402FFFFu: return "Cortex-A72";
    case 0x1407FFFFu: return "Cortex-A76";
    case 0x1300FFFFu: return "RV64";
    case 0x13FFFFFFu: return "RISC-V";
    default: break;
  }
  if (const auto it = dynamicNames.find(core); it != dynamicNames.end()) return it->second;
  switch (core >> 24) {
    case 0x07u: return "ARM7";
    case 0x09u: return "ARM9";
    case 0x0Bu: return "ARM11";
    case 0x0Du: return "Renesas RX";
    case 0x10u: return "PowerPC";
    case 0x11u: return "PIC32";
    case 0x12u: return "8051";
    case 0x13u: return "RISC-V";
    case 0x16u: return "DSP";
    default: return "Other";
  }
}

std::vector<JLinkDeviceInfo> builtinJLinkDevices() {
  return {
      {"ArteryTek", "AT32F403ACGT7", "Cortex-M4", 1024, 96},
      {"ArteryTek", "AT32F435ZMT7", "Cortex-M4", 4032, 384},
      {"Espressif", "ESP32-C3", "RISC-V", 4096, 400},
      {"Geehy", "APM32F103CB", "Cortex-M3", 128, 20},
      {"Geehy", "APM32F407VG", "Cortex-M4", 1024, 192},
      {"GigaDevice", "GD32F103C8", "Cortex-M3", 64, 20},
      {"GigaDevice", "GD32F303RC", "Cortex-M4", 256, 48},
      {"GigaDevice", "GD32F407VG", "Cortex-M4", 1024, 192},
      {"GigaDevice", "GD32H759IM", "Cortex-M7", 3840, 1024},
      {"Infineon", "XMC4500-1024", "Cortex-M4", 1024, 160},
      {"Microchip", "ATSAME54P20A", "Cortex-M4", 1024, 256},
      {"Nations", "N32G455REL7", "Cortex-M4", 512, 144},
      {"Nordic Semi", "nRF52832_xxAA", "Cortex-M4", 512, 64},
      {"Nordic Semi", "nRF52840_xxAA", "Cortex-M4", 1024, 256},
      {"Nordic Semi", "nRF5340_xxAA_APP", "Cortex-M33", 1024, 512},
      {"NXP", "LPC1768", "Cortex-M3", 512, 64},
      {"NXP", "MIMXRT1062xxx6A", "Cortex-M7", 0, 1024},
      {"Raspberry Pi", "RP2040", "Cortex-M0/M0+", 0, 264},
      {"Renesas", "R7FA6M5BH", "Cortex-M33", 2048, 512},
      {"ST", "STM32C031C6", "Cortex-M0/M0+", 32, 12},
      {"ST", "STM32F030C8", "Cortex-M0/M0+", 64, 8},
      {"ST", "STM32F103C8", "Cortex-M3", 64, 20},
      {"ST", "STM32F103CB", "Cortex-M3", 128, 20},
      {"ST", "STM32F103RC", "Cortex-M3", 256, 48},
      {"ST", "STM32F103ZE", "Cortex-M3", 512, 64},
      {"ST", "STM32F401CC", "Cortex-M4", 256, 64},
      {"ST", "STM32F405RG", "Cortex-M4", 1024, 192},
      {"ST", "STM32F407VG", "Cortex-M4", 1024, 192},
      {"ST", "STM32F407ZG", "Cortex-M4", 1024, 192},
      {"ST", "STM32F411CE", "Cortex-M4", 512, 128},
      {"ST", "STM32F429IG", "Cortex-M4", 1024, 256},
      {"ST", "STM32G070RB", "Cortex-M0/M0+", 128, 36},
      {"ST", "STM32G431CB", "Cortex-M4", 128, 32},
      {"ST", "STM32G474RE", "Cortex-M4", 512, 128},
      {"ST", "STM32H723ZG", "Cortex-M7", 1024, 564},
      {"ST", "STM32H743VI", "Cortex-M7", 2048, 1024},
      {"ST", "STM32H750VB", "Cortex-M7", 128, 1024},
      {"ST", "STM32L476RG", "Cortex-M4", 1024, 128},
      {"ST", "STM32U575VI", "Cortex-M33", 2048, 786},
      {"TI", "MSPM0G3507", "Cortex-M0/M0+", 128, 32},
      {"TI", "TM4C123GH6PM", "Cortex-M4", 256, 32},
  };
}

struct CachedDeviceDb {
  bool loaded = false;
  std::string source = "builtin";
  std::vector<JLinkDeviceInfo> all;
  std::vector<std::string> manufacturers;
  std::vector<std::string> cores;
};

void buildCatalogIndex(CachedDeviceDb& db) {
  std::sort(db.all.begin(), db.all.end(), [](const JLinkDeviceInfo& a, const JLinkDeviceInfo& b) {
    if (a.manufacturer != b.manufacturer) return a.manufacturer < b.manufacturer;
    return a.name < b.name;
  });
  std::set<std::string> manus, cores;
  for (const auto& d : db.all) {
    if (!d.manufacturer.empty()) manus.insert(d.manufacturer);
    if (!d.core.empty()) cores.insert(d.core);
  }
  db.manufacturers.assign(manus.begin(), manus.end());
  db.cores.assign(cores.begin(), cores.end());
}

bool loadFromInstalledJLinkDll(CachedDeviceDb& db) {
  const std::wstring exe = registeredCommander();
  if (exe.empty()) return false;
  const std::filesystem::path dllPath = std::filesystem::path(exe).parent_path() / L"JLink_x64.dll";
  if (!fileExists(dllPath)) return false;

  HMODULE mod = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!mod) return false;

  struct LibGuard {
    HMODULE m;
    ~LibGuard() { if (m) FreeLibrary(m); }
  } guard{mod};

  const auto getInfo = reinterpret_cast<FnDeviceGetInfo>(
      reinterpret_cast<void*>(GetProcAddress(mod, "JLINKARM_DEVICE_GetInfo")));
  if (!getInfo) return false;

  const int total = getInfo(-1, nullptr);
  if (total <= 0 || total > 200000) return false;

  std::unordered_map<uint32_t, std::string> dynamicCoreNames;
  std::vector<JLinkDeviceInfo> rows;
  rows.reserve(static_cast<size_t>(total));

  // Pass 1: collect generic "Unspecified" entries for human-readable core fallback names,
  // and gather all valid single-token devices.
  struct RawItem {
    std::string manu;
    std::string name;
    uint32_t core;
    uint32_t flashKB;
    uint32_t ramKB;
  };
  std::vector<RawItem> raw;
  raw.reserve(static_cast<size_t>(total));

  for (int i = 0; i < total; ++i) {
    JLinkRawDeviceInfo info{};
    info.SizeOfStruct = sizeof(JLinkRawDeviceInfo);
    if (getInfo(i, &info) != 0 || !info.sName) continue;
    std::string_view name(info.sName);
    std::string_view manu = info.sManu ? std::string_view(info.sManu) : std::string_view();
    if (manu == "Unspecified" && !name.empty() && name.size() <= 32) {
      dynamicCoreNames.try_emplace(info.Core, std::string(name));
    }
    if (!isValidSingleTokenDevice(name)) continue;
    raw.push_back({std::string(manu.empty() ? "Other" : manu), std::string(name), info.Core,
                   info.FlashSize / 1024u, info.RAMSize / 1024u});
  }
  if (raw.empty()) return false;

  for (auto& r : raw) {
    rows.push_back({std::move(r.manu), std::move(r.name), coreNameForId(r.core, dynamicCoreNames),
                    r.flashKB, r.ramKB});
  }
  db.source = "jlink_dll";
  db.all = std::move(rows);
  buildCatalogIndex(db);
  return true;
}

const CachedDeviceDb& getDeviceDb() {
  static std::mutex mu;
  static CachedDeviceDb db;
  std::lock_guard<std::mutex> lock(mu);
  if (!db.loaded) {
    try {
      if (!loadFromInstalledJLinkDll(db)) {
        db.source = "builtin";
        db.all = builtinJLinkDevices();
        buildCatalogIndex(db);
      }
    } catch (...) {
      db.source = "builtin";
      db.all = builtinJLinkDevices();
      buildCatalogIndex(db);
    }
    db.loaded = true;
  }
  return db;
}

bool startsWithIgnoreCase(std::string_view s, std::string_view prefix) {
  if (prefix.empty() || s.size() < prefix.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(s[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

std::vector<std::string_view> splitTokens(std::string_view s) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    const size_t start = i;
    while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i > start) out.push_back(s.substr(start, i - start));
  }
  return out;
}

}  // namespace

JLinkDeviceCatalog queryJLinkDevices(std::string_view manufacturer,
                                     std::string_view core,
                                     std::string_view query,
                                     size_t limit) {
  const CachedDeviceDb& db = getDeviceDb();
  JLinkDeviceCatalog out;
  out.source = db.source;
  out.total = db.all.size();
  out.manufacturers = db.manufacturers;
  out.cores = db.cores;

  const size_t cap = std::max<size_t>(1, std::min<size_t>(500, limit));
  const std::vector<std::string_view> tokens = splitTokens(query);

  std::vector<const JLinkDeviceInfo*> prefixHits;
  std::vector<const JLinkDeviceInfo*> otherHits;
  for (const auto& d : db.all) {
    if (!manufacturer.empty() && d.manufacturer != manufacturer) continue;
    if (!core.empty() && d.core != core) continue;
    bool ok = true;
    for (const std::string_view tok : tokens) {
      if (!containsIgnoreCase(d.name, tok) &&
          !containsIgnoreCase(d.manufacturer, tok) &&
          !containsIgnoreCase(d.core, tok)) {
        ok = false;
        break;
      }
    }
    if (!ok) continue;
    ++out.matched;
    if (!tokens.empty() && startsWithIgnoreCase(d.name, tokens[0])) {
      if (prefixHits.size() < cap) prefixHits.push_back(&d);
    } else if (prefixHits.size() + otherHits.size() < cap) {
      otherHits.push_back(&d);
    }
  }

  out.devices.reserve(std::min(cap, out.matched));
  for (const auto* d : prefixHits) {
    if (out.devices.size() >= cap) break;
    out.devices.push_back(*d);
  }
  for (const auto* d : otherHits) {
    if (out.devices.size() >= cap) break;
    out.devices.push_back(*d);
  }
  return out;
}

}  // namespace edt::hal
