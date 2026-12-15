#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>

#include "core/auth.h"
#include "core/clock.h"
#include "core/engine.h"
#include "core/events.h"
#include "core/json.h"
#include "hal/can_transport.h"
#include "protocol/zqwl_canfd.h"
#include "testing.h"
#include "webserver/api_server.h"

using namespace edt;

namespace {

struct WsaInit {
  WsaInit() {
    WSADATA d{};
    WSAStartup(MAKEWORD(2, 2), &d);
  }
  ~WsaInit() { WSACleanup(); }
} wsaInit;

struct SimFilterSlot {
  bool enabled = false;
  bool extended = false;
  uint32_t acceptId = 0;
  uint32_t mask = 0;
};

struct SimChannelState {
  bool enabled = false;
  bool filterMasterEnable = false;
  bool customBaud = false;
  uint8_t baudCode = 0;
  std::array<SimFilterSlot, 14> filters{};
};

// In-memory Virtual ZQWL-USBCANFD Firmware Simulator implementing CanByteStream.
struct VirtualZqwlFirmwareState {
  std::mutex mu;
  std::condition_variable cv;
  bool open = false;
  bool stop = false;
  bool disconnectOnNextRead = false;
  bool silentHandshake = false;
  bool failWriteAck = false;
  std::deque<uint8_t> rxQueue;
  zqwl::StreamParser hostToDeviceParser;

  zqwl::DevConfig simDev{};
  std::array<uint8_t, 1024> simRawBuf{};
  std::array<SimChannelState, 4> channels{};
  std::vector<zqwl::DevConfig> receivedDevConfigs;
  std::vector<zqwl::CanFrame> receivedTxFrames;
  std::optional<uint8_t> autoReplyOnBaudCode;
  uint64_t autoReplyInjectedCount = 0;

  VirtualZqwlFirmwareState() {
    std::memcpy(simDev.softVer.data(), "V2.1", 4);
    std::memcpy(simDev.model.data(), "UCANFD-200U\0", 12);
    simDev.serialDate = {0x05, 0x29, 0x56, 0x2E};
    simDev.serialCpuId = {0xA5D9B9C1u, 0, 0};
    std::memcpy(simDev.bootVer.data(), "V1.0", 4);
    simDev.protocolVer = 1;
    const auto bytes = zqwl::serializeDevConfig(simDev);
    std::memcpy(simRawBuf.data(), bytes.data(), bytes.size());
  }

  void pushToHost(const uint8_t* data, size_t len) {
    {
      std::lock_guard<std::mutex> lock(mu);
      rxQueue.insert(rxQueue.end(), data, data + len);
    }
    cv.notify_all();
  }

  bool passesFilter(uint8_t ch, const zqwl::CanFrame& f) {
    if (ch >= 4) return false;
    const auto& st = channels[ch];
    if (!st.filterMasterEnable) return true;
    const bool ext = f.format == zqwl::FrameFormat::Extended;
    bool anyActive = false;
    for (size_t i = 0; i < st.filters.size(); ++i) {
      const auto& slot = st.filters[i];
      if (!slot.enabled) break;  // ZQWL V1.05 p.7: stops at first disabled slot
      anyActive = true;
      if (slot.extended != ext) continue;
      if ((f.id & slot.mask) == (slot.acceptId & slot.mask)) return true;
    }
    return !anyActive ? false : false;
  }

  void injectRxFrame(const zqwl::CanFrame& f) {
    std::vector<uint8_t> wire;
    if (!zqwl::encodeCanFrame(f, wire, nullptr)) return;
    std::lock_guard<std::mutex> lock(mu);
    if (!passesFilter(f.channel, f)) return;
    rxQueue.insert(rxQueue.end(), wire.begin(), wire.end());
    cv.notify_all();
  }

  void injectHeartbeat2Ch(bool ch0Open, bool ch1Open, zqwl::BusState ch0Bus, zqwl::BusState ch1Bus,
                          uint16_t ch0TxFps, uint16_t ch0RxFps, uint8_t ch0Tec, uint8_t ch0Rec) {
    std::array<uint8_t, 17> hb{};
    hb[0] = 0x5A;
    hb[1] = 0xFF;
    hb[2] = static_cast<uint8_t>(ch0TxFps >> 8);
    hb[3] = static_cast<uint8_t>(ch0TxFps & 0xFF);
    hb[4] = static_cast<uint8_t>(ch0RxFps >> 8);
    hb[5] = static_cast<uint8_t>(ch0RxFps & 0xFF);
    hb[10] = static_cast<uint8_t>((ch0Open ? 0x20 : 0) | (ch1Open ? 0x10 : 0) |
                                  ((static_cast<uint8_t>(ch0Bus) & 3) << 2) |
                                  (static_cast<uint8_t>(ch1Bus) & 3));
    hb[12] = ch0Tec;
    hb[13] = ch0Rec;
    hb[16] = 0xA5;
    pushToHost(hb.data(), hb.size());
  }

  void injectHeartbeat2ChV11(uint8_t statusBus, uint8_t bufStatus, uint8_t ch0Tec,
                             uint8_t ch0Rec) {
    std::array<uint8_t, 18> hb{};
    hb[0] = 0x5A;
    hb[1] = 0xFF;
    hb[10] = statusBus;
    hb[11] = bufStatus;
    hb[12] = ch0Tec;
    hb[13] = ch0Rec;
    uint8_t x = 0;
    for (size_t i = 0; i < 16; ++i) x ^= hb[i];
    hb[16] = x;
    hb[17] = 0xA5;
    pushToHost(hb.data(), hb.size());
  }

  void injectDisconnect() {
    {
      std::lock_guard<std::mutex> lock(mu);
      disconnectOnNextRead = true;
    }
    cv.notify_all();
  }
};

class VirtualZqwlStream final : public hal::CanByteStream {
 public:
  explicit VirtualZqwlStream(std::shared_ptr<VirtualZqwlFirmwareState> state)
      : st_(std::move(state)) {}

  std::optional<hal::Error> open(const std::atomic<bool>& cancel) override {
    if (cancel.load()) return hal::Error{"cancelled", "已取消"};
    std::lock_guard<std::mutex> lock(st_->mu);
    st_->open = true;
    st_->stop = false;
    st_->disconnectOnNextRead = false;
    return std::nullopt;
  }

