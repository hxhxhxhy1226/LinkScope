// Engine core: shared helpers, operations, JSON views, snapshot and shutdown.
// Channel requests are in engine_channels.cpp, the channel worker in
// engine_lifecycle.cpp, stream handling in engine_sink.cpp, send and Modbus requests in
// engine_send.cpp and project files in engine_project.cpp.
#include "core/engine.h"

#include <chrono>
#include <utility>

#include "core/clock.h"
#include "core/crypto.h"
#include "core/engine_internal.h"
#include "core/strings.h"
#include "edt_version.h"

namespace edt::engine {

const char* toString(ChState s) {
  switch (s) {
    case ChState::Stopped: return "stopped";
    case ChState::Opening: return "opening";
    case ChState::Running: return "running";
    case ChState::Error: return "error";
    case ChState::Closing: return "closing";
  }
  return "stopped";
}

// ---------------------------------------------------------------- helpers ----

std::optional<std::string> firstUnknown(const Json& o, std::initializer_list<const char*> allowed) {
  for (auto it = o.begin(); it != o.end(); ++it) {
    bool known = false;
    for (const char* a : allowed) known = known || it.key() == a;
    if (!known) return it.key();
  }
  return std::nullopt;
}

bool parseDecimal(const std::string& s, uint64_t& out) {
  if (s.empty() || s.size() > 20 || (s.size() > 1 && s[0] == '0')) return false;
  uint64_t v = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return false;
    const uint64_t d = static_cast<uint64_t>(c - '0');
    if (v > (UINT64_MAX - d) / 10) return false;
    v = v * 10 + d;
  }
  out = v;
  return true;
}

Json endpointJson(const hal::Endpoint& ep) {
  Json j = Json::object();
  const bool hasLocal = !ep.localAddress.empty();
  j["localAddress"] = hasLocal ? Json(ep.localAddress) : Json(nullptr);
  j["localPort"] = hasLocal ? Json(ep.localPort) : Json(nullptr);
  const bool hasRemote = !ep.remoteAddress.empty() && ep.remotePort != 0;
  j["remoteAddress"] = hasRemote ? Json(ep.remoteAddress) : Json(nullptr);
  j["remotePort"] = hasRemote ? Json(ep.remotePort) : Json(nullptr);
  return j;
}

Json modemLinesJson(const Instance& inst) {
  if (!inst.hasModemLines) return Json(nullptr);
  Json j = Json::object();
  j["dtr"] = inst.dtr ? Json(*inst.dtr) : Json(nullptr);
  j["rts"] = inst.rts ? Json(*inst.rts) : Json(nullptr);
  j["rtsControllable"] = inst.rtsControllable;
  return j;
}

Json peerJson(const PeerState& p) {
  Json j = Json::object();
  j["peerId"] = peerIdString(p.peer.peerId);
  j["remoteAddress"] = p.peer.remoteAddress;
  j["remotePort"] = p.peer.remotePort;
  j["connectedAtUs"] = std::to_string(p.connectedAtWallUs);
  return j;
}

Json reasonJson(const std::optional<hal::Error>& e) {
  if (!e) return nullptr;
  Json j = Json::object();
  j["code"] = e->code;
  j["message"] = e->message;
  return j;
}

ApiError invalidRequest(const std::string& field, const std::string& message) {
  return makeError(400, "invalid_request", message, field);
}
ApiError invalidField(const std::string& field, const std::string& message) {
  return makeError(400, "invalid_field", message, field);
}
ApiError notFound(const std::string& message) { return makeError(404, "not_found", message); }
ApiError shuttingDownError() {
  return makeError(409, "shutting_down", "程序正在退出，不再接受新的操作");
}
ApiError quotaError(const std::string& message) {
  return makeError(429, "quota_exceeded", message);
}
ApiError invalidState(const ChannelRuntime& rt, const std::string& message) {
  ApiError e = makeError(409, "invalid_state", message, {}, rt.id);
  e.extras["state"] = toString(rt.state);
  return e;
}
ApiError busyError(const std::string& message, const std::string& channelId) {
  return makeError(409, "busy", message, {}, channelId);
}

ApiResult channelError(ApiError e, const std::string& channelId) {
  if (e.channelId.empty()) e.channelId = channelId;
  return toResult(e);
}

ApiError validationApiError(const project::ValidationError& e) {
  // Messages of project.cpp that mean the request shape is wrong, not a value.
  static const char* const kShape[] = {"缺少必填字段", "未知字段", "应为整数", "应为布尔值",
                                       "应为数组", "应为对象", "应为字符串", "请求体应为 JSON 对象"};
  const std::string text = e.path.empty() ? e.message : e.path + "：" + e.message;
  for (const char* m : kShape)
    if (e.message == m) return invalidRequest(e.path, text);
  return invalidField(e.path, text);
}

