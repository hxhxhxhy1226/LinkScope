#include "hal/can_transport.h"

#include <windows.h>
#include <setupapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "core/clock.h"
#include "core/strings.h"

namespace edt::hal {
namespace {

constexpr DWORD kReadBufferBytes = 4096;
constexpr DWORD kDriverQueueBytes = 1024 * 1024;
constexpr DWORD kCancelWaitMs = 1000;
constexpr int kOpenPollMs = 20;
constexpr int64_t kStatusTickUs = 1'000'000;
constexpr int kConfigIoTimeoutMs = 1000;

int64_t nowUs() { return edt::clock::monotonicUs(); }
int64_t wallUs() { return edt::clock::wallUs(); }

int64_t remainingMs(int64_t deadlineUs) {
  return std::max<int64_t>(0, (deadlineUs - nowUs() + 999) / 1000);
}

Error makeError(const char* code, std::string message) {
  return Error{code, std::move(message)};
}

std::string sysText(DWORD code) { return edt::str::systemMessage(code); }

unsigned comNumber(const std::string& name) {
  if (name.size() < 4 || name.size() > 7 || name.compare(0, 3, "COM") != 0) return 0;
  if (name[3] < '1' || name[3] > '9') return 0;
  unsigned n = 0;
  for (size_t i = 3; i < name.size(); ++i) {
    if (name[i] < '0' || name[i] > '9') return 0;
    n = n * 10 + static_cast<unsigned>(name[i] - '0');
  }
  return n >= 1 && n <= 9999 ? n : 0;
}

bool isDeviceGone(DWORD e) {
  switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_BAD_COMMAND:
    case ERROR_ACCESS_DENIED:
    case ERROR_INVALID_HANDLE:
    case ERROR_GEN_FAILURE:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_NO_SUCH_DEVICE:
      return true;
    default:
      return false;
  }
}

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
    return cv_.wait_for(lock, std::chrono::milliseconds(std::max<int64_t>(timeoutMs, 0)),
                        [&] { return done_; });
  }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  bool done_ = false;
};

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

bool finishThread(std::thread& t, Done& done, int64_t deadlineUs) {
  if (!t.joinable()) return true;
  if (t.get_id() == std::this_thread::get_id()) {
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

// ------------------------------------------------ Win32 CDC Byte Stream ----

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
  DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
  bool closeIt = false;
  {
    std::lock_guard<std::mutex> lock(job->m);
    if (job->abandoned) {
      closeIt = h != INVALID_HANDLE_VALUE;
    } else {
      job->h = h;
      job->error = err;
      job->done = true;
    }
  }
  if (closeIt) CloseHandle(h);
  job->cv.notify_all();
}

struct CdcShared {
  std::string port;
  std::mutex hMutex;
  HANDLE h = INVALID_HANDLE_VALUE;
  HANDLE readEvent = nullptr;
  HANDLE writeEvent = nullptr;
  HANDLE stopEvent = nullptr;
  DWORD eventError = 0;

  std::atomic<bool> stop{false};
  std::atomic<bool> writeStuck{false};
  OVERLAPPED readOv{};
  OVERLAPPED writeOv{};
  std::array<uint8_t, kReadBufferBytes> readBuf{};
  std::vector<uint8_t> writeBuf;

  CdcShared() {
    readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readEvent) eventError = GetLastError();
    writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!writeEvent && !eventError) eventError = GetLastError();
    stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent && !eventError) eventError = GetLastError();
  }
  ~CdcShared() {
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (readEvent) CloseHandle(readEvent);
    if (writeEvent) CloseHandle(writeEvent);
    if (stopEvent) CloseHandle(stopEvent);
  }
  bool eventsOk() const { return readEvent && writeEvent && stopEvent; }
  HANDLE handle() {
    std::lock_guard<std::mutex> lock(hMutex);
    return h;
  }
};

class Win32CdcByteStream final : public CanByteStream {
 public:
  explicit Win32CdcByteStream(std::string portName) : sh_(std::make_shared<CdcShared>()) {
    if (unsigned n = comNumber(portName)) sh_->port = "COM" + std::to_string(n);
  }
  ~Win32CdcByteStream() override {
    if (!shutdown(2000)) (void)new std::shared_ptr<CdcShared>(sh_);
  }

  std::optional<Error> open(const std::atomic<bool>& cancel) override;
  int read(uint8_t* buf, size_t maxLen, int timeoutMs, std::optional<Error>& error) override;
  WriteResult write(const uint8_t* data, size_t len) override;
  void requestStop() override;
  bool shutdown(int timeoutMs) override;

 private:
  std::optional<Error> configureHandle(HANDLE h);
  std::shared_ptr<CdcShared> sh_;
  std::atomic<bool> reading_{false};
  bool opened_ = false;
  bool shutDown_ = false;
  bool shutdownResult_ = true;
};

std::optional<Error> Win32CdcByteStream::configureHandle(HANDLE h) {
  const std::string& port = sh_->port;
  SetupComm(h, kDriverQueueBytes, kDriverQueueBytes);
  DCB dcb{};
  dcb.DCBlength = sizeof(dcb);
  if (!GetCommState(h, &dcb))
    return makeError("io_error", "读取 CAN 设备串口 " + port + " 参数失败：" + sysText(GetLastError()));
  dcb.ByteSize = 8;
  dcb.Parity = NOPARITY;
  dcb.StopBits = ONESTOPBIT;
  dcb.fBinary = TRUE;
  dcb.fParity = FALSE;
  dcb.fOutxCtsFlow = FALSE;
  dcb.fOutxDsrFlow = FALSE;
  dcb.fDtrControl = DTR_CONTROL_DISABLE;
  dcb.fDsrSensitivity = FALSE;
  dcb.fOutX = FALSE;
  dcb.fInX = FALSE;
  dcb.fErrorChar = FALSE;
  dcb.fNull = FALSE;
  dcb.fRtsControl = RTS_CONTROL_DISABLE;
  dcb.fAbortOnError = FALSE;
  // ZQWL CDC hardware auto-matches baudrate (V1.05 p.4, 9600..48000000); try 6000000 then 115200.
  dcb.BaudRate = 6000000;
  if (!SetCommState(h, &dcb)) {
    dcb.BaudRate = 115200;
    if (!SetCommState(h, &dcb)) {
      return makeError("unsupported_settings",
                       "配置 CAN 设备串口 " + port + " 参数失败：" + sysText(GetLastError()));
    }
  }
  COMMTIMEOUTS timeouts{2, 0, 20, 0, 0};
  if (!SetCommTimeouts(h, &timeouts))
    return makeError("io_error", "设置 CAN 设备串口 " + port + " 超时失败：" + sysText(GetLastError()));
  PurgeComm(h, PURGE_RXABORT | PURGE_RXCLEAR | PURGE_TXABORT | PURGE_TXCLEAR);
  DWORD flags = 0;
  ClearCommError(h, &flags, nullptr);
  Sleep(20);
  PurgeComm(h, PURGE_RXABORT | PURGE_RXCLEAR | PURGE_TXABORT | PURGE_TXCLEAR);
  return std::nullopt;
}

