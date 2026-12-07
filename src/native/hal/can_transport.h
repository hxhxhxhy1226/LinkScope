#pragma once
// CAN / CANFD hardware abstraction layer (native ZQWL USB-CDC protocol and
// optional dynamic 64-bit zlgcan.dll backend).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "hal/transport.h"
#include "project/project.h"
#include "protocol/zqwl_canfd.h"

namespace edt::hal {

struct CanDeviceInfo {
  uint16_t vid = 0;
  uint16_t pid = 0;
  std::string portName;
  std::string friendlyName;
  std::string modelCode;
  std::string modelName;
  uint8_t channelCount = 1;
  bool supportsCanFd = true;
  uint32_t zlgDeviceType = 42;
  uint32_t deviceIndex = 0;
};

struct ZlgDllStatus {
  bool available = false;
  std::string path;
  std::string message;
};

struct CanDeviceHardwareInfo {
  std::string model;
  std::string firmwareVersion;
  std::string bootVersion;
  std::string serialNumber;
};

struct CanSubChannelStatus {
  uint8_t index = 0;
  bool open = false;
  zqwl::BusState busState = zqwl::BusState::Normal;
  uint16_t txRateFps = 0;
  uint16_t rxRateFps = 0;
  uint8_t txErrorCount = 0;
  uint8_t rxErrorCount = 0;
  double busLoadPct = 0.0;
};

struct CanDeviceStatus {
  uint8_t channelCount = 1;
  std::array<CanSubChannelStatus, 4> channels{};
};

struct CanFrameEvent {
  zqwl::CanFrame frame{};
  bool isTx = false;
  bool echoed = false;
  int64_t wallUs = 0;
  uint64_t deviceTimestampUs = 0;
};

enum class CanRepeaterMode : uint8_t {
  Disabled = 0,
  Ch0ToCh1 = 1,
  Ch1ToCh0 = 2,
  Bidirectional = 3,
};

const char* toString(CanRepeaterMode m);
std::optional<CanRepeaterMode> canRepeaterModeFromString(std::string_view s);

// Narrow byte-stream interface backing NativeZqwlCanTransport (Win32 OVERLAPPED COM
// in production, in-memory ZQWL simulator in tests).
class CanByteStream {
 public:
  virtual ~CanByteStream() = default;
  virtual std::optional<Error> open(const std::atomic<bool>& cancel) = 0;
  // Returns bytes read (>= 0), or -1 on fatal error / stop requested.
  virtual int read(uint8_t* buf, size_t maxLen, int timeoutMs, std::optional<Error>& error) = 0;
  virtual WriteResult write(const uint8_t* data, size_t len) = 0;
  virtual void requestStop() = 0;
  virtual bool shutdown(int timeoutMs) = 0;
};

class CanTransport : public Transport {
 public:
  CanTransport* asCanTransport() override { return this; }

  WriteResult write(uint64_t, const uint8_t*, size_t) override {
    WriteResult r;
    r.error = Error{"unsupported", "CAN/CANFD 通道不支持原始字节发送，请使用 CAN 帧发送接口"};
    return r;
  }

  virtual CanDeviceHardwareInfo deviceInfo() const = 0;
  virtual CanDeviceStatus latestStatus() const = 0;
  virtual CanRepeaterMode repeaterMode() const = 0;

  virtual std::optional<Error> sendCanFrame(const zqwl::CanFrame& frame) = 0;
  virtual std::optional<Error> configureSubChannel(uint8_t ch,
                                                   const project::CanSubChannelConfig& cfg,
                                                   bool saveToFlash) = 0;
  virtual std::optional<Error> setSubChannelEnabled(uint8_t ch, bool enabled, bool saveToFlash) = 0;
  virtual std::optional<Error> applyFilters(uint8_t ch, bool filterEnabled,
                                            const std::vector<project::CanFilterRule>& rules,
                                            bool saveToFlash) = 0;
  virtual std::optional<Error> resetDevice() = 0;
  virtual std::optional<Error> setRepeaterMode(CanRepeaterMode mode) = 0;
};

// SetupAPI enumeration matching USB VID_3562 & PID_0100..0105.
std::vector<CanDeviceInfo> enumerateCanDevices();

// Checks <dir>\drivers\zlgcan.dll then <dir>\zlgcan.dll (defaults to exe directory)
// without searching PATH or CWD.
ZlgDllStatus probeZlgCanDll(std::string_view searchDirOverride = {});

std::unique_ptr<CanTransport> makeCanFdTransport(const project::CanFdSettings& settings);
std::unique_ptr<CanTransport> makeNativeZqwlCanTransport(
    const project::CanFdSettings& settings, std::unique_ptr<CanByteStream> customStream = nullptr);
std::unique_ptr<CanTransport> makeZlgCanDllTransport(const project::CanFdSettings& settings,
                                                     std::string searchDirOverride = {});

}  // namespace edt::hal
