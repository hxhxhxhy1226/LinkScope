// CAN / CANFD channel operations, live control jobs and 60 MHz baudrate calculator.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "core/bytes.h"
#include "core/clock.h"
#include "core/engine_internal.h"
#include "protocol/zqwl_canfd.h"

namespace edt::engine {
namespace {

hal::Error halError(const char* code, std::string message) {
  hal::Error e;
  e.code = code;
  e.message = std::move(message);
  return e;
}

ops::OpError opError(const hal::Error& e) {
  ops::OpError o;
  o.code = e.code;
  o.message = e.message;
  return o;
}

const char* busStateStr(zqwl::BusState s) {
  switch (s) {
    case zqwl::BusState::Normal: return "normal";
    case zqwl::BusState::Warning: return "warning";
    case zqwl::BusState::Passive: return "passive";
    case zqwl::BusState::BusOff: return "busOff";
  }
  return "normal";
}

const char* txModeStr(zqwl::TransmitMode m) {
  switch (m) {
    case zqwl::TransmitMode::Normal: return "normal";
    case zqwl::TransmitMode::SingleShot: return "singleShot";
    case zqwl::TransmitMode::SelfTest: return "selfTest";
    case zqwl::TransmitMode::SingleSelfTest: return "singleSelfTest";
  }
  return "normal";
}

std::optional<zqwl::TransmitMode> parseTxMode(std::string_view s) {
  if (s == "normal") return zqwl::TransmitMode::Normal;
  if (s == "singleShot") return zqwl::TransmitMode::SingleShot;
  if (s == "selfTest") return zqwl::TransmitMode::SelfTest;
  if (s == "singleSelfTest") return zqwl::TransmitMode::SingleSelfTest;
  return std::nullopt;
}

int64_t asInt64(const Json& v) {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    constexpr uint64_t kMax = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    return u > kMax ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(u);
  }
  return v.get<int64_t>();
}

std::optional<ApiError> readIntRange(const Json& body, const char* key, bool required, int64_t lo,
                                     int64_t hi, std::optional<int64_t>& out) {
  const auto it = body.find(key);
  if (it == body.end()) {
    if (required) return invalidRequest(key, std::string("缺少 ") + key);
    return std::nullopt;
  }
  if (!it->is_number_integer()) return invalidRequest(key, std::string(key) + " 应为整数");
  const int64_t v = asInt64(*it);
  if (v < lo || v > hi) {
    return invalidField(key, std::string(key) + " 应在 " + std::to_string(lo) + " 到 " +
                                 std::to_string(hi) + " 之间");
  }
  out = v;
  return std::nullopt;
}

std::optional<ApiError> readOptBool(const Json& body, const char* key, bool defaultVal, bool& out) {
  out = defaultVal;
  const auto it = body.find(key);
  if (it == body.end()) return std::nullopt;
  if (!it->is_boolean()) return invalidRequest(key, std::string(key) + " 应为布尔值");
  out = it->get<bool>();
  return std::nullopt;
}

std::optional<ApiError> parseTimingJson(const Json& obj, const std::string& prefix,
                                        project::CanBitTimingConfig& out) {
  if (!obj.is_object()) return invalidRequest(prefix, prefix + " 应为对象");
  if (auto k = firstUnknown(obj, {"brp", "tseg1", "tseg2", "sjw"})) {
    return invalidRequest(prefix + "." + *k, *k + "：未知字段");
  }
  std::optional<int64_t> brp, t1, t2, sjw;
  if (auto e = readIntRange(obj, "brp", true, 1, 1024, brp)) return e;
  if (auto e = readIntRange(obj, "tseg1", true, 1, 16, t1)) return e;
  if (auto e = readIntRange(obj, "tseg2", true, 1, 8, t2)) return e;
  if (auto e = readIntRange(obj, "sjw", true, 1, 4, sjw)) return e;
  if (*t2 < *sjw) return invalidField(prefix + ".tseg2", "TSEG2 不能小于 SJW");
  out.brp = static_cast<uint16_t>(*brp);
  out.tseg1 = static_cast<uint8_t>(*t1);
  out.tseg2 = static_cast<uint8_t>(*t2);
  out.sjw = static_cast<uint8_t>(*sjw);
  return std::nullopt;
}

Json candidateJson(const zqwl::BitTimingCandidate& c) {
  Json j = Json::object();
  j["brp"] = c.timing.brp;
  j["tseg1"] = c.timing.tseg1;
  j["tseg2"] = c.timing.tseg2;
  j["sjw"] = c.timing.sjw;
  j["actualBaud"] = c.actualBaud;
  j["samplePointPct"] = c.samplePointPct;
  j["diffPct"] = c.diffPct;
  j["zlgValue"] = c.zlgValueHex;
  return j;
}

Json subChannelArrayJson(const hal::CanDeviceStatus& st) {
  Json arr = Json::array();
  for (uint8_t i = 0; i < st.channelCount && i < 4; ++i) {
    const auto& c = st.channels[i];
    Json sc = Json::object();
    sc["index"] = c.index;
    sc["open"] = c.open;
    sc["busState"] = busStateStr(c.busState);
    sc["txRateFps"] = c.txRateFps;
    sc["rxRateFps"] = c.rxRateFps;
    sc["txErrorCount"] = c.txErrorCount;
    sc["rxErrorCount"] = c.rxErrorCount;
    sc["busLoadPct"] = c.busLoadPct;
    arr.push_back(std::move(sc));
  }
  return arr;
}

std::string formatIdHex(uint32_t id) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%X", id);
  return buf;
}

}  // namespace