  int read(uint8_t* buf, size_t maxLen, int timeoutMs,
           std::optional<hal::Error>& error) override {
    std::unique_lock<std::mutex> lock(st_->mu);
    st_->cv.wait_for(lock, std::chrono::milliseconds(std::max(timeoutMs, 1)), [&] {
      return st_->stop || st_->disconnectOnNextRead || !st_->rxQueue.empty();
    });
    if (st_->stop) {
      error = hal::Error{"stopping", "通道正在关闭"};
      return -1;
    }
    if (st_->disconnectOnNextRead) {
      error = hal::Error{"device_lost", "模拟 CAN 设备已拔出"};
      return -1;
    }
    size_t n = 0;
    while (n < maxLen && !st_->rxQueue.empty()) {
      buf[n++] = st_->rxQueue.front();
      st_->rxQueue.pop_front();
    }
    return static_cast<int>(n);
  }

  hal::WriteResult write(const uint8_t* data, size_t len) override {
    hal::WriteResult wr;
    std::lock_guard<std::mutex> lock(st_->mu);
    if (st_->stop) {
      wr.error = hal::Error{"stopping", "通道正在关闭"};
      return wr;
    }
    std::vector<zqwl::ParsedPacket> pkts;
    st_->hostToDeviceParser.feed(data, len, pkts);
    for (const auto& p : pkts) {
      if (p.kind == zqwl::ParsedPacket::Kind::DevConfigAck && p.devAck.op == 0x00) {
        if (!st_->silentHandshake) {
          const uint16_t page =
              static_cast<uint16_t>((uint16_t(p.devAck.raw[3]) << 8) | p.devAck.raw[4]);
          const auto serialized = zqwl::serializeDevConfig(st_->simDev);
          const auto reply = zqwl::encodeDevConfigReplyPage(page, serialized);
          st_->rxQueue.insert(st_->rxQueue.end(), reply.begin(), reply.end());
        }
      } else if (p.kind == zqwl::ParsedPacket::Kind::DevConfigPage && p.devPage.op == 0x01) {
        CHECK(p.devPage.crcValid);
        const size_t off = static_cast<size_t>(p.devPage.page) * zqwl::kDevPagePayloadBytes;
        if (off + zqwl::kDevPagePayloadBytes <= st_->simRawBuf.size()) {
          std::memcpy(&st_->simRawBuf[off], p.devPage.payload.data(), zqwl::kDevPagePayloadBytes);
        }
        zqwl::DevConfig parsed{};
        if (zqwl::deserializeDevConfig(st_->simRawBuf.data(), zqwl::kDevStructBytes, parsed)) {
          st_->simDev = parsed;
          st_->receivedDevConfigs.push_back(parsed);
          for (size_t ch = 0; ch < 4; ++ch) {
            const auto& dc = parsed.channels[ch];
            st_->channels[ch].enabled = dc.enableFlag != 0;
            st_->channels[ch].filterMasterEnable = (dc.canTypeFilter & zqwl::kDevCanFilterEnBit) != 0;
            st_->channels[ch].customBaud = (dc.baud.selfFlag & 0x01u) != 0;
            st_->channels[ch].baudCode = dc.baud.arbitData;
            for (size_t f = 0; f < zqwl::kMaxFiltersPerChannel; ++f) {
              const auto& slot = dc.filters[f];
              st_->channels[ch].filters[f].enabled =
                  (slot.enFrameTypeMaskId & zqwl::kDevFilterEnableBit) != 0;
              st_->channels[ch].filters[f].extended =
                  (slot.enFrameTypeMaskId & zqwl::kDevFilterExtendedBit) != 0;
              st_->channels[ch].filters[f].mask = slot.enFrameTypeMaskId & zqwl::kDevFilterMaskBits;
              st_->channels[ch].filters[f].acceptId = slot.id & zqwl::kDevFilterMaskBits;
            }
          }
        }
        if (!st_->failWriteAck) {
          const std::array<uint8_t, 11> ack = {
              0x49,
              0x3B,
              0x01,
              static_cast<uint8_t>((p.devPage.page >> 8) & 0xFF),
              static_cast<uint8_t>(p.devPage.page & 0xFF),
              0x20,
              0x00,
              0x56,
              0x32,
              0x45,
              0x2E};
          st_->rxQueue.insert(st_->rxQueue.end(), ack.begin(), ack.end());
        }
        if (st_->autoReplyOnBaudCode && st_->channels[0].enabled &&
            st_->channels[0].baudCode == *st_->autoReplyOnBaudCode) {
          zqwl::CanFrame f;
          f.channel = 0;
          f.id = 0x321;
          f.format = zqwl::FrameFormat::Standard;
          f.type = zqwl::FrameType::Data;
          f.protocol = zqwl::Protocol::CanFd;
          f.brs = true;
          f.dlc = 4;
          f.data[0] = 0xAA;
          f.data[1] = 0xBB;
          f.data[2] = 0xCC;
          f.data[3] = 0xDD;
          std::vector<uint8_t> wire;
          if (zqwl::encodeCanFrame(f, wire, nullptr)) {
            st_->rxQueue.insert(st_->rxQueue.end(), wire.begin(), wire.end());
            ++st_->autoReplyInjectedCount;
          }
        }
      } else if (p.kind == zqwl::ParsedPacket::Kind::CanFrame) {
        st_->receivedTxFrames.push_back(p.frame);
      }
    }
    st_->cv.notify_all();
    wr.bytesWritten = len;
    return wr;
  }

  void requestStop() override {
    {
      std::lock_guard<std::mutex> lock(st_->mu);
      st_->stop = true;
    }
    st_->cv.notify_all();
  }

  bool shutdown(int) override {
    requestStop();
    return true;
  }

