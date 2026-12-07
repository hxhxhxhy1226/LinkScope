// Raw send and Modbus requests (docs/API.md sections 7 and 8): request checks in the
// documented order and the write jobs. runSend and runModbus run on the channel worker
// with the engine lock held and release it only around Transport::write().
#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#include "core/bytes.h"
#include "core/clock.h"
#include "core/engine_internal.h"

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

ApiError invalidData(const std::string& message) {
  return makeError(400, "invalid_data", message, "data");
}

ApiError payloadTooLarge(const std::string& message) {
  return makeError(413, "payload_too_large", message, "data");
}

ApiError modbusBusy(const std::string& channelId) {
  return makeError(409, "modbus_busy", "通道上的 Modbus 交易尚未结束，请等待应答或超时", {},
                   channelId);
}

// requestStop() was called during the write: the user closed the channel or the program exits.
bool isStopping(const std::optional<hal::Error>& e) { return e && e->code == "stopping"; }

// A JSON integer as int64; unsigned values beyond INT64_MAX clamp to INT64_MAX, which is
// outside every documented range.
int64_t asInt(const Json& v) {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    constexpr uint64_t kMax = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    return u > kMax ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(u);
  }
  return v.get<int64_t>();
}

struct IntField {
  bool present = false;
  int64_t value = 0;
};

std::optional<ApiError> readInt(const Json& body, const char* key, IntField& out) {
  const auto it = body.find(key);
  if (it == body.end()) return std::nullopt;
  if (!it->is_number_integer()) return invalidRequest(key, std::string(key) + " 应为整数");
  out.present = true;
  out.value = asInt(*it);
  return std::nullopt;
}

std::optional<ApiError> readBool(const Json& body, const char* key, bool& out) {
  const auto it = body.find(key);
  if (it == body.end()) return std::nullopt;
  if (!it->is_boolean()) return invalidRequest(key, std::string(key) + " 应为布尔值");
  out = it->get<bool>();
  return std::nullopt;
}

// Our request as a frame, for its summary and the tx modbus.frame event.
modbus::Frame requestFrame(modbus::Transport transport, const modbus::Request& req, uint16_t tid,
                           const std::vector<uint8_t>& adu) {
  modbus::Frame f;
  f.transport = transport;
  f.bytes = adu;
  f.status = modbus::FrameStatus::Ok;
  f.role = modbus::Role::Request;
  f.unitId = req.unitId;
  f.functionCode = req.functionCode;
  f.transactionId = tid;
  f.pdu = modbus::buildPdu(req);
  return f;
}

// Where a write went: the transport's answer, else (tcpServer) the connection's peer.
void addRemote(const Instance& inst, uint64_t peerId, const hal::WriteResult& wr, Json& j) {
  std::string address = wr.remoteAddress;
  uint16_t port = wr.remotePort;
  if (address.empty() && inst.type == project::ChannelType::TcpServer) {
    const auto it = inst.peers.find(peerId);
    if (it != inst.peers.end()) {
      address = it->second.peer.remoteAddress;
      port = it->second.peer.remotePort;
    }
  }
  j["remoteAddress"] = address.empty() ? Json(nullptr) : Json(address);
  j["remotePort"] = address.empty() ? Json(nullptr) : Json(port);
}

// A speculative parse must preserve an earlier TCP half frame while leaving the
// confirmed TX stream and its offsets untouched.
Framer copyFramer(const Framer& source) {
  Framer copy;
  if (source.rtu) copy.rtu = std::make_unique<modbus::RtuFramer>(*source.rtu);
  if (source.mbap) copy.mbap = std::make_unique<modbus::MbapFramer>(*source.mbap);
  return copy;
}

void removeConfirmedFrames(std::vector<modbus::Frame>& possible,
                           const std::vector<modbus::Frame>& confirmed) {
  // Framer output is in stream order. Binary search keeps a large raw send from
  // comparing every possible frame with every confirmed frame under the engine lock.
  possible.erase(std::remove_if(possible.begin(), possible.end(), [&](const modbus::Frame& frame) {
    const auto same = std::lower_bound(confirmed.begin(), confirmed.end(), frame.streamOffset,
        [](const modbus::Frame& candidate, uint64_t offset) { return candidate.streamOffset < offset; });
    return same != confirmed.end() && same->streamOffset == frame.streamOffset && same->bytes == frame.bytes;
  }), possible.end());
}

}  // namespace