std::string peerIdString(uint64_t peerId) { return "p-" + std::to_string(peerId); }

bool parsePeerId(const std::string& s, uint64_t& out) {
  if (s.size() < 3 || s.compare(0, 2, "p-") != 0 || s[2] == '0') return false;
  return parseDecimal(s.substr(2), out);
}

Json toJson(const std::optional<ProjectFileInfo>& f) {
  if (!f) return nullptr;
  Json j = Json::object();
  j["name"] = f->name;
  j["path"] = f->pathUtf8;
  return j;
}

ProjectFileInfo makeProjectFileInfo(const std::wstring& path) {
  ProjectFileInfo info;
  info.path = path;
  info.pathUtf8 = str::narrow(path);
  const size_t slash = path.find_last_of(L"\\/");
  info.name = str::narrow(slash == std::wstring::npos ? path : path.substr(slash + 1));
  return info;
}

// ---------------------------------------------------------------- Impl ----

Engine::Impl::Impl(Options o) : opt(std::move(o)), hub(opt.eventLimits), ops(opt.opLimits) {
  instanceId = opt.instanceId.empty() ? crypto::randomHex(16) : opt.instanceId;  // 32 hex digits
  if (!opt.transportFactory) opt.transportFactory = makeDefaultTransport;
  if (opt.opWaitMs < 0) opt.opWaitMs = 0;
  if (opt.closeTimeoutMs < 1) opt.closeTimeoutMs = 1;
  project.projectId = "proj-" + crypto::randomHex(4);  // 8 hex digits
  projectWorker = std::thread([this] { projectLoop(); });
}

void Engine::Impl::emit(const char* type, Json payload) {
  hub.publish(type, payload, clock::wallUs());
}

namespace {
Json operationEvent(const ops::Operation& op) {
  Json j = Json::object();
  j["operation"] = ops::toJson(op);
  return j;
}
}  // namespace

ops::Operation& Engine::Impl::newOp(ops::Kind kind, const std::string& channelId) {
  ops.prune(clock::monotonicUs());
  ops::Operation& op = ops.create(kind, channelId, clock::wallUs());
  emit("operation", operationEvent(op));
  return op;
}

void Engine::Impl::opRunning(uint64_t seq) {
  ops::Operation* op = ops.findSeq(seq);
  if (!op || op->state != ops::State::Queued) return;
  ops.setRunning(*op, clock::wallUs());
  emit("operation", operationEvent(*op));
}

void Engine::Impl::opFinish(uint64_t seq, ops::State state, Json result,
                            std::optional<ops::OpError> error,
                            std::optional<size_t> bytesWritten) {
  ops::Operation* op = ops.findSeq(seq);
  if (!op || ops::isTerminal(op->state) || !ops::isTerminal(state)) return;
  op->result = std::move(result);
  op->error = std::move(error);
  if (bytesWritten) op->bytesWritten = bytesWritten;
  ops.finish(*op, state, clock::wallUs(), clock::monotonicUs());
  emit("operation", operationEvent(*op));
  opCv.notify_all();
}

ops::OpError Engine::Impl::cancelledError() const {
  ops::OpError e;
  e.code = "cancelled";
  e.message = shuttingDown ? "程序退出，操作已取消" : "通道关闭，操作已取消";
  return e;
}

ApiResult Engine::Impl::waitOp(std::unique_lock<std::mutex>& lock, uint64_t seq) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(opt.opWaitMs);
  opCv.wait_until(lock, deadline, [&] {
    const ops::Operation* op = ops.findSeq(seq);
    return !op || ops::isTerminal(op->state);
  });
  const ops::Operation* op = ops.findSeq(seq);
  if (!op) return toResult(makeError(500, "internal_error", "操作记录已被清理"));
  Json body = Json::object();
  body["operation"] = ops::toJson(*op);
  return okResult(std::move(body), ops::isTerminal(op->state) ? 200 : 202);
}

std::optional<ApiError> Engine::Impl::checkRevision(const Json& body, uint64_t* parsed) const {
  const auto it = body.find("expectedRevision");
  if (it == body.end()) return invalidRequest("expectedRevision", "缺少 expectedRevision");
  if (!it->is_string())
    return invalidRequest("expectedRevision", "expectedRevision 须为字符串");
  uint64_t v = 0;
  if (!parseDecimal(it->get<std::string>(), v))
    return invalidField("expectedRevision", "expectedRevision 须为十进制修订号");
  if (parsed) *parsed = v;
  if (v != revision) return revisionConflict();
  return std::nullopt;
}

ApiError Engine::Impl::revisionConflict() const {
  ApiError e = makeError(409, "revision_conflict",
                         "工程已被修改（当前修订 " + std::to_string(revision) + "），请刷新后重试");
  e.extras["projectRevision"] = std::to_string(revision);
  return e;
}

