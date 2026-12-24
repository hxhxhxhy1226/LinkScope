#include "hal/can_transport.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#include "core/clock.h"
#include "core/gzip.h"
#include "core/strings.h"
#include "edt_version.h"
#include "webserver/embedded_assets.h"

namespace edt::hal {
namespace {

using ZlgHandle = uintptr_t;
constexpr ZlgHandle kInvalidZlgHandle = 0;

constexpr UINT kZlgStatusOk = 1;
constexpr UINT kTypeCan = 0;
constexpr UINT kTypeCanFd = 1;
constexpr uint32_t kCanEffFlag = 0x80000000u;
constexpr uint32_t kCanRtrFlag = 0x40000000u;
constexpr uint32_t kCanIdMask = 0x1FFFFFFFu;
constexpr uint8_t kCanFdBrsFlag = 0x01;
constexpr uint8_t kCanFdEsiFlag = 0x02;

#pragma pack(push, 8)
struct ZlgDeviceInfo {
  USHORT hwVersion;
  USHORT fwVersion;
  USHORT drVersion;
  USHORT inVersion;
  USHORT irqNum;
  BYTE canNum;
  UCHAR serialNum[20];
  UCHAR hwType[40];
  USHORT reserved[4];
};

struct ZlgChannelInitConfig {
  UINT canType;
  union {
    struct {
      UINT accCode;
      UINT accMask;
      UINT reserved;
      BYTE filter;
      BYTE timing0;
      BYTE timing1;
      BYTE mode;
    } can;
    struct {
      UINT accCode;
      UINT accMask;
      UINT abitTiming;
      UINT dbitTiming;
      UINT brp;
      BYTE filter;
      BYTE mode;
      USHORT pad;
      UINT reserved;
    } canfd;
    BYTE rawPad[64];
  };
};

struct ZlgCanFrame {
  UINT canId;
  BYTE canDlc;
  BYTE pad;
  BYTE res0;
  BYTE res1;
  BYTE data[8];
};

struct ZlgCanFdFrame {
  UINT canId;
  BYTE len;
  BYTE flags;
  BYTE res0;
  BYTE res1;
  BYTE data[64];
};

struct ZlgTransmitData {
  ZlgCanFrame frame;
  UINT transmitType;
};

struct ZlgReceiveData {
  ZlgCanFrame frame;
  UINT64 timestamp;
};

struct ZlgTransmitFdData {
  ZlgCanFdFrame frame;
  UINT transmitType;
};

struct ZlgReceiveFdData {
  ZlgCanFdFrame frame;
  UINT64 timestamp;
};
#pragma pack(pop)

#pragma pack(push, 1)
struct ZlgChannelErrInfo {
  UINT errorCode;
  BYTE passiveErrData[3];
  BYTE arLostErrData;
};
#pragma pack(pop)

struct ZlgApi {
  HMODULE mod = nullptr;
  ZlgHandle(__stdcall* openDevice)(int, int, int) = nullptr;
  long(__stdcall* closeDevice)(ZlgHandle) = nullptr;
  long(__stdcall* getDeviceInf)(ZlgHandle, ZlgDeviceInfo*) = nullptr;
  ZlgHandle(__stdcall* initCan)(ZlgHandle, UINT, ZlgChannelInitConfig*) = nullptr;
  int(__stdcall* startCan)(ZlgHandle) = nullptr;
  UINT(__stdcall* resetCan)(ZlgHandle) = nullptr;
  UINT(__stdcall* clearBuffer)(ZlgHandle) = nullptr;
  UINT(__stdcall* transmit)(ZlgHandle, ZlgTransmitData*, UINT) = nullptr;
  UINT(__stdcall* transmitFd)(ZlgHandle, ZlgTransmitFdData*, UINT) = nullptr;
  UINT(__stdcall* getReceiveNum)(ZlgHandle, BYTE) = nullptr;
  UINT(__stdcall* receive)(ZlgHandle, ZlgReceiveData*, UINT, int) = nullptr;
  UINT(__stdcall* receiveFd)(ZlgHandle, ZlgReceiveFdData*, UINT, int) = nullptr;
  UINT(__stdcall* setValue)(ZlgHandle, const char*, const char*) = nullptr;
  UINT(__stdcall* readChannelErrInfo)(ZlgHandle, ZlgChannelErrInfo*) = nullptr;

  ~ZlgApi() {
    if (mod) FreeLibrary(mod);
  }
};

template <typename Fn>
bool loadSym(HMODULE mod, const char* name, Fn& out) {
  out = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(mod, name)));
  return out != nullptr;
}

