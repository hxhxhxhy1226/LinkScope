// Serial transport and COM port enumeration (docs/ARCHITECTURE.md "传输与字节规则").
// Behaviour the engine relies on (see also hal/transport.h):
//  * open() runs CreateFileW on a helper thread, because opening some ports (Bluetooth
//    SPP) blocks for seconds. open() polls `cancel` every 20 ms and abandons the helper,
//    which closes the handle itself if CreateFileW returns later.
//  * Settings are never changed silently: a SetCommState failure or a read-back that
//    differs gives unsupported_settings.
//  * One reader thread runs overlapped ReadFile with baud-rate-adapted COMMTIMEOUTS
//    (ReadIntervalTimeout in [4, 20] ms, ReadTotalTimeoutMultiplier = 0,
//    ReadTotalTimeoutConstant = 45 ms), so contiguous frames are not split after byte 0
//    and reads still return within ~45 ms. onTick() follows every empty read and comes
//    at least every 45 ms while data flows.
//  * ClearCommError after every read: line errors go to onLineError(); a failing
//    ClearCommError or a read error meaning the port is gone gives
//    onStopped(false, device_lost). onStopped() is never started after requestStop().
//  * write() is overlapped, in chunks of 4 KiB, with a deadline of twice the nominal
//    transmission time plus 2000 ms (write_timeout). requestStop() makes it return
//    "stopping" with the count the driver confirmed.
//  * shutdown(): stop event, CancelIoEx, bounded wait for the reader, then PurgeComm and
//    CloseHandle on the calling thread. If the reader or a cancelled write did not
//    finish, it returns false and the OVERLAPPED structures and buffers are never freed.

#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/clock.h"
#include "core/strings.h"
#include "hal/serial_control_internal.h"
#include "hal/transport.h"