Json Engine::Impl::canRuntimeJson(const ChannelRuntime& rt) const {
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->can.active) return nullptr;
  const auto& c = rt.inst->can;
  Json j = Json::object();
  j["driverMode"] = c.driverMode;
  j["channelCount"] = c.channelCount;
  Json dev = Json::object();
  dev["model"] = c.hardwareInfo.model;
  dev["firmwareVersion"] = c.hardwareInfo.firmwareVersion;
  dev["bootVersion"] = c.hardwareInfo.bootVersion;
  dev["serialNumber"] = c.hardwareInfo.serialNumber;
  j["deviceInfo"] = std::move(dev);
  j["repeaterMode"] = hal::toString(c.repeaterMode);
  j["subChannels"] = subChannelArrayJson(c.status);
  j["txTask"] = canTxTaskJson(*rt.inst);
  j["capture"] = canCaptureJson(*rt.inst);
  j["detect"] = canDetectJson(*rt.inst);
  return j;
}

void Engine::Impl::emitCanFrameEvent(ChannelRuntime& rt, const hal::CanFrameEvent& ev,
                                     const std::string& operationId) {
  const auto& f = ev.frame;
  const size_t dataLen = f.type == zqwl::FrameType::Remote ? 0 : f.dlc;
  Json j = Json::object();
  j["channelId"] = rt.id;
  j["subChannel"] = f.channel;
  j["direction"] = ev.isTx ? "tx" : "rx";
  j["protocol"] = f.protocol == zqwl::Protocol::CanFd ? "canfd" : "can";
  j["format"] = f.format == zqwl::FrameFormat::Extended ? "extended" : "standard";
  j["frameType"] = f.type == zqwl::FrameType::Remote ? "remote" : "data";
  j["brs"] = f.brs;
  j["esi"] = f.esi;
  j["txMode"] = txModeStr(f.txMode);
  j["id"] = f.id;
  j["idHex"] = formatIdHex(f.id);
  j["dlc"] = f.dlc;
  j["dataHex"] = dataLen > 0 ? bytes::toHex(f.data.data(), dataLen) : std::string();
  j["data"] = dataLen > 0 ? bytes::toBase64(f.data.data(), dataLen) : std::string();
  j["echoed"] = ev.echoed;
  j["deviceTimestampUs"] = std::to_string(ev.deviceTimestampUs);
  j["operationId"] = operationId.empty() ? Json(nullptr) : Json(operationId);
  emit("can.frame", std::move(j));
}

// ------------------------------------------------------------ workers ----

void Engine::Impl::runCanSend(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  hal::CanTransport* ct = rt.inst->transport->asCanTransport();
  if (!ct) {
    opFinish(seq, ops::State::Failed, nullptr,
             opError(halError("unsupported", "当前通道不是 CAN/CANFD 通道")), std::nullopt);
    return;
  }
  opRunning(seq);
  Instance* inst = rt.inst.get();
  rt.inflightSeq = seq;
  const zqwl::CanFrame frame = job.canFrame;
  lock.unlock();
  std::optional<hal::Error> err;
  try {
    err = ct->sendCanFrame(frame);
  } catch (...) {
    err = halError("io_error", "发送 CAN 帧失败");
  }
  lock.lock();
  rt.inflightSeq = 0;

  if (err) {
    if (err->code == "stopping" || err->code == "cancelled") {
      opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    } else {
      opFinish(seq, ops::State::Failed, nullptr, opError(*err), std::nullopt);
    }
    return;
  }

  const size_t wireBytes = frame.type == zqwl::FrameType::Remote ? 0 : frame.dlc;
  if (runtime(rt.id) == &rt && rt.inst.get() == inst) {
    rt.txBytes += wireBytes;
    ++rt.txEvents;
    hal::CanFrameEvent ev;
    ev.frame = frame;
    ev.isTx = true;
    ev.echoed = false;
    ev.wallUs = clock::wallUs();
    const ops::Operation* op = seq != 0 ? ops.findSeq(seq) : nullptr;
    logCanFrameIfCapturing(*inst, ev);
    emitCanFrameEvent(rt, ev, op ? op->id : std::string());
  }
  Json res = Json::object();
  res["channelIndex"] = frame.channel;
  res["id"] = frame.id;
  res["dlc"] = frame.dlc;
  res["bytesWritten"] = wireBytes;
  opFinish(seq, ops::State::Succeeded, std::move(res), std::nullopt, wireBytes);
}