 private:
  std::shared_ptr<VirtualZqwlFirmwareState> st_;
};

Json make2ChCanChannelDef() {
  return Json::parse(R"({
    "displayName": "虚拟双通道 CANFD",
    "type": "canFd",
    "settings": {
      "driverMode": "native",
      "portName": "COM9",
      "deviceType": 41,
      "deviceIndex": 0,
      "channelCount": 2,
      "saveToFlash": false,
      "channels": [
        {
          "enabled": true,
          "protocol": "canfd",
          "canfdStandard": "iso",
          "workMode": "normal",
          "arbBaud": 500000,
          "dataBaud": 2000000,
          "customBaud": false,
          "resistanceEnabled": true,
          "filterEnabled": false,
          "filters": []
        },
        {
          "enabled": true,
          "protocol": "canfd",
          "canfdStandard": "iso",
          "workMode": "normal",
          "arbBaud": 500000,
          "dataBaud": 2000000,
          "customBaud": false,
          "resistanceEnabled": false,
          "filterEnabled": false,
          "filters": []
        }
      ]
    }
  })");
}

std::vector<Json> collectEvents(events::EventHub& hub, uint64_t& cursor) {
  std::string text;
  const uint64_t limit = hub.lastEventId();
  if (cursor < limit) (void)hub.read(cursor, limit, 1024 * 1024, text);
  std::vector<Json> out;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t dataPos = text.find("data: ", pos);
    if (dataPos == std::string::npos) break;
    const size_t lineEnd = text.find("\n", dataPos);
    const std::string line = text.substr(dataPos + 6, lineEnd - (dataPos + 6));
    Json j = Json::parse(line, nullptr, false);
    if (j.is_object()) out.push_back(std::move(j));
    pos = lineEnd + 1;
  }
  return out;
}

template <typename Pred>
bool waitForCondition(events::EventHub& hub, uint64_t& cursor, std::vector<Json>& bag, Pred pred,
                      int timeoutMs = 2000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    auto batch = collectEvents(hub, cursor);
    bag.insert(bag.end(), std::make_move_iterator(batch.begin()),
               std::make_move_iterator(batch.end()));
    if (pred(bag)) return true;
    hub.waitFor(cursor, 25);
  }
  return false;
}

}  // namespace