std::optional<Error> Win32CdcByteStream::open(const std::atomic<bool>& cancel) {
  if (cancel.load() || sh_->stop.load()) return makeError("cancelled", "已取消");
  if (opened_ || shutDown_) return makeError("io_error", "CAN 设备串口已打开或已关闭");
  if (sh_->port.empty()) return makeError("port_not_found", "CAN 设备串口名称无效");
  if (!sh_->eventsOk())
    return makeError("io_error", "无法创建 CAN 设备事件：" + sysText(sh_->eventError));

  auto job = std::make_shared<OpenJob>();
  const std::wstring path = L"\\\\.\\" + edt::str::widen(sh_->port);
  try {
    std::thread([job, path] { runOpenJob(job, path); }).detach();
  } catch (...) {
    return makeError("io_error", "打开串口 " + sh_->port + " 失败：无法创建线程");
  }
  HANDLE h = INVALID_HANDLE_VALUE;
  DWORD error = 0;
  {
    std::unique_lock<std::mutex> lock(job->m);
    while (!job->done) {
      if (cancel.load() || sh_->stop.load()) {
        job->abandoned = true;
        return makeError("cancelled", "已取消");
      }
      job->cv.wait_for(lock, std::chrono::milliseconds(kOpenPollMs));
    }
    h = job->h;
    error = job->error;
  }
  if (h == INVALID_HANDLE_VALUE) {
    switch (error) {
      case ERROR_FILE_NOT_FOUND:
      case ERROR_PATH_NOT_FOUND:
        return makeError("port_not_found", "CAN 设备串口 " + sh_->port + " 不存在");
      case ERROR_ACCESS_DENIED:
      case ERROR_SHARING_VIOLATION:
        return makeError("port_busy", "CAN 设备串口 " + sh_->port + " 已被其他程序占用（请检查是否打开了 ZQWL 上位机或 ZCANPRO）");
      default:
        return makeError("io_error", "打开串口 " + sh_->port + " 失败：" + sysText(error));
    }
  }
  if (auto e = configureHandle(h)) {
    CloseHandle(h);
    return e;
  }
  if (cancel.load() || sh_->stop.load()) {
    CloseHandle(h);
    return makeError("cancelled", "已取消");
  }
  {
    std::lock_guard<std::mutex> lock(sh_->hMutex);
    sh_->h = h;
  }
  opened_ = true;
  return std::nullopt;
}

int Win32CdcByteStream::read(uint8_t* buf, size_t maxLen, int timeoutMs,
                             std::optional<Error>& error) {
  error.reset();
  if (sh_->stop.load()) {
    error = makeError("stopping", "通道正在关闭");
    return -1;
  }
  const HANDLE h = sh_->handle();
  if (h == INVALID_HANDLE_VALUE) {
    error = makeError("io_error", "串口未打开");
    return -1;
  }
  const DWORD toRead =
      static_cast<DWORD>(std::min<size_t>(maxLen, sh_->readBuf.size()));
  if (toRead == 0) return 0;

  ResetEvent(sh_->readEvent);
  sh_->readOv = OVERLAPPED{};
  sh_->readOv.hEvent = sh_->readEvent;
  reading_.store(true);
  DWORD got = 0;
  BOOL ok = ReadFile(h, sh_->readBuf.data(), toRead, &got, &sh_->readOv);
  if (!ok) {
    const DWORD err = GetLastError();
    if (err != ERROR_IO_PENDING) {
      reading_.store(false);
      if (err == ERROR_OPERATION_ABORTED || sh_->stop.load()) {
        error = makeError("stopping", "通道正在关闭");
        return -1;
      }
      error = makeError(isDeviceGone(err) ? "device_lost" : "io_error",
                        "读取 CAN 设备失败：" + sysText(err));
      return -1;
    }
    HANDLE events[2] = {sh_->readEvent, sh_->stopEvent};
    const DWORD w = WaitForMultipleObjects(2, events, FALSE,
                                           static_cast<DWORD>(std::max(timeoutMs, 1)));
    if (w != WAIT_OBJECT_0) {
      CancelIoEx(h, &sh_->readOv);
      DWORD ignored = 0;
      if (!GetOverlappedResult(h, &sh_->readOv, &ignored, TRUE)) {
        const DWORD ce = GetLastError();
        if (ce != ERROR_OPERATION_ABORTED && ce != ERROR_NOT_FOUND && !sh_->stop.load()) {
          reading_.store(false);
          error = makeError(isDeviceGone(ce) ? "device_lost" : "io_error",
                            "读取 CAN 设备失败：" + sysText(ce));
          return -1;
        }
      } else {
        got = ignored;
        reading_.store(false);
        if (got > 0) {
          std::memcpy(buf, sh_->readBuf.data(), got);
          return static_cast<int>(got);
        }
      }
      reading_.store(false);
      if (sh_->stop.load()) {
        error = makeError("stopping", "通道正在关闭");
        return -1;
      }
      return 0;
    }
    if (!GetOverlappedResult(h, &sh_->readOv, &got, FALSE)) {
      const DWORD ge = GetLastError();
      reading_.store(false);
      if (ge == ERROR_OPERATION_ABORTED && sh_->stop.load()) {
        error = makeError("stopping", "通道正在关闭");
        return -1;
      }
      error = makeError(isDeviceGone(ge) ? "device_lost" : "io_error",
                        "读取 CAN 设备失败：" + sysText(ge));
      return -1;
    }
  }
  reading_.store(false);
  if (got > 0) std::memcpy(buf, sh_->readBuf.data(), got);
  return static_cast<int>(got);
}