void Engine::Impl::runCanSubChannelConfig(ChannelRuntime& rt, Job& job,
                                          std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  hal::CanTransport* ct = rt.inst->transport->asCanTransport();
  if (!ct) {
    opFinish(seq, ops::State::Failed, nullptr,
             opError(halError("unsupported", "当前通道不是 CAN/CANFD 通道")), std::nullopt);
    return;
  }
  opRunning(seq);
  Instance* inst = rt.inst.get();
  lock.unlock();
  std::optional<hal::Error> err;
  try {
    err = ct->configureSubChannel(job.canSubChannel, job.canSubConfig, job.canSaveToFlash);
  } catch (...) {
    err = halError("io_error", "配置 CAN 子通道失败");
  }
  hal::CanDeviceStatus latest = ct->latestStatus();
  lock.lock();
  if (err) {
    if (err->code == "stopping" || err->code == "cancelled") {
      opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    } else {
      opFinish(seq, ops::State::Failed, nullptr, opError(*err), std::nullopt);
    }
    return;
  }
  if (runtime(rt.id) == &rt && rt.inst.get() == inst) {
    onCanStatus(rt, *inst, latest, clock::monotonicUs());
  }
  Json res = Json::object();
  res["channelIndex"] = job.canSubChannel;
  res["subChannels"] = subChannelArrayJson(latest);
  opFinish(seq, ops::State::Succeeded, std::move(res), std::nullopt, std::nullopt);
}

void Engine::Impl::runCanSubChannelToggle(ChannelRuntime& rt, Job& job,
                                          std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  hal::CanTransport* ct = rt.inst->transport->asCanTransport();
  if (!ct) {
    opFinish(seq, ops::State::Failed, nullptr,
             opError(halError("unsupported", "当前通道不是 CAN/CANFD 通道")), std::nullopt);
    return;
  }
  opRunning(seq);
  Instance* inst = rt.inst.get();
  const uint8_t count = inst->can.channelCount;
  lock.unlock();
  std::optional<hal::Error> err;
  try {
    if (job.canAllSubChannels) {
      for (uint8_t i = 0; i < count && i < 4; ++i) {
        err = ct->setSubChannelEnabled(i, job.canEnabled, job.canSaveToFlash && (i + 1 == count));
        if (err) break;
      }
    } else {
      err = ct->setSubChannelEnabled(job.canSubChannel, job.canEnabled, job.canSaveToFlash);
    }
  } catch (...) {
    err = halError("io_error", "切换 CAN 子通道状态失败");
  }
  hal::CanDeviceStatus latest = ct->latestStatus();
  lock.lock();
  if (err) {
    if (err->code == "stopping" || err->code == "cancelled") {
      opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    } else {
      opFinish(seq, ops::State::Failed, nullptr, opError(*err), std::nullopt);
    }
    return;
  }
  if (runtime(rt.id) == &rt && rt.inst.get() == inst) {
    onCanStatus(rt, *inst, latest, clock::monotonicUs());
  }
  Json res = Json::object();
  res["subChannels"] = subChannelArrayJson(latest);
  opFinish(seq, ops::State::Succeeded, std::move(res), std::nullopt, std::nullopt);
}

void Engine::Impl::runCanFilters(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  hal::CanTransport* ct = rt.inst->transport->asCanTransport();
  if (!ct) {
    opFinish(seq, ops::State::Failed, nullptr,
             opError(halError("unsupported", "当前通道不是 CAN/CANFD 通道")), std::nullopt);
    return;
  }
  opRunning(seq);
  lock.unlock();
  std::optional<hal::Error> err;
  try {
    err = ct->applyFilters(job.canSubChannel, job.canFilterEnabled, job.canFilters,
                           job.canSaveToFlash);
  } catch (...) {
    err = halError("io_error", "设置 CAN 硬件滤波器失败");
  }
  lock.lock();
  if (err) {
    if (err->code == "stopping" || err->code == "cancelled") {
      opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    } else {
      opFinish(seq, ops::State::Failed, nullptr, opError(*err), std::nullopt);
    }
    return;
  }
  Json res = Json::object();
  res["channelIndex"] = job.canSubChannel;
  res["filterEnabled"] = job.canFilterEnabled;
  res["count"] = job.canFilters.size();
  opFinish(seq, ops::State::Succeeded, std::move(res), std::nullopt, std::nullopt);
}

