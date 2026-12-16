// Stream handling: Modbus framing of received and written bytes, transaction matching,
// data and frame events, and the transport callbacks (docs/API.md section 10,
// docs/ARCHITECTURE.md "Modbus 线路"). Engine::Impl methods here run with the engine
// lock held; SinkProxy takes it.
#include <algorithm>
#include <cstdio>
#include <string_view>
#include <utility>

#include "core/bytes.h"
#include "core/clock.h"
#include "core/engine_internal.h"

namespace edt::engine {
namespace {

// RX frames kept while our request is being written (classified once it is written).
constexpr size_t kMaxDeferredRx = 64;

bool isReply(modbus::FrameStatus s) {
  return s == modbus::FrameStatus::Matched || s == modbus::FrameStatus::Late ||
         s == modbus::FrameStatus::Duplicate || s == modbus::FrameStatus::Ambiguous;
}

// Unit, function code and TID are valid unless the bytes could not be framed; an MBAP
// junk span (Malformed without a PDU) has no header either.
bool hasHeader(const modbus::Frame& f) {
  switch (f.status) {
    case modbus::FrameStatus::Unparsed:
    case modbus::FrameStatus::Stale: return false;
    case modbus::FrameStatus::Malformed: return !f.pdu.empty();
    default: return true;
  }
}

Json fieldsJson(const modbus::Frame& f) {
  Json j = Json::object();
  if (!hasHeader(f) || f.status == modbus::FrameStatus::CrcError) return j;
  const modbus::FrameFields ff = modbus::decodeFields(f);
  if (ff.address) j["address"] = *ff.address;
  if (ff.quantity) j["quantity"] = *ff.quantity;
  if (ff.value) j["value"] = *ff.value;
  if (ff.byteCount) j["byteCount"] = *ff.byteCount;
  if (!ff.registers.empty()) j["registers"] = ff.registers;
  if (ff.exception) j["exceptionCode"] = ff.exceptionCode;
  return j;
}

// Quantity reported in a Modbus result: one value for 05 and 06.
uint16_t resultQuantity(const modbus::Request& req) {
  if (req.functionCode == modbus::kWriteSingleCoil || req.functionCode == modbus::kWriteSingleRegister)
    return 1;
  return req.quantity;
}
// Runs `f` for a callback of instance `generation` of channel `channelId`, under the
// proxy lock and then the engine lock. Callbacks of a detached proxy, of an older
// instance, or of a channel that is neither running nor closing are dropped.
template <typename F>
void deliver(std::mutex& m, const bool& detached, Engine::Impl& d, const std::string& channelId,
             uint64_t generation, F&& f) {
  std::lock_guard<std::mutex> guard(m);
  if (detached) return;
  std::lock_guard<std::mutex> lock(d.mu);
  ChannelRuntime* rt = d.runtime(channelId);
  if (!rt || !rt->inst || rt->inst->generation != generation) return;
  if (rt->state != ChState::Running && rt->state != ChState::Closing) return;
  try {
    f(*rt, *rt->inst);
  } catch (...) {
    // Only allocation failures get here: this event is lost, the stream goes on.
  }
}

}  // namespace

// ---------------------------------------------------------------- framers ----

void Framer::feed(const uint8_t* data, size_t len, int64_t nowUs, std::vector<modbus::Frame>& out) {
  if (rtu)
    rtu->feed(data, len, nowUs, out);
  else if (mbap)
    mbap->feed(data, len, nowUs, out);
}

void Framer::feedWrite(const uint8_t* data, size_t len, int64_t nowUs, std::vector<modbus::Frame>& out) {
  feed(data, len, nowUs, out);
  if (rtu) rtu->flush(nowUs, out);
}

void Framer::poll(int64_t nowUs, std::vector<modbus::Frame>& out) {
  if (rtu)
    rtu->poll(nowUs, out);
  else if (mbap)
    mbap->poll(nowUs, out);
}

void Framer::flush(int64_t nowUs, std::vector<modbus::Frame>& out) {
  if (rtu)
    rtu->flush(nowUs, out);
  else if (mbap)
    mbap->flush(nowUs, out);
}

uint64_t Framer::streamOffset() const {
  if (rtu) return rtu->streamOffset();
  if (mbap) return mbap->streamOffset();
  return 0;
}
// ---------------------------------------------------------------- SinkProxy ----

SinkProxy::SinkProxy(Engine::Impl* impl, std::string channelId, uint64_t generation)
    : impl_(impl), channelId_(std::move(channelId)), generation_(generation) {}

void SinkProxy::detach() {
  std::lock_guard<std::mutex> guard(m_);
  detached_ = true;
}

void SinkProxy::onReceive(const hal::RxInfo& info, const uint8_t* data, size_t len, int64_t monoUs) {
  deliver(m_, detached_, *impl_, channelId_, generation_, [&](ChannelRuntime& rt, Instance& inst) {
    impl_->onReceive(rt, inst, info, data, len, monoUs);
  });
}

void SinkProxy::onTick(int64_t monoUs) {
  deliver(m_, detached_, *impl_, channelId_, generation_,
          [&](ChannelRuntime& rt, Instance& inst) { impl_->onTick(rt, inst, monoUs); });
}

void SinkProxy::onPeerConnected(const hal::Peer& peer, int64_t monoUs) {
  deliver(m_, detached_, *impl_, channelId_, generation_, [&](ChannelRuntime& rt, Instance& inst) {
    impl_->onPeerConnected(rt, inst, peer, monoUs);
  });
}

void SinkProxy::onPeerDisconnected(uint64_t peerId, const hal::Error& reason, int64_t monoUs) {
  deliver(m_, detached_, *impl_, channelId_, generation_, [&](ChannelRuntime& rt, Instance& inst) {
    impl_->onPeerDisconnected(rt, inst, peerId, reason, monoUs);
  });
}

void SinkProxy::onPeerRejected(const hal::Peer& peer, const hal::Error& reason, int64_t) {
  deliver(m_, detached_, *impl_, channelId_, generation_, [&](ChannelRuntime& rt, Instance& inst) {
    impl_->onPeerRejected(rt, inst, peer, reason);
  });
}

void SinkProxy::onLineError(const std::vector<std::string>& errors, int64_t) {
  deliver(m_, detached_, *impl_, channelId_, generation_,
          [&](ChannelRuntime& rt, Instance& inst) { impl_->onLineError(rt, inst, errors); });
}

void SinkProxy::onCanFrame(const hal::CanFrameEvent& ev, int64_t monoUs) {
  deliver(m_, detached_, *impl_, channelId_, generation_, [&](ChannelRuntime& rt, Instance& inst) {
    impl_->onCanFrame(rt, inst, ev, monoUs);
  });
}

void SinkProxy::onCanStatus(const hal::CanDeviceStatus& status, int64_t monoUs) {
  deliver(m_, detached_, *impl_, channelId_, generation_, [&](ChannelRuntime& rt, Instance& inst) {
    impl_->onCanStatus(rt, inst, status, monoUs);
  });
}

void SinkProxy::onStopped(bool orderly, const hal::Error& reason, int64_t monoUs) {
  deliver(m_, detached_, *impl_, channelId_, generation_, [&](ChannelRuntime& rt, Instance& inst) {
    impl_->onStopped(rt, inst, orderly, reason, monoUs);
  });
}
// ---------------------------------------------------------------- frames ----

bool Engine::Impl::bound(const ChannelRuntime& rt) const { return project.parserFor(rt.id) != nullptr; }

void Engine::Impl::emitFrame(const ChannelRuntime& rt, const modbus::Frame& f, const char* direction,
                             const std::string& peerId, const std::string& operationId) {
  const bool header = hasHeader(f);
  Json j = Json::object();
  j["channelId"] = rt.id;
  if (!peerId.empty()) j["peerId"] = peerId;
  j["direction"] = direction;
  j["transport"] = modbus::toString(f.transport);
  j["status"] = modbus::toString(f.status);
  j["role"] = modbus::toString(f.role);
  j["bytes"] = bytes::toHex(f.bytes);
  j["reason"] = f.reason.empty() ? Json(nullptr) : Json(f.reason);
  j["operationId"] = operationId.empty() ? Json(nullptr) : Json(operationId);
  j["transactionId"] =
      f.transport == modbus::Transport::Tcp && header ? Json(f.transactionId) : Json(nullptr);
  j["unitId"] = header ? Json(f.unitId) : Json(nullptr);
  j["functionCode"] = header ? Json(f.functionCode) : Json(nullptr);
  j["fields"] = fieldsJson(f);
  j["summary"] = modbus::summarize(f);
  emit("modbus.frame", std::move(j));
}

// tcpServer connections are only observed: frames are reported on bound channels.
void Engine::Impl::emitPeerFrames(ChannelRuntime& rt, const PeerState& peer, const char* direction,
                                  std::vector<modbus::Frame>& frames) {
  if (bound(rt)) {
    const std::string peerId = peerIdString(peer.peer.peerId);
    for (modbus::Frame& f : frames) {
      if (f.status == modbus::FrameStatus::Ok) f.status = modbus::FrameStatus::Observed;
      emitFrame(rt, f, direction, peerId, std::string());
    }
  }
  frames.clear();
}

// Raw-sent frames: a request among them may still get a reply, so the tracker records it.
void Engine::Impl::handleTx(ChannelRuntime& rt, Instance& inst, std::vector<modbus::Frame>& frames,
                            int64_t nowMono) {
  const bool isBound = bound(rt);
  for (modbus::Frame& f : frames) {
    if (inst.tracker) inst.tracker->onRawTxFrame(f, nowMono);
    if (!isBound) continue;
    if (f.status == modbus::FrameStatus::Ok) f.status = modbus::FrameStatus::Observed;
    emitFrame(rt, f, "tx", std::string(), std::string());
  }
  frames.clear();
}
// ---------------------------------------------------------------- receive ----

void Engine::Impl::handleRx(ChannelRuntime& rt, Instance& inst, std::vector<modbus::Frame>& frames,
                            int64_t nowMono) {
  for (modbus::Frame& f : frames) {
    if (inst.tracker && inst.tracker->pending() && !inst.tracker->waiting()) {
      // Our request is being written: a reply may be read before the worker records the
      // end of the write, so classify after written() or writeFailed().
      if (inst.deferredRx.size() >= kMaxDeferredRx) {
        modbus::Frame oldest = std::move(inst.deferredRx.front());
        inst.deferredRx.erase(inst.deferredRx.begin());
        classifyRx(rt, inst, oldest, nowMono);
      }
      inst.deferredRx.push_back(std::move(f));
    } else {
      classifyRx(rt, inst, f, nowMono);
    }
  }
  frames.clear();
}

// Bound channels report every frame; unbound ones only frames seen while a transaction is
// pending and replies (matched, late, duplicate, ambiguous). Bad frames never change the
// channel state.
void Engine::Impl::classifyRx(ChannelRuntime& rt, Instance& inst, modbus::Frame& f, int64_t nowMono) {
  const bool isBound = bound(rt);
  if (!inst.tracker) {
    if (!isBound) return;
    if (f.status == modbus::FrameStatus::Ok) f.status = modbus::FrameStatus::Observed;
    emitFrame(rt, f, "rx", std::string(), std::string());
    return;
  }
  const bool inTxn = inst.tracker->pending();
  const uint64_t txnSeq = inst.txnOpSeq;
  modbus::TransactionTracker::RxResult r = inst.tracker->onRxFrame(f, nowMono);
  f.status = r.status;
  if (isReply(r.status)) {
    f.role = modbus::Role::Response;
    f.reason = r.reason;
  } else if (!r.reason.empty()) {
    f.reason = r.reason;
  }
  std::string operationId;
  if ((r.status == modbus::FrameStatus::Matched || r.status == modbus::FrameStatus::Ambiguous) &&
      txnSeq != 0) {
    if (const ops::Operation* op = ops.findSeq(txnSeq)) operationId = op->id;
  }
  if (isBound || inTxn || isReply(r.status)) emitFrame(rt, f, "rx", std::string(), operationId);
  if (r.resolved) resolveTxn(rt, inst, *r.resolved);
}
void Engine::Impl::replayDeferred(ChannelRuntime& rt, Instance& inst, int64_t nowMono) {
  std::vector<modbus::Frame> frames;
  frames.swap(inst.deferredRx);
  for (modbus::Frame& f : frames) classifyRx(rt, inst, f, nowMono);
}

// Emits everything the framers still hold (the stream ended).
void Engine::Impl::flushAll(ChannelRuntime& rt, Instance& inst, int64_t nowMono) {
  std::vector<modbus::Frame> frames;
  inst.rx.flush(nowMono, frames);
  handleRx(rt, inst, frames, nowMono);
  if (!inst.deferredRx.empty()) replayDeferred(rt, inst, nowMono);
  inst.tx.flush(nowMono, frames);
  handleTx(rt, inst, frames, nowMono);
  for (auto& entry : inst.peers) {
    entry.second.rx.flush(nowMono, frames);
    emitPeerFrames(rt, entry.second, "rx", frames);
    entry.second.tx.flush(nowMono, frames);
    emitPeerFrames(rt, entry.second, "tx", frames);
  }
}

// ---------------------------------------------------------------- transactions ----

void Engine::Impl::resolveTxn(ChannelRuntime& rt, Instance& inst, const modbus::Outcome& outcome) {
  const uint64_t seq = inst.txnOpSeq;
  inst.txnOpSeq = 0;
  if (seq == 0) return;
  if (rt.modbusOpSeq == seq) rt.modbusOpSeq = 0;
  const modbus::Request& req = inst.txnRequest;
  const size_t written = inst.txnAdu.size();  // waiting implies the whole ADU was written
  if (outcome.kind == modbus::Outcome::Kind::Timeout) {
    ops::OpError e;
    e.code = "timeout";
    e.message = "未收到匹配应答";
    opFinish(seq, ops::State::Failed, nullptr, std::move(e), written);
    return;
  }
  Json result = Json::object();
  result["transport"] = modbus::toString(inst.mbTransport);
  result["unitId"] = req.unitId;
  result["functionCode"] = req.functionCode;
  result["address"] = req.address;
  result["quantity"] = resultQuantity(req);
  result["transactionId"] =
      inst.mbTransport == modbus::Transport::Tcp ? Json(inst.txnTid) : Json(nullptr);
  result["requestAdu"] = bytes::toHex(inst.txnAdu);
  result["responseAdu"] = bytes::toHex(outcome.responseAdu);
  if (outcome.kind == modbus::Outcome::Kind::Success) {
    const modbus::ResponseCheck& c = outcome.check;
    Json echo = Json::object();
    switch (req.functionCode) {
      case modbus::kReadCoils:
      case modbus::kReadDiscreteInputs: result["bits"] = c.bits; break;
      case modbus::kReadHoldingRegisters:
      case modbus::kReadInputRegisters: result["registers"] = c.registers; break;
      case modbus::kWriteSingleCoil:
      case modbus::kWriteSingleRegister:
        echo["address"] = c.echoAddress;
        echo["value"] = c.echoValue;
        result["echo"] = std::move(echo);
        break;
      case modbus::kWriteMultipleCoils:
      case modbus::kWriteMultipleRegisters:
        echo["address"] = c.echoAddress;
        echo["quantity"] = c.echoValue;  // 0F/10 echo the quantity
        result["echo"] = std::move(echo);
        break;
      default: break;
    }
  }
  result["elapsedUs"] = std::to_string(std::max<int64_t>(0, outcome.responseUs - inst.txnWrittenUs));
  if (outcome.kind == modbus::Outcome::Kind::Success) {
    opFinish(seq, ops::State::Succeeded, std::move(result), std::nullopt, written);
    return;
  }
  ops::OpError e;
  if (outcome.kind == modbus::Outcome::Kind::Exception) {
    const uint8_t code = outcome.check.exceptionCode;
    char hex[8];
    std::snprintf(hex, sizeof hex, "%02X", static_cast<unsigned>(code));
    e.code = "modbus_exception";
    e.message = std::string("从站返回异常 ") + hex + " " + modbus::exceptionName(code);
    e.extras["exceptionCode"] = code;
    e.extras["exceptionName"] = modbus::exceptionName(code);
  } else {
    e.code = "ambiguous_response";
    e.message = "应答无法确定归属：它同时符合本次请求和之前未获应答的请求";
  }
  opFinish(seq, ops::State::Failed, std::move(result), std::move(e), written);
}

// ---------------------------------------------------------------- callbacks ----

namespace {

void appendJsonString(std::string& out, std::string_view s) {
  out.push_back('"');
  for (const unsigned char c : s) {
    if (c == '"') out.append("\\\"");
    else if (c == '\\') out.append("\\\\");
    else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
      out.append(buf);
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  out.push_back('"');
}

void appendBase64(std::string& out, const uint8_t* data, size_t len) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (len == 0) return;
  const size_t base = out.size();
  const size_t b64Len = ((len + 2) / 3) * 4;
  out.resize(base + b64Len);
  char* dst = out.data() + base;
  size_t i = 0;
  for (; i + 3 <= len; i += 3) {
    const uint32_t n = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) | data[i + 2];
    dst[0] = kAlphabet[(n >> 18) & 63];
    dst[1] = kAlphabet[(n >> 12) & 63];
    dst[2] = kAlphabet[(n >> 6) & 63];
    dst[3] = kAlphabet[n & 63];
    dst += 4;
  }
  if (len - i == 1) {
    const uint32_t n = uint32_t(data[i]) << 16;
    dst[0] = kAlphabet[(n >> 18) & 63];
    dst[1] = kAlphabet[(n >> 12) & 63];
    dst[2] = '=';
    dst[3] = '=';
  } else if (len - i == 2) {
    const uint32_t n = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8);
    dst[0] = kAlphabet[(n >> 18) & 63];
    dst[1] = kAlphabet[(n >> 12) & 63];
    dst[2] = kAlphabet[(n >> 6) & 63];
    dst[3] = '=';
  }
}

}  // namespace