WriteResult Win32CdcByteStream::write(const uint8_t* data, size_t len) {
  WriteResult wr;
  if (sh_->stop.load()) {
    wr.error = makeError("stopping", "通道正在关闭");
    return wr;
  }
  if (sh_->writeStuck.load()) {
    wr.error = makeError("write_timeout", "上次写入未结束");
    wr.bytesWrittenKnown = false;
    return wr;
  }
  const HANDLE h = sh_->handle();
  if (h == INVALID_HANDLE_VALUE) {
    wr.error = makeError("io_error", "串口未打开");
    return wr;
  }
  sh_->writeBuf.assign(data, data + len);
  size_t done = 0;
  while (done < sh_->writeBuf.size()) {
    if (sh_->stop.load()) {
      wr.bytesWritten = done;
      wr.error = makeError("stopping", "通道正在关闭");
      return wr;
    }
    ResetEvent(sh_->writeEvent);
    sh_->writeOv = OVERLAPPED{};
    sh_->writeOv.hEvent = sh_->writeEvent;
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(4096, sh_->writeBuf.size() - done));
    DWORD n = 0;
    BOOL ok = WriteFile(h, sh_->writeBuf.data() + done, chunk, &n, &sh_->writeOv);
    if (!ok) {
      const DWORD err = GetLastError();
      if (err != ERROR_IO_PENDING) {
        wr.bytesWritten = done;
        wr.error = makeError(isDeviceGone(err) ? "device_lost" : "io_error",
                             "写入 CAN 设备失败：" + sysText(err));
        return wr;
      }
      HANDLE events[2] = {sh_->writeEvent, sh_->stopEvent};
      const DWORD w = WaitForMultipleObjects(2, events, FALSE, 2000);
      if (w != WAIT_OBJECT_0) {
        CancelIoEx(h, &sh_->writeOv);
        if (WaitForSingleObject(sh_->writeEvent, kCancelWaitMs) != WAIT_OBJECT_0 ||
            !GetOverlappedResult(h, &sh_->writeOv, &n, FALSE)) {
          sh_->writeStuck.store(true);
          wr.bytesWritten = done;
          wr.bytesWrittenKnown = false;
          wr.error = sh_->stop.load() ? makeError("stopping", "通道正在关闭")
                                      : makeError("write_timeout", "写入 CAN 设备超时");
          return wr;
        }
        done += n;
        wr.bytesWritten = done;
        wr.error = sh_->stop.load() ? makeError("stopping", "通道正在关闭")
                                    : makeError("write_timeout", "写入 CAN 设备超时");
        return wr;
      }
      if (!GetOverlappedResult(h, &sh_->writeOv, &n, FALSE)) {
        const DWORD ge = GetLastError();
        wr.bytesWritten = done;
        wr.error = makeError(isDeviceGone(ge) ? "device_lost" : "io_error",
                             "写入 CAN 设备失败：" + sysText(ge));
        return wr;
      }
    }
    done += n;
    if (n == 0) Sleep(1);
  }
  wr.bytesWritten = done;
  return wr;
}

void Win32CdcByteStream::requestStop() {
  sh_->stop.store(true);
  if (sh_->stopEvent) SetEvent(sh_->stopEvent);
  std::lock_guard<std::mutex> lock(sh_->hMutex);
  if (sh_->h != INVALID_HANDLE_VALUE) CancelIoEx(sh_->h, nullptr);
}