// ---------------------------------------------------------------- JSON ----

Json Engine::Impl::channelJson(const ChannelRuntime& rt) const {
  Json j = Json::object();
  j["id"] = rt.id;
  j["state"] = toString(rt.state);
  j["stateReason"] = reasonJson(rt.reason);
  const bool live = rt.state == ChState::Running || rt.state == ChState::Closing;
  const bool showEndpoint = live && rt.inst && rt.inst->endpointKnown;
  j["endpoint"] = showEndpoint ? endpointJson(rt.inst->endpoint) : Json(nullptr);
  j["modemLines"] = (rt.state == ChState::Running && rt.inst) ? modemLinesJson(*rt.inst) : Json(nullptr);
  Json peers = Json::array();
  if (live && rt.inst && rt.inst->type == project::ChannelType::TcpServer)
    for (const auto& entry : rt.inst->peers) peers.push_back(peerJson(entry.second));
  j["peers"] = std::move(peers);
  Json c = Json::object();
  c["rxBytes"] = std::to_string(rt.rxBytes);
  c["txBytes"] = std::to_string(rt.txBytes);
  c["rxEvents"] = std::to_string(rt.rxEvents);
  c["txEvents"] = std::to_string(rt.txEvents);
  j["counters"] = std::move(c);
  j["modbusBusy"] = rt.modbusOpSeq != 0;
  j["can"] = canRuntimeJson(rt);
  return j;
}

Json Engine::Impl::channelsJson() const {
  Json arr = Json::array();
  for (const auto& ch : project.channels) {
    const auto it = runtimes.find(ch.id);
    if (it != runtimes.end()) arr.push_back(channelJson(*it->second));
  }
  return arr;
}

Json Engine::Impl::projectUpdated(const char* cause, const std::string& channelId) const {
  Json j = Json::object();
  j["cause"] = cause;
  if (!channelId.empty()) j["channelId"] = channelId;
  j["projectGeneration"] = std::to_string(projectGeneration);
  j["projectRevision"] = std::to_string(revision);
  j["savedRevision"] = savedRevision ? Json(std::to_string(savedRevision)) : Json(nullptr);
  j["dirty"] = revision != baseline;
  j["projectFile"] = toJson(projectFile);
  j["project"] = project::toJson(project);
  j["channels"] = channelsJson();
  return j;
}

// ---------------------------------------------------------------- snapshot ----

namespace {

// docs/API.md "快照" capabilities, exactly as documented for this version.
const Json& capabilitiesJson() {
  static const Json caps = Json::parse(R"({
    "channelTypes": ["serial", "tcpClient", "tcpServer", "udp", "jlinkRtt", "canFd"],
    "rawSend": {"serial": true, "tcpClient": true, "tcpServer": true, "udp": true, "jlinkRtt": true, "canFd": false},
    "modbusRequests": {"serial": "rtu", "tcpClient": "tcp", "tcpServer": null, "udp": null, "jlinkRtt": null, "canFd": null},
    "modbusObserve": {"serial": "rtu", "tcpClient": "tcp", "tcpServer": "tcp", "udp": null, "jlinkRtt": null, "canFd": null},
    "projectFiles": true,
    "broadcast": false, "slaveSimulation": false, "loopSend": true, "periodicPoll": false,
    "autoReconnect": false, "scriptedWrite": false, "can": true, "jlinkRtt": true,
    "waveform": true, "diskCapture": false})");
  return caps;
}

// Keys in the order of docs/API.md "快照" limits.
Json limitsJson(const Options& opt) {
  Json j = Json::object();
  j["maxJsonBodyBytes"] = kMaxJsonBodyBytes;
  j["maxSendBytes"] = kMaxSendBytes;
  j["maxUdpDatagramBytes"] = kMaxUdpDatagramBytes;
  j["maxChannels"] = kMaxChannels;
  j["historyEvents"] = opt.eventLimits.historyEvents;
  j["historyBytes"] = opt.eventLimits.historyBytes;
  j["clientLagBytes"] = kClientLagBytes;
  j["viewRows"] = kViewRows;
  j["maxTcpPeers"] = kMaxTcpPeers;
  j["maxEventStreams"] = opt.eventLimits.maxStreams;
  j["maxPendingOperations"] = opt.opLimits.maxPending;
  j["maxQueuedPerChannel"] = opt.opLimits.maxPendingPerChannel;
  j["operationRetentionMs"] = opt.opLimits.retentionUs / 1000;
  return j;
}

}  // namespace