void Engine::Impl::onReceive(ChannelRuntime& rt, Instance& inst, const hal::RxInfo& info,
                             const uint8_t* data, size_t len, int64_t monoUs) {
  rt.rxBytes += len;
  ++rt.rxEvents;
  std::string fields;
  fields.reserve(rt.id.size() + ((len + 2) / 3) * 4 + 160);
  fields.append("\"channelId\":");
  appendJsonString(fields, rt.id);
  fields.append(",\"direction\":\"rx\",\"byteCount\":");
  fields.append(std::to_string(len));
  fields.append(",\"data\":\"");
  appendBase64(fields, data, len);
  fields.push_back('"');
  if (inst.type == project::ChannelType::TcpServer) {
    fields.append(",\"peerId\":");
    appendJsonString(fields, peerIdString(info.peerId));
    fields.append(",\"remoteAddress\":");
    appendJsonString(fields, info.remoteAddress);
    fields.append(",\"remotePort\":");
    fields.append(std::to_string(info.remotePort));
  } else if (inst.type == project::ChannelType::Udp) {
    fields.append(",\"remoteAddress\":");
    appendJsonString(fields, info.remoteAddress);
    fields.append(",\"remotePort\":");
    fields.append(std::to_string(info.remotePort));
    fields.append(",\"truncated\":");
    fields.append(info.truncated ? "true" : "false");
  }
  hub.publishJsonFields("data", fields, clock::wallUs());
  std::vector<modbus::Frame> frames;
  if (inst.type == project::ChannelType::TcpServer) {
    const auto it = inst.peers.find(info.peerId);
    if (it == inst.peers.end()) return;
    it->second.rx.feed(data, len, monoUs, frames);
    emitPeerFrames(rt, it->second, "rx", frames);
  } else if (inst.rx.active()) {
    inst.rx.feed(data, len, monoUs, frames);
    handleRx(rt, inst, frames, monoUs);
  }
}