bool Win32CdcByteStream::shutdown(int timeoutMs) {
  if (shutDown_) return shutdownResult_;
  shutDown_ = true;
  requestStop();
  const int64_t deadline = nowUs() + static_cast<int64_t>(std::max(timeoutMs, 0)) * 1000;
  while (reading_.load() && nowUs() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  bool ok = !reading_.load() && !sh_->writeStuck.load();
  if (ok) {
    HANDLE h = INVALID_HANDLE_VALUE;
    {
      std::lock_guard<std::mutex> lock(sh_->hMutex);
      std::swap(h, sh_->h);
    }
    if (h != INVALID_HANDLE_VALUE) {
      PurgeComm(h, PURGE_RXABORT | PURGE_RXCLEAR | PURGE_TXABORT | PURGE_TXCLEAR);
      CloseHandle(h);
    }
  }
  shutdownResult_ = ok;
  return ok;
}

// ------------------------------------------------ Native ZQWL Transport ----

class NativeZqwlCanTransport final : public CanTransport {
 public:
  NativeZqwlCanTransport(project::CanFdSettings settings, std::unique_ptr<CanByteStream> stream)
      : settings_(std::move(settings)), stream_(std::move(stream)) {
    if (!stream_) stream_ = std::make_unique<Win32CdcByteStream>(settings_.portName);
    status_.channelCount = settings_.channelCount;
    for (uint8_t i = 0; i < 4; ++i) {
      status_.channels[i].index = i;
      if (i < settings_.channels.size()) {
        subConfigs_[i] = settings_.channels[i];
        channelEnabled_[i] = settings_.channels[i].enabled;
        status_.channels[i].open = settings_.channels[i].enabled;
      }
    }
    if (const auto* spec = zqwl::findModelByZlgType(settings_.deviceType)) {
      hwInfo_.model = spec->code;
    }
  }

  ~NativeZqwlCanTransport() override { shutdown(2000); }

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override;
  void start(Sink* sink) override;
  void requestStop() override;
  bool shutdown(int timeoutMs) override;

  CanDeviceHardwareInfo deviceInfo() const override {
    std::lock_guard<std::mutex> lock(stateMu_);
    return hwInfo_;
  }
  CanDeviceStatus latestStatus() const override {
    std::lock_guard<std::mutex> lock(stateMu_);
    return status_;
  }
  CanRepeaterMode repeaterMode() const override {
    std::lock_guard<std::mutex> lock(stateMu_);
    return repeaterMode_;
  }

  std::optional<Error> sendCanFrame(const zqwl::CanFrame& frame) override;
  std::optional<Error> configureSubChannel(uint8_t ch, const project::CanSubChannelConfig& cfg,
                                           bool saveToFlash) override;
  std::optional<Error> setSubChannelEnabled(uint8_t ch, bool enabled, bool saveToFlash) override;
  std::optional<Error> applyFilters(uint8_t ch, bool filterEnabled,
                                    const std::vector<project::CanFilterRule>& rules,
                                    bool saveToFlash) override;
  std::optional<Error> resetDevice() override;
  std::optional<Error> setRepeaterMode(CanRepeaterMode mode) override;

 private:
  bool isStopping(const std::atomic<bool>* cancel = nullptr) const {
    return life_.stop.load() || (cancel && cancel->load());
  }
  std::optional<Error> writeBytes(const uint8_t* data, size_t len);
  std::optional<Error> readDevPageDuringOpen(uint16_t page, int timeoutMs,
                                             const std::atomic<bool>& cancel,
                                             std::array<uint8_t, zqwl::kDevPagePayloadBytes>& out);
  std::optional<Error> writeDevPageDuringOpen(
      uint16_t page, const std::array<uint8_t, zqwl::kDevStructBytes>& serialized, int timeoutMs,
      const std::atomic<bool>& cancel);
  std::optional<Error> commitDevConfigLive(const zqwl::DevConfig& nextDev);
  void drainOpenReplies(int windowMs, const std::atomic<bool>& cancel);
  void readLoop();
  void handleParsedPackets(const std::vector<zqwl::ParsedPacket>& pkts, int64_t monoNow);
  void forwardRepeater(const zqwl::CanFrame& rxFrame, int64_t monoNow);

  project::CanFdSettings settings_;
  std::unique_ptr<CanByteStream> stream_;
  Lifecycle life_;
  SinkGate gate_;
  Done readerDone_;
  std::thread reader_;

  std::mutex txMu_;
  std::mutex cfgOpMu_;
  std::mutex cfgAckMu_;
  std::condition_variable cfgAckCv_;
  bool waitingCfgAck_ = false;
  bool cfgAckReceived_ = false;

  mutable std::mutex stateMu_;
  CanDeviceHardwareInfo hwInfo_;
  CanDeviceStatus status_;
  zqwl::DevConfig devConfig_{};
  std::array<project::CanSubChannelConfig, 4> subConfigs_{};
  std::array<bool, 4> channelEnabled_{};
  bool sawHwOpenFlags_ = false;
  CanRepeaterMode repeaterMode_ = CanRepeaterMode::Disabled;
  zqwl::StreamParser parser_;
  zqwl::BusLoadEstimator busLoad_;

  bool opened_ = false;
  bool shutDown_ = false;
  bool shutdownResult_ = true;
};

namespace {

std::optional<Error> applyFiltersToDevConfig(zqwl::DevConfig& dev, uint8_t ch, bool filterEnabled,
                                             const std::vector<project::CanFilterRule>& rules) {
  if (ch >= 4) return makeError("invalid_field", "CAN 子通道号超出范围");
  if (rules.size() > zqwl::kMaxFiltersPerChannel) {
    return makeError("invalid_field", "每个通道最多支持 14 组硬件滤波器");
  }
  auto& c = dev.channels[ch];
  if (filterEnabled) {
    c.canTypeFilter |= zqwl::kDevCanFilterEnBit;
  } else {
    c.canTypeFilter &= static_cast<uint8_t>(~zqwl::kDevCanFilterEnBit);
  }
  c.filters.fill(zqwl::DevCanFilterSlot{});
  size_t nextGroup = 0;
  for (const auto& rule : rules) {
    if (!rule.enabled) continue;
    if (nextGroup >= zqwl::kMaxFiltersPerChannel) break;
    const uint32_t maxMask = rule.extended ? 0x1FFFFFFFu : 0x7FFu;
    auto& slot = c.filters[nextGroup++];
    slot.enFrameTypeMaskId = zqwl::kDevFilterEnableBit |
                             (rule.extended ? zqwl::kDevFilterExtendedBit : 0u) |
                             (rule.mask & maxMask);
    slot.id = rule.acceptId & maxMask;
  }
  return std::nullopt;
}

std::optional<Error> applySubChannelToDevConfig(zqwl::DevConfig& dev, uint8_t ch,
                                                const project::CanSubChannelConfig& cfg) {
  if (ch >= 4) return makeError("invalid_field", "CAN 子通道号超出范围");
  if (cfg.customBaud && ch == 3) {
    return makeError("invalid_field", "CAN3 仅支持常用波特率码，不支持自定义波特率");
  }
  const auto arbCodeOpt = zqwl::arbBaudToCode(cfg.arbBaud);
  const auto dataCodeOpt = zqwl::dataBaudToCode(cfg.dataBaud);
  if (!cfg.customBaud) {
    if (!arbCodeOpt) return makeError("invalid_field", "仲裁域波特率不在常用波特率列表中");
    if (!dataCodeOpt) return makeError("invalid_field", "数据域波特率不在常用波特率列表中");
  }
  const zqwl::BitTiming arbT{cfg.arbTiming.brp, cfg.arbTiming.tseg1, cfg.arbTiming.tseg2,
                             cfg.arbTiming.sjw};
  const zqwl::BitTiming dataT{cfg.dataTiming.brp, cfg.dataTiming.tseg1, cfg.dataTiming.tseg2,
                              cfg.dataTiming.sjw};
  if (cfg.customBaud && (!zqwl::isValidBitTiming(arbT) || !zqwl::isValidBitTiming(dataT))) {
    return makeError("invalid_field", "自定义波特率位时序参数超出范围");
  }

  auto& c = dev.channels[ch];
  c.canTypeFilter &= static_cast<uint8_t>(
      ~(zqwl::kDevCanTypeFdBit | zqwl::kDevCanNonIsoBit | zqwl::kDevCanFilterEnBit));
  if (cfg.protocol == "canfd") c.canTypeFilter |= zqwl::kDevCanTypeFdBit;
  if (cfg.canfdStandard == "nonIso") c.canTypeFilter |= zqwl::kDevCanNonIsoBit;
  if (cfg.filterEnabled) c.canTypeFilter |= zqwl::kDevCanFilterEnBit;
  c.enableFlag = cfg.enabled ? 1 : 0;

  if (cfg.customBaud) {
    c.baud.selfFlag |= 0x01u;
  } else {
    c.baud.selfFlag &= static_cast<uint8_t>(~0x01u);
  }
  const uint8_t arbCode = arbCodeOpt.value_or(2);
  const uint8_t dataCode = dataCodeOpt.value_or(2);
  c.baud.arbitData = static_cast<uint8_t>((arbCode << 4) | (dataCode & 0x0Fu));
  if (cfg.customBaud) {
    c.baud.arbSjw = static_cast<uint8_t>(arbT.sjw > 0 ? arbT.sjw - 1 : 0);
    c.baud.arbTseg1 = static_cast<uint8_t>(arbT.tseg1 > 0 ? arbT.tseg1 - 1 : 0);
    c.baud.arbTseg2 = static_cast<uint8_t>(arbT.tseg2 > 0 ? arbT.tseg2 - 1 : 0);
    c.baud.arbBrp = arbT.brp;
    c.baud.dataSjw = static_cast<uint8_t>(dataT.sjw > 0 ? dataT.sjw - 1 : 0);
    c.baud.dataTseg1 = static_cast<uint8_t>(dataT.tseg1 > 0 ? dataT.tseg1 - 1 : 0);
    c.baud.dataTseg2 = static_cast<uint8_t>(dataT.tseg2 > 0 ? dataT.tseg2 - 1 : 0);
    c.baud.dataBrp = dataT.brp;
  }

  return applyFiltersToDevConfig(dev, ch, cfg.filterEnabled, cfg.filters);
}

}  // namespace

std::optional<Error> NativeZqwlCanTransport::writeBytes(const uint8_t* data, size_t len) {
  std::lock_guard<std::mutex> lock(txMu_);
  const WriteResult wr = stream_->write(data, len);
  if (wr.error) return wr.error;
  if (wr.bytesWritten < len) return makeError("io_error", "CAN 命令未完整写出");
  return std::nullopt;
}

std::optional<Error> NativeZqwlCanTransport::readDevPageDuringOpen(
    uint16_t page, int timeoutMs, const std::atomic<bool>& cancel,
    std::array<uint8_t, zqwl::kDevPagePayloadBytes>& out) {
  const auto req = zqwl::encodeDevConfigReadReq(page);
  std::vector<uint8_t> buf(1024);
  std::vector<zqwl::ParsedPacket> pkts;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (isStopping(&cancel)) return makeError("cancelled", "已取消");
    if (auto e = writeBytes(req.data(), req.size())) return e;
    const int64_t deadline = nowUs() + static_cast<int64_t>(timeoutMs) * 1000;
    while (nowUs() < deadline) {
      if (isStopping(&cancel)) return makeError("cancelled", "已取消");
      std::optional<Error> rerr;
      const int n = stream_->read(buf.data(), buf.size(), 30, rerr);
      if (n < 0) return rerr ? rerr : makeError("io_error", "读取 CAN 设备响应失败");
      if (n > 0) {
        pkts.clear();
        parser_.feed(buf.data(), static_cast<size_t>(n), pkts);
        for (const auto& p : pkts) {
          if (p.kind == zqwl::ParsedPacket::Kind::DevConfigPage) {
            out = p.devPage.payload;
            return std::nullopt;
          }
        }
      }
    }
  }
  return makeError(
      "handshake_failed",
      "未能从 CAN 设备读取配置（533 字节设备参数握手超时，请确认设备型号为 ZQWL USB-CANFD 且未被其他上位机占用）");
}