EDT_TEST(engine_canfd_lifecycle_send_receive_filters_repeater_and_errors) {
  auto fw = std::make_shared<VirtualZqwlFirmwareState>();
  engine::Options opt;
  opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
      -> std::unique_ptr<hal::Transport> {
    if (ch.type() == project::ChannelType::CanFd) {
      return hal::makeNativeZqwlCanTransport(std::get<project::CanFdSettings>(ch.settings),
                                             std::make_unique<VirtualZqwlStream>(fw));
    }
    return nullptr;
  };
  engine::Engine eng(std::move(opt));

  // Verify snapshot capabilities
  const Json snap0 = eng.snapshot(0);
  CHECK_EQ(snap0.at("capabilities").at("can"), Json(true));
  CHECK_EQ(snap0.at("capabilities").at("rawSend").at("canFd"), Json(false));

  // Create & open canFd channel
  Json def = make2ChCanChannelDef();
  def["expectedRevision"] = "1";
  const ApiResult created = eng.createChannel(def);
  CHECK_EQ(created.status, 201);
  const std::string chId = created.body.at("channel").at("id").get<std::string>();

  const ApiResult opened = eng.openChannel(chId);
  CHECK_EQ(opened.status, 200);
  CHECK_EQ(opened.body.at("operation").at("state"), Json("succeeded"));

  // Verify live channel.state SSE event includes can runtime metadata on open
  uint64_t evCursor = 0;
  std::vector<Json> evBag;
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [&](const std::vector<Json>& bag) {
    for (const auto& e : bag) {
      if (e.at("type") == "channel.state" && e.at("channelId") == chId &&
          e.at("state") == "running") {
        if (e.contains("can") && e.at("can").is_object() &&
            e.at("can").at("deviceInfo").at("model") == Json("UCANFD-200U") &&
            e.at("can").at("channelCount") == Json(2)) {
          return true;
        }
      }
    }
    return false;
  }));

  const Json snap1 = eng.snapshot(0);
  const Json& chRt = snap1.at("channels").at(0);
  CHECK_EQ(chRt.at("state"), Json("running"));
  CHECK_EQ(chRt.at("can").at("deviceInfo").at("model"), Json("UCANFD-200U"));
  CHECK_EQ(chRt.at("can").at("deviceInfo").at("firmwareVersion"), Json("V2.1"));
  CHECK_EQ(chRt.at("can").at("deviceInfo").at("serialNumber"), Json("0529562EC1B9D9A5"));
  CHECK_EQ(chRt.at("can").at("channelCount"), Json(2));

  // Raw send must return 501 unsupported
  const ApiResult rawSendRes =
      eng.send(chId, Json{{"encoding", "hex"}, {"data", "01 02 03"}});
  CHECK_EQ(rawSendRes.status, 501);
  CHECK_EQ(rawSendRes.body.at("error").at("code"), Json("unsupported"));

  // Send CANFD BRS 64B frame on ch0
  evBag.clear();
  const ApiResult sendRes = eng.sendCanFrame(
      chId, Json{{"channelIndex", 0},
                 {"id", 0x321},
                 {"extended", false},
                 {"remote", false},
                 {"canfd", true},
                 {"brs", true},
                 {"txMode", "normal"},
                 {"dlc", 12},
                 {"dataHex", "11 22 33 44 55"}});
  CHECK_EQ(sendRes.status, 200);
  CHECK_EQ(sendRes.body.at("operation").at("state"), Json("succeeded"));
  CHECK_EQ(sendRes.body.at("operation").at("bytesWritten"), Json(12));

  {
    std::lock_guard<std::mutex> lock(fw->mu);
    CHECK_EQ(fw->receivedTxFrames.size(), size_t{1});
    CHECK_EQ(fw->receivedTxFrames[0].id, 0x321u);
    CHECK_EQ(fw->receivedTxFrames[0].dlc, 12);
    CHECK(fw->receivedTxFrames[0].brs);
    CHECK_EQ(fw->receivedTxFrames[0].data[0], 0x11);
    CHECK_EQ(fw->receivedTxFrames[0].data[11], 0x00);
  }

  // Apply 2 hardware filter rules on ch0
  const ApiResult fltRes = eng.canApplyFilters(
      chId, Json{{"channelIndex", 0},
                 {"filterEnabled", true},
                 {"saveToFlash", false},
                 {"filters", Json::array({
                                 Json{{"enabled", true},
                                      {"extended", false},
                                      {"acceptId", 0x120},
                                      {"mask", 0x7F0}},
                                 Json{{"enabled", true},
                                      {"extended", true},
                                      {"acceptId", 0x00030400},
                                      {"mask", 0x1FF0FFFF}},
                             })}});
  CHECK_EQ(fltRes.status, 200);

  // Inject 4 RX frames: 2 pass, 2 blocked by firmware filter simulator
  zqwl::CanFrame fPassStd{};
  fPassStd.channel = 0;
  fPassStd.id = 0x12A;
  fPassStd.dlc = 2;
  fPassStd.data[0] = 0xAA;
  fPassStd.data[1] = 0xBB;

  zqwl::CanFrame fBlockStd = fPassStd;
  fBlockStd.id = 0x200;

  zqwl::CanFrame fPassExt{};
  fPassExt.channel = 0;
  fPassExt.id = 0x00050400;
  fPassExt.format = zqwl::FrameFormat::Extended;
  fPassExt.protocol = zqwl::Protocol::CanFd;
  fPassExt.brs = true;
  fPassExt.dlc = 8;

  zqwl::CanFrame fBlockExt = fPassExt;
  fBlockExt.id = 0x00050401;

  fw->injectRxFrame(fBlockStd);
  fw->injectRxFrame(fPassStd);
  fw->injectRxFrame(fBlockExt);
  fw->injectRxFrame(fPassExt);

  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [](const std::vector<Json>& bag) {
    int rxCount = 0;
    for (const auto& e : bag) {
      if (e.at("type") == "can.frame" && e.at("direction") == "rx") ++rxCount;
    }
    return rxCount >= 2;
  }));

  std::vector<uint32_t> rxIds;
  for (const auto& e : evBag) {
    if (e.at("type") == "can.frame" && e.at("direction") == "rx") {
      rxIds.push_back(e.at("id").get<uint32_t>());
    }
  }
  CHECK_EQ(rxIds.size(), size_t{2});
  CHECK_EQ(rxIds[0], 0x12Au);
  CHECK_EQ(rxIds[1], 0x00050400u);

  // Enable software repeater ch0 -> ch1 and verify RX on ch0 forwards to ch1
  const ApiResult repRes = eng.canSetRepeater(chId, Json{{"mode", "ch0ToCh1"}});
  CHECK_EQ(repRes.status, 200);
  fw->injectRxFrame(fPassStd);
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [](const std::vector<Json>& bag) {
    for (const auto& e : bag) {
      if (e.at("type") == "can.frame" && e.at("direction") == "tx" && e.at("subChannel") == 1 &&
          e.at("id") == 0x12A)
        return true;
    }
    return false;
  }));

  // Inject passive error heartbeat -> expect can.error event
  fw->injectHeartbeat2Ch(true, true, zqwl::BusState::Passive, zqwl::BusState::Normal, 10, 20, 45,
                         135);
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [](const std::vector<Json>& bag) {
    for (const auto& e : bag) {
      if (e.at("type") == "can.error" && e.at("busState") == "passive" &&
          e.at("rxErrorCount") == 135)
        return true;
    }
    return false;
  }));

  // Live subchannel reconfigure with custom baudrate & control toggle
  const ApiResult cfgRes = eng.canConfigureSubChannel(
      chId, Json{{"channelIndex", 1},
                 {"enabled", true},
                 {"protocol", "canfd"},
                 {"canfdStandard", "iso"},
                 {"workMode", "normal"},
                 {"arbBaud", 1000000},
                 {"dataBaud", 5000000},
                 {"customBaud", true},
                 {"arbTiming", {{"brp", 3}, {"tseg1", 14}, {"tseg2", 5}, {"sjw", 1}}},
                 {"dataTiming", {{"brp", 1}, {"tseg1", 8}, {"tseg2", 3}, {"sjw", 1}}},
                 {"saveToFlash", false}});
  CHECK_EQ(cfgRes.status, 200);

  const ApiResult ctrlRes =
      eng.canControlSubChannel(chId, Json{{"action", "stop"}, {"channelIndex", 1}});
  CHECK_EQ(ctrlRes.status, 200);

  const ApiResult closeRes = eng.closeChannel(chId);
  CHECK_EQ(closeRes.status, 200);
  eng.shutdown();
}

EDT_TEST(engine_canfd_device_lost_and_missing_zlgcan_dll) {
  CHECK(!hal::probeZlgCanDll("__edt_missing_zlg_dir__").available);
  const auto bundled = hal::probeZlgCanDll();
  CHECK(bundled.available);
  CHECK(bundled.path.find("zlgcan.dll") != std::string::npos);

  auto fw = std::make_shared<VirtualZqwlFirmwareState>();
  engine::Options opt;
  opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
      -> std::unique_ptr<hal::Transport> {
    const auto& s = std::get<project::CanFdSettings>(ch.settings);
    if (s.driverMode == "zlgcan") return hal::makeZlgCanDllTransport(s, "__edt_missing_zlg_dir__");
    return hal::makeNativeZqwlCanTransport(s, std::make_unique<VirtualZqwlStream>(fw));
  };
  engine::Engine eng(std::move(opt));

  Json def = make2ChCanChannelDef();
  def["expectedRevision"] = "1";
  const ApiResult created = eng.createChannel(def);
  CHECK_EQ(created.status, 201);
  const std::string chId = created.body.at("channel").at("id").get<std::string>();

  CHECK_EQ(eng.openChannel(chId).status, 200);
  uint64_t cursor = 0;
  std::vector<Json> bag;
  fw->injectDisconnect();
  CHECK(waitForCondition(eng.hub(), cursor, bag, [&](const std::vector<Json>& events) {
    for (const auto& e : events) {
      if (e.at("type") == "channel.state" && e.at("channelId") == chId && e.at("state") == "error")
        return true;
    }
    return false;
  }));
  CHECK_EQ(eng.closeChannel(chId).status, 200);

  // zlgcan mode fails cleanly with zlg_dll_not_found when DLL is absent
  Json zlgDef = make2ChCanChannelDef();
  zlgDef["settings"]["driverMode"] = "zlgcan";
  zlgDef["expectedRevision"] = "2";
  const ApiResult zlgCreated = eng.createChannel(zlgDef);
  CHECK_EQ(zlgCreated.status, 201);
  const std::string zlgId = zlgCreated.body.at("channel").at("id").get<std::string>();
  const ApiResult zlgOpen = eng.openChannel(zlgId);
  CHECK_EQ(zlgOpen.status, 200);
  CHECK_EQ(zlgOpen.body.at("operation").at("state"), Json("failed"));
  CHECK_EQ(zlgOpen.body.at("operation").at("error").at("code"), Json("zlg_dll_not_found"));
  CHECK_EQ(eng.closeChannel(zlgId).status, 200);
  eng.shutdown();
}