namespace edt::hal {
namespace detail {

const SerialControlApi& nativeSerialControlApi() {
  static const SerialControlApi api{
      nullptr,
      [](void*, HANDLE event) { return ResetEvent(event) != FALSE; },
      [](void*, HANDLE port, DWORD code, OVERLAPPED* ov) {
        // No async input/output buffers or stack-local result pointers.
        return DeviceIoControl(port, code, nullptr, 0, nullptr, 0, nullptr, ov) != FALSE;
      },
      [](void*, HANDLE event, HANDLE stop, DWORD timeout) {
        HANDLE events[2] = {event, stop};  // completion wins when both are signalled
        return WaitForMultipleObjects(2, events, FALSE, timeout);
      },
      [](void*, HANDLE port, OVERLAPPED* ov) { return CancelIoEx(port, ov) != FALSE; },
      [](void*, HANDLE event, DWORD timeout) { return WaitForSingleObject(event, timeout); },
      [](void*, HANDLE port, OVERLAPPED* ov) {
        DWORD ignored = 0;  // GetOverlappedResult is synchronous, never retains this pointer
        return GetOverlappedResult(port, ov, &ignored, FALSE) != FALSE;
      },
      [](void*) { return GetLastError(); }};
  return api;
}

SerialControlResult runSerialLineControl(SerialControlState& state, HANDLE port,
                                        HANDLE controlEvent, HANDLE stopEvent,
                                        const std::atomic<bool>& stopping, DWORD code,
                                        const SerialControlApi& api) {
  const auto unfinished = [&](bool timedOut) -> SerialControlResult {
    state.stuck.store(true);
    return {stopping.load() ? SerialControlStatus::Stopping : SerialControlStatus::Stuck,
            ERROR_IO_INCOMPLETE, timedOut};
  };
  const auto failed = [&](DWORD error, bool timedOut = false) -> SerialControlResult {
    return {error == ERROR_OPERATION_ABORTED && stopping.load() ? SerialControlStatus::Stopping
                                                              : SerialControlStatus::Failed,
            error, timedOut};
  };
  if (state.stuck.load()) return unfinished(false);  // no reset, reissue, collection or retry
  if (stopping.load()) return {SerialControlStatus::Stopping, ERROR_OPERATION_ABORTED, false};
  if (!port || port == INVALID_HANDLE_VALUE || !controlEvent || !stopEvent)
    return failed(ERROR_INVALID_HANDLE);
  if (!api.resetEvent(api.context, controlEvent)) return failed(api.lastError(api.context));
  state.overlapped = OVERLAPPED{};
  state.overlapped.hEvent = controlEvent;
  if (api.issue(api.context, port, code, &state.overlapped))
    return {SerialControlStatus::Succeeded, 0, false};
  const DWORD initialError = api.lastError(api.context);
  if (initialError != ERROR_IO_PENDING) return failed(initialError);

  const DWORD wait = api.waitControl(api.context, controlEvent, stopEvent, kControlWaitMs);
  const DWORD waitError = wait == WAIT_FAILED ? api.lastError(api.context) : 0;
  if (wait != WAIT_OBJECT_0) {
    // Cancellation is a request, not proof of completion. ERROR_NOT_FOUND may simply
    // mean that completion won the race; always collect its final result when possible.
    api.cancel(api.context, port, &state.overlapped);
    if (api.waitCancellation(api.context, controlEvent, kControlCancelWaitMs) != WAIT_OBJECT_0)
      return unfinished(wait == WAIT_TIMEOUT);
  }
  if (api.collect(api.context, port, &state.overlapped))
    return {SerialControlStatus::Succeeded, 0, false};
  const DWORD finalError = api.lastError(api.context);
  if (finalError == ERROR_IO_INCOMPLETE) return unfinished(wait == WAIT_TIMEOUT);
  if (finalError == ERROR_OPERATION_ABORTED && wait == WAIT_FAILED && !stopping.load())
    return failed(waitError);
  return failed(finalError, wait == WAIT_TIMEOUT);
}

}  // namespace detail
namespace {

using project::FlowControl;
using project::Parity;
using project::SerialSettings;
using project::StopBits;

constexpr DWORD kReadBufferBytes = 4 * 1024;  // aligns with terminal MAX_ROW_BYTES (4 KiB) & cuts continuous-stream latency on USB-UART drivers
constexpr DWORD kWriteChunkBytes = 4096;
constexpr DWORD kDriverQueueBytes = 256 * 1024;
constexpr DWORD kReadTimeoutMs = 45;      // ReadTotalTimeoutConstant (keeps onTick <= 50 ms)
constexpr DWORD kMinReadIntervalMs = 4;   // ReadIntervalTimeout lower clamp (covers USB polling jitter)
constexpr DWORD kMaxReadIntervalMs = 20;  // ReadIntervalTimeout upper clamp (covers 1200 bps)
constexpr int64_t kTickUs = 45'000;
constexpr int kOpenPollMs = 20;
constexpr DWORD kCancelWaitMs = 1000;  // how long cancelled write I/O may take to complete
constexpr int kMaxAborts = 20;        // consecutive reads aborted by the driver

int64_t nowUs() { return edt::clock::monotonicUs(); }

int64_t remainingMs(int64_t deadlineUs) {
  return std::max<int64_t>(0, (deadlineUs - nowUs() + 999) / 1000);
}

Error makeError(const char* code, std::string message) { return Error{code, std::move(message)}; }

Error stoppingError() { return makeError("stopping", "通道正在关闭，发送已中止"); }

Error cancelledError() { return makeError("cancelled", "已取消"); }

WriteResult failedWrite(Error e, size_t written = 0) {
  WriteResult r;
  r.bytesWritten = written;
  r.error = std::move(e);
  return r;
}

std::string sysText(DWORD code) { return edt::str::systemMessage(code); }

class Done {
 public:
  void set() {
    {
      std::lock_guard<std::mutex> lock(m_);
      done_ = true;
    }
    cv_.notify_all();
  }
  bool waitFor(int64_t timeoutMs) {
    std::unique_lock<std::mutex> lock(m_);
    return cv_.wait_for(lock, std::chrono::milliseconds(std::max<int64_t>(timeoutMs, 0)), [&] { return done_; });
  }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  bool done_ = false;
};

// Delivers callbacks until close(); close() waits (bounded) for a callback in progress.
class SinkGate {
 public:
  void open(Sink* sink) {
    std::lock_guard<std::mutex> lock(m_);
    sink_ = sink;
  }
  template <typename F>
  void call(F&& f) {
    Sink* sink = nullptr;
    {
      std::lock_guard<std::mutex> lock(m_);
      if (closed_ || !sink_) return;
      sink = sink_;
      ++active_;
    }
    struct Leave {
      SinkGate& gate;
      ~Leave() {
        {
          std::lock_guard<std::mutex> lock(gate.m_);
          --gate.active_;
        }
        gate.cv_.notify_all();
      }
    } leave{*this};
    f(*sink);
  }
  bool close(int64_t timeoutMs) {
    std::unique_lock<std::mutex> lock(m_);
    closed_ = true;
    return cv_.wait_for(lock, std::chrono::milliseconds(std::max<int64_t>(timeoutMs, 0)),
                        [&] { return active_ == 0; });
  }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  Sink* sink_ = nullptr;
  bool closed_ = false;
  int active_ = 0;
};

struct Lifecycle {
  std::atomic<bool> stop{false};
  std::atomic<int> state{0};  // 0 running, 1 stop requested, 2 stopped on its own
  void requestStop() {
    stop.store(true);
    int expected = 0;
    state.compare_exchange_strong(expected, 1);
  }
  bool claimSelfStop() {
    int expected = 0;
    return state.compare_exchange_strong(expected, 2);
  }
};

// Joins `t` if it finishes before the deadline; otherwise detaches it and returns false.
bool finishThread(std::thread& t, Done& done, int64_t deadlineUs) {
  if (!t.joinable()) return true;
  if (t.get_id() == std::this_thread::get_id()) {  // never join yourself
    t.detach();
    return false;
  }
  if (done.waitFor(remainingMs(deadlineUs))) {
    t.join();
    return true;
  }
  t.detach();
  return false;
}

const char* parityText(Parity p) {
  switch (p) {
    case Parity::None: return "无校验";
    case Parity::Odd: return "奇校验";
    case Parity::Even: return "偶校验";
    case Parity::Mark: return "Mark 校验";
    case Parity::Space: return "Space 校验";
  }
  return "未知校验";
}

const char* stopBitsText(StopBits s) {
  switch (s) {
    case StopBits::One: return "1";
    case StopBits::OnePointFive: return "1.5";
    case StopBits::Two: return "2";
  }
  return "?";
}

const char* flowText(FlowControl f) {
  switch (f) {
    case FlowControl::None: return "无流控";
    case FlowControl::Hardware: return "RTS/CTS 硬件流控";
    case FlowControl::Software: return "XON/XOFF 软件流控";
  }
  return "未知流控";
}

std::string settingsText(const SerialSettings& s) {
  return std::to_string(s.baudRate) + " bps，" + std::to_string(s.dataBits) + " 数据位，" + parityText(s.parity) +
         "，" + stopBitsText(s.stopBits) + " 停止位，" + flowText(s.flowControl);
}

// The driver's read-back in the same words as settingsText().
std::string dcbText(const DCB& d) {
  static const char* const kParity[] = {"无校验", "奇校验", "偶校验", "Mark 校验", "Space 校验"};
  static const char* const kStop[] = {"1", "1.5", "2"};
  const char* flow = d.fOutxCtsFlow ? "RTS/CTS 硬件流控" : (d.fOutX || d.fInX) ? "XON/XOFF 软件流控" : "无流控";
  return std::to_string(d.BaudRate) + " bps，" + std::to_string(d.ByteSize) + " 数据位，" +
         (d.Parity < 5 ? kParity[d.Parity] : "未知校验") + "，" + (d.StopBits < 3 ? kStop[d.StopBits] : "?") +
         " 停止位，" + flow;
}

// Start + data + parity + stop bits (computed here because project.cpp is not linked).
double charBits(const SerialSettings& s) {
  double stop = s.stopBits == StopBits::Two ? 2.0 : s.stopBits == StopBits::OnePointFive ? 1.5 : 1.0;
  return 1.0 + s.dataBits + (s.parity == Parity::None ? 0.0 : 1.0) + stop;
}

// "COM<n>" with n in 1..9999 and no leading zero, case-insensitive; 0 if invalid.
unsigned comNumber(const std::string& name) {
  if (name.size() < 4 || name.size() > 7) return 0;
  for (size_t i = 0; i < 3; ++i) {
    char c = name[i];
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (c != "COM"[i]) return 0;
  }
  if (name[3] == '0') return 0;
  unsigned n = 0;
  for (size_t i = 3; i < name.size(); ++i) {
    if (name[i] < '0' || name[i] > '9') return 0;
    n = n * 10 + static_cast<unsigned>(name[i] - '0');
  }
  return n;
}

// Errors that mean the port went away (USB unplugged, Bluetooth link lost): access denied,
// not ready, bad command, gen failure, dev not exist, no such device, not connected, removed.
bool isDeviceGone(DWORD e) {
  static const DWORD kGone[] = {5, 21, 22, 31, 55, 433, 1167, 1617};
  return std::find(std::begin(kGone), std::end(kGone), e) != std::end(kGone);
}

// Everything the reader thread uses; shared so a detached reader never touches freed memory.
struct SerialShared {
  SerialShared() {
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    controlEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!eventsOk()) eventError = GetLastError();
  }
  ~SerialShared() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    for (HANDLE e : {stopEvent, readEvent, writeEvent, controlEvent})
      if (e) CloseHandle(e);
  }
  SerialShared(const SerialShared&) = delete;
  SerialShared& operator=(const SerialShared&) = delete;
  bool eventsOk() const { return stopEvent && readEvent && writeEvent && controlEvent; }
  HANDLE handle() {
    std::lock_guard<std::mutex> lock(hMutex);
    return h;
  }