void Engine::Impl::runCanReset(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  hal::CanTransport* ct = rt.inst->transport->asCanTransport();
  if (!ct) {
    opFinish(seq, ops::State::Failed, nullptr,
             opError(halError("unsupported", "当前通道不是 CAN/CANFD 通道")), std::nullopt);
    return;
  }
  opRunning(seq);
  Instance* inst = rt.inst.get();
  lock.unlock();
  std::optional<hal::Error> err;
  try {
    err = ct->resetDevice();
  } catch (...) {
    err = halError("io_error", "复位 CAN 设备失败");
  }
  hal::CanDeviceStatus latest = ct->latestStatus();
  lock.lock();
  if (err) {
    if (err->code == "stopping" || err->code == "cancelled") {
      opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    } else {
      opFinish(seq, ops::State::Failed, nullptr, opError(*err), std::nullopt);
    }
    return;
  }
  if (runtime(rt.id) == &rt && rt.inst.get() == inst) {
    onCanStatus(rt, *inst, latest, clock::monotonicUs());
  }
  Json res = Json::object();
  res["subChannels"] = subChannelArrayJson(latest);
  opFinish(seq, ops::State::Succeeded, std::move(res), std::nullopt, std::nullopt);
}

void Engine::Impl::runCanRepeater(ChannelRuntime& rt, Job& job,
                                  std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  hal::CanTransport* ct = rt.inst->transport->asCanTransport();
  if (!ct) {
    opFinish(seq, ops::State::Failed, nullptr,
             opError(halError("unsupported", "当前通道不是 CAN/CANFD 通道")), std::nullopt);
    return;
  }
  opRunning(seq);
  Instance* inst = rt.inst.get();
  lock.unlock();
  std::optional<hal::Error> err;
  try {
    err = ct->setRepeaterMode(job.canRepeaterMode);
  } catch (...) {
    err = halError("io_error", "设置 CAN 中继器模式失败");
  }
  lock.lock();
  if (err) {
    opFinish(seq, ops::State::Failed, nullptr, opError(*err), std::nullopt);
    return;
  }
  if (runtime(rt.id) == &rt && rt.inst.get() == inst) {
    inst->can.repeaterMode = job.canRepeaterMode;
  }
  Json res = Json::object();
  res["repeaterMode"] = hal::toString(job.canRepeaterMode);
  opFinish(seq, ops::State::Succeeded, std::move(res), std::nullopt, std::nullopt);
}

// ------------------------------------------------------------ requests ----

ApiResult Engine::sendCanFrame(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"channelIndex", "id", "extended", "remote", "canfd", "brs",
                                   "txMode", "dlc", "dataHex"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }
  std::optional<int64_t> chIdx, idVal, dlcVal;
  bool extended = false, remote = false, canfd = false, brs = false;
  if (auto e = readIntRange(body, "channelIndex", false, 0, 3, chIdx)) return toResult(*e);
  if (auto e = readOptBool(body, "extended", false, extended)) return toResult(*e);
  if (auto e = readOptBool(body, "remote", false, remote)) return toResult(*e);
  if (auto e = readOptBool(body, "canfd", false, canfd)) return toResult(*e);
  if (auto e = readOptBool(body, "brs", false, brs)) return toResult(*e);
  const int64_t maxId = extended ? 0x1FFFFFFFL : 0x7FFL;
  if (auto e = readIntRange(body, "id", true, 0, maxId, idVal)) return toResult(*e);
  if (auto e = readIntRange(body, "dlc", false, 0, 64, dlcVal)) return toResult(*e);

  zqwl::TransmitMode txMode = zqwl::TransmitMode::Normal;
  if (const auto it = body.find("txMode"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("txMode", "txMode 应为字符串"));
    const auto parsed = parseTxMode(it->get_ref<const std::string&>());
    if (!parsed)
      return toResult(
          invalidField("txMode", "txMode 应为 normal、singleShot、selfTest 或 singleSelfTest"));
    txMode = *parsed;
  }

  std::string dataHex;
  if (const auto it = body.find("dataHex"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("dataHex", "dataHex 应为字符串"));
    dataHex = it->get_ref<const std::string&>();
  }
  std::string hexErr;
  const auto decoded = bytes::parseHex(dataHex, &hexErr);
  if (!decoded) return toResult(invalidField("dataHex", "无法按 Hex 解码：" + hexErr));
  if (remote && !decoded->empty()) return toResult(invalidField("dataHex", "远程帧不能携带数据"));
  if (decoded->size() > zqwl::kMaxCanFdPayload)
    return toResult(invalidField("dataHex", "数据长度不能超过 64 字节"));

  uint8_t dlc = 0;
  if (dlcVal) {
    dlc = static_cast<uint8_t>(*dlcVal);
  } else if (!remote) {
    dlc = canfd ? zqwl::normalizeCanFdDlc(decoded->size())
                : static_cast<uint8_t>(std::min<size_t>(decoded->size(), 8));
  }

  if (canfd && remote) return toResult(invalidField("remote", "CANFD 协议不支持远程帧"));
  if (!canfd && brs) return toResult(invalidField("brs", "标准 CAN 帧不能启用 BRS 加速"));
  if (canfd) {
    if (!zqwl::isValidCanFdDlc(dlc))
      return toResult(invalidField("dlc", "CANFD 长度必须为 0–8、12、16、20、24、32、48 或 64"));
  } else if (!zqwl::isValidCanDlc(dlc)) {
    return toResult(invalidField("dlc", "CAN 长度必须在 0–8 之间"));
  }
  if (!remote && decoded->size() > dlc) {
    return toResult(invalidField("dataHex", "数据字节数不能超过帧长度 DLC"));
  }

  zqwl::CanFrame frame;
  frame.channel = static_cast<uint8_t>(chIdx.value_or(0));
  frame.id = static_cast<uint32_t>(*idVal);
  frame.format = extended ? zqwl::FrameFormat::Extended : zqwl::FrameFormat::Standard;
  frame.type = remote ? zqwl::FrameType::Remote : zqwl::FrameType::Data;
  frame.protocol = canfd ? zqwl::Protocol::CanFd : zqwl::Protocol::Can;
  frame.brs = brs;
  frame.txMode = txMode;
  frame.dlc = dlc;
  if (!remote && !decoded->empty()) {
    std::copy(decoded->begin(), decoded->end(), frame.data.begin());
  }

  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  if (ch->type() != project::ChannelType::CanFd) {
    return toResult(makeError(501, "unsupported", "只有 CAN/CANFD 通道支持发送 CAN 帧", {},
                              channelId));
  }
  if (rt->state != ChState::Running || !rt->inst)
    return toResult(invalidState(*rt, "通道未运行，不能发送 CAN 帧"));
  const auto& settings = std::get<project::CanFdSettings>(ch->settings);
  if (frame.channel >= settings.channelCount) {
    return channelError(invalidField("channelIndex", "CAN 子通道号超出当前设备通道数"), channelId);
  }
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);

  const uint64_t seq = d.newOp(ops::Kind::CanSend, channelId).seq;
  Job job;
  job.type = Job::Type::CanSend;
  job.opSeq = seq;
  job.canFrame = frame;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