EDT_TEST(http_api_canfd_endpoints_and_calc_baud) {
  auto fw = std::make_shared<VirtualZqwlFirmwareState>();
  engine::Options opt;
  opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
      -> std::unique_ptr<hal::Transport> {
    return hal::makeNativeZqwlCanTransport(std::get<project::CanFdSettings>(ch.settings),
                                           std::make_unique<VirtualZqwlStream>(fw));
  };
  engine::Engine eng(std::move(opt));
  auth::SessionManager sessions;
  const std::string code = sessions.issueLaunchCode();

  server::ApiServer svr(eng, sessions, server::ServerOptions{});
  std::string err;
  const int port = svr.start(&err);
  CHECK(port > 0);

  httplib::Client cli("127.0.0.1", port);
  const std::string origin = "http://127.0.0.1:" + std::to_string(port);

  auto exRes = cli.Post("/api/v1/session/exchange", {{"Origin", origin}},
                        Json{{"code", code}}.dump(), "application/json");
  CHECK(exRes && exRes->status == 200);
  const std::string token = Json::parse(exRes->body).at("token").get<std::string>();
  const httplib::Headers authHdrs = {{"Authorization", "Bearer " + token}, {"Origin", origin}};

  auto devRes = cli.Get("/api/v1/can-devices", authHdrs);
  CHECK(devRes && devRes->status == 200);
  const Json devJson = Json::parse(devRes->body);
  CHECK(devJson.at("devices").is_array());
  CHECK(devJson.at("zlgDll").is_object());

  auto calcRes = cli.Post("/api/v1/can/calc-baud", authHdrs,
                          Json{{"arbBaud", 1000000}, {"dataBaud", 5000000}, {"maxDiffPct", 0.05}}.dump(),
                          "application/json");
  CHECK(calcRes && calcRes->status == 200);
  const Json calcJson = Json::parse(calcRes->body);
  CHECK_EQ(calcJson.at("clockHz"), Json(60000000));
  CHECK(!calcJson.at("arbCandidates").empty());
  CHECK(!calcJson.at("dataCandidates").empty());
  CHECK(calcJson.at("defaultCustomBaudString").is_string());

  auto parseStrRes = cli.Post(
      "/api/v1/can/calc-baud", authHdrs,
      Json{{"customBaudString", "1Mbps(75%),5Mbps(75%),(60,03800E05,01800803)"}}.dump(),
      "application/json");
  CHECK(parseStrRes && parseStrRes->status == 200);
  const Json parsedJson = Json::parse(parseStrRes->body);
  CHECK_EQ(parsedJson.at("arbTiming").at("brp"), Json(3));
  CHECK_EQ(parsedJson.at("dataTiming").at("brp"), Json(1));

  // Create, open, send, control & close via HTTP
  Json def = make2ChCanChannelDef();
  def["expectedRevision"] = "1";
  auto chRes = cli.Post("/api/v1/channels", authHdrs, def.dump(), "application/json");
  CHECK(chRes && chRes->status == 201);
  const std::string chId = Json::parse(chRes->body).at("channel").at("id").get<std::string>();

  auto openRes = cli.Post(("/api/v1/channels/" + chId + "/open").c_str(), authHdrs, "", "application/json");
  CHECK(openRes && openRes->status == 200);

  auto txRes = cli.Post(("/api/v1/channels/" + chId + "/can/send").c_str(), authHdrs,
                        Json{{"channelIndex", 0}, {"id", 0x101}, {"dlc", 4}, {"dataHex", "DE AD BE EF"}}.dump(),
                        "application/json");
  CHECK(txRes && txRes->status == 200);

  auto ctrlRes = cli.Post(("/api/v1/channels/" + chId + "/can/control").c_str(), authHdrs,
                          Json{{"action", "reset"}}.dump(), "application/json");
  CHECK(ctrlRes && ctrlRes->status == 200);

  // Verify snapshot capabilities include diskCapture=true and new Stage 3/4 endpoints respond properly
  auto snapRes = cli.Get("/api/v1/snapshot", authHdrs);
  CHECK(snapRes && snapRes->status == 200);
  CHECK_EQ(Json::parse(snapRes->body).at("capabilities").at("diskCapture"), Json(true));

  auto startTxRes = cli.Post(
      ("/api/v1/channels/" + chId + "/can/tx-task/start").c_str(), authHdrs,
      Json{{"mode", "single"},
           {"periodMs", 0},
           {"repeatCount", 3},
           {"frame", {{"channelIndex", 0}, {"id", 0x200}, {"dlc", 2}, {"dataHex", "11 22"}}}}
          .dump(),
      "application/json");
  CHECK(startTxRes && startTxRes->status == 200);
  auto stopTxRes = cli.Post(("/api/v1/channels/" + chId + "/can/tx-task/stop").c_str(), authHdrs, "",
                            "application/json");
  CHECK(stopTxRes && stopTxRes->status == 200);

  const std::filesystem::path httpCapPath =
      std::filesystem::temp_directory_path() / "edt_http_can_capture_test.csv";
  std::error_code ec;
  std::filesystem::remove(httpCapPath, ec);
  auto capStartRes = cli.Post(
      ("/api/v1/channels/" + chId + "/can/capture/start").c_str(), authHdrs,
      Json{{"format", "csv"}, {"maxFileSizeMb", 1}, {"path", httpCapPath.u8string()}}.dump(),
      "application/json");
  CHECK(capStartRes && capStartRes->status == 200);
  auto capStopRes = cli.Post(("/api/v1/channels/" + chId + "/can/capture/stop").c_str(), authHdrs, "",
                             "application/json");
  CHECK(capStopRes && capStopRes->status == 200);
  std::filesystem::remove(httpCapPath, ec);

  auto detStartRes = cli.Post(
      ("/api/v1/channels/" + chId + "/can/detect-baud/start").c_str(), authHdrs,
      Json{{"subChannel", 0}, {"mode", "quick"}, {"detectCanFd", false}, {"dwellMs", 100}}.dump(),
      "application/json");
  CHECK(detStartRes && detStartRes->status == 200);
  auto detStopRes = cli.Post(("/api/v1/channels/" + chId + "/can/detect-baud/stop").c_str(), authHdrs,
                             "", "application/json");
  CHECK(detStopRes && detStopRes->status == 200);

  auto closeRes = cli.Post(("/api/v1/channels/" + chId + "/close").c_str(), authHdrs, "", "application/json");
  CHECK(closeRes && closeRes->status == 200);

  eng.shutdown();
  svr.stop();
}