bool fileExistsW(const std::wstring& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring exeDirectoryW() {
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, &buf[0], static_cast<DWORD>(buf.size()));
    if (n == 0) return {};
    if (n < buf.size() - 1) {
      buf.resize(n);
      break;
    }
    if (buf.size() >= 32768) return {};
    buf.resize(buf.size() * 2, L'\0');
  }
  const size_t slash = buf.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return {};
  return buf.substr(0, slash);
}

std::string trimCString(const UCHAR* bytes, size_t maxLen) {
  size_t n = 0;
  while (n < maxLen && bytes[n] != 0) ++n;
  std::string out;
  out.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    if (bytes[i] >= 0x20 && bytes[i] < 0x7F) out.push_back(static_cast<char>(bytes[i]));
  }
  return out;
}

std::string hexSerial(const UCHAR* bytes, size_t len) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string s;
  s.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    s.push_back(kHex[(bytes[i] >> 4) & 0x0F]);
    s.push_back(kHex[bytes[i] & 0x0F]);
  }
  return s;
}

std::string formatHexU32(uint32_t v) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%X", v);
  return buf;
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

class ZlgCanDllTransport final : public CanTransport {
 public:
  explicit ZlgCanDllTransport(project::CanFdSettings settings,
                              std::string searchDirOverride = {})
      : settings_(std::move(settings)),
        searchDirOverride_(std::move(searchDirOverride)) {
    status_.channelCount = settings_.channelCount;
    for (uint8_t i = 0; i < 4; ++i) {
      status_.channels[i].index = i;
      if (i < settings_.channels.size()) subConfigs_[i] = settings_.channels[i];
    }
  }
  ~ZlgCanDllTransport() override { shutdown(2000); }

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override;
  void start(Sink* sink) override;
  void requestStop() override;
  bool shutdown(int timeoutMs) override;