void Engine::Impl::onTick(ChannelRuntime& rt, Instance& inst, int64_t monoUs) {
  std::vector<modbus::Frame> frames;
  inst.rx.poll(monoUs, frames);
  handleRx(rt, inst, frames, monoUs);
  inst.tx.poll(monoUs, frames);
  handleTx(rt, inst, frames, monoUs);
  for (auto& entry : inst.peers) {
    entry.second.rx.poll(monoUs, frames);
    emitPeerFrames(rt, entry.second, "rx", frames);
    entry.second.tx.poll(monoUs, frames);
    emitPeerFrames(rt, entry.second, "tx", frames);
  }
  if (inst.tracker && inst.tracker->waiting()) {
    if (std::optional<modbus::Outcome> o = inst.tracker->poll(monoUs)) resolveTxn(rt, inst, *o);
  }
}

void Engine::Impl::onPeerConnected(ChannelRuntime& rt, Instance& inst, const hal::Peer& peer, int64_t) {
  PeerState ps;
  ps.peer = peer;
  ps.connectedAtWallUs = clock::wallUs();
  ps.rx.mbap = std::make_unique<modbus::MbapFramer>(modbus::Role::Request);
  ps.tx.mbap = std::make_unique<modbus::MbapFramer>(modbus::Role::Response);
  const auto it = inst.peers.insert_or_assign(peer.peerId, std::move(ps)).first;
  Json j = Json::object();
  j["channelId"] = rt.id;
  j["peer"] = peerJson(it->second);
  emit("peer.connected", std::move(j));
}
void Engine::Impl::onPeerDisconnected(ChannelRuntime& rt, Instance& inst, uint64_t peerId,
                                      const hal::Error& reason, int64_t monoUs) {
  const auto it = inst.peers.find(peerId);
  if (it == inst.peers.end()) return;
  std::vector<modbus::Frame> frames;
  it->second.rx.flush(monoUs, frames);
  emitPeerFrames(rt, it->second, "rx", frames);
  it->second.tx.flush(monoUs, frames);
  emitPeerFrames(rt, it->second, "tx", frames);
  inst.peers.erase(it);
  Json j = Json::object();
  j["channelId"] = rt.id;
  j["peerId"] = peerIdString(peerId);
  j["reason"] = reasonJson(reason);
  emit("peer.disconnected", std::move(j));
}