EDT_TEST(engine_canfd_tx_scheduler_zero_ms_and_group_send) {
  auto fw = std::make_shared<VirtualZqwlFirmwareState>();
  engine::Options opt;
  opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
      -> std::unique_ptr<hal::Transport> {
    return hal::makeNativeZqwlCanTransport(std::get<project::CanFdSettings>(ch.settings),
                                           std::make_unique<VirtualZqwlStream>(fw));
  };
  engine::Engine eng(std::move(opt));
  Json def = make2ChCanChannelDef();
  def["expectedRevision"] = "1";
  const ApiResult created = eng.createChannel(def);
  CHECK_EQ(created.status, 201);
  const std::string chId = created.body.at("channel").at("id").get<std::string>();
  CHECK_EQ(eng.openChannel(chId).status, 200);

  uint64_t evCursor = 0;
  std::vector<Json> evBag;

  // 1. 0 ms full-speed single TX with ID & data increment (5 frames)
  const ApiResult singleStart = eng.canStartTxTask(
      chId, Json{{"mode", "single"},
                 {"periodMs", 0},
                 {"repeatCount", 5},
                 {"idIncrement", true},
                 {"dataIncrement", true},
                 {"frame",
                  {{"channelIndex", 0},
                   {"id", 0x100},
                   {"canfd", true},
                   {"brs", true},
                   {"dlc", 4},
                   {"dataHex", "FF 00 00 00"}}}});
  CHECK_EQ(singleStart.status, 200);
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [&](const std::vector<Json>& events) {
    for (const auto& e : events) {
      if (e.at("type") == "can.txTask" && e.at("channelId") == chId && e.at("running") == Json(false) &&
          e.at("sentFrames") == Json("5"))
        return true;
    }
    return false;
  }));
  {
    std::lock_guard<std::mutex> lock(fw->mu);
    CHECK_EQ(fw->receivedTxFrames.size(), size_t(5));
    CHECK_EQ(fw->receivedTxFrames[0].id, 0x100u);
    CHECK_EQ(fw->receivedTxFrames[4].id, 0x104u);
    CHECK_EQ(fw->receivedTxFrames[1].data[0], 0x00u);
    CHECK_EQ(fw->receivedTxFrames[1].data[1], 0x01u);
    fw->receivedTxFrames.clear();
  }

  // 2. Group send with 2 enabled items + 1 disabled item, repeatCount = 2 -> 4 frames
  const ApiResult grpStart = eng.canStartTxTask(
      chId,
      Json{{"mode", "group"},
           {"periodMs", 5},
           {"repeatCount", 2},
           {"items",
            Json::array({
                {{"enabled", true}, {"channelIndex", 0}, {"id", 0x201}, {"dlc", 2}, {"dataHex", "01 02"}, {"delayMs", 2}},
                {{"enabled", false}, {"channelIndex", 0}, {"id", 0x799}, {"dlc", 1}, {"dataHex", "EE"}, {"delayMs", 0}},
                {{"enabled", true}, {"channelIndex", 1}, {"id", 0x202}, {"dlc", 2}, {"dataHex", "03 04"}, {"delayMs", 0}},
            })}});
  CHECK_EQ(grpStart.status, 200);
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [&](const std::vector<Json>& events) {
    for (const auto& e : events) {
      if (e.at("type") == "can.txTask" && e.at("channelId") == chId && e.at("running") == Json(false) &&
          e.at("sentFrames") == Json("4"))
        return true;
    }
    return false;
  }));
  {
    std::lock_guard<std::mutex> lock(fw->mu);
    CHECK_EQ(fw->receivedTxFrames.size(), size_t(4));
    CHECK_EQ(fw->receivedTxFrames[0].id, 0x201u);
    CHECK_EQ(fw->receivedTxFrames[1].id, 0x202u);
  }

  // 3. Continuous group send stopped cleanly
  const ApiResult contStart = eng.canStartTxTask(
      chId, Json{{"mode", "group"},
                 {"periodMs", 5},
                 {"repeatCount", -1},
                 {"items",
                  Json::array({{{"enabled", true}, {"channelIndex", 0}, {"id", 0x300}, {"dlc", 1}, {"dataHex", "AA"}, {"delayMs", 0}}})}});
  CHECK_EQ(contStart.status, 200);
  const ApiResult stopped = eng.canStopTxTask(chId);
  CHECK_EQ(stopped.status, 200);
  CHECK_EQ(stopped.body.at("txTask").at("running"), Json(false));

  CHECK_EQ(eng.closeChannel(chId).status, 200);
  eng.shutdown();
}