ApiResult Engine::canConfigureSubChannel(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"channelIndex", "enabled", "protocol", "canfdStandard",
                                   "workMode", "arbBaud", "dataBaud", "customBaud", "arbTiming",
                                   "dataTiming", "customBaudString", "resistanceEnabled",
                                   "saveToFlash"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }
  std::optional<int64_t> chIdx, arbBaud, dataBaud;
  if (auto e = readIntRange(body, "channelIndex", true, 0, 3, chIdx)) return toResult(*e);
  bool enabled = true, customBaud = false, resistanceEnabled = false, saveToFlash = false;
  if (auto e = readOptBool(body, "enabled", true, enabled)) return toResult(*e);
  if (auto e = readOptBool(body, "customBaud", false, customBaud)) return toResult(*e);
  if (auto e = readOptBool(body, "resistanceEnabled", false, resistanceEnabled))
    return toResult(*e);
  if (auto e = readOptBool(body, "saveToFlash", false, saveToFlash)) return toResult(*e);

  std::string protocol = "canfd";
  if (const auto it = body.find("protocol"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("protocol", "protocol 应为字符串"));
    protocol = it->get_ref<const std::string&>();
  }
  if (protocol != "can" && protocol != "canfd")
    return toResult(invalidField("protocol", "应为 can 或 canfd"));

  std::string canfdStandard = "iso";
  if (const auto it = body.find("canfdStandard"); it != body.end()) {
    if (!it->is_string())
      return toResult(invalidRequest("canfdStandard", "canfdStandard 应为字符串"));
    canfdStandard = it->get_ref<const std::string&>();
  }
  if (canfdStandard != "iso" && canfdStandard != "nonIso")
    return toResult(invalidField("canfdStandard", "应为 iso 或 nonIso"));

  std::string workMode = "normal";
  if (const auto it = body.find("workMode"); it != body.end()) {
    if (!it->is_string()) return toResult(invalidRequest("workMode", "workMode 应为字符串"));
    workMode = it->get_ref<const std::string&>();
  }
  if (workMode != "normal" && workMode != "listenOnly")
    return toResult(invalidField("workMode", "应为 normal 或 listenOnly"));

  if (auto e = readIntRange(body, "arbBaud", true, 1, 10000000, arbBaud)) return toResult(*e);
  if (!zqwl::arbBaudToCode(static_cast<uint32_t>(*arbBaud)))
    return toResult(invalidField("arbBaud", "仲裁域波特率不在预置列表中"));
  if (auto e = readIntRange(body, "dataBaud", true, 1, 10000000, dataBaud)) return toResult(*e);
  if (!zqwl::dataBaudToCode(static_cast<uint32_t>(*dataBaud)))
    return toResult(invalidField("dataBaud", "数据域波特率不在预置列表中"));

  project::CanSubChannelConfig sub;
  sub.enabled = enabled;
  sub.protocol = protocol;
  sub.canfdStandard = canfdStandard;
  sub.workMode = workMode;
  sub.arbBaud = static_cast<uint32_t>(*arbBaud);
  sub.dataBaud = static_cast<uint32_t>(*dataBaud);
  sub.customBaud = customBaud;
  sub.resistanceEnabled = resistanceEnabled;

  if (customBaud && *chIdx == 3) {
    return toResult(invalidField("customBaud", "CAN3 仅支持常用波特率码，不支持自定义波特率"));
  }
  if (const auto it = body.find("arbTiming"); it != body.end()) {
    if (auto e = parseTimingJson(*it, "arbTiming", sub.arbTiming)) return toResult(*e);
  } else if (customBaud) {
    return toResult(invalidRequest("arbTiming", "缺少 arbTiming"));
  }
  if (const auto it = body.find("dataTiming"); it != body.end()) {
    if (auto e = parseTimingJson(*it, "dataTiming", sub.dataTiming)) return toResult(*e);
  } else if (customBaud) {
    return toResult(invalidRequest("dataTiming", "缺少 dataTiming"));
  }
  if (const auto it = body.find("customBaudString"); it != body.end()) {
    if (!it->is_string())
      return toResult(invalidRequest("customBaudString", "customBaudString 应为字符串"));
    sub.customBaudString = it->get_ref<const std::string&>();
    if (sub.customBaudString.size() > 128)
      return toResult(invalidField("customBaudString", "customBaudString 不能超过 128 个字符"));
  }

  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  if (ch->type() != project::ChannelType::CanFd) {
    return toResult(makeError(501, "unsupported", "只有 CAN/CANFD 通道支持子通道配置", {},
                              channelId));
  }
  if (rt->state != ChState::Running || !rt->inst)
    return toResult(invalidState(*rt, "通道未运行，不能实时修改子通道参数"));
  const auto& settings = std::get<project::CanFdSettings>(ch->settings);
  if (*chIdx >= settings.channelCount) {
    return channelError(invalidField("channelIndex", "CAN 子通道号超出当前设备通道数"), channelId);
  }
  if (settings.driverMode == "native") {
    if (sub.canfdStandard == "nonIso") {
      return channelError(
          invalidField("canfdStandard", "原生串口协议模式不支持 Non-ISO，请切换为 zlgcan DLL 模式"),
          channelId);
    }
    if (sub.workMode == "listenOnly") {
      return channelError(
          invalidField("workMode", "原生串口协议模式不支持只听模式，请切换为 zlgcan DLL 模式"),
          channelId);
    }
  }
  if (static_cast<size_t>(*chIdx) < settings.channels.size()) {
    sub.filterEnabled = settings.channels[static_cast<size_t>(*chIdx)].filterEnabled;
    sub.filters = settings.channels[static_cast<size_t>(*chIdx)].filters;
  }
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);

  const uint64_t seq = d.newOp(ops::Kind::CanControl, channelId).seq;
  Job job;
  job.type = Job::Type::CanSubChannelConfig;
  job.opSeq = seq;
  job.canSubChannel = static_cast<uint8_t>(*chIdx);
  job.canSubConfig = std::move(sub);
  job.canSaveToFlash = saveToFlash;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