void Engine::Impl::onPeerRejected(ChannelRuntime& rt, Instance&, const hal::Peer& peer,
                                  const hal::Error& reason) {
  Json j = Json::object();
  j["channelId"] = rt.id;
  j["remoteAddress"] = peer.remoteAddress;
  j["remotePort"] = peer.remotePort;
  j["reason"] = reasonJson(reason);
  emit("peer.rejected", std::move(j));
}

void Engine::Impl::onLineError(ChannelRuntime& rt, Instance&, const std::vector<std::string>& errors) {
  Json j = Json::object();
  j["channelId"] = rt.id;
  j["errors"] = errors;
  emit("line.error", std::move(j));
}

namespace {
const char* busStateString(zqwl::BusState s) {
  switch (s) {
    case zqwl::BusState::Normal: return "normal";
    case zqwl::BusState::Warning: return "warning";
    case zqwl::BusState::Passive: return "passive";
    case zqwl::BusState::BusOff: return "busOff";
  }
  return "normal";
}
}  // namespace

void Engine::Impl::onCanFrame(ChannelRuntime& rt, Instance& inst, const hal::CanFrameEvent& ev,
                              int64_t) {
  const size_t n = ev.frame.type == zqwl::FrameType::Remote ? 0 : ev.frame.dlc;
  if (ev.isTx) {
    rt.txBytes += n;
    ++rt.txEvents;
  } else {
    rt.rxBytes += n;
    ++rt.rxEvents;
    if (ev.frame.channel < 4) {
      inst.can.rxFrameCounter[ev.frame.channel].fetch_add(1, std::memory_order_relaxed);
    }
  }
  logCanFrameIfCapturing(inst, ev);
  emitCanFrameEvent(rt, ev, std::string());
}