// The tx data event of a write: the bytes the OS confirmed, even when the write failed
// later. Skipped when the channel was deleted or replaced meanwhile.
void Engine::Impl::emitTxData(ChannelRuntime& rt, const Instance* inst, const Job& job,
                              const hal::WriteResult& wr) {
  if (!inst || runtime(rt.id) != &rt) return;
  const size_t n = std::min(wr.bytesWritten, job.data.size());
  const bool udp = inst->type == project::ChannelType::Udp;
  if (n == 0 && !(udp && !wr.error)) return;  // a zero-length datagram counts as sent
  rt.txBytes += n;
  ++rt.txEvents;
  Json j = Json::object();
  j["channelId"] = rt.id;
  j["direction"] = "tx";
  j["byteCount"] = n;
  j["data"] = bytes::toBase64(job.data.data(), n);
  const ops::Operation* op = job.opSeq != 0 ? ops.findSeq(job.opSeq) : nullptr;
  j["operationId"] = op ? Json(op->id) : Json(nullptr);
  if (inst->type == project::ChannelType::TcpServer) j["peerId"] = peerIdString(job.peerId);
  if (inst->type == project::ChannelType::TcpServer || udp) addRemote(*inst, job.peerId, wr, j);
  emit("data", std::move(j));
}

// ---------------------------------------------------------------- raw send ----

void Engine::Impl::runSend(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), size_t{0});
    return;
  }
  opRunning(seq);
  Instance* inst = rt.inst.get();  // stays valid: only this worker destroys instances
  Framer attemptedTx;
  if (inst->tracker) attemptedTx = copyFramer(inst->tx);
  rt.inflightSeq = seq;
  hal::WriteResult wr;
  lock.unlock();
  try {
    wr = inst->transport->write(job.peerId, job.data.data(), job.data.size());
  } catch (...) {
    wr = hal::WriteResult();
    wr.error = halError("io_error", "写出失败");
    wr.bytesWrittenKnown = false;  // an exception does not prove zero bytes reached I/O
  }
  lock.lock();
  rt.inflightSeq = 0;
  const int64_t now = clock::monotonicUs();
  const size_t n = std::min(wr.bytesWritten, job.data.size());
  wr.bytesWritten = n;
  const std::optional<size_t> finalCount = wr.bytesWrittenKnown ? std::optional<size_t>(n) : std::nullopt;
  emitTxData(rt, inst, job, wr);
  const bool current =
      runtime(rt.id) == &rt && rt.inst.get() == inst && rt.state == ChState::Running;
  std::vector<modbus::Frame> possibleTxFrames;
  if (current && !wr.bytesWrittenKnown && inst->tracker) {
    // Any prefix through the complete attempted buffer may have reached the wire.
    // Record possible requests only for reply isolation, never as confirmed TX.
    attemptedTx.feedWrite(job.data.data(), job.data.size(), now, possibleTxFrames);
  }
  if (current && n > 0) {
    // A Modbus request sent raw is recorded, so a reply to it is reported as late.
    std::vector<modbus::Frame> frames;
    if (inst->type == project::ChannelType::TcpServer) {
      const auto it = inst->peers.find(job.peerId);
      if (it != inst->peers.end()) {
        it->second.tx.feedWrite(job.data.data(), n, now, frames);
        emitPeerFrames(rt, it->second, "tx", frames);
      }
    } else if (inst->tx.active()) {
      inst->tx.feedWrite(job.data.data(), n, now, frames);
      removeConfirmedFrames(possibleTxFrames, frames);
      handleTx(rt, *inst, frames, now);
    }
  }
  if (current && inst->tracker)
    for (const modbus::Frame& frame : possibleTxFrames) inst->tracker->onRawTxFrame(frame, now);
  if (isStopping(wr.error)) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), finalCount);
    return;
  }
  if (!wr.error && (!wr.bytesWrittenKnown || n < job.data.size()))
    wr.error = halError("io_error", wr.bytesWrittenKnown ? "未能写出全部数据" : "无法确定最终写出字节数");
  if (wr.error) {
    opFinish(seq, ops::State::Failed, nullptr, opError(*wr.error), finalCount);
    return;
  }
  Json result = Json::object();
  result["requestedBytes"] = job.data.size();
  result["bytesWritten"] = n;
  if (inst->type == project::ChannelType::TcpServer) result["peerId"] = peerIdString(job.peerId);
  if (inst->type == project::ChannelType::TcpServer || inst->type == project::ChannelType::Udp)
    addRemote(*inst, job.peerId, wr, result);
  opFinish(seq, ops::State::Succeeded, std::move(result), std::nullopt, finalCount);
}