std::optional<Error> NativeZqwlCanTransport::writeDevPageDuringOpen(
    uint16_t page, const std::array<uint8_t, zqwl::kDevStructBytes>& serialized, int timeoutMs,
    const std::atomic<bool>& cancel) {
  const auto pkt = zqwl::encodeDevConfigWritePage(page, serialized);
  if (auto e = writeBytes(pkt.data(), pkt.size())) return e;
  const int64_t deadline = nowUs() + static_cast<int64_t>(timeoutMs) * 1000;
  std::vector<uint8_t> buf(512);
  std::vector<zqwl::ParsedPacket> pkts;
  while (nowUs() < deadline) {
    if (isStopping(&cancel)) return makeError("cancelled", "已取消");
    std::optional<Error> rerr;
    const int n = stream_->read(buf.data(), buf.size(), 30, rerr);
    if (n < 0) return rerr ? rerr : makeError("io_error", "读取 CAN 设备配置应答失败");
    if (n > 0) {
      pkts.clear();
      parser_.feed(buf.data(), static_cast<size_t>(n), pkts);
      for (const auto& p : pkts) {
        if (p.kind == zqwl::ParsedPacket::Kind::DevConfigAck) return std::nullopt;
      }
    }
  }
  return makeError("config_timeout", "写入 CAN 设备配置失败：未收到设备应答（请检查设备连接）");
}

std::optional<Error> NativeZqwlCanTransport::commitDevConfigLive(const zqwl::DevConfig& nextDev) {
  std::lock_guard<std::mutex> opLock(cfgOpMu_);
  const std::array<uint8_t, zqwl::kDevStructBytes> serialized = zqwl::serializeDevConfig(nextDev);
  const uint16_t pages = zqwl::devConfigPageCount(settings_.channelCount);
  for (uint16_t page = 0; page < pages; ++page) {
    {
      std::lock_guard<std::mutex> ackLock(cfgAckMu_);
      waitingCfgAck_ = true;
      cfgAckReceived_ = false;
    }
    const auto pkt = zqwl::encodeDevConfigWritePage(page, serialized);
    if (auto e = writeBytes(pkt.data(), pkt.size())) {
      std::lock_guard<std::mutex> ackLock(cfgAckMu_);
      waitingCfgAck_ = false;
      return e;
    }
    std::unique_lock<std::mutex> ackLock(cfgAckMu_);
    const bool ok = cfgAckCv_.wait_for(ackLock, std::chrono::milliseconds(kConfigIoTimeoutMs), [&] {
      return life_.stop.load() || cfgAckReceived_;
    });
    const bool gotAck = cfgAckReceived_;
    waitingCfgAck_ = false;
    ackLock.unlock();

    if (life_.stop.load()) return makeError("stopping", "通道正在关闭");
    if (!ok || !gotAck) {
      return makeError("config_timeout", "更新 CAN 设备配置失败：未收到设备应答");
    }
  }
  return std::nullopt;
}

void NativeZqwlCanTransport::drainOpenReplies(int windowMs, const std::atomic<bool>& cancel) {
  const int64_t deadline = nowUs() + static_cast<int64_t>(windowMs) * 1000;
  std::vector<uint8_t> buf(512);
  std::vector<zqwl::ParsedPacket> pkts;
  while (nowUs() < deadline && !isStopping(&cancel)) {
    std::optional<Error> rerr;
    const int n = stream_->read(buf.data(), buf.size(), 15, rerr);
    if (n <= 0) break;
    pkts.clear();
    parser_.feed(buf.data(), static_cast<size_t>(n), pkts);
  }
}

std::optional<Error> NativeZqwlCanTransport::open(const std::atomic<bool>& cancel,
                                                  Endpoint& endpoint) {
  endpoint = Endpoint{};
  if (isStopping(&cancel)) return makeError("cancelled", "已取消");
  if (opened_ || shutDown_) return makeError("io_error", "CAN 通道已打开或已关闭");
  if (auto e = stream_->open(cancel)) return e;

  // 1. Read full 552-byte DEV configuration structure page-by-page (533B packets, matching V1.0.2).
  const uint16_t pages = zqwl::devConfigPageCount(settings_.channelCount);
  std::array<uint8_t, 1024> rawDevBuf{};
  for (uint16_t page = 0; page < pages; ++page) {
    std::array<uint8_t, zqwl::kDevPagePayloadBytes> payload{};
    if (auto e = readDevPageDuringOpen(page, kConfigIoTimeoutMs, cancel, payload)) {
      stream_->shutdown(500);
      return e;
    }
    std::memcpy(&rawDevBuf[static_cast<size_t>(page) * zqwl::kDevPagePayloadBytes], payload.data(),
                payload.size());
  }

  zqwl::DevConfig dev{};
  if (!zqwl::deserializeDevConfig(rawDevBuf.data(), zqwl::kDevStructBytes, dev)) {
    stream_->shutdown(500);
    return makeError("handshake_failed", "解析 CAN 设备 552 字节配置结构失败");
  }
  parser_.setProtocolVersion(dev.protocolVer);

  // Extract device hardware metadata from DEV header.
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    const std::string model = zqwl::devConfigModelString(dev);
    if (!model.empty()) hwInfo_.model = model;
    hwInfo_.firmwareVersion = zqwl::devConfigSoftVerString(dev);
    hwInfo_.bootVersion = zqwl::devConfigBootVerString(dev);
    hwInfo_.serialNumber = zqwl::devConfigSerialString(dev);
  }

  // 2. Apply user sub-channel parameters & filters onto the read DEV struct,
  // preserving device factory/reserved fields and protocolVer.
  dev.useDllFlag = 0;
  dev.updateFlag = 0;
  dev.canRepeaterDir = 0;
  for (uint8_t ch = 0; ch < 4; ++ch) {
    if (ch < settings_.channelCount && ch < settings_.channels.size()) {
      if (auto e = applySubChannelToDevConfig(dev, ch, settings_.channels[ch])) {
        stream_->shutdown(500);
        return e;
      }
    } else {
      dev.channels[ch].enableFlag = 0;
    }
  }

  // 3. Write modified DEV struct back with Modbus CRC16 and verify 11-byte ACK per page.
  const std::array<uint8_t, zqwl::kDevStructBytes> serialized = zqwl::serializeDevConfig(dev);
  for (uint16_t page = 0; page < pages; ++page) {
    if (auto e = writeDevPageDuringOpen(page, serialized, kConfigIoTimeoutMs, cancel)) {
      stream_->shutdown(500);
      return e;
    }
  }

  drainOpenReplies(30, cancel);
  if (isStopping(&cancel)) {
    stream_->shutdown(500);
    return makeError("cancelled", "已取消");
  }

  {
    std::lock_guard<std::mutex> lock(stateMu_);
    devConfig_ = dev;
    for (uint8_t ch = 0; ch < settings_.channelCount && ch < 4; ++ch) {
      const bool en = settings_.channels[ch].enabled;
      channelEnabled_[ch] = en;
      status_.channels[ch].open = en;
    }
  }

  opened_ = true;
  return std::nullopt;
}