Json Engine::Impl::snapshotLocked(int64_t sessionExpiresAtUs) const {
  Json j = Json::object();
  j["instanceId"] = instanceId;
  // Every event is published under mu, so these agree with the state below.
  const uint64_t last = hub.lastEventId();
  j["eventId"] = std::to_string(last);
  Json history = Json::object();
  history["firstEventId"] = std::to_string(hub.firstEventId());
  history["lastEventId"] = std::to_string(last);
  j["history"] = std::move(history);
  j["projectGeneration"] = std::to_string(projectGeneration);
  j["projectRevision"] = std::to_string(revision);
  j["savedRevision"] = savedRevision ? Json(std::to_string(savedRevision)) : Json(nullptr);
  j["dirty"] = revision != baseline;
  j["projectFile"] = toJson(projectFile);
  j["project"] = project::toJson(project);
  j["channels"] = channelsJson();
  Json operations = Json::array();
  for (const ops::Operation* op : ops.nonTerminal()) operations.push_back(ops::toJson(*op));
  j["operations"] = std::move(operations);
  j["capabilities"] = capabilitiesJson();
  j["limits"] = limitsJson(opt);
  Json session = Json::object();
  session["expiresAtUs"] = std::to_string(sessionExpiresAtUs);
  j["session"] = std::move(session);
  Json server = Json::object();
  server["name"] = "EmbeddedDebugTerminal";
  server["version"] = EDT_VERSION_STRING;
  j["server"] = std::move(server);
  j["serverTimeUs"] = std::to_string(clock::wallUs());
  return j;
}

// ---------------------------------------------------------------- Engine ----

Engine::Engine(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}

Engine::~Engine() { shutdown(); }

const std::string& Engine::instanceId() const { return impl_->instanceId; }

events::EventHub& Engine::hub() { return impl_->hub; }

Json Engine::snapshot(int64_t sessionExpiresAtUs) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshotLocked(sessionExpiresAtUs);
}

ApiResult Engine::getOperation(const std::string& operationId) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->ops.prune(clock::monotonicUs());
  const ops::Operation* op = impl_->ops.find(operationId);
  if (!op) return toResult(notFound("操作不存在或已过期"));
  Json body = Json::object();
  body["operation"] = ops::toJson(*op);
  return okResult(std::move(body));
}

bool Engine::shuttingDown() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->shuttingDown;
}

void Engine::shutdown() {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> once(d.shutdownMu);
  if (d.shutdownDone) return;
  std::shared_ptr<PathPicker> picker;
  {
    std::lock_guard<std::mutex> lock(d.mu);
    d.shuttingDown = true;
    for (auto& entry : d.runtimes) {
      ChannelRuntime& rt = *entry.second;
      if (rt.state != ChState::Stopped && rt.state != ChState::Closing) d.requestClose(rt, 0);
    }
    for (auto& entry : d.runtimes) {
      entry.second->quit = true;
      entry.second->cv.notify_all();
    }
    for (auto& rt : d.retired) {
      rt->quit = true;
      rt->cv.notify_all();
    }
    d.projectQuit = true;
    d.projectCv.notify_all();
    picker = d.opt.picker;
  }
  if (picker) picker->cancel();
  // Joined without the lock. Safe: create, delete and the load commit refuse once
  // shuttingDown is set, so `runtimes` and `retired` no longer change.
  if (d.projectWorker.joinable()) d.projectWorker.join();
  for (auto& entry : d.runtimes)
    if (entry.second->worker.joinable()) entry.second->worker.join();
  for (auto& rt : d.retired)
    if (rt->worker.joinable()) rt->worker.join();
  {
    std::lock_guard<std::mutex> lock(d.mu);
    d.hub.close();  // streams end with "shutdown" after the events above
    d.shutdownDone = true;
  }
}

std::unique_ptr<hal::Transport> makeDefaultTransport(const project::Channel& channel,
                                                     std::atomic<uint64_t>* peerIds) {
  switch (channel.type()) {
    case project::ChannelType::Serial:
      return hal::makeSerialTransport(std::get<project::SerialSettings>(channel.settings));
    case project::ChannelType::TcpClient:
      return hal::makeTcpClientTransport(std::get<project::TcpClientSettings>(channel.settings));
    case project::ChannelType::TcpServer:
      return hal::makeTcpServerTransport(std::get<project::TcpServerSettings>(channel.settings),
                                         peerIds, kMaxTcpPeers);
    case project::ChannelType::Udp:
      return hal::makeUdpTransport(std::get<project::UdpSettings>(channel.settings),
                                   kMaxUdpDatagramBytes);
    case project::ChannelType::JLinkRtt:
      return hal::makeJLinkRttTransport(std::get<project::JLinkRttSettings>(channel.settings));
    case project::ChannelType::CanFd:
      return hal::makeCanFdTransport(std::get<project::CanFdSettings>(channel.settings));
  }
  return nullptr;
}

}  // namespace edt::engine