  SerialSettings settings;
  std::string port;  // canonical "COM<n>"; empty when the configured name is invalid
  double bitsPerChar = 10.0;
  std::mutex hMutex;  // guards h, so requestStop() never cancels I/O on a closed handle
  HANDLE h = INVALID_HANDLE_VALUE;
  HANDLE stopEvent = nullptr, readEvent = nullptr, writeEvent = nullptr;
  HANDLE controlEvent = nullptr;  // all events are manual reset; control I/O is worker-only
  DWORD eventError = 0;
  OVERLAPPED readOv{};
  std::vector<uint8_t> readBuf = std::vector<uint8_t>(kReadBufferBytes);
  std::mutex writeMutex;  // serializes write()
  OVERLAPPED writeOv{};
  std::vector<uint8_t> writeBuf;
  std::atomic<bool> writeStuck{false};  // a cancelled write never completed: keep writeOv
  detail::SerialControlState control;   // never reuse/free control.overlapped after stuck
  SinkGate gate;
  Lifecycle life;
  Done readerDone;
  std::mutex endMutex;
  std::optional<Error> ended;  // why the reader stopped on its own
};

// CreateFileW runs on a helper thread; open() abandons the job on cancel.
struct OpenJob {
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  bool abandoned = false;
  HANDLE h = INVALID_HANDLE_VALUE;
  DWORD error = 0;
};

void runOpenJob(const std::shared_ptr<OpenJob>& job, const std::wstring& path) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OVERLAPPED, nullptr);
  DWORD error = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
  std::lock_guard<std::mutex> lock(job->m);
  if (job->abandoned) {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  } else {
    job->h = h;
    job->error = error;
  }
  job->done = true;
  job->cv.notify_all();
}

Error lostError(const SerialShared& s, DWORD e) {
  return makeError("device_lost", "串口 " + s.port + " 已断开：" + sysText(e));
}

Error readError(const SerialShared& s, DWORD e) {
  if (isDeviceGone(e)) return lostError(s, e);
  return makeError("io_error", "读取串口 " + s.port + " 失败：" + sysText(e));
}