ApiResult Engine::send(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  // The envelope is checked and the data decoded before the lock is taken; the errors are
  // reported in the documented order below.
  std::optional<ApiError> shapeError;
  const Json* encoding = nullptr;
  const Json* data = nullptr;
  const Json* peer = nullptr;
  if (!body.is_object()) {
    shapeError = invalidRequest("", "请求体应为 JSON 对象");
  } else if (auto k = firstUnknown(body, {"encoding", "data", "peerId"})) {
    shapeError = invalidRequest(*k, *k + "：未知字段");
  } else {
    const auto enc = body.find("encoding");
    const auto dat = body.find("data");
    const auto pid = body.find("peerId");
    if (enc == body.end())
      shapeError = invalidRequest("encoding", "缺少 encoding");
    else if (!enc->is_string())
      shapeError = invalidRequest("encoding", "encoding 应为字符串");
    else if (dat == body.end())
      shapeError = invalidRequest("data", "缺少 data");
    else if (!dat->is_string())
      shapeError = invalidRequest("data", "data 应为字符串");
    else if (pid != body.end() && !pid->is_string())
      shapeError = invalidRequest("peerId", "peerId 应为字符串");
    if (!shapeError) {
      encoding = &*enc;
      data = &*dat;
      if (pid != body.end()) peer = &*pid;
    }
  }
  const std::string encodingName = encoding ? encoding->get<std::string>() : std::string();
  const bool knownEncoding = encodingName == "hex" || encodingName == "base64";
  std::optional<std::vector<uint8_t>> decoded;
  std::string decodeError;
  if (data && knownEncoding) {
    const std::string& text = data->get_ref<const std::string&>();
    decoded = encodingName == "hex" ? bytes::parseHex(text, &decodeError)
                                    : bytes::parseBase64(text, &decodeError);
  }
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  if (shapeError) return toResult(*shapeError);
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  const project::ChannelType type = ch->type();
  if (type == project::ChannelType::CanFd) {
    return toResult(
        makeError(501, "unsupported", "CAN/CANFD 通道请使用 CAN 帧发送接口", {}, channelId));
  }
  if (rt->state != ChState::Running || !rt->inst)
    return toResult(invalidState(*rt, "通道未运行，不能发送"));
  if (!knownEncoding)
    return channelError(invalidField("encoding", "encoding 只能是 hex 或 base64"), channelId);
  if (!decoded) return channelError(invalidData("发送数据无法解码：" + decodeError), channelId);
  const bool udp = type == project::ChannelType::Udp;
  if (udp && decoded->size() > kMaxUdpDatagramBytes)
    return channelError(payloadTooLarge("UDP 数据报不能超过 65507 字节"), channelId);
  if (decoded->size() > kMaxSendBytes)
    return channelError(payloadTooLarge("发送数据解码后不能超过 1 MiB"), channelId);
  if (!udp && decoded->empty()) return channelError(invalidData("发送内容不能为空"), channelId);
  uint64_t peerId = 0;
  if (type == project::ChannelType::TcpServer) {
    if (!peer) return channelError(invalidField("peerId", "TCP 服务端通道须指定 peerId"), channelId);
    if (!parsePeerId(peer->get_ref<const std::string&>(), peerId))
      return channelError(invalidField("peerId", "peerId 格式无效"), channelId);
    if (rt->inst->peers.count(peerId) == 0)
      return channelError(makeError(409, "peer_not_connected", "该连接未建立或已断开", "peerId"),
                          channelId);
  } else if (peer) {
    return channelError(invalidField("peerId", "只有 TCP 服务端通道使用 peerId"), channelId);
  }
  if (udp && !std::get<project::UdpSettings>(ch->settings).hasRemote())
    return channelError(makeError(409, "no_remote", "UDP 通道未设置远端地址，只能接收"), channelId);
  if (rt->modbusOpSeq != 0) return toResult(modbusBusy(channelId));
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);
  const uint64_t seq = d.newOp(ops::Kind::Send, channelId).seq;
  Job job;
  job.type = Job::Type::Send;
  job.opSeq = seq;
  job.data = std::move(*decoded);
  job.peerId = peerId;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