  CanDeviceHardwareInfo deviceInfo() const override {
    std::lock_guard<std::mutex> lock(mu_);
    return hwInfo_;
  }
  CanDeviceStatus latestStatus() const override {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
  }
  CanRepeaterMode repeaterMode() const override {
    std::lock_guard<std::mutex> lock(mu_);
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
  std::optional<Error> initAndStartSubChannel(uint8_t ch, const project::CanSubChannelConfig& cfg);
  std::optional<Error> applyZlgFilters(uint8_t ch, bool filterEnabled,
                                       const std::vector<project::CanFilterRule>& rules);
  void pollLoop();
  void emitFrame(const zqwl::CanFrame& f, bool isTx, uint64_t tsUs, int64_t monoNow);
  void forwardRepeater(const zqwl::CanFrame& rxFrame, int64_t monoNow);

  project::CanFdSettings settings_;
  std::string searchDirOverride_;
  std::unique_ptr<ZlgApi> api_;
  ZlgHandle devHandle_ = kInvalidZlgHandle;
  std::array<ZlgHandle, 4> chHandles_{};

  mutable std::mutex mu_;
  std::mutex dllTxMu_;
  std::mutex sinkMu_;
  Sink* sink_ = nullptr;
  CanDeviceHardwareInfo hwInfo_;
  CanDeviceStatus status_;
  std::array<project::CanSubChannelConfig, 4> subConfigs_{};
  CanRepeaterMode repeaterMode_ = CanRepeaterMode::Disabled;
  zqwl::BusLoadEstimator busLoad_;

  std::atomic<bool> stop_{false};
  std::thread poller_;
  Done pollerDone_;
  bool opened_ = false;
  bool shutDown_ = false;
  bool shutdownResult_ = true;
};

std::optional<Error> ZlgCanDllTransport::applyZlgFilters(
    uint8_t ch, bool filterEnabled, const std::vector<project::CanFilterRule>& rules) {
  const std::string pClear = std::to_string(ch) + "/filter_clear";
  api_->setValue(devHandle_, pClear.c_str(), "0");
  if (!filterEnabled || rules.empty()) return std::nullopt;

  for (const auto& rule : rules) {
    if (!rule.enabled) continue;
    // zlgcan.dll supports start/end ID range filtering. When mask allows exact or trailing wildcard,
    // convert to [start, end]; otherwise fall back to start = acceptId & mask, end = acceptId | (~mask).
    const uint32_t maxId = rule.extended ? 0x1FFFFFFFu : 0x7FFu;
    const uint32_t maskedBase = rule.acceptId & rule.mask & maxId;
    const uint32_t startId = maskedBase;
    const uint32_t endId = maskedBase | (~rule.mask & maxId);
    const std::string pMode = std::to_string(ch) + "/filter_mode";
    const std::string pStart = std::to_string(ch) + "/filter_start";
    const std::string pEnd = std::to_string(ch) + "/filter_end";
    api_->setValue(devHandle_, pMode.c_str(), rule.extended ? "1" : "0");
    api_->setValue(devHandle_, pStart.c_str(), formatHexU32(startId).c_str());
    api_->setValue(devHandle_, pEnd.c_str(), formatHexU32(endId).c_str());
  }
  const std::string pAck = std::to_string(ch) + "/filter_ack";
  api_->setValue(devHandle_, pAck.c_str(), "0");
  return std::nullopt;
}

std::optional<Error> ZlgCanDllTransport::initAndStartSubChannel(
    uint8_t ch, const project::CanSubChannelConfig& cfg) {
  const std::string prefix = std::to_string(ch) + "/";
  api_->setValue(devHandle_, (prefix + "canfd_standard").c_str(),
                 cfg.canfdStandard == "nonIso" ? "1" : "0");
  if (cfg.customBaud) {
    std::string custom = cfg.customBaudString;
    if (custom.empty()) {
      const zqwl::BitTiming arb{cfg.arbTiming.brp, cfg.arbTiming.tseg1, cfg.arbTiming.tseg2,
                                cfg.arbTiming.sjw};
      const zqwl::BitTiming data{cfg.dataTiming.brp, cfg.dataTiming.tseg1, cfg.dataTiming.tseg2,
                                 cfg.dataTiming.sjw};
      custom = zqwl::formatZlgCustomBaudString(arb, data);
    }
    if (api_->setValue(devHandle_, (prefix + "baud_rate_custom").c_str(), custom.c_str()) !=
        kZlgStatusOk) {
      return Error{"unsupported_settings", "zlgcan.dll 设置自定义波特率失败"};
    }
  } else {
    if (api_->setValue(devHandle_, (prefix + "canfd_abit_baud_rate").c_str(),
                       std::to_string(cfg.arbBaud).c_str()) != kZlgStatusOk) {
      return Error{"unsupported_settings", "zlgcan.dll 设置仲裁域波特率失败"};
    }
    if (cfg.protocol == "canfd") {
      api_->setValue(devHandle_, (prefix + "canfd_dbit_baud_rate").c_str(),
                     std::to_string(cfg.dataBaud).c_str());
    }
  }

  // Vendor DLL manual V1.04 §4 lists initenal_resistance before ZCAN_InitCAN, while some examples
  // also set it afterward; applying both keeps termination resistor behavior consistent.
  api_->setValue(devHandle_, (prefix + "initenal_resistance").c_str(),
                 cfg.resistanceEnabled ? "1" : "0");

  ZlgChannelInitConfig initCfg{};
  initCfg.canType = cfg.protocol == "canfd" ? kTypeCanFd : kTypeCan;
  if (initCfg.canType == kTypeCanFd) {
    initCfg.canfd.accMask = 0xFFFFFFFFu;
    initCfg.canfd.mode = cfg.workMode == "listenOnly" ? 1 : 0;
  } else {
    initCfg.can.accMask = 0xFFFFFFFFu;
    initCfg.can.mode = cfg.workMode == "listenOnly" ? 1 : 0;
  }
  const ZlgHandle chHandle = api_->initCan(devHandle_, ch, &initCfg);
  if (chHandle == kInvalidZlgHandle) {
    return Error{"io_error", "zlgcan.dll 初始化 CAN" + std::to_string(ch) + " 失败"};
  }
  api_->setValue(devHandle_, (prefix + "initenal_resistance").c_str(),
                 cfg.resistanceEnabled ? "1" : "0");
  if (auto fe = applyZlgFilters(ch, cfg.filterEnabled, cfg.filters)) {
    return fe;
  }
  if (cfg.enabled) {
    if (api_->startCan(chHandle) != static_cast<int>(kZlgStatusOk)) {
      return Error{"io_error", "zlgcan.dll 启动 CAN" + std::to_string(ch) + " 失败"};
    }
  }
  chHandles_[ch] = chHandle;
  std::lock_guard<std::mutex> lock(mu_);
  status_.channels[ch].open = cfg.enabled;
  subConfigs_[ch] = cfg;
  return std::nullopt;
}

std::optional<Error> ZlgCanDllTransport::open(const std::atomic<bool>& cancel, Endpoint& endpoint) {
  endpoint = Endpoint{};
  if (cancel.load() || stop_.load()) return Error{"cancelled", "已取消"};
  if (opened_ || shutDown_) return Error{"io_error", "CAN 设备已打开或已关闭"};

  const ZlgDllStatus dll = probeZlgCanDll(searchDirOverride_);
  if (!dll.available) {
    return Error{"zlg_dll_not_found", "未找到 64 位 zlgcan.dll"};
  }

  auto api = std::make_unique<ZlgApi>();
  const std::wstring wpath = edt::str::widen(dll.path);
  api->mod = LoadLibraryExW(wpath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!api->mod) {
    const DWORD err = GetLastError();
    std::string hint;
    if (err == ERROR_MOD_NOT_FOUND) {
      hint = "（zlgcan.dll 依赖 Microsoft Visual C++ 2015-2022 x64 运行库，请先安装 VC++ x64 运行库，或改用免 DLL 的「原生 USB-CDC 协议」模式）";
    } else if (err == ERROR_BAD_EXE_FORMAT) {
      hint = "（DLL 架构不匹配，请确认使用 64 位 x64 版本 zlgcan.dll）";
    }
    return Error{"zlg_dll_load_failed",
                 "加载 zlgcan.dll 失败：" + edt::str::systemMessage(err) + hint};
  }
  const bool okSyms = loadSym(api->mod, "ZCAN_OpenDevice", api->openDevice) &&
                      loadSym(api->mod, "ZCAN_CloseDevice", api->closeDevice) &&
                      loadSym(api->mod, "ZCAN_GetDeviceInf", api->getDeviceInf) &&
                      loadSym(api->mod, "ZCAN_InitCAN", api->initCan) &&
                      loadSym(api->mod, "ZCAN_StartCAN", api->startCan) &&
                      loadSym(api->mod, "ZCAN_ResetCAN", api->resetCan) &&
                      loadSym(api->mod, "ZCAN_ClearBuffer", api->clearBuffer) &&
                      loadSym(api->mod, "ZCAN_Transmit", api->transmit) &&
                      loadSym(api->mod, "ZCAN_TransmitFD", api->transmitFd) &&
                      loadSym(api->mod, "ZCAN_GetReceiveNum", api->getReceiveNum) &&
                      loadSym(api->mod, "ZCAN_Receive", api->receive) &&
                      loadSym(api->mod, "ZCAN_ReceiveFD", api->receiveFd) &&
                      loadSym(api->mod, "ZCAN_SetValue", api->setValue) &&
                      loadSym(api->mod, "ZCAN_ReadChannelErrInfo", api->readChannelErrInfo);
  if (!okSyms) {
    return Error{"zlg_dll_load_failed", "zlgcan.dll 缺少必要的导出函数，请使用厂家 64 位 zlgcan.dll"};
  }

  devHandle_ = api->openDevice(static_cast<int>(settings_.deviceType),
                               static_cast<int>(settings_.deviceIndex), 0);
  if (devHandle_ == kInvalidZlgHandle) {
    return Error{"port_busy", "ZCAN_OpenDevice 打开设备失败（请确认设备已连接且未被其他上位机占用）"};
  }
  api_ = std::move(api);

  ZlgDeviceInfo devInfo{};
  if (api_->getDeviceInf(devHandle_, &devInfo) == static_cast<long>(kZlgStatusOk)) {
    std::lock_guard<std::mutex> lock(mu_);
    // ZQWL DLL manual V1.04 §3.3 packs ASCII model/fw/boot inside str_hw_Type[0..19].
    const std::string fwSlice = trimCString(devInfo.hwType + 12, 4);
    const std::string bootSlice = trimCString(devInfo.hwType + 16, 4);
    if (!fwSlice.empty() || !bootSlice.empty()) {
      hwInfo_.model = trimCString(devInfo.hwType, 12);
      hwInfo_.firmwareVersion = fwSlice;
      hwInfo_.bootVersion = bootSlice;
    } else {
      hwInfo_.model = trimCString(devInfo.hwType, sizeof(devInfo.hwType));
    }
    if (hwInfo_.firmwareVersion.empty() && devInfo.fwVersion != 0) {
      char ver[16];
      std::snprintf(ver, sizeof(ver), "V%u.%02u", devInfo.fwVersion >> 8, devInfo.fwVersion & 0xFF);
      hwInfo_.firmwareVersion = ver;
    }
    hwInfo_.serialNumber = hexSerial(devInfo.serialNum, 8);
  }

  for (uint8_t ch = 0; ch < settings_.channelCount && ch < 4; ++ch) {
    if (cancel.load() || stop_.load()) {
      api_->closeDevice(devHandle_);
      devHandle_ = kInvalidZlgHandle;
      api_.reset();
      return Error{"cancelled", "已取消"};
    }
    if (auto e = initAndStartSubChannel(ch, settings_.channels[ch])) {
      api_->closeDevice(devHandle_);
      devHandle_ = kInvalidZlgHandle;
      api_.reset();
      return e;
    }
  }
  opened_ = true;
  return std::nullopt;
}

void ZlgCanDllTransport::start(Sink* sink) {
  if (!opened_ || shutDown_ || poller_.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(sinkMu_);
    sink_ = sink;
  }
  poller_ = std::thread([this] { pollLoop(); });
}

void ZlgCanDllTransport::emitFrame(const zqwl::CanFrame& f, bool isTx, uint64_t tsUs,
                                   int64_t monoNow) {
  CanFrameEvent ev;
  ev.frame = f;
  ev.isTx = isTx;
  ev.echoed = false;
  ev.wallUs = edt::clock::wallUs();
  ev.deviceTimestampUs = tsUs;
  std::lock_guard<std::mutex> lock(sinkMu_);
  if (sink_) sink_->onCanFrame(ev, monoNow);
}

void ZlgCanDllTransport::forwardRepeater(const zqwl::CanFrame& rxFrame, int64_t monoNow) {
  uint8_t targetCh = 0;
  bool shouldForward = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (repeaterMode_ == CanRepeaterMode::Disabled || status_.channelCount < 2) return;
    if (rxFrame.channel == 0 &&
        (repeaterMode_ == CanRepeaterMode::Ch0ToCh1 || repeaterMode_ == CanRepeaterMode::Bidirectional)) {
      targetCh = 1;
      shouldForward = status_.channels[1].open;
    } else if (rxFrame.channel == 1 &&
               (repeaterMode_ == CanRepeaterMode::Ch1ToCh0 || repeaterMode_ == CanRepeaterMode::Bidirectional)) {
      targetCh = 0;
      shouldForward = status_.channels[0].open;
    }
  }
  if (!shouldForward) return;
  zqwl::CanFrame fwd = rxFrame;
  fwd.channel = targetCh;
  fwd.txMode = zqwl::TransmitMode::Normal;
  if (!sendCanFrame(fwd)) {
    emitFrame(fwd, true, 0, monoNow);
  }
}