Error writeError(const SerialShared& s, DWORD e) {
  if (isDeviceGone(e)) return lostError(s, e);
  return makeError("io_error", "写入串口 " + s.port + " 失败：" + sysText(e));
}

// Reports line errors; false (with the OS error) when the port no longer answers.
bool checkLine(SerialShared& s, HANDLE h, DWORD& error) {
  DWORD flags = 0;
  if (!ClearCommError(h, &flags, nullptr)) {
    error = GetLastError();
    return false;
  }
  std::vector<std::string> list;
  if (flags & CE_FRAME) list.push_back("framing");
  if (flags & CE_RXPARITY) list.push_back("parity");
  if (flags & CE_OVERRUN) list.push_back("overrun");
  if (flags & CE_RXOVER) list.push_back("rxOverflow");
  if (flags & CE_BREAK) list.push_back("break");
  if (!list.empty()) {
    int64_t t = nowUs();
    s.gate.call([&](Sink& k) { k.onLineError(list, t); });
  }
  return true;
}

class SerialTransport final : public Transport {
 public:
  explicit SerialTransport(const SerialSettings& s) : sh_(std::make_shared<SerialShared>()) {
    sh_->settings = s;
    if (unsigned n = comNumber(s.portName)) sh_->port = "COM" + std::to_string(n);
    sh_->bitsPerChar = charBits(s);
  }
  // When shutdown fails the OS may still write to the OVERLAPPED structures: keep them.
  ~SerialTransport() override {
    if (!shutdown(2000)) (void)new std::shared_ptr<SerialShared>(sh_);
  }
  SerialTransport(const SerialTransport&) = delete;
  SerialTransport& operator=(const SerialTransport&) = delete;

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override;
  void start(Sink* sink) override;
  WriteResult write(uint64_t peerId, const uint8_t* data, size_t len) override;
  std::optional<Error> setModemLines(std::optional<bool> dtr, std::optional<bool> rts) override;
  void requestStop() override;
  bool shutdown(int timeoutMs) override;

 private:
  bool cancelled(const std::atomic<bool>& cancel) const { return cancel.load() || sh_->life.stop.load(); }
  std::optional<Error> createHandle(const std::atomic<bool>& cancel, HANDLE& out);
  std::optional<Error> configure(HANDLE h);
  static void readLoop(const std::shared_ptr<SerialShared>& sh);
  int64_t writeBudgetMs(size_t len) const;

  std::shared_ptr<SerialShared> sh_;
  std::thread reader_;
  bool opened_ = false;
  bool shutDown_ = false;
  bool result_ = true;
};

std::optional<Error> SerialTransport::createHandle(const std::atomic<bool>& cancel, HANDLE& out) {
  const std::string& port = sh_->port;
  auto job = std::make_shared<OpenJob>();
  std::wstring path = L"\\\\.\\" + edt::str::widen(port);
  try {
    std::thread([job, path] { runOpenJob(job, path); }).detach();
  } catch (...) {
    return makeError("io_error", "打开串口 " + port + " 失败：无法创建线程");
  }
  HANDLE h = INVALID_HANDLE_VALUE;
  DWORD error = 0;
  {
    std::unique_lock<std::mutex> lock(job->m);
    while (!job->done) {
      if (cancelled(cancel)) {
        job->abandoned = true;  // the helper closes the handle if CreateFileW still succeeds
        return cancelledError();
      }
      job->cv.wait_for(lock, std::chrono::milliseconds(kOpenPollMs));
    }
    h = job->h;
    error = job->error;
  }
  if (h != INVALID_HANDLE_VALUE) {
    out = h;
    return std::nullopt;
  }
  switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
      return makeError("port_not_found", "串口 " + port + " 不存在");
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
      return makeError("port_busy", "串口 " + port + " 已被其他程序占用");
    default:
      return makeError("io_error", "打开串口 " + port + " 失败：" + sysText(error));
  }
}

// The flow control the driver reports back, compared with the requested one.
bool flowMatches(const DCB& d, FlowControl f) {
  bool cts = d.fOutxCtsFlow, rts = d.fRtsControl == RTS_CONTROL_HANDSHAKE, x = d.fOutX || d.fInX;
  switch (f) {
    case FlowControl::None: return !cts && !rts && !x;
    case FlowControl::Hardware: return cts && rts && !x;
    case FlowControl::Software: return !cts && !rts && d.fOutX && d.fInX;
  }
  return false;
}