EDT_TEST(engine_canfd_realtime_disk_capture_csv_and_txt) {
  auto fw = std::make_shared<VirtualZqwlFirmwareState>();
  engine::Options opt;
  opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
      -> std::unique_ptr<hal::Transport> {
    return hal::makeNativeZqwlCanTransport(std::get<project::CanFdSettings>(ch.settings),
                                           std::make_unique<VirtualZqwlStream>(fw));
  };
  engine::Engine eng(std::move(opt));
  Json def = make2ChCanChannelDef();
  def["expectedRevision"] = "1";
  const ApiResult created = eng.createChannel(def);
  CHECK_EQ(created.status, 201);
  const std::string chId = created.body.at("channel").at("id").get<std::string>();
  CHECK_EQ(eng.openChannel(chId).status, 200);

  const std::filesystem::path csvPath =
      std::filesystem::temp_directory_path() / "edt_can_capture_unit_test.csv";
  const std::filesystem::path txtPath =
      std::filesystem::temp_directory_path() / "edt_can_capture_unit_test.txt";
  std::error_code ec;
  std::filesystem::remove(csvPath, ec);
  std::filesystem::remove(txtPath, ec);

  CHECK_EQ(eng.canStartCapture(chId, Json{{"format", "csv"}, {"maxFileSizeMb", 10}, {"path", csvPath.u8string()}}).status,
           200);
  uint64_t evCursor = 0;
  std::vector<Json> evBag;
  zqwl::CanFrame rxF;
  rxF.channel = 0;
  rxF.id = 0x1AB;
  rxF.protocol = zqwl::Protocol::CanFd;
  rxF.brs = true;
  rxF.dlc = 4;
  rxF.data = {0xDE, 0xAD, 0xBE, 0xEF};
  fw->injectRxFrame(rxF);
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [&](const std::vector<Json>& events) {
    for (const auto& e : events) {
      if (e.at("type") == "can.frame" && e.at("channelId") == chId && e.at("id") == Json(0x1AB))
        return true;
    }
    return false;
  }));
  CHECK_EQ(eng.sendCanFrame(chId, Json{{"channelIndex", 0}, {"id", 0x2CD}, {"dlc", 2}, {"dataHex", "12 34"}}).status,
           200);
  const ApiResult stopCsv = eng.canStopCapture(chId);
  CHECK_EQ(stopCsv.status, 200);
  CHECK_EQ(stopCsv.body.at("capture").at("active"), Json(false));
  CHECK_EQ(stopCsv.body.at("capture").at("savedFrames"), Json("2"));

  {
    std::ifstream ifs(csvPath, std::ios::binary);
    CHECK(ifs.good());
    const std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    CHECK(content.rfind("\xEF\xBB\xBF", 0) == 0);
    CHECK(content.find("0x1AB") != std::string::npos);
    CHECK(content.find("0x2CD") != std::string::npos);
  }
  std::filesystem::remove(csvPath, ec);

  // TXT capture smoke check
  CHECK_EQ(eng.canStartCapture(chId, Json{{"format", "txt"}, {"path", txtPath.u8string()}}).status, 200);
  rxF.id = 0x555;
  fw->injectRxFrame(rxF);
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [&](const std::vector<Json>& events) {
    for (const auto& e : events) {
      if (e.at("type") == "can.frame" && e.at("channelId") == chId && e.at("id") == Json(0x555))
        return true;
    }
    return false;
  }));
  const ApiResult stopTxt = eng.canStopCapture(chId);
  CHECK_EQ(stopTxt.status, 200);
  {
    std::ifstream ifs(txtPath, std::ios::binary);
    CHECK(ifs.good());
    const std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    CHECK(content.find("0x555") != std::string::npos);
  }
  std::filesystem::remove(txtPath, ec);

  CHECK_EQ(eng.closeChannel(chId).status, 200);
  eng.shutdown();
}

EDT_TEST(engine_canfd_baudrate_auto_detection_quick_and_cancel) {
  auto fw = std::make_shared<VirtualZqwlFirmwareState>();
  // 500 kbps arb (code 2) / 2 Mbps data (code 2) => 0x22
  fw->autoReplyOnBaudCode = 0x22;
  engine::Options opt;
  opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
      -> std::unique_ptr<hal::Transport> {
    return hal::makeNativeZqwlCanTransport(std::get<project::CanFdSettings>(ch.settings),
                                           std::make_unique<VirtualZqwlStream>(fw));
  };
  engine::Engine eng(std::move(opt));
  Json def = make2ChCanChannelDef();
  def["expectedRevision"] = "1";
  const ApiResult created = eng.createChannel(def);
  CHECK_EQ(created.status, 201);
  const std::string chId = created.body.at("channel").at("id").get<std::string>();
  CHECK_EQ(eng.openChannel(chId).status, 200);

  uint64_t evCursor = 0;
  std::vector<Json> evBag;
  const ApiResult detStart = eng.canStartBaudDetect(
      chId, Json{{"subChannel", 0}, {"mode", "quick"}, {"detectCanFd", true}, {"dwellMs", 120}});
  CHECK_EQ(detStart.status, 200);
  CHECK(waitForCondition(eng.hub(), evCursor, evBag, [&](const std::vector<Json>& events) {
    for (const auto& e : events) {
      if (e.at("type") == "can.detect" && e.at("channelId") == chId && e.at("running") == Json(false) &&
          e.at("done") == Json(true))
        return true;
    }
    return false;
  }));
  bool found500k = false;
  for (const auto& e : evBag) {
    if (e.at("type") == "can.detect" && e.at("done") == Json(true) && e.at("matched") == Json(true)) {
      const auto& matches = e.at("matches");
      if (!matches.empty() && matches[0].at("arbBaud") == Json(500000) &&
          matches[0].at("dataBaud") == Json(2000000)) {
        found500k = true;
      }
    }
  }
  CHECK(found500k);

  // Full BRP scan cancellation test (no reply injected)
  {
    std::lock_guard<std::mutex> lock(fw->mu);
    fw->autoReplyOnBaudCode.reset();
  }
  const ApiResult fullStart = eng.canStartBaudDetect(
      chId, Json{{"subChannel", 0}, {"mode", "full"}, {"brpMin", 1}, {"brpMax", 8}, {"dwellMs", 150}});
  CHECK_EQ(fullStart.status, 200);
  const ApiResult stopped = eng.canStopBaudDetect(chId);
  CHECK_EQ(stopped.status, 200);
  CHECK_EQ(stopped.body.at("detect").at("running"), Json(false));
  CHECK_EQ(stopped.body.at("detect").at("cancelled"), Json(true));

  CHECK_EQ(eng.closeChannel(chId).status, 200);
  eng.shutdown();
}