// ---------------------------------------------------------------- Modbus ----

void Engine::Impl::runModbus(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock) {
  const uint64_t seq = job.opSeq;
  const auto endTxn = [&] {
    if (rt.modbusOpSeq == seq) rt.modbusOpSeq = 0;
  };
  if (rt.state != ChState::Running || !rt.inst || !rt.inst->transport) {
    endTxn();
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), size_t{0});
    return;
  }
  Instance* inst = rt.inst.get();  // stays valid: only this worker destroys instances
  if (!inst->tracker || inst->tracker->pending()) {
    endTxn();
    opFinish(seq, ops::State::Failed, nullptr,
             opError(halError("io_error", "内部错误：交易状态不一致")), size_t{0});
    return;
  }
  opRunning(seq);
  const int64_t start = clock::monotonicUs();
  // A raw-sent frame still incomplete ends where our request starts.
  std::vector<modbus::Frame> frames;
  inst->tx.flush(start, frames);
  handleTx(rt, *inst, frames, start);
  // The transaction is registered before the write; replies read meanwhile wait in
  // deferredRx until the end of the write is known.
  job.data = inst->tracker->begin(job.request, inst->rx.streamOffset(), job.maxResponseUs, start);
  inst->txnOpSeq = seq;
  inst->txnRequest = job.request;
  inst->txnTid = inst->tracker->transactionId();
  inst->txnAdu = job.data;
  inst->txnWrittenUs = 0;
  rt.inflightSeq = seq;
  hal::WriteResult wr;
  lock.unlock();
  try {
    wr = inst->transport->write(0, job.data.data(), job.data.size());
  } catch (...) {
    wr = hal::WriteResult();
    wr.error = halError("io_error", "写出失败");
    wr.bytesWrittenKnown = false;
  }
  lock.lock();
  rt.inflightSeq = 0;
  const int64_t now = clock::monotonicUs();
  const size_t n = std::min(wr.bytesWritten, job.data.size());
  wr.bytesWritten = n;
  const std::optional<size_t> finalCount = wr.bytesWrittenKnown ? std::optional<size_t>(n) : std::nullopt;
  emitTxData(rt, inst, job, wr);
  const ops::Operation* op = ops.findSeq(seq);
  const std::string operationId = op ? op->id : std::string();
  const bool complete = wr.bytesWrittenKnown && !wr.error && n == job.data.size();
  const bool live = runtime(rt.id) == &rt && rt.inst.get() == inst;  // running or closing
  const bool current = live && rt.state == ChState::Running;
  if (current) {
    if (complete) {
      inst->tracker->written(now, job.timeoutUs);  // the timeout starts now
      inst->txnWrittenUs = now;
    } else {
      inst->tracker->writeFailed(n, now, wr.bytesWrittenKnown);
    }
  } else if (inst->tracker->pending()) {
    inst->tracker->cancel(now);
  }
  if (complete && live)
    emitFrame(rt, requestFrame(inst->mbTransport, job.request, inst->txnTid, job.data), "tx",
              std::string(), operationId);
  if (live)
    replayDeferred(rt, *inst, now);
  else
    inst->deferredRx.clear();
  if (current && complete) return;  // resolveTxn() finishes it: reply, exception or timeout
  inst->txnOpSeq = 0;
  endTxn();
  if (isStopping(wr.error) || (!current && (rt.state == ChState::Closing || shuttingDown))) {
    opFinish(seq, ops::State::Cancelled, nullptr, cancelledError(), finalCount);
    return;
  }
  hal::Error reason = halError("io_error", "未能写出完整的请求");
  if (wr.error)
    reason = *wr.error;
  else if (!current)
    reason = rt.reason ? *rt.reason : halError("io_error", "通道已停止");
  opFinish(seq, ops::State::Failed, nullptr, opError(reason), finalCount);
}