std::optional<Error> SerialTransport::configure(HANDLE h) {
  const SerialSettings& s = sh_->settings;
  const std::string& port = sh_->port;
  SetupComm(h, kDriverQueueBytes, kDriverQueueBytes);  // only a hint; some drivers refuse it
  DCB dcb{};
  dcb.DCBlength = sizeof(dcb);
  if (!GetCommState(h, &dcb))
    return makeError("io_error", "读取串口 " + port + " 参数失败：" + sysText(GetLastError()));
  static const BYTE kParity[] = {NOPARITY, ODDPARITY, EVENPARITY, MARKPARITY, SPACEPARITY};
  static const BYTE kStop[] = {ONESTOPBIT, ONE5STOPBITS, TWOSTOPBITS};
  const bool hardware = s.flowControl == FlowControl::Hardware;
  const bool software = s.flowControl == FlowControl::Software;
  dcb.BaudRate = s.baudRate;
  dcb.ByteSize = static_cast<BYTE>(s.dataBits);
  dcb.Parity = kParity[static_cast<int>(s.parity)];
  dcb.StopBits = kStop[static_cast<int>(s.stopBits)];
  dcb.fBinary = TRUE;
  dcb.fParity = s.parity != Parity::None;
  dcb.fOutxCtsFlow = hardware;
  dcb.fOutxDsrFlow = FALSE;
  dcb.fDtrControl = DTR_CONTROL_ENABLE;
  dcb.fDsrSensitivity = FALSE;
  dcb.fTXContinueOnXoff = TRUE;
  dcb.fOutX = software;
  dcb.fInX = software;
  dcb.fErrorChar = FALSE;
  dcb.fNull = FALSE;
  dcb.fRtsControl = hardware ? RTS_CONTROL_HANDSHAKE : RTS_CONTROL_ENABLE;
  dcb.fAbortOnError = FALSE;
  dcb.XonChar = 0x11;
  dcb.XoffChar = 0x13;  // XonLim/XoffLim stay as the driver reported them
  if (!SetCommState(h, &dcb))
    return makeError("unsupported_settings", "串口 " + port + " 不支持当前参数（" + settingsText(s) +
                                                  "）：" + sysText(GetLastError()));
  DCB back{};
  back.DCBlength = sizeof(back);
  if (!GetCommState(h, &back))
    return makeError("io_error", "读取串口 " + port + " 参数失败：" + sysText(GetLastError()));
  if (back.BaudRate != dcb.BaudRate || back.ByteSize != dcb.ByteSize || back.Parity != dcb.Parity ||
      back.StopBits != dcb.StopBits || !flowMatches(back, s.flowControl) ||
      back.fDtrControl != DTR_CONTROL_ENABLE ||
      back.fRtsControl != (hardware ? RTS_CONTROL_HANDSHAKE : RTS_CONTROL_ENABLE))
    return makeError("unsupported_settings", "串口 " + port + " 未按要求应用参数（要求 " + settingsText(s) +
                                                  "，驱动实际为 " + dcbText(back) + "）");
  const SerialReadTimeouts rt = computeSerialReadTimeouts(s);
  COMMTIMEOUTS timeouts{rt.intervalMs, rt.totalMultiplierMs, rt.totalConstantMs, 0, 0};
  if (!SetCommTimeouts(h, &timeouts))
    return makeError("io_error", "设置串口 " + port + " 超时失败：" + sysText(GetLastError()));
  PurgeComm(h, PURGE_RXABORT | PURGE_RXCLEAR | PURGE_TXABORT | PURGE_TXCLEAR);
  DWORD flags = 0;
  ClearCommError(h, &flags, nullptr);
  return std::nullopt;
}

std::optional<Error> SerialTransport::open(const std::atomic<bool>& cancel, Endpoint& endpoint) {
  endpoint = Endpoint{};
  SerialShared& s = *sh_;
  const SerialSettings& set = s.settings;
  if (cancelled(cancel)) return cancelledError();
  if (opened_ || shutDown_) return makeError("io_error", "串口已打开或已关闭");
  if (s.port.empty())
    return makeError("port_not_found",
                     "串口名称无效：" + (set.portName.empty() ? std::string("（未填写）") : set.portName));
  if (set.dataBits < 5 || set.dataBits > 8 || set.baudRate == 0 || static_cast<unsigned>(set.parity) > 4 ||
      static_cast<unsigned>(set.stopBits) > 2 || static_cast<unsigned>(set.flowControl) > 2 ||
      (set.dataBits == 5 && set.stopBits == StopBits::Two) ||
      (set.dataBits != 5 && set.stopBits == StopBits::OnePointFive))
    return makeError("unsupported_settings", "串口 " + s.port + " 不支持当前参数（" + settingsText(set) + "）");
  if (!s.eventsOk()) return makeError("io_error", "无法创建串口事件：" + sysText(s.eventError));
  HANDLE h = INVALID_HANDLE_VALUE;
  if (auto e = createHandle(cancel, h)) return e;
  std::optional<Error> e = configure(h);
  if (!e && cancelled(cancel)) e = cancelledError();
  if (e) {
    CloseHandle(h);
    return e;
  }
  {
    std::lock_guard<std::mutex> lock(s.hMutex);
    s.h = h;
  }
  opened_ = true;
  return std::nullopt;
}

void SerialTransport::start(Sink* sink) {
  if (!opened_ || shutDown_ || reader_.joinable()) return;
  sh_->gate.open(sink);
  std::shared_ptr<SerialShared> sh = sh_;
  try {
    reader_ = std::thread([sh] { readLoop(sh); });
  } catch (...) {
    std::lock_guard<std::mutex> lock(sh_->endMutex);
    sh_->ended = makeError("io_error", "无法启动串口 " + sh_->port + " 的读取线程");
    throw;  // the engine reports failed open immediately, including receive-only use
  }
}