void NativeZqwlCanTransport::start(Sink* sink) {
  if (!opened_ || shutDown_ || reader_.joinable()) return;
  gate_.open(sink);
  try {
    reader_ = std::thread([this] { readLoop(); });
  } catch (...) {
    throw std::runtime_error("cannot start CAN reader thread");
  }
}

void NativeZqwlCanTransport::forwardRepeater(const zqwl::CanFrame& rxFrame, int64_t monoNow) {
  CanRepeaterMode mode = CanRepeaterMode::Disabled;
  uint8_t chCount = 1;
  uint32_t targetArbBaud = 500000;
  uint32_t targetDataBaud = 2000000;
  bool targetOpen = false;
  uint8_t targetCh = 0;
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    mode = repeaterMode_;
    chCount = status_.channelCount;
    if (mode == CanRepeaterMode::Disabled || chCount < 2) return;
    if (rxFrame.channel == 0 &&
        (mode == CanRepeaterMode::Ch0ToCh1 || mode == CanRepeaterMode::Bidirectional)) {
      targetCh = 1;
    } else if (rxFrame.channel == 1 &&
               (mode == CanRepeaterMode::Ch1ToCh0 || mode == CanRepeaterMode::Bidirectional)) {
      targetCh = 0;
    } else {
      return;
    }
    targetOpen = status_.channels[targetCh].open || channelEnabled_[targetCh];
    targetArbBaud = subConfigs_[targetCh].arbBaud;
    targetDataBaud = subConfigs_[targetCh].dataBaud;
  }
  if (!targetOpen) return;

  zqwl::CanFrame fwd = rxFrame;
  fwd.channel = targetCh;
  fwd.txMode = zqwl::TransmitMode::Normal;
  std::vector<uint8_t> wire;
  if (!zqwl::encodeCanFrame(fwd, wire, nullptr)) return;
  zqwl::padUsbCdcTxIfNeeded(wire, chCount);
  if (writeBytes(wire.data(), wire.size())) return;

  {
    std::lock_guard<std::mutex> lock(stateMu_);
    busLoad_.record(targetCh, fwd, true, targetArbBaud, targetDataBaud, monoNow);
  }
  CanFrameEvent txEv;
  txEv.frame = fwd;
  txEv.isTx = true;
  txEv.echoed = false;
  txEv.wallUs = wallUs();
  gate_.call([&](Sink& k) { k.onCanFrame(txEv, monoNow); });
}

void NativeZqwlCanTransport::handleParsedPackets(const std::vector<zqwl::ParsedPacket>& pkts,
                                                 int64_t monoNow) {
  for (const auto& p : pkts) {
    if (p.kind == zqwl::ParsedPacket::Kind::CanFrame) {
      const uint8_t ch = p.frame.channel;
      if (ch < 4) {
        std::lock_guard<std::mutex> lock(stateMu_);
        busLoad_.record(ch, p.frame, false, subConfigs_[ch].arbBaud, subConfigs_[ch].dataBaud,
                        monoNow);
      }
      CanFrameEvent ev;
      ev.frame = p.frame;
      ev.isTx = false;
      ev.echoed = false;
      ev.wallUs = wallUs();
      gate_.call([&](Sink& k) { k.onCanFrame(ev, monoNow); });
      forwardRepeater(p.frame, monoNow);
    } else if (p.kind == zqwl::ParsedPacket::Kind::DevConfigAck) {
      std::lock_guard<std::mutex> ackLock(cfgAckMu_);
      if (waitingCfgAck_) {
        cfgAckReceived_ = true;
        cfgAckCv_.notify_all();
      }
    } else if (p.kind == zqwl::ParsedPacket::Kind::Heartbeat) {
      CanDeviceStatus snapshot;
      {
        std::lock_guard<std::mutex> lock(stateMu_);
        if (p.heartbeat.hasOpenFlags) sawHwOpenFlags_ = true;
        const uint8_t cnt = status_.channelCount;
        for (uint8_t i = 0; i < cnt && i < 4; ++i) {
          const auto& hbCh = p.heartbeat.channels[i];
          auto& st = status_.channels[i];
          st.index = i;
          st.open = sawHwOpenFlags_ ? hbCh.open : channelEnabled_[i];
          st.busState = hbCh.busState;
          st.txErrorCount = hbCh.txErrorCount;
          st.rxErrorCount = hbCh.rxErrorCount;
          const auto bs = busLoad_.query(i, monoNow);
          st.busLoadPct = bs.busLoadPct;
          if (p.heartbeat.isProtocolV11) {
            st.txRateFps = bs.txFps;
            st.rxRateFps = bs.rxFps;
          } else {
            st.txRateFps = hbCh.txRateFps != 0 ? hbCh.txRateFps : bs.txFps;
            st.rxRateFps = hbCh.rxRateFps != 0 ? hbCh.rxRateFps : bs.rxFps;
          }
        }
        snapshot = status_;
      }
      gate_.call([&](Sink& k) { k.onCanStatus(snapshot, monoNow); });
    }
  }
}

void NativeZqwlCanTransport::readLoop() {
  std::array<uint8_t, kReadBufferBytes> buf{};
  std::vector<zqwl::ParsedPacket> pkts;
  int64_t lastStatusTick = nowUs();
  std::optional<Error> fatal;

  while (!life_.stop.load()) {
    std::optional<Error> rerr;
    const int n = stream_->read(buf.data(), buf.size(), 40, rerr);
    const int64_t t = nowUs();
    if (n < 0) {
      if (!life_.stop.load()) fatal = rerr ? rerr : makeError("io_error", "读取 CAN 设备失败");
      break;
    }
    if (n > 0) {
      pkts.clear();
      parser_.feed(buf.data(), static_cast<size_t>(n), pkts);
      if (!pkts.empty()) handleParsedPackets(pkts, t);
    }
    if (t - lastStatusTick >= kStatusTickUs) {
      lastStatusTick = t;
      CanDeviceStatus snapshot;
      {
        std::lock_guard<std::mutex> lock(stateMu_);
        for (uint8_t i = 0; i < status_.channelCount && i < 4; ++i) {
          const auto bs = busLoad_.query(i, t);
          status_.channels[i].busLoadPct = bs.busLoadPct;
          if (status_.channels[i].txRateFps == 0) status_.channels[i].txRateFps = bs.txFps;
          if (status_.channels[i].rxRateFps == 0) status_.channels[i].rxRateFps = bs.rxFps;
        }
        snapshot = status_;
      }
      gate_.call([&](Sink& k) { k.onCanStatus(snapshot, t); });
      gate_.call([&](Sink& k) { k.onTick(t); });
    }
  }

  if (fatal && life_.claimSelfStop()) {
    gate_.call([&](Sink& k) { k.onStopped(false, *fatal, nowUs()); });
  }
  readerDone_.set();
}

