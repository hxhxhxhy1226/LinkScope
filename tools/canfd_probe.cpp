// Standalone ZQWL USB-CANFD hardware verification & oscilloscope smoke-test CLI.
// Uses the exact same NativeZqwlCanTransport stack as EmbeddedDebugTerminal.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/bytes.h"
#include "hal/can_transport.h"
#include "protocol/zqwl_canfd.h"

namespace {

const char* busStateName(edt::zqwl::BusState s) {
  switch (s) {
    case edt::zqwl::BusState::Normal: return "Normal";
    case edt::zqwl::BusState::Warning: return "Warning";
    case edt::zqwl::BusState::Passive: return "Passive";
    case edt::zqwl::BusState::BusOff: return "BusOff";
  }
  return "Unknown";
}

class ProbeSink final : public edt::hal::Sink {
 public:
  void onReceive(const edt::hal::RxInfo&, const uint8_t*, size_t, int64_t) override {}
  void onTick(int64_t) override {}
  void onPeerConnected(const edt::hal::Peer&, int64_t) override {}
  void onPeerDisconnected(uint64_t, const edt::hal::Error&, int64_t) override {}
  void onPeerRejected(const edt::hal::Peer&, const edt::hal::Error&, int64_t) override {}
  void onLineError(const std::vector<std::string>&, int64_t) override {}
  void onStopped(bool clean, const edt::hal::Error& err, int64_t) override {
    std::lock_guard<std::mutex> lock(mu_);
    std::printf("[stopped] clean=%d code=%s msg=%s\n", clean ? 1 : 0, err.code.c_str(),
                err.message.c_str());
    std::fflush(stdout);
  }
  void onCanStatus(const edt::hal::CanDeviceStatus& status, int64_t) override {
    std::lock_guard<std::mutex> lock(mu_);
    for (uint8_t i = 0; i < status.channelCount && i < 4; ++i) {
      const auto& c = status.channels[i];
      std::printf("[status] CAN%u open=%d bus=%s txFps=%u rxFps=%u TEC=%u REC=%u\n", i,
                  c.open ? 1 : 0, busStateName(c.busState), c.txRateFps, c.rxRateFps,
                  c.txErrorCount, c.rxErrorCount);
    }
    std::fflush(stdout);
  }
  void onCanFrame(const edt::hal::CanFrameEvent& ev, int64_t) override {
    std::lock_guard<std::mutex> lock(mu_);
    const auto& f = ev.frame;
    const std::string hex = edt::bytes::toHex(f.data.data(), f.dlc);
    std::printf("[%s] CAN%u id=0x%X %s %s dlc=%u data=[%s]\n", ev.isTx ? "TX" : "RX", f.channel,
                f.id, f.protocol == edt::zqwl::Protocol::CanFd ? (f.brs ? "FD+BRS" : "FD") : "CAN",
                f.format == edt::zqwl::FrameFormat::Extended ? "EXT" : "STD", f.dlc, hex.c_str());
    std::fflush(stdout);
  }

 private:
  std::mutex mu_;
};

void printUsage() {
  std::printf(
      "Usage: edt_canfd_probe [COMx] [options]\n"
      "  --send N          Number of frames to transmit (default: 5)\n"
      "  --interval-ms M   Interval between TX frames in ms (default: 100)\n"
      "  --arb BAUD        Arbitration baudrate in bps (default: 500000)\n"
      "  --data BAUD       Data phase baudrate in bps (default: 2000000)\n"
      "  --canfd 1|0       1=CANFD (default), 0=Classic CAN\n"
      "  --brs 1|0         1=BRS enabled (default), 0=BRS disabled\n"
      "  --non-iso         Use Non-ISO CANFD standard (default: ISO)\n"
      "  --single-shot     Use SingleShot TX mode (default: Normal)\n"
      "  --id HEX          Frame ID in hex (default: 123)\n"
      "  --data-hex \"...\"  Payload bytes in hex (default: \"11 22 33 44 55 66 77 88\")\n");
}

}  // namespace