void SerialTransport::readLoop(const std::shared_ptr<SerialShared>& sh) {
  SerialShared& s = *sh;
  HANDLE h = s.handle();
  int64_t lastTick = nowUs();
  auto tick = [&](bool force) {
    int64_t t = nowUs();
    if (!force && t - lastTick < kTickUs) return;
    lastTick = t;
    s.gate.call([&](Sink& k) { k.onTick(t); });
  };
  int aborts = 0;
  std::optional<Error> fatal;
  while (!s.life.stop.load()) {
    ResetEvent(s.readEvent);
    s.readOv = OVERLAPPED{};
    s.readOv.hEvent = s.readEvent;
    DWORD got = 0, error = 0;
    const int64_t readStart = nowUs();
    if (!ReadFile(h, s.readBuf.data(), kReadBufferBytes, nullptr, &s.readOv)) error = GetLastError();
    if (error == ERROR_IO_PENDING) {
      HANDLE events[2] = {s.readEvent, s.stopEvent};
      for (;;) {
        DWORD w = WaitForMultipleObjects(2, events, FALSE, kReadTimeoutMs);
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_TIMEOUT) {
          tick(false);
          continue;
        }
        CancelIoEx(h, &s.readOv);  // stop requested, or the wait itself failed
        break;
      }
    }
    if (error == 0 || error == ERROR_IO_PENDING)
      error = GetOverlappedResult(h, &s.readOv, &got, TRUE) ? 0 : GetLastError();
    if (got > 0) {  // bytes that arrived before a stop are still delivered
      int64_t t = nowUs();
      s.gate.call([&](Sink& k) { k.onReceive(RxInfo{}, s.readBuf.data(), got, t); });
    }
    if (s.life.stop.load()) break;
    // Some drivers abort reads after a line error until ClearCommError() is called.
    if (error == 0 || (error == ERROR_OPERATION_ABORTED && ++aborts < kMaxAborts)) {
      DWORD lineError = 0;
      if (!checkLine(s, h, lineError)) {
        fatal = lostError(s, lineError);
        break;
      }
      if (error == 0) {
        aborts = 0;
        tick(got == 0);
        // An empty read normally takes the 45 ms read timeout; a driver that returns at
        // once would otherwise spin this loop (and flood onTick).
        if (got == 0 && nowUs() - readStart < 5'000) Sleep(10);
      } else {
        tick(false);
        Sleep(10);
      }
      continue;
    }
    fatal = error == ERROR_OPERATION_ABORTED ? makeError("io_error", "读取串口 " + s.port + " 反复被驱动中止")
                                             : readError(s, error);
    break;
  }
  if (fatal) {
    {
      std::lock_guard<std::mutex> lock(s.endMutex);
      s.ended = *fatal;
    }
    if (s.life.claimSelfStop()) {
      int64_t t = nowUs();
      s.gate.call([&](Sink& k) { k.onStopped(false, *fatal, t); });
    }
  }
  s.readerDone.set();
}

int64_t SerialTransport::writeBudgetMs(size_t len) const {
  double bits = static_cast<double>(len) * sh_->bitsPerChar;
  double nominalMs = std::ceil(bits * 1000.0 / std::max<double>(sh_->settings.baudRate, 1.0));
  return static_cast<int64_t>(2.0 * nominalMs) + 2000;
}

WriteResult SerialTransport::write(uint64_t /*peerId*/, const uint8_t* data, size_t len) {
  SerialShared& s = *sh_;
  if (s.life.stop.load()) return failedWrite(stoppingError());
  {
    std::lock_guard<std::mutex> lock(s.endMutex);
    if (s.ended) return failedWrite(*s.ended);
  }
  if (!opened_ || shutDown_) return failedWrite(makeError("io_error", "串口未打开"));
  if (s.control.stuck.load())
    return failedWrite(makeError("control_timeout", "引脚控制 I/O 未能结束，请关闭通道后重新打开"));
  if (len == 0) return WriteResult{};
  std::lock_guard<std::mutex> lock(s.writeMutex);  // never needed by the reader or requestStop()
  if (s.writeStuck.load()) return failedWrite(makeError("io_error", "上一次发送未能取消，串口不可再写"));
  s.writeBuf.assign(data, data + len);
  const int64_t budgetMs = writeBudgetMs(len);
  const int64_t deadline = nowUs() + budgetMs * 1000;
  const HANDLE h = s.handle();
  HANDLE events[2] = {s.writeEvent, s.stopEvent};
  auto timeout = [&](size_t done) {
    std::string text = "发送超时（" + std::to_string(budgetMs) + " ms），已发送 " + std::to_string(done) + " 字节";
    if (s.settings.flowControl != FlowControl::None) text += "，可能被流控阻塞";
    return failedWrite(makeError("write_timeout", text), done);
  };
  size_t done = 0;
  while (done < len) {
    if (s.life.stop.load()) return failedWrite(stoppingError(), done);
    if (nowUs() >= deadline) return timeout(done);
    DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, kWriteChunkBytes));
    ResetEvent(s.writeEvent);
    s.writeOv = OVERLAPPED{};
    s.writeOv.hEvent = s.writeEvent;
    const bool completed = WriteFile(h, s.writeBuf.data() + done, chunk, nullptr, &s.writeOv) != FALSE;
    if (!completed) {
      DWORD e = GetLastError();
      if (e != ERROR_IO_PENDING) return failedWrite(writeError(s, e), done);
    }
    DWORD waitMs = static_cast<DWORD>(std::min<int64_t>(remainingMs(deadline), 0x7FFFFFFF));
    // A synchronous completion already owns its final byte count. Do not wait for
    // the event in that case: drivers may complete directly without a pending I/O.
    DWORD w = completed ? WAIT_OBJECT_0 : WaitForMultipleObjects(2, events, FALSE, waitMs);
    DWORD n = 0;
    if (w != WAIT_OBJECT_0) {  // stop, deadline or a failed wait: cancel, then collect the count
      CancelIoEx(h, &s.writeOv);
      if (WaitForSingleObject(s.writeEvent, kCancelWaitMs) != WAIT_OBJECT_0) {
        s.writeStuck.store(true);  // the OS still owns writeOv and writeBuf
        WriteResult unknown = s.life.stop.load() ? failedWrite(stoppingError(), done) : timeout(done);
        unknown.bytesWrittenKnown = false;
        return unknown;
      }
      GetOverlappedResult(h, &s.writeOv, &n, FALSE);
      done += n;
      if (done >= len) break;
      return s.life.stop.load() ? failedWrite(stoppingError(), done) : timeout(done);
    }
    if (!GetOverlappedResult(h, &s.writeOv, &n, FALSE)) {
      DWORD e = GetLastError();
      done += n;
      return failedWrite(s.life.stop.load() ? stoppingError() : writeError(s, e), done);
    }
    done += n;
    if (n == 0) Sleep(1);
  }
  WriteResult r;
  r.bytesWritten = done;
  return r;
}