std::optional<Error> NativeZqwlCanTransport::sendCanFrame(const zqwl::CanFrame& frame) {
  if (life_.stop.load()) return makeError("stopping", "通道正在关闭，发送已中止");
  if (!opened_ || shutDown_) return makeError("io_error", "CAN 设备未打开");

  uint32_t arbBaud = 500000;
  uint32_t dataBaud = 2000000;
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    if (frame.channel >= status_.channelCount)
      return makeError("invalid_field", "CAN 子通道号超出当前设备通道数");
    if (sawHwOpenFlags_) {
      if (!status_.channels[frame.channel].open) {
        return makeError("invalid_state",
                         "硬件心跳显示 CAN" + std::to_string(frame.channel) + " 未启动，请重新启动该子通道");
      }
    } else if (!channelEnabled_[frame.channel]) {
      return makeError("invalid_state", "CAN" + std::to_string(frame.channel) + " 尚未启动");
    }
    arbBaud = subConfigs_[frame.channel].arbBaud;
    dataBaud = subConfigs_[frame.channel].dataBaud;
  }

  std::vector<uint8_t> wire;
  std::string err;
  if (!zqwl::encodeCanFrame(frame, wire, &err)) return makeError("invalid_field", err);
  zqwl::padUsbCdcTxIfNeeded(wire, settings_.channelCount);
  if (auto e = writeBytes(wire.data(), wire.size())) return e;

  const int64_t t = nowUs();
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    busLoad_.record(frame.channel, frame, true, arbBaud, dataBaud, t);
  }
  return std::nullopt;
}

std::optional<Error> NativeZqwlCanTransport::configureSubChannel(
    uint8_t ch, const project::CanSubChannelConfig& cfg, bool saveToFlash) {
  (void)saveToFlash;
  if (life_.stop.load()) return makeError("stopping", "通道正在关闭");
  if (!opened_ || shutDown_) return makeError("io_error", "CAN 设备未打开");

  zqwl::DevConfig nextDev;
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    if (ch >= status_.channelCount) return makeError("invalid_field", "CAN 子通道号超出范围");
    nextDev = devConfig_;
  }
  if (auto e = applySubChannelToDevConfig(nextDev, ch, cfg)) return e;
  if (auto e = commitDevConfigLive(nextDev)) return e;

  {
    std::lock_guard<std::mutex> lock(stateMu_);
    devConfig_ = nextDev;
    subConfigs_[ch] = cfg;
    channelEnabled_[ch] = cfg.enabled;
    status_.channels[ch].open = cfg.enabled;
  }
  return std::nullopt;
}

std::optional<Error> NativeZqwlCanTransport::setSubChannelEnabled(uint8_t ch, bool enabled,
                                                                  bool saveToFlash) {
  (void)saveToFlash;
  if (life_.stop.load()) return makeError("stopping", "通道正在关闭");
  if (!opened_ || shutDown_) return makeError("io_error", "CAN 设备未打开");

  zqwl::DevConfig nextDev;
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    if (ch >= status_.channelCount) return makeError("invalid_field", "CAN 子通道号超出范围");
    nextDev = devConfig_;
  }
  nextDev.channels[ch].enableFlag = enabled ? 1 : 0;
  if (auto e = commitDevConfigLive(nextDev)) return e;

  {
    std::lock_guard<std::mutex> lock(stateMu_);
    devConfig_ = nextDev;
    channelEnabled_[ch] = enabled;
    subConfigs_[ch].enabled = enabled;
    status_.channels[ch].open = enabled;
  }
  return std::nullopt;
}

std::optional<Error> NativeZqwlCanTransport::applyFilters(
    uint8_t ch, bool filterEnabled, const std::vector<project::CanFilterRule>& rules,
    bool saveToFlash) {
  (void)saveToFlash;
  if (life_.stop.load()) return makeError("stopping", "通道正在关闭");
  if (!opened_ || shutDown_) return makeError("io_error", "CAN 设备未打开");

  zqwl::DevConfig nextDev;
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    if (ch >= status_.channelCount) return makeError("invalid_field", "CAN 子通道号超出范围");
    nextDev = devConfig_;
  }
  if (auto e = applyFiltersToDevConfig(nextDev, ch, filterEnabled, rules)) return e;
  if (auto e = commitDevConfigLive(nextDev)) return e;

  {
    std::lock_guard<std::mutex> lock(stateMu_);
    devConfig_ = nextDev;
    subConfigs_[ch].filterEnabled = filterEnabled;
    subConfigs_[ch].filters = rules;
  }
  return std::nullopt;
}

std::optional<Error> NativeZqwlCanTransport::resetDevice() {
  if (life_.stop.load()) return makeError("stopping", "通道正在关闭");
  if (!opened_ || shutDown_) return makeError("io_error", "CAN 设备未打开");

  zqwl::DevConfig nextDev;
  {
    std::lock_guard<std::mutex> lock(stateMu_);
    nextDev = devConfig_;
  }
  for (uint8_t i = 0; i < 4; ++i) {
    nextDev.channels[i].enableFlag = 0;
  }
  if (auto e = commitDevConfigLive(nextDev)) return e;

  {
    std::lock_guard<std::mutex> lock(stateMu_);
    devConfig_ = nextDev;
    for (uint8_t i = 0; i < 4; ++i) {
      channelEnabled_[i] = false;
      status_.channels[i].open = false;
    }
    busLoad_.clearAll();
  }
  return std::nullopt;
}

std::optional<Error> NativeZqwlCanTransport::setRepeaterMode(CanRepeaterMode mode) {
  std::lock_guard<std::mutex> lock(stateMu_);
  if (status_.channelCount < 2 && mode != CanRepeaterMode::Disabled) {
    return makeError("unsupported", "只有双通道及以上的 CAN 设备支持中继器功能");
  }
  repeaterMode_ = mode;
  return std::nullopt;
}

void NativeZqwlCanTransport::requestStop() {
  life_.requestStop();
  {
    std::lock_guard<std::mutex> ackLock(cfgAckMu_);
    cfgAckCv_.notify_all();
  }
  stream_->requestStop();
}