void ZlgCanDllTransport::pollLoop() {
  std::array<ZlgReceiveData, 64> canBuf{};
  std::array<ZlgReceiveFdData, 64> fdBuf{};
  int64_t lastStatusUs = edt::clock::monotonicUs();

  while (!stop_.load()) {
    bool any = false;
    const int64_t t = edt::clock::monotonicUs();
    for (uint8_t ch = 0; ch < settings_.channelCount && ch < 4; ++ch) {
      const ZlgHandle h = chHandles_[ch];
      if (h == kInvalidZlgHandle) continue;

      const UINT canCount = api_->getReceiveNum(h, kTypeCan);
      if (canCount > 0) {
        const UINT got = api_->receive(h, canBuf.data(),
                                       std::min<UINT>(canCount, static_cast<UINT>(canBuf.size())), 0);
        for (UINT i = 0; i < got; ++i) {
          any = true;
          zqwl::CanFrame f;
          f.channel = ch;
          f.id = canBuf[i].frame.canId & kCanIdMask;
          f.format = (canBuf[i].frame.canId & kCanEffFlag) != 0 ? zqwl::FrameFormat::Extended
                                                                : zqwl::FrameFormat::Standard;
          f.type = (canBuf[i].frame.canId & kCanRtrFlag) != 0 ? zqwl::FrameType::Remote
                                                              : zqwl::FrameType::Data;
          f.protocol = zqwl::Protocol::Can;
          f.dlc = std::min<uint8_t>(canBuf[i].frame.canDlc, 8);
          if (f.type == zqwl::FrameType::Data && f.dlc > 0) {
            std::memcpy(f.data.data(), canBuf[i].frame.data, f.dlc);
          }
          {
            std::lock_guard<std::mutex> lock(mu_);
            busLoad_.record(ch, f, false, subConfigs_[ch].arbBaud, subConfigs_[ch].dataBaud, t);
          }
          emitFrame(f, false, canBuf[i].timestamp, t);
          forwardRepeater(f, t);
        }
      }

      const UINT fdCount = api_->getReceiveNum(h, kTypeCanFd);
      if (fdCount > 0) {
        const UINT got = api_->receiveFd(h, fdBuf.data(),
                                         std::min<UINT>(fdCount, static_cast<UINT>(fdBuf.size())), 0);
        for (UINT i = 0; i < got; ++i) {
          any = true;
          zqwl::CanFrame f;
          f.channel = ch;
          f.id = fdBuf[i].frame.canId & kCanIdMask;
          f.format = (fdBuf[i].frame.canId & kCanEffFlag) != 0 ? zqwl::FrameFormat::Extended
                                                               : zqwl::FrameFormat::Standard;
          f.type = (fdBuf[i].frame.canId & kCanRtrFlag) != 0 ? zqwl::FrameType::Remote
                                                             : zqwl::FrameType::Data;
          f.protocol = zqwl::Protocol::CanFd;
          f.brs = (fdBuf[i].frame.flags & kCanFdBrsFlag) != 0;
          f.esi = (fdBuf[i].frame.flags & kCanFdEsiFlag) != 0;
          f.dlc = std::min<uint8_t>(fdBuf[i].frame.len, 64);
          if (f.type == zqwl::FrameType::Data && f.dlc > 0) {
            std::memcpy(f.data.data(), fdBuf[i].frame.data, f.dlc);
          }
          {
            std::lock_guard<std::mutex> lock(mu_);
            busLoad_.record(ch, f, false, subConfigs_[ch].arbBaud, subConfigs_[ch].dataBaud, t);
          }
          emitFrame(f, false, fdBuf[i].timestamp, t);
          forwardRepeater(f, t);
        }
      }
    }

    if (t - lastStatusUs >= 1'000'000) {
      lastStatusUs = t;
      CanDeviceStatus snapshot;
      {
        std::lock_guard<std::mutex> lock(mu_);
        for (uint8_t ch = 0; ch < status_.channelCount && ch < 4; ++ch) {
          const auto bs = busLoad_.query(ch, t);
          status_.channels[ch].busLoadPct = bs.busLoadPct;
          status_.channels[ch].txRateFps = bs.txFps;
          status_.channels[ch].rxRateFps = bs.rxFps;
          if (chHandles_[ch] != kInvalidZlgHandle) {
            ZlgChannelErrInfo errInfo{};
            if (api_->readChannelErrInfo(chHandles_[ch], &errInfo) == kZlgStatusOk) {
              if ((errInfo.errorCode & 0x20u) != 0)
                status_.channels[ch].busState = zqwl::BusState::BusOff;
              else if ((errInfo.errorCode & 0x04u) != 0)
                status_.channels[ch].busState = zqwl::BusState::Passive;
              else if ((errInfo.errorCode & 0x02u) != 0)
                status_.channels[ch].busState = zqwl::BusState::Warning;
              else
                status_.channels[ch].busState = zqwl::BusState::Normal;
            }
          }
        }
        snapshot = status_;
      }
      std::lock_guard<std::mutex> lock(sinkMu_);
      if (sink_) {
        sink_->onCanStatus(snapshot, t);
        sink_->onTick(t);
      }
    }

    if (!any) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  pollerDone_.set();
}

std::optional<Error> ZlgCanDllTransport::sendCanFrame(const zqwl::CanFrame& frame) {
  if (stop_.load()) return Error{"stopping", "通道正在关闭，发送已中止"};
  if (!opened_ || shutDown_) return Error{"io_error", "CAN 设备未打开"};
  if (frame.channel >= settings_.channelCount || frame.channel >= 4)
    return Error{"invalid_field", "CAN 子通道号超出当前设备通道数"};
  const ZlgHandle h = chHandles_[frame.channel];
  if (h == kInvalidZlgHandle) return Error{"invalid_state", "CAN 子通道未初始化"};

  const uint32_t rawId = (frame.id & kCanIdMask) |
                         (frame.format == zqwl::FrameFormat::Extended ? kCanEffFlag : 0u) |
                         (frame.type == zqwl::FrameType::Remote ? kCanRtrFlag : 0u);
  UINT sent = 0;
  {
    std::lock_guard<std::mutex> lock(dllTxMu_);
    if (frame.protocol == zqwl::Protocol::CanFd) {
      ZlgTransmitFdData tx{};
      tx.transmitType = static_cast<UINT>(frame.txMode);
      tx.frame.canId = rawId;
      tx.frame.len = frame.dlc;
      tx.frame.flags = frame.brs ? kCanFdBrsFlag : 0;
      if (frame.dlc > 0) std::memcpy(tx.frame.data, frame.data.data(), frame.dlc);
      sent = api_->transmitFd(h, &tx, 1);
    } else {
      ZlgTransmitData tx{};
      tx.transmitType = static_cast<UINT>(frame.txMode);
      tx.frame.canId = rawId;
      tx.frame.canDlc = std::min<uint8_t>(frame.dlc, 8);
      if (frame.type == zqwl::FrameType::Data && tx.frame.canDlc > 0) {
        std::memcpy(tx.frame.data, frame.data.data(), tx.frame.canDlc);
      }
      sent = api_->transmit(h, &tx, 1);
    }
  }
  if (sent != 1) return Error{"io_error", "zlgcan.dll 发送 CAN 帧失败"};

  std::lock_guard<std::mutex> lock(mu_);
  busLoad_.record(frame.channel, frame, true, subConfigs_[frame.channel].arbBaud,
                  subConfigs_[frame.channel].dataBaud, edt::clock::monotonicUs());
  return std::nullopt;
}

std::optional<Error> ZlgCanDllTransport::configureSubChannel(
    uint8_t ch, const project::CanSubChannelConfig& cfg, bool) {
  if (stop_.load()) return Error{"stopping", "通道正在关闭"};
  if (!opened_ || shutDown_) return Error{"io_error", "CAN 设备未打开"};
  if (ch >= settings_.channelCount) return Error{"invalid_field", "CAN 子通道号超出范围"};
  if (chHandles_[ch] != kInvalidZlgHandle) api_->resetCan(chHandles_[ch]);
  return initAndStartSubChannel(ch, cfg);
}

std::optional<Error> ZlgCanDllTransport::setSubChannelEnabled(uint8_t ch, bool enabled, bool) {
  if (stop_.load()) return Error{"stopping", "通道正在关闭"};
  if (!opened_ || shutDown_) return Error{"io_error", "CAN 设备未打开"};
  if (ch >= settings_.channelCount || chHandles_[ch] == kInvalidZlgHandle)
    return Error{"invalid_field", "CAN 子通道号超出范围"};
  if (enabled) {
    if (api_->startCan(chHandles_[ch]) != static_cast<int>(kZlgStatusOk))
      return Error{"io_error", "zlgcan.dll 启动子通道失败"};
  } else {
    if (api_->resetCan(chHandles_[ch]) != kZlgStatusOk)
      return Error{"io_error", "zlgcan.dll 停止子通道失败"};
  }
  std::lock_guard<std::mutex> lock(mu_);
  status_.channels[ch].open = enabled;
  subConfigs_[ch].enabled = enabled;
  return std::nullopt;
}

std::optional<Error> ZlgCanDllTransport::applyFilters(
    uint8_t ch, bool filterEnabled, const std::vector<project::CanFilterRule>& rules, bool) {
  if (stop_.load()) return Error{"stopping", "通道正在关闭"};
  if (!opened_ || shutDown_) return Error{"io_error", "CAN 设备未打开"};
  if (ch >= settings_.channelCount) return Error{"invalid_field", "CAN 子通道号超出范围"};
  if (auto e = applyZlgFilters(ch, filterEnabled, rules)) return e;
  std::lock_guard<std::mutex> lock(mu_);
  subConfigs_[ch].filterEnabled = filterEnabled;
  subConfigs_[ch].filters = rules;
  return std::nullopt;
}

std::optional<Error> ZlgCanDllTransport::resetDevice() {
  if (stop_.load()) return Error{"stopping", "通道正在关闭"};
  if (!opened_ || shutDown_) return Error{"io_error", "CAN 设备未打开"};
  for (uint8_t ch = 0; ch < settings_.channelCount && ch < 4; ++ch) {
    if (chHandles_[ch] != kInvalidZlgHandle) api_->resetCan(chHandles_[ch]);
  }
  std::lock_guard<std::mutex> lock(mu_);
  for (uint8_t ch = 0; ch < 4; ++ch) status_.channels[ch].open = false;
  busLoad_.clearAll();
  return std::nullopt;
}

std::optional<Error> ZlgCanDllTransport::setRepeaterMode(CanRepeaterMode mode) {
  std::lock_guard<std::mutex> lock(mu_);
  if (settings_.channelCount < 2 && mode != CanRepeaterMode::Disabled) {
    return Error{"unsupported", "只有双通道及以上的 CAN 设备支持中继器功能"};
  }
  repeaterMode_ = mode;
  return std::nullopt;
}

void ZlgCanDllTransport::requestStop() { stop_.store(true); }

bool ZlgCanDllTransport::shutdown(int timeoutMs) {
  if (shutDown_) return shutdownResult_;
  shutDown_ = true;
  stop_.store(true);
  if (poller_.joinable()) {
    if (pollerDone_.waitFor(std::max(timeoutMs, 100))) {
      poller_.join();
    } else {
      poller_.detach();
      shutdownResult_ = false;
      return false;
    }
  }
  {
    std::lock_guard<std::mutex> lock(sinkMu_);
    sink_ = nullptr;
  }
  if (api_ && devHandle_ != kInvalidZlgHandle) {
    for (uint8_t ch = 0; ch < 4; ++ch) {
      if (chHandles_[ch] != kInvalidZlgHandle) {
        api_->resetCan(chHandles_[ch]);
        chHandles_[ch] = kInvalidZlgHandle;
      }
    }
    api_->closeDevice(devHandle_);
    devHandle_ = kInvalidZlgHandle;
  }
  api_.reset();
  shutdownResult_ = true;
  return true;
}

bool verifyFileCrcAndSizeW(const std::wstring& path, size_t expectedSize, uint32_t expectedCrc) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER sz{};
  bool ok = false;
  if (GetFileSizeEx(h, &sz) && sz.QuadPart == static_cast<LONGLONG>(expectedSize)) {
    std::vector<uint8_t> buf(expectedSize);
    size_t total = 0;
    bool readOk = true;
    while (readOk && total < expectedSize) {
      DWORD got = 0;
      readOk = ReadFile(h, buf.data() + total, static_cast<DWORD>(expectedSize - total), &got,
                        nullptr) &&
               got > 0;
      total += got;
    }
    if (readOk && edt::gzip::crc32(buf.data(), buf.size()) == expectedCrc) ok = true;
  }
  CloseHandle(h);
  return ok;
}