std::optional<Error> SerialTransport::setModemLines(std::optional<bool> dtr, std::optional<bool> rts) {
  SerialShared& s = *sh_;
  if (s.life.stop.load()) return makeError("stopping", "通道正在关闭，引脚控制已中止");
  if (!opened_ || shutDown_) return makeError("io_error", "串口未打开");
  {
    std::lock_guard<std::mutex> lock(s.endMutex);
    if (s.ended) return *s.ended;
  }
  if (rts.has_value() && s.settings.flowControl == FlowControl::Hardware)
    return makeError("unsupported_settings", "当前串口启用了 RTS/CTS 硬件流控，无法手动切换 RTS 电平");
  const auto unfinishedControl = [&] {
    return s.life.stop.load() ? makeError("stopping", "通道正在关闭，引脚控制结果未知")
                             : makeError("control_timeout", "引脚控制 I/O 未能结束，结果未知，请关闭通道并核对设备");
  };
  if (s.control.stuck.load()) return unfinishedControl();
  // Only the channel worker calls open/write/control/shutdown, in sequence. It cannot
  // close this handle until this control returns. requestStop() only cancels I/O, so
  // copying h under a short lock is safe and never holds hMutex across a driver call.
  const HANDLE h = s.handle();
  if (h == INVALID_HANDLE_VALUE) return makeError("io_error", "串口未打开");
  const auto setLine = [&](DWORD code, const char* line) -> std::optional<Error> {
    const detail::SerialControlResult r = detail::runSerialLineControl(
        s.control, h, s.controlEvent, s.stopEvent, s.life.stop, code, detail::nativeSerialControlApi());
    switch (r.status) {
      case detail::SerialControlStatus::Succeeded:
        return std::nullopt;
      case detail::SerialControlStatus::Stopping:
        return makeError("stopping",
                         s.control.stuck.load() ? "通道正在关闭，引脚控制结果未知" : "通道正在关闭，引脚控制已中止");
      case detail::SerialControlStatus::Stuck:
        return makeError("control_timeout", "引脚控制 I/O 未能结束，结果未知，请关闭通道并核对设备");
      case detail::SerialControlStatus::Failed:
        if (r.error == ERROR_OPERATION_ABORTED && r.timedOut)
          return makeError("io_error", std::string("设置 ") + line + " 电平超时，结果未知，请核对设备");
        return isDeviceGone(r.error)
                   ? lostError(s, r.error)
                   : makeError("io_error", std::string("设置 ") + line + " 电平失败：" + sysText(r.error));
    }
    return makeError("io_error", std::string("设置 ") + line + " 电平失败");
  };
  if (dtr.has_value())
    if (auto e = setLine(*dtr ? detail::kSetDtrIoctl : detail::kClearDtrIoctl, "DTR")) return e;
  if (rts.has_value())
    if (auto e = setLine(*rts ? detail::kSetRtsIoctl : detail::kClearRtsIoctl, "RTS")) return e;
  return std::nullopt;
}

void SerialTransport::requestStop() {
  SerialShared& s = *sh_;
  s.life.requestStop();
  if (s.stopEvent) SetEvent(s.stopEvent);
  std::lock_guard<std::mutex> lock(s.hMutex);  // held only briefly, never while waiting
  if (s.h != INVALID_HANDLE_VALUE) CancelIoEx(s.h, nullptr);
}

bool SerialTransport::shutdown(int timeoutMs) {
  if (shutDown_) return result_;
  shutDown_ = true;
  SerialShared& s = *sh_;
  requestStop();
  const int64_t deadline = nowUs() + static_cast<int64_t>(std::max(timeoutMs, 0)) * 1000;
  bool ok = finishThread(reader_, s.readerDone, deadline);
  ok = s.gate.close(remainingMs(deadline)) && ok;
  if (s.writeStuck.load() || s.control.stuck.load()) ok = false;
  if (ok) {  // otherwise the handle stays open: the OS may still complete I/O into our buffers
    HANDLE h = INVALID_HANDLE_VALUE;
    {
      std::lock_guard<std::mutex> lock(s.hMutex);
      std::swap(h, s.h);
    }
    if (h != INVALID_HANDLE_VALUE) {
      PurgeComm(h, PURGE_RXABORT | PURGE_RXCLEAR | PURGE_TXABORT | PURGE_TXCLEAR);
      CloseHandle(h);
    }
  }
  result_ = ok;
  return ok;
}