ApiResult Engine::canControlSubChannel(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"action", "channelIndex", "saveToFlash"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }
  const auto actIt = body.find("action");
  if (actIt == body.end()) return toResult(invalidRequest("action", "缺少 action"));
  if (!actIt->is_string()) return toResult(invalidRequest("action", "action 应为字符串"));
  const std::string& action = actIt->get_ref<const std::string&>();
  const bool single = (action == "start" || action == "stop");
  const bool all = (action == "startAll" || action == "stopAll");
  const bool reset = (action == "reset");
  if (!single && !all && !reset) {
    return toResult(
        invalidField("action", "action 应为 start、stop、startAll、stopAll 或 reset"));
  }
  std::optional<int64_t> chIdx;
  if (auto e = readIntRange(body, "channelIndex", single, 0, 3, chIdx)) return toResult(*e);
  bool saveToFlash = false;
  if (auto e = readOptBool(body, "saveToFlash", false, saveToFlash)) return toResult(*e);

  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  if (ch->type() != project::ChannelType::CanFd) {
    return toResult(
        makeError(501, "unsupported", "只有 CAN/CANFD 通道支持子通道启停与复位", {}, channelId));
  }
  if (rt->state != ChState::Running || !rt->inst)
    return toResult(invalidState(*rt, "通道未运行"));
  const auto& settings = std::get<project::CanFdSettings>(ch->settings);
  if (single && *chIdx >= settings.channelCount) {
    return channelError(invalidField("channelIndex", "CAN 子通道号超出当前设备通道数"), channelId);
  }
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);

  const uint64_t seq = d.newOp(ops::Kind::CanControl, channelId).seq;
  Job job;
  job.opSeq = seq;
  if (reset) {
    job.type = Job::Type::CanReset;
  } else {
    job.type = Job::Type::CanSubChannelToggle;
    job.canSubChannel = static_cast<uint8_t>(chIdx.value_or(0));
    job.canAllSubChannels = all;
    job.canEnabled = (action == "start" || action == "startAll");
    job.canSaveToFlash = saveToFlash;
  }
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