std::wstring ensureEmbeddedZlgDllExtracted() {
  const assets::EmbeddedAsset* asset = assets::embeddedZlgCanDll();
  if (!asset || !asset->gzData || asset->rawSize == 0) return {};

  static std::mutex extractMu;
  std::lock_guard<std::mutex> lock(extractMu);

  std::wstring base;
  PWSTR knownPath = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &knownPath)) &&
      knownPath != nullptr) {
    base.assign(knownPath);
    CoTaskMemFree(knownPath);
  } else {
    if (knownPath != nullptr) CoTaskMemFree(knownPath);
    wchar_t buf[MAX_PATH * 4]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
      base.assign(buf, n);
    } else {
      n = GetTempPathW(static_cast<DWORD>(std::size(buf)), buf);
      if (n > 0 && n < std::size(buf)) base.assign(buf, n);
    }
  }
  if (base.empty()) return {};
  while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();

  const std::wstring dir1 = base + L"\\LinkScope";
  const std::wstring dir2 = dir1 + L"\\runtime";
  const std::wstring dir3 = dir2 + L"\\v" + edt::str::widen(EDT_VERSION_STRING);
  CreateDirectoryW(dir1.c_str(), nullptr);
  CreateDirectoryW(dir2.c_str(), nullptr);
  CreateDirectoryW(dir3.c_str(), nullptr);

  const std::wstring dst = dir3 + L"\\zlgcan.dll";
  if (verifyFileCrcAndSizeW(dst, asset->rawSize, asset->crc32)) return dst;

  auto raw = edt::gzip::decompress(asset->gzData, asset->gzSize, asset->rawSize + 64);
  if (!raw || raw->size() != asset->rawSize ||
      edt::gzip::crc32(raw->data(), raw->size()) != asset->crc32) {
    return {};
  }
  const std::wstring tmp =
      dst + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return verifyFileCrcAndSizeW(dst, asset->rawSize, asset->crc32) ? dst : std::wstring{};
  }
  size_t writtenTotal = 0;
  bool writeOk = true;
  while (writeOk && writtenTotal < raw->size()) {
    DWORD written = 0;
    writeOk = WriteFile(h, raw->data() + writtenTotal,
                        static_cast<DWORD>(raw->size() - writtenTotal), &written, nullptr) &&
              written > 0;
    writtenTotal += written;
  }
  CloseHandle(h);
  if (writeOk) {
    if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      return dst;
    }
  }
  DeleteFileW(tmp.c_str());
  // Another process may already hold dst open with identical content.
  return verifyFileCrcAndSizeW(dst, asset->rawSize, asset->crc32) ? dst : std::wstring{};
}

}  // namespace