bool NativeZqwlCanTransport::shutdown(int timeoutMs) {
  if (shutDown_) return shutdownResult_;
  shutDown_ = true;
  if (opened_ && !life_.stop.load()) {
    zqwl::DevConfig offDev;
    {
      std::lock_guard<std::mutex> lock(stateMu_);
      offDev = devConfig_;
    }
    for (uint8_t i = 0; i < 4; ++i) offDev.channels[i].enableFlag = 0;
    const auto serialized = zqwl::serializeDevConfig(offDev);
    const uint16_t pages = zqwl::devConfigPageCount(settings_.channelCount);
    std::lock_guard<std::mutex> lock(txMu_);
    for (uint16_t page = 0; page < pages; ++page) {
      const auto pkt = zqwl::encodeDevConfigWritePage(page, serialized);
      (void)stream_->write(pkt.data(), pkt.size());
    }
  }
  requestStop();
  const int64_t deadline = nowUs() + static_cast<int64_t>(std::max(timeoutMs, 0)) * 1000;
  bool ok = finishThread(reader_, readerDone_, deadline);
  ok = gate_.close(remainingMs(deadline)) && ok;
  ok = stream_->shutdown(static_cast<int>(remainingMs(deadline))) && ok;
  shutdownResult_ = ok;
  return ok;
}

// ------------------------------------------------ SetupAPI CAN Enumerator ----

const GUID kPortsClass = {0x4D36E978, 0xE325, 0x11CE, {0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}};
const GUID kComPortInterface = {0x86E0D1E0, 0x8089, 0x11D0, {0x9C, 0xE4, 0x08, 0x00, 0x3E, 0x30, 0x1F, 0x73}};

std::string readPortName(HKEY key) {
  wchar_t buf[256] = {};
  DWORD type = 0, bytes = sizeof(buf) - sizeof(wchar_t);
  if (RegQueryValueExW(key, L"PortName", nullptr, &type, reinterpret_cast<BYTE*>(buf), &bytes) !=
          ERROR_SUCCESS ||
      type != REG_SZ)
    return {};
  return edt::str::narrow(std::wstring(buf, wcsnlen(buf, bytes / sizeof(wchar_t))));
}

std::string readFriendlyName(HDEVINFO set, SP_DEVINFO_DATA& dev) {
  wchar_t buf[512] = {};
  DWORD type = 0;
  if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_FRIENDLYNAME, &type,
                                         reinterpret_cast<BYTE*>(buf),
                                         sizeof(buf) - sizeof(wchar_t), nullptr) ||
      type != REG_SZ)
    return {};
  return edt::str::narrow(std::wstring(buf, wcsnlen(buf, 511)));
}

bool matchZqwlHardwareId(HDEVINFO set, SP_DEVINFO_DATA& dev, uint16_t& vidOut, uint16_t& pidOut) {
  wchar_t buf[2048] = {};
  DWORD type = 0;
  if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, &type,
                                         reinterpret_cast<BYTE*>(buf),
                                         sizeof(buf) - 2 * sizeof(wchar_t), nullptr))
    return false;
  if (type != REG_MULTI_SZ && type != REG_SZ) return false;
  const wchar_t* p = buf;
  while (*p != L'\0') {
    const std::string s = edt::str::narrow(std::wstring(p));
    uint16_t vid = 0;
    uint16_t pid = 0;
    if (zqwl::parseVidPidFromHardwareId(s, vid, pid) && vid == zqwl::kZqwlVendorId &&
        zqwl::findModelByPid(pid) != nullptr) {
      vidOut = vid;
      pidOut = pid;
      return true;
    }
    if (type == REG_SZ) break;
    p += std::wcslen(p) + 1;
  }
  return false;
}

void enumCanSet(const GUID& guid, DWORD flags, std::map<unsigned, CanDeviceInfo>& out) {
  HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr, flags);
  if (set == INVALID_HANDLE_VALUE) return;
  SP_DEVINFO_DATA dev{};
  dev.cbSize = sizeof(dev);
  for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
    uint16_t vid = 0;
    uint16_t pid = 0;
    if (!matchZqwlHardwareId(set, dev, vid, pid)) continue;
    HKEY key = SetupDiOpenDevRegKey(set, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (key == nullptr || key == static_cast<HKEY>(INVALID_HANDLE_VALUE)) continue;
    const std::string port = readPortName(key);
    RegCloseKey(key);
    const unsigned n = comNumber(port);
    if (n == 0) continue;
    const auto* spec = zqwl::findModelByPid(pid);
    if (!spec) continue;
    CanDeviceInfo& info = out[n];
    info.vid = vid;
    info.pid = pid;
    info.portName = "COM" + std::to_string(n);
    const std::string fn = readFriendlyName(set, dev);
    if (info.friendlyName.empty() || info.friendlyName == info.portName) {
      info.friendlyName = fn.empty() ? info.portName : fn;
    }
    info.modelCode = spec->code;
    info.modelName = spec->displayName;
    info.channelCount = spec->channelCount;
    info.supportsCanFd = spec->supportsCanFd;
    info.zlgDeviceType = spec->zlgDeviceType;
  }
  SetupDiDestroyDeviceInfoList(set);
}

}  // namespace

const char* toString(CanRepeaterMode m) {
  switch (m) {
    case CanRepeaterMode::Disabled: return "disabled";
    case CanRepeaterMode::Ch0ToCh1: return "ch0ToCh1";
    case CanRepeaterMode::Ch1ToCh0: return "ch1ToCh0";
    case CanRepeaterMode::Bidirectional: return "bidirectional";
  }
  return "disabled";
}

std::optional<CanRepeaterMode> canRepeaterModeFromString(std::string_view s) {
  if (s == "disabled") return CanRepeaterMode::Disabled;
  if (s == "ch0ToCh1") return CanRepeaterMode::Ch0ToCh1;
  if (s == "ch1ToCh0") return CanRepeaterMode::Ch1ToCh0;
  if (s == "bidirectional") return CanRepeaterMode::Bidirectional;
  return std::nullopt;
}

std::vector<CanDeviceInfo> enumerateCanDevices() {
  std::vector<CanDeviceInfo> result;
  try {
    std::map<unsigned, CanDeviceInfo> map;
    enumCanSet(kPortsClass, DIGCF_PRESENT, map);
    enumCanSet(kComPortInterface, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE, map);
    std::map<uint32_t, uint32_t> indexByType;
    result.reserve(map.size());
    for (auto& [comNum, item] : map) {
      (void)comNum;
      item.deviceIndex = indexByType[item.zlgDeviceType]++;
      result.push_back(std::move(item));
    }
  } catch (...) {
    result.clear();
  }
  return result;
}

std::unique_ptr<CanTransport> makeNativeZqwlCanTransport(
    const project::CanFdSettings& settings, std::unique_ptr<CanByteStream> customStream) {
  return std::make_unique<NativeZqwlCanTransport>(settings, std::move(customStream));
}

std::unique_ptr<CanTransport> makeCanFdTransport(const project::CanFdSettings& settings) {
  if (settings.driverMode == "zlgcan") return makeZlgCanDllTransport(settings);
  return makeNativeZqwlCanTransport(settings, nullptr);
}

}  // namespace edt::hal