ApiResult Engine::modbusRequest(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  // ---- shape: members and their JSON types ----
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"unitId", "functionCode", "address", "quantity", "value",
                                   "values", "timeoutMs", "maxResponseMs", "preview",
                                   "confirmed"}))
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  IntField unit, fc, address, quantity, timeoutMs, maxResponseMs;
  bool preview = false, confirmed = false;
  const auto valueIt = body.find("value");
  const auto valuesIt = body.find("values");
  const auto maxIt = body.find("maxResponseMs");
  std::optional<ApiError> e = readInt(body, "unitId", unit);
  if (!e) e = readInt(body, "functionCode", fc);
  if (!e) e = readInt(body, "address", address);
  if (!e) e = readInt(body, "quantity", quantity);
  if (!e && valueIt != body.end() && !valueIt->is_boolean() && !valueIt->is_number_integer())
    e = invalidRequest("value", "value 应为布尔值或整数");
  if (!e && valuesIt != body.end() && !valuesIt->is_array())
    e = invalidRequest("values", "values 应为数组");
  if (!e) e = readInt(body, "timeoutMs", timeoutMs);
  if (!e && !(maxIt != body.end() && maxIt->is_null()))
    e = readInt(body, "maxResponseMs", maxResponseMs);
  if (!e) e = readBool(body, "preview", preview);
  if (!e) e = readBool(body, "confirmed", confirmed);
  if (!e && !unit.present) e = invalidRequest("unitId", "缺少 unitId");
  if (!e && !fc.present) e = invalidRequest("functionCode", "缺少 functionCode");
  if (!e && !address.present) e = invalidRequest("address", "缺少 address");
  if (e) return toResult(*e);
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  const project::ChannelType type = ch->type();
  if (type != project::ChannelType::Serial && type != project::ChannelType::TcpClient)
    return toResult(makeError(501, "unsupported", "只有串口和 TCP 客户端通道支持发起 Modbus 请求", {},
                              channelId));
  const modbus::Transport transport =
      type == project::ChannelType::Serial ? modbus::Transport::Rtu : modbus::Transport::Tcp;
  const auto bad = [&](const std::string& field, const std::string& message) {
    return channelError(invalidField(field, message), channelId);
  };
  const auto shape = [&](const std::string& field, const std::string& message) {
    return channelError(invalidRequest(field, message), channelId);
  };
  // ---- values ----
  if (fc.value < 0 || fc.value > 255 || !modbus::isSupportedFunction(static_cast<uint8_t>(fc.value)))
    return bad("functionCode", "不支持的功能码，首版支持 01、02、03、04、05、06、15、16");
  const uint8_t code = static_cast<uint8_t>(fc.value);
  const bool isRead = code >= modbus::kReadCoils && code <= modbus::kReadInputRegisters;
  const bool isSingle = code == modbus::kWriteSingleCoil || code == modbus::kWriteSingleRegister;
  const bool isMultiple =
      code == modbus::kWriteMultipleCoils || code == modbus::kWriteMultipleRegisters;
  if (!isRead && quantity.present) return bad("quantity", "该功能码不使用 quantity");
  if (!isSingle && valueIt != body.end()) return bad("value", "该功能码不使用 value");
  if (!isMultiple && valuesIt != body.end()) return bad("values", "该功能码不使用 values");
  if (isRead && !quantity.present) return shape("quantity", "缺少 quantity");
  if (isSingle && valueIt == body.end()) return shape("value", "缺少 value");
  if (isMultiple && valuesIt == body.end()) return shape("values", "缺少 values");
  if (transport == modbus::Transport::Rtu && (unit.value < 1 || unit.value > 247))
    return bad("unitId", "RTU 站号须在 1–247 之间（0 为广播，首版不支持）");
  if (unit.value < 0 || unit.value > 255) return bad("unitId", "Unit ID 须在 0–255 之间");
  if (address.value < 0 || address.value > 65535)
    return bad("address", "address 须在 0–65535 之间");
  modbus::Request req;
  req.unitId = static_cast<uint8_t>(unit.value);
  req.functionCode = code;
  req.address = static_cast<uint16_t>(address.value);
  if (isRead)  // out-of-range counts become 0, which validateRequest() reports
    req.quantity = quantity.value >= 1 && quantity.value <= 65535
                       ? static_cast<uint16_t>(quantity.value)
                       : uint16_t{0};
  if (code == modbus::kWriteSingleCoil) {
    if (valueIt->is_boolean()) {
      req.value = valueIt->get<bool>() ? uint16_t{0xFF00} : uint16_t{0};
    } else {
      const int64_t v = asInt(*valueIt);
      if (v != 0xFF00 && v != 0) return bad("value", "value 只能是 true/false 或 65280/0");
      req.value = static_cast<uint16_t>(v);
    }
  } else if (code == modbus::kWriteSingleRegister) {
    if (!valueIt->is_number_integer()) return shape("value", "value 应为整数");
    const int64_t v = asInt(*valueIt);
    if (v < 0 || v > 65535) return bad("value", "value 须在 0–65535 之间");
    req.value = static_cast<uint16_t>(v);
  } else if (code == modbus::kWriteMultipleCoils) {
    const Json& arr = *valuesIt;
    for (size_t i = 0; i < arr.size(); ++i) {
      if (arr[i].is_boolean()) continue;
      const std::string path = "values[" + std::to_string(i) + "]";
      return shape(path, path + " 应为布尔值");
    }
    if (arr.empty() || arr.size() > 1968) return bad("values", "values 须有 1–1968 项");
    for (const Json& b : arr) req.coils.push_back(b.get<bool>());
    req.quantity = static_cast<uint16_t>(arr.size());
  } else if (code == modbus::kWriteMultipleRegisters) {
    const Json& arr = *valuesIt;
    for (size_t i = 0; i < arr.size(); ++i) {
      const Json& item = arr[i];
      if (item.is_number_integer()) {
        const int64_t v = asInt(item);
        if (v >= 0 && v <= 65535) continue;
        const std::string path = "values[" + std::to_string(i) + "]";
        return bad(path, path + " 须在 0–65535 之间");
      }
      const std::string path = "values[" + std::to_string(i) + "]";
      return shape(path, path + " 应为整数");
    }
    if (arr.empty() || arr.size() > 123) return bad("values", "values 须有 1–123 项");
    for (const Json& v : arr) req.registers.push_back(static_cast<uint16_t>(asInt(v)));
    req.quantity = static_cast<uint16_t>(arr.size());
  }
  if (auto fe = modbus::validateRequest(req, transport)) return bad(fe->field, fe->message);
  if (type == project::ChannelType::Serial &&
      std::get<project::SerialSettings>(ch->settings).dataBits != 8)
    return bad("", "串口通道须为 8 数据位才能使用 Modbus RTU");
  if (timeoutMs.present && (timeoutMs.value < 1 || timeoutMs.value > 60000))
    return bad("timeoutMs", "timeoutMs 须在 1–60000 之间");
  if (maxResponseMs.present && (maxResponseMs.value < 1 || maxResponseMs.value > 60000))
    return bad("maxResponseMs", "maxResponseMs 须在 1–60000 之间，或为 null");
  const bool tcp = transport == modbus::Transport::Tcp;
  if (preview) {  // frames only: no channel state, no confirmation
    const std::vector<uint8_t> adu = tcp ? modbus::buildTcpAdu(req, 0) : modbus::buildRtuAdu(req);
    const modbus::Frame f = requestFrame(transport, req, 0, adu);
    std::string summary = modbus::summarize(f);
    static const std::string kTidPrefix = "事务 0 · ";  // the TID is a placeholder
    if (tcp && summary.compare(0, kTidPrefix.size(), kTidPrefix) == 0)
      summary.erase(0, kTidPrefix.size());
    Json p = Json::object();
    p["transport"] = modbus::toString(transport);
    p["adu"] = bytes::toHex(adu);
    p["pdu"] = bytes::toHex(f.pdu);
    p["transactionId"] = nullptr;
    p["transactionIdPlaceholder"] = tcp;
    p["summary"] = std::move(summary);
    Json out = Json::object();
    out["preview"] = std::move(p);
    return okResult(std::move(out));
  }
  // ---- send ----
  if (modbus::isWriteFunction(code) && !confirmed)
    return toResult(makeError(400, "confirmation_required",
                              "写操作须确认（confirmed: true）后才会发送", "confirmed", channelId));
  if (rt->state != ChState::Running || !rt->inst || !rt->inst->tracker)
    return toResult(invalidState(*rt, "通道未运行，不能发送 Modbus 请求"));
  if (rt->modbusOpSeq != 0) return toResult(modbusBusy(channelId));
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);
  const uint64_t seq = d.newOp(ops::Kind::Modbus, channelId).seq;
  rt->modbusOpSeq = seq;
  Job job;
  job.type = Job::Type::Modbus;
  job.opSeq = seq;
  job.request = std::move(req);
  job.timeoutUs = (timeoutMs.present ? timeoutMs.value : 1000) * 1000;
  job.maxResponseUs = maxResponseMs.present ? maxResponseMs.value * 1000 : 0;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

}  // namespace edt::engine