ZlgDllStatus probeZlgCanDll(std::string_view searchDirOverride) {
  const std::wstring dir = searchDirOverride.empty()
                               ? exeDirectoryW()
                               : edt::str::widen(std::string(searchDirOverride));
  if (dir.empty()) {
    return ZlgDllStatus{false, "", "无法定位程序目录，不能搜索 zlgcan.dll"};
  }
  const std::wstring driversCandidate = dir + L"\\drivers\\zlgcan.dll";
  if (fileExistsW(driversCandidate)) {
    return ZlgDllStatus{true, edt::str::narrow(driversCandidate), "已发现 64 位 zlgcan.dll"};
  }
  const std::wstring rootCandidate = dir + L"\\zlgcan.dll";
  if (fileExistsW(rootCandidate)) {
    return ZlgDllStatus{true, edt::str::narrow(rootCandidate), "已发现 64 位 zlgcan.dll"};
  }
  if (searchDirOverride.empty()) {
    const std::wstring extracted = ensureEmbeddedZlgDllExtracted();
    if (!extracted.empty()) {
      return ZlgDllStatus{true, edt::str::narrow(extracted),
                          "已就绪内置 64 位 zlgcan.dll"};
    }
  }
  return ZlgDllStatus{false, "",
                      "未在程序目录或 drivers\\zlgcan.dll 下找到 64 位 zlgcan.dll（原生串口协议模式无需该文件）"};
}

std::unique_ptr<CanTransport> makeZlgCanDllTransport(const project::CanFdSettings& settings,
                                                     std::string searchDirOverride) {
  return std::make_unique<ZlgCanDllTransport>(settings, std::move(searchDirOverride));
}

}  // namespace edt::hal