// GUID_DEVCLASS_PORTS and GUID_DEVINTERFACE_COMPORT, defined here so no extra import library
// is needed for them.
const GUID kPortsClass = {0x4D36E978, 0xE325, 0x11CE, {0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}};
const GUID kComPortInterface = {0x86E0D1E0, 0x8089, 0x11D0, {0x9C, 0xE4, 0x08, 0x00, 0x3E, 0x30, 0x1F, 0x73}};

using PortMap = std::map<unsigned, SerialPortInfo>;  // sorted by COM number, unique

void addPort(PortMap& out, const std::string& name, const std::string& friendly) {
  unsigned n = comNumber(name);
  if (n == 0) return;
  SerialPortInfo& info = out[n];
  info.portName = "COM" + std::to_string(n);
  if (info.friendlyName.empty() || info.friendlyName == info.portName)
    info.friendlyName = friendly.empty() ? info.portName : friendly;
}

// The "PortName" value of a device's registry key, e.g. "COM3".
std::string readPortName(HKEY key) {
  wchar_t buf[256] = {};
  DWORD type = 0, bytes = sizeof(buf) - sizeof(wchar_t);
  if (RegQueryValueExW(key, L"PortName", nullptr, &type, reinterpret_cast<BYTE*>(buf), &bytes) != ERROR_SUCCESS ||
      type != REG_SZ)
    return {};
  return edt::str::narrow(std::wstring(buf, wcsnlen(buf, bytes / sizeof(wchar_t))));
}

std::string friendlyName(HDEVINFO set, SP_DEVINFO_DATA& dev) {
  wchar_t buf[512] = {};
  DWORD type = 0;
  if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_FRIENDLYNAME, &type, reinterpret_cast<BYTE*>(buf),
                                         sizeof(buf) - sizeof(wchar_t), nullptr) ||
      type != REG_SZ)
    return {};
  return edt::str::narrow(std::wstring(buf, wcsnlen(buf, 511)));
}

void enumerateSet(const GUID& guid, DWORD flags, PortMap& out) {
  HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr, flags);
  if (set == INVALID_HANDLE_VALUE) return;
  SP_DEVINFO_DATA dev{};
  dev.cbSize = sizeof(dev);
  for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
    HKEY key = SetupDiOpenDevRegKey(set, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (key == nullptr || key == static_cast<HKEY>(INVALID_HANDLE_VALUE)) continue;
    std::string name = readPortName(key);
    RegCloseKey(key);
    addPort(out, name, friendlyName(set, dev));
  }
  SetupDiDestroyDeviceInfoList(set);
}

// HKLM\HARDWARE\DEVICEMAP\SERIALCOMM: value data is the port name of every active
// serial driver instance, including ports without a SetupAPI entry.
void enumerateSerialComm(PortMap& out) {
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &key) != ERROR_SUCCESS)
    return;
  for (DWORD i = 0; i < 4096; ++i) {
    wchar_t name[256];
    wchar_t value[256] = {};
    DWORD nameLen = 256, type = 0, bytes = sizeof(value) - sizeof(wchar_t);
    LONG r = RegEnumValueW(key, i, name, &nameLen, nullptr, &type, reinterpret_cast<BYTE*>(value), &bytes);
    if (r == ERROR_NO_MORE_ITEMS) break;
    if (r != ERROR_SUCCESS || type != REG_SZ) continue;
    addPort(out, edt::str::narrow(std::wstring(value, wcsnlen(value, bytes / sizeof(wchar_t)))), {});
  }
  RegCloseKey(key);
}

}  // namespace

SerialReadTimeouts computeSerialReadTimeouts(const project::SerialSettings& settings) {
  const double bits = charBits(settings);
  const double baud = static_cast<double>(std::max<uint32_t>(settings.baudRate, 1));
  const double charTimeMs = bits * 1000.0 / baud;
  const double rawIntervalMs = std::ceil(charTimeMs * 3.5);
  const uint32_t intervalMs = static_cast<uint32_t>(
      std::clamp(rawIntervalMs, static_cast<double>(kMinReadIntervalMs),
                 static_cast<double>(kMaxReadIntervalMs)));
  return SerialReadTimeouts{intervalMs, 0, kReadTimeoutMs};
}

std::unique_ptr<Transport> makeSerialTransport(const project::SerialSettings& settings) {
  return std::make_unique<SerialTransport>(settings);
}

std::vector<SerialPortInfo> enumerateSerialPorts() {
  std::vector<SerialPortInfo> result;
  try {
    PortMap ports;
    enumerateSet(kPortsClass, DIGCF_PRESENT, ports);
    enumerateSet(kComPortInterface, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE, ports);
    enumerateSerialComm(ports);
    result.reserve(ports.size());
    for (auto& entry : ports) result.push_back(std::move(entry.second));
  } catch (...) {
    result.clear();
  }
  return result;
}

}  // namespace edt::hal