int main(int argc, char** argv) {
  SetConsoleOutputCP(CP_UTF8);

  std::string portName;
  int sendCount = 5;
  int intervalMs = 100;
  uint32_t arbBaud = 500000;
  uint32_t dataBaud = 2000000;
  bool canfd = true;
  bool brs = true;
  bool nonIso = false;
  bool singleShot = false;
  uint32_t frameId = 0x123;
  std::string dataHex = "11 22 33 44 55 66 77 88";

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      printUsage();
      return 0;
    } else if (arg == "--send" && i + 1 < argc) {
      sendCount = std::atoi(argv[++i]);
    } else if (arg == "--interval-ms" && i + 1 < argc) {
      intervalMs = std::atoi(argv[++i]);
    } else if (arg == "--arb" && i + 1 < argc) {
      arbBaud = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--data" && i + 1 < argc) {
      dataBaud = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--canfd" && i + 1 < argc) {
      canfd = std::atoi(argv[++i]) != 0;
    } else if (arg == "--brs" && i + 1 < argc) {
      brs = std::atoi(argv[++i]) != 0;
    } else if (arg == "--non-iso") {
      nonIso = true;
    } else if (arg == "--single-shot") {
      singleShot = true;
    } else if (arg == "--id" && i + 1 < argc) {
      frameId = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 16));
    } else if (arg == "--data-hex" && i + 1 < argc) {
      dataHex = argv[++i];
    } else if (arg.rfind("COM", 0) == 0 || arg.rfind("com", 0) == 0) {
      portName = arg;
      for (char& c : portName) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    } else {
      std::printf("Unknown argument: %s\n", arg.c_str());
      printUsage();
      return 2;
    }
  }

  const auto devices = edt::hal::enumerateCanDevices();
  std::printf("Detected ZQWL CAN devices: %zu\n", devices.size());
  for (const auto& d : devices) {
    std::printf("  - %s: %s (%s), %uch, fd=%d, zlgType=%u, pid=0x%04X\n", d.portName.c_str(),
                d.modelCode.c_str(), d.friendlyName.c_str(), d.channelCount,
                d.supportsCanFd ? 1 : 0, d.zlgDeviceType, d.pid);
  }

  edt::hal::CanDeviceInfo selected{};
  bool found = false;
  if (portName.empty()) {
    if (!devices.empty()) {
      selected = devices.front();
      found = true;
    }
  } else {
    for (const auto& d : devices) {
      if (d.portName == portName) {
        selected = d;
        found = true;
        break;
      }
    }
    if (!found) {
      selected.portName = portName;
      selected.channelCount = 1;
      selected.zlgDeviceType = 42;
      selected.supportsCanFd = true;
      found = true;
    }
  }
  if (!found) {
    std::printf("No ZQWL CAN device found and no COM port specified.\n");
    return 1;
  }

  std::string hexErr;
  const auto payload = edt::bytes::parseHex(dataHex, &hexErr);
  if (!payload || payload->size() > 64) {
    std::printf("Invalid --data-hex: %s\n", hexErr.c_str());
    return 2;
  }

  edt::project::CanFdSettings settings;
  settings.driverMode = "native";
  settings.portName = selected.portName;
  settings.deviceType = selected.zlgDeviceType;
  settings.deviceIndex = selected.deviceIndex;
  settings.channelCount = selected.channelCount;
  edt::project::CanSubChannelConfig ch0;
  ch0.enabled = true;
  ch0.protocol = canfd ? "canfd" : "can";
  ch0.canfdStandard = nonIso ? "nonIso" : "iso";
  ch0.workMode = "normal";
  ch0.arbBaud = arbBaud;
  ch0.dataBaud = dataBaud;
  settings.channels.assign(settings.channelCount, ch0);
  for (size_t i = 1; i < settings.channels.size(); ++i) settings.channels[i].enabled = false;

  auto transport = edt::hal::makeNativeZqwlCanTransport(settings, nullptr);
  std::atomic<bool> cancel{false};
  edt::hal::Endpoint ep;
  std::printf("Opening %s (%uch, %s, %u/%u)...\n", settings.portName.c_str(), settings.channelCount,
              ch0.protocol.c_str(), arbBaud, dataBaud);
  if (auto err = transport->open(cancel, ep)) {
    std::printf("OPEN FAILED [%s]: %s\n", err->code.c_str(), err->message.c_str());
    return 1;
  }
  const auto info = transport->deviceInfo();
  std::printf("OPEN OK! Model='%s' FW='%s' Boot='%s' SN='%s'\n", info.model.c_str(),
              info.firmwareVersion.c_str(), info.bootVersion.c_str(), info.serialNumber.c_str());

  ProbeSink sink;
  transport->start(&sink);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  edt::zqwl::CanFrame frame{};
  frame.channel = 0;
  frame.id = frameId;
  frame.format = frameId > 0x7FFu ? edt::zqwl::FrameFormat::Extended
                                  : edt::zqwl::FrameFormat::Standard;
  frame.type = edt::zqwl::FrameType::Data;
  frame.protocol = canfd ? edt::zqwl::Protocol::CanFd : edt::zqwl::Protocol::Can;
  frame.brs = canfd && brs;
  frame.txMode = singleShot ? edt::zqwl::TransmitMode::SingleShot : edt::zqwl::TransmitMode::Normal;
  frame.dlc = canfd ? edt::zqwl::normalizeCanFdDlc(payload->size())
                    : static_cast<uint8_t>(std::min<size_t>(payload->size(), 8));
  if (!payload->empty()) std::memcpy(frame.data.data(), payload->data(), payload->size());

  for (int i = 0; i < sendCount; ++i) {
    if (auto err = transport->sendCanFrame(frame)) {
      std::printf("[send #%d] FAILED [%s]: %s\n", i + 1, err->code.c_str(), err->message.c_str());
    } else {
      std::printf("[send #%d] OK id=0x%X dlc=%u\n", i + 1, frame.id, frame.dlc);
    }
    std::fflush(stdout);
    if (i + 1 < sendCount && intervalMs > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
    }
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  transport->shutdown(1000);
  std::printf("Closed cleanly.\n");
  return 0;
}