ApiResult Engine::canApplyFilters(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"channelIndex", "filterEnabled", "filters", "saveToFlash"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }
  std::optional<int64_t> chIdx;
  if (auto e = readIntRange(body, "channelIndex", true, 0, 3, chIdx)) return toResult(*e);
  const auto enIt = body.find("filterEnabled");
  if (enIt == body.end()) return toResult(invalidRequest("filterEnabled", "缺少 filterEnabled"));
  if (!enIt->is_boolean()) return toResult(invalidRequest("filterEnabled", "filterEnabled 应为布尔值"));
  const bool filterEnabled = enIt->get<bool>();
  const auto fltIt = body.find("filters");
  if (fltIt == body.end()) return toResult(invalidRequest("filters", "缺少 filters"));
  if (!fltIt->is_array()) return toResult(invalidRequest("filters", "filters 应为数组"));
  if (fltIt->size() > zqwl::kMaxFiltersPerChannel) {
    return toResult(invalidField("filters", "每个通道最多支持 14 组硬件滤波器"));
  }
  bool saveToFlash = false;
  if (auto e = readOptBool(body, "saveToFlash", false, saveToFlash)) return toResult(*e);

  std::vector<project::CanFilterRule> rules;
  rules.reserve(fltIt->size());
  for (size_t i = 0; i < fltIt->size(); ++i) {
    const Json& item = (*fltIt)[i];
    const std::string path = "filters[" + std::to_string(i) + "]";
    if (!item.is_object()) return toResult(invalidRequest(path, path + " 应为对象"));
    if (auto k = firstUnknown(item, {"enabled", "extended", "acceptId", "mask"})) {
      return toResult(invalidRequest(path + "." + *k, *k + "：未知字段"));
    }
    project::CanFilterRule r;
    const auto eIt = item.find("enabled");
    const auto xIt = item.find("extended");
    if (eIt == item.end()) return toResult(invalidRequest(path + ".enabled", "缺少 enabled"));
    if (!eIt->is_boolean()) return toResult(invalidRequest(path + ".enabled", "enabled 应为布尔值"));
    if (xIt == item.end()) return toResult(invalidRequest(path + ".extended", "缺少 extended"));
    if (!xIt->is_boolean())
      return toResult(invalidRequest(path + ".extended", "extended 应为布尔值"));
    r.enabled = eIt->get<bool>();
    r.extended = xIt->get<bool>();
    const int64_t maxId = r.extended ? 0x1FFFFFFFL : 0x7FFL;
    std::optional<int64_t> acc, mask;
    if (auto e = readIntRange(item, "acceptId", true, 0, maxId, acc)) return toResult(*e);
    if (auto e = readIntRange(item, "mask", true, 0, maxId, mask)) return toResult(*e);
    r.acceptId = static_cast<uint32_t>(*acc);
    r.mask = static_cast<uint32_t>(*mask);
    rules.push_back(r);
  }

  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  if (ch->type() != project::ChannelType::CanFd) {
    return toResult(
        makeError(501, "unsupported", "只有 CAN/CANFD 通道支持硬件滤波器", {}, channelId));
  }
  if (rt->state != ChState::Running || !rt->inst)
    return toResult(invalidState(*rt, "通道未运行，不能设置滤波器"));
  const auto& settings = std::get<project::CanFdSettings>(ch->settings);
  if (*chIdx >= settings.channelCount) {
    return channelError(invalidField("channelIndex", "CAN 子通道号超出当前设备通道数"), channelId);
  }
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);

  const uint64_t seq = d.newOp(ops::Kind::CanControl, channelId).seq;
  Job job;
  job.type = Job::Type::CanFilters;
  job.opSeq = seq;
  job.canSubChannel = static_cast<uint8_t>(*chIdx);
  job.canFilterEnabled = filterEnabled;
  job.canFilters = std::move(rules);
  job.canSaveToFlash = saveToFlash;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