void Engine::Impl::onCanStatus(ChannelRuntime& rt, Instance& inst,
                               const hal::CanDeviceStatus& status, int64_t) {
  inst.can.status = status;
  Json subs = Json::array();
  for (uint8_t i = 0; i < status.channelCount && i < 4; ++i) {
    const auto& ch = status.channels[i];
    Json sc = Json::object();
    sc["index"] = ch.index;
    sc["open"] = ch.open;
    sc["busState"] = busStateString(ch.busState);
    sc["txRateFps"] = ch.txRateFps;
    sc["rxRateFps"] = ch.rxRateFps;
    sc["txErrorCount"] = ch.txErrorCount;
    sc["rxErrorCount"] = ch.rxErrorCount;
    sc["busLoadPct"] = ch.busLoadPct;
    subs.push_back(std::move(sc));
  }
  Json stEv = Json::object();
  stEv["channelId"] = rt.id;
  stEv["channelCount"] = status.channelCount;
  stEv["subChannels"] = std::move(subs);
  emit("can.status", std::move(stEv));

  for (uint8_t i = 0; i < status.channelCount && i < 4; ++i) {
    const auto& ch = status.channels[i];
    const bool stateDegraded =
        ch.busState != zqwl::BusState::Normal && ch.busState != inst.can.lastBusState[i];
    const bool errIncreased =
        ch.txErrorCount > inst.can.lastTec[i] || ch.rxErrorCount > inst.can.lastRec[i];
    if (stateDegraded || errIncreased) {
      Json errEv = Json::object();
      errEv["channelId"] = rt.id;
      errEv["subChannel"] = ch.index;
      errEv["busState"] = busStateString(ch.busState);
      errEv["txErrorCount"] = ch.txErrorCount;
      errEv["rxErrorCount"] = ch.rxErrorCount;
      emit("can.error", std::move(errEv));
    }
    inst.can.lastBusState[i] = ch.busState;
    inst.can.lastTec[i] = ch.txErrorCount;
    inst.can.lastRec[i] = ch.rxErrorCount;
  }
}

// The transport ended by itself (device lost, connection closed or failed). Never called
// after requestStop(), so a closing channel is finished by its close job instead.
void Engine::Impl::onStopped(ChannelRuntime& rt, Instance& inst, bool orderly, const hal::Error& reason,
                             int64_t monoUs) {
  if (rt.state != ChState::Running) return;
  signalCanBackgroundStop(inst);
  flushAll(rt, inst, monoUs);
  for (const auto& entry : inst.peers) {
    Json j = Json::object();
    j["channelId"] = rt.id;
    j["peerId"] = peerIdString(entry.first);
    j["reason"] = reasonJson(reason);
    emit("peer.disconnected", std::move(j));
  }
  inst.peers.clear();
  failPendingWork(rt, reason);
  // The worker shuts the transport down; `inst` stays alive in the job until then.
  Job reap;
  reap.type = Job::Type::Reap;
  reap.instance = std::move(rt.inst);
  pushJob(rt, std::move(reap), true);
  // docs/API.md: an orderly end (TCP EOF) returns to stopped with the reason, errors go to error.
  setState(rt, orderly ? ChState::Stopped : ChState::Error, reason);
}

}  // namespace edt::engine