EDT_TEST(engine_canfd_handshake_failure_heartbeat_gate_and_non_iso) {
  // 1. Silent handshake must fail cleanly with handshake_failed instead of false open!
  {
    auto fw = std::make_shared<VirtualZqwlFirmwareState>();
    fw->silentHandshake = true;
    engine::Options opt;
    opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
        -> std::unique_ptr<hal::Transport> {
      return hal::makeNativeZqwlCanTransport(std::get<project::CanFdSettings>(ch.settings),
                                             std::make_unique<VirtualZqwlStream>(fw));
    };
    engine::Engine eng(std::move(opt));
    Json def = make2ChCanChannelDef();
    def["expectedRevision"] = "1";
    const ApiResult created = eng.createChannel(def);
    CHECK_EQ(created.status, 201);
    const std::string chId = created.body.at("channel").at("id").get<std::string>();
    const ApiResult opened = eng.openChannel(chId);
    CHECK(opened.status == 200 || opened.status == 202);
    const std::string opId = opened.body.at("operation").at("id").get<std::string>();
    if (opened.status == 200) {
      CHECK_EQ(opened.body.at("operation").at("state"), Json("failed"));
      CHECK_EQ(opened.body.at("operation").at("error").at("code"), Json("handshake_failed"));
    } else {
      uint64_t cursor = 0;
      std::vector<Json> bag;
      CHECK(waitForCondition(
          eng.hub(), cursor, bag,
          [&](const std::vector<Json>& events) {
            for (const auto& e : events) {
              if (e.value("type", "") == "operation" && e.contains("operation")) {
                const auto& op = e.at("operation");
                if (op.value("id", "") == opId && op.value("state", "") == "failed" &&
                    op.contains("error") && !op.at("error").is_null() &&
                    op.at("error").value("code", "") == "handshake_failed") {
                  return true;
                }
              }
            }
            return false;
          },
          3500));
    }
    CHECK_EQ(eng.closeChannel(chId).status, 200);
    eng.shutdown();
  }

  // 2. Non-ISO CANFD + Heartbeat reporting open == false blocks TX loudly
  {
    auto fw = std::make_shared<VirtualZqwlFirmwareState>();
    engine::Options opt;
    opt.transportFactory = [fw](const project::Channel& ch, std::atomic<uint64_t>*)
        -> std::unique_ptr<hal::Transport> {
      return hal::makeNativeZqwlCanTransport(std::get<project::CanFdSettings>(ch.settings),
                                             std::make_unique<VirtualZqwlStream>(fw));
    };
    engine::Engine eng(std::move(opt));
    Json def = make2ChCanChannelDef();
    def["settings"]["channels"][0]["canfdStandard"] = "nonIso";
    def["settings"]["channels"][1]["protocol"] = "can";
    def["expectedRevision"] = "1";
    const ApiResult created = eng.createChannel(def);
    CHECK_EQ(created.status, 201);
    const std::string chId = created.body.at("channel").at("id").get<std::string>();
    CHECK_EQ(eng.openChannel(chId).status, 200);

    {
      std::lock_guard<std::mutex> lock(fw->mu);
      CHECK(!fw->receivedDevConfigs.empty());
      const auto& lastCfg = fw->receivedDevConfigs.back();
      CHECK_EQ(lastCfg.channels[0].canTypeFilter,
               uint8_t(zqwl::kDevCanTypeFdBit | zqwl::kDevCanNonIsoBit));
      CHECK_EQ(lastCfg.channels[1].canTypeFilter, uint8_t{0x00});
    }

    // Sub-case A: V1.1 18-byte heartbeat with status_bus = 0x00 (no open flags, UCANFD-100 style)
    // must keep CAN0 TX enabled and deliver the frame cleanly.
    uint64_t cursor = 0;
    std::vector<Json> bag;
    fw->injectHeartbeat2ChV11(0x00, 0x00, 0, 0);
    CHECK(waitForCondition(eng.hub(), cursor, bag, [&](const std::vector<Json>& events) {
      for (const auto& e : events) {
        if (e.value("type", "") == "can.status") return true;
      }
      return false;
    }));
    const ApiResult txV11Allowed = eng.sendCanFrame(
        chId, Json{{"channelIndex", 0}, {"id", 0x110}, {"dlc", 2}, {"dataHex", "AA BB"}});
    CHECK_EQ(txV11Allowed.status, 200);
    CHECK_EQ(txV11Allowed.body.at("operation").at("state"), Json("succeeded"));
    {
      std::lock_guard<std::mutex> lock(fw->mu);
      CHECK(!fw->receivedTxFrames.empty());
      CHECK_EQ(fw->receivedTxFrames.back().id, uint32_t{0x110});
    }

    // Sub-case B: Heartbeat explicitly reporting open flags (ch0=false, ch1=true) blocks ch0 TX loudly
    fw->injectHeartbeat2Ch(false, true, zqwl::BusState::Normal, zqwl::BusState::Normal, 0, 0, 0, 0);
    CHECK(waitForCondition(eng.hub(), cursor, bag, [&](const std::vector<Json>& events) {
      for (const auto& e : events) {
        if (e.value("type", "") == "can.status" && e.contains("subChannels") &&
            e.at("subChannels").is_array() && !e.at("subChannels").empty() &&
            e.at("subChannels")[0].value("open", true) == false)
          return true;
      }
      return false;
    }));

    const ApiResult txBlocked = eng.sendCanFrame(
        chId, Json{{"channelIndex", 0}, {"id", 0x111}, {"dlc", 2}, {"dataHex", "01 02"}});
    CHECK_EQ(txBlocked.status, 200);
    CHECK_EQ(txBlocked.body.at("operation").at("state"), Json("failed"));
    CHECK_EQ(txBlocked.body.at("operation").at("error").at("code"), Json("invalid_state"));

    CHECK_EQ(eng.closeChannel(chId).status, 200);
    eng.shutdown();
  }
}

EDT_TEST_MAIN()