ApiResult Engine::canSetRepeater(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"mode"})) return toResult(invalidRequest(*k, *k + "：未知字段"));
  const auto mIt = body.find("mode");
  if (mIt == body.end()) return toResult(invalidRequest("mode", "缺少 mode"));
  if (!mIt->is_string()) return toResult(invalidRequest("mode", "mode 应为字符串"));
  const auto mode = hal::canRepeaterModeFromString(mIt->get_ref<const std::string&>());
  if (!mode) {
    return toResult(
        invalidField("mode", "mode 应为 disabled、ch0ToCh1、ch1ToCh0 或 bidirectional"));
  }

  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  if (ch->type() != project::ChannelType::CanFd) {
    return toResult(makeError(501, "unsupported", "只有 CAN/CANFD 通道支持中继器", {}, channelId));
  }
  if (rt->state != ChState::Running || !rt->inst)
    return toResult(invalidState(*rt, "通道未运行，不能设置中继器"));
  const auto& settings = std::get<project::CanFdSettings>(ch->settings);
  if (settings.channelCount < 2 && *mode != hal::CanRepeaterMode::Disabled) {
    return toResult(makeError(501, "unsupported", "只有双通道及以上的 CAN 设备支持中继器功能", {},
                              channelId));
  }
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);

  const uint64_t seq = d.newOp(ops::Kind::CanControl, channelId).seq;
  Job job;
  job.type = Job::Type::CanRepeater;
  job.opSeq = seq;
  job.canRepeaterMode = *mode;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

ApiResult Engine::canCalculateBaud(const Json& body) {
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"arbBaud", "dataBaud", "arbSjw", "dataSjw", "requireTseg2GeSjw",
                                   "maxDiffPct", "customBaudString"})) {
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  }

  if (const auto sIt = body.find("customBaudString"); sIt != body.end() && body.size() == 1) {
    if (!sIt->is_string())
      return toResult(invalidRequest("customBaudString", "customBaudString 应为字符串"));
    zqwl::BitTiming arb{};
    zqwl::BitTiming data{};
    if (!zqwl::parseZlgCustomBaudString(sIt->get_ref<const std::string&>(), arb, data)) {
      return toResult(
          invalidField("customBaudString", "无法解析自定义波特率字符串，格式应包含 (60,XXXXXXXX,XXXXXXXX)"));
    }
    Json out = Json::object();
    out["clockHz"] = zqwl::kZqwlClockHz;
    out["arbTiming"] = {{"brp", arb.brp},
                        {"tseg1", arb.tseg1},
                        {"tseg2", arb.tseg2},
                        {"sjw", arb.sjw},
                        {"actualBaud", zqwl::actualBaud(arb)},
                        {"samplePointPct", zqwl::samplePointPct(arb)}};
    out["dataTiming"] = {{"brp", data.brp},
                         {"tseg1", data.tseg1},
                         {"tseg2", data.tseg2},
                         {"sjw", data.sjw},
                         {"actualBaud", zqwl::actualBaud(data)},
                         {"samplePointPct", zqwl::samplePointPct(data)}};
    out["customBaudString"] = zqwl::formatZlgCustomBaudString(arb, data);
    return okResult(std::move(out));
  }

  std::optional<int64_t> arbBaud, dataBaud, arbSjw, dataSjw;
  if (auto e = readIntRange(body, "arbBaud", true, 1000, 10000000, arbBaud)) return toResult(*e);
  if (auto e = readIntRange(body, "dataBaud", false, 1000, 10000000, dataBaud)) return toResult(*e);
  if (auto e = readIntRange(body, "arbSjw", false, 1, 4, arbSjw)) return toResult(*e);
  if (auto e = readIntRange(body, "dataSjw", false, 1, 4, dataSjw)) return toResult(*e);
  bool requireTseg2GeSjw = true;
  if (auto e = readOptBool(body, "requireTseg2GeSjw", true, requireTseg2GeSjw)) return toResult(*e);

  double maxDiffPct = 0.5;
  if (const auto it = body.find("maxDiffPct"); it != body.end()) {
    if (!it->is_number()) return toResult(invalidRequest("maxDiffPct", "maxDiffPct 应为数字"));
    maxDiffPct = it->get<double>();
    if (maxDiffPct < 0.0 || maxDiffPct > 10.0)
      return toResult(invalidField("maxDiffPct", "maxDiffPct 应在 0 到 10 之间"));
  }

  const auto arbList = zqwl::calculateBitTimings(
      static_cast<uint32_t>(*arbBaud), static_cast<uint8_t>(arbSjw.value_or(1)), requireTseg2GeSjw,
      maxDiffPct);
  const auto dataList = zqwl::calculateBitTimings(
      static_cast<uint32_t>(dataBaud.value_or(5000000)), static_cast<uint8_t>(dataSjw.value_or(1)),
      requireTseg2GeSjw, maxDiffPct);

  Json arbJson = Json::array();
  for (const auto& c : arbList) arbJson.push_back(candidateJson(c));
  Json dataJson = Json::array();
  for (const auto& c : dataList) dataJson.push_back(candidateJson(c));

  Json out = Json::object();
  out["clockHz"] = zqwl::kZqwlClockHz;
  out["arbCandidates"] = std::move(arbJson);
  out["dataCandidates"] = std::move(dataJson);
  if (!arbList.empty() && !dataList.empty()) {
    out["defaultCustomBaudString"] =
        zqwl::formatZlgCustomBaudString(arbList.front().timing, dataList.front().timing);
  } else {
    out["defaultCustomBaudString"] = nullptr;
  }
  return okResult(std::move(out));
}

}  // namespace edt::engine
