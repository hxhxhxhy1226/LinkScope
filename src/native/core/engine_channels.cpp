// Channel runtimes and channel requests: create, update, delete, open and close
// (docs/API.md sections 5 and 6).
#include <algorithm>
#include <stdexcept>
#include <utility>

#include "core/clock.h"
#include "core/crypto.h"
#include "core/engine_internal.h"

namespace edt::engine {
namespace {

// Whole-project paths of channel `index` ("channels[3].settings.port") as request paths.
project::ValidationError forRequest(project::ValidationError e, size_t index) {
  const std::string prefix = "channels[" + std::to_string(index) + "]";
  if (e.path.compare(0, prefix.size(), prefix) == 0) {
    e.path.erase(0, prefix.size());
    if (!e.path.empty() && e.path[0] == '.') e.path.erase(0, 1);
  }
  return e;
}

// Ends queued send, Modbus and line-control jobs and the waiting transaction. A job
// already running without the lock is finished by its own worker routine.
void endPending(Engine::Impl& d, ChannelRuntime& rt, ops::State state, const ops::OpError& err,
                int64_t nowMono) {
  for (auto it = rt.jobs.begin(); it != rt.jobs.end();) {
    if (it->type == Job::Type::Send || it->type == Job::Type::Modbus ||
        it->type == Job::Type::Lines || it->type == Job::Type::CanSend ||
        it->type == Job::Type::CanSubChannelConfig || it->type == Job::Type::CanSubChannelToggle ||
        it->type == Job::Type::CanFilters || it->type == Job::Type::CanReset ||
        it->type == Job::Type::CanRepeater) {
      if (it->opSeq != 0) {
        if (rt.modbusOpSeq == it->opSeq) rt.modbusOpSeq = 0;
        const bool byteJob = it->type == Job::Type::Send || it->type == Job::Type::Modbus;
        const std::optional<size_t> count = byteJob ? std::optional<size_t>(0) : std::nullopt;
        d.opFinish(it->opSeq, state, nullptr, err, count);
      }
      it = rt.jobs.erase(it);
    } else {
      ++it;
    }
  }
  if (rt.modbusOpSeq != 0 && rt.modbusOpSeq != rt.inflightSeq) {
    size_t written = 0;
    if (rt.inst && rt.inst->txnOpSeq == rt.modbusOpSeq) {
      written = rt.inst->txnAdu.size();
      if (rt.inst->tracker) rt.inst->tracker->cancel(nowMono);
      rt.inst->txnOpSeq = 0;
      rt.inst->deferredRx.clear();
    }
    d.opFinish(rt.modbusOpSeq, state, nullptr, err, written);
    rt.modbusOpSeq = 0;
  }
}

}  // namespace

// ---------------------------------------------------------------- runtimes ----

ChannelRuntime* Engine::Impl::runtime(const std::string& id) {
  const auto it = runtimes.find(id);
  return it == runtimes.end() ? nullptr : it->second.get();
}

ChannelRuntime& Engine::Impl::addRuntime(RuntimeMap& into, const std::string& id) {
  auto [it, inserted] = into.try_emplace(id, std::make_unique<ChannelRuntime>());
  if (!inserted) throw std::logic_error("duplicate channel runtime");
  ChannelRuntime* raw = it->second.get();
  raw->id = id;
  try {
    raw->worker = std::thread([this, raw] { workerLoop(raw); });
  } catch (...) {
    into.erase(it);  // the thread was never created, so nothing is joinable
    throw;
  }
  return *raw;
}

ChannelRuntime& Engine::Impl::addRuntime(const std::string& id) { return addRuntime(runtimes, id); }

void Engine::Impl::retire(std::unique_ptr<ChannelRuntime> rt) {
  if (!rt) return;
  rt->quit = true;
  rt->cv.notify_all();
  retired.push_back(std::move(rt));
}

std::vector<std::unique_ptr<ChannelRuntime>> Engine::Impl::takeFinished() {
  std::vector<std::unique_ptr<ChannelRuntime>> done;
  for (auto it = retired.begin(); it != retired.end();) {
    if ((*it)->finished) {
      done.push_back(std::move(*it));
      it = retired.erase(it);
    } else {
      ++it;
    }
  }
  return done;
}
void Engine::Impl::setState(ChannelRuntime& rt, ChState s, std::optional<hal::Error> reason) {
  const ChState previous = rt.state;
  rt.state = s;
  rt.reason = std::move(reason);
  Json j = Json::object();
  j["channelId"] = rt.id;
  j["state"] = toString(s);
  j["previousState"] = toString(previous);
  j["stateReason"] = reasonJson(rt.reason);
  const bool live = s == ChState::Running || s == ChState::Closing;
  const bool showEndpoint = live && rt.inst && rt.inst->endpointKnown;
  j["endpoint"] = showEndpoint ? endpointJson(rt.inst->endpoint) : Json(nullptr);
  j["modemLines"] = (s == ChState::Running && rt.inst) ? modemLinesJson(*rt.inst) : Json(nullptr);
  j["can"] = canRuntimeJson(rt);
  emit("channel.state", std::move(j));
}

void Engine::Impl::pushJob(ChannelRuntime& rt, Job job, bool front) {
  if (front)
    rt.jobs.push_front(std::move(job));
  else
    rt.jobs.push_back(std::move(job));
  rt.cv.notify_all();
}

void Engine::Impl::cancelPendingWork(ChannelRuntime& rt, int64_t nowMono) {
  endPending(*this, rt, ops::State::Cancelled, cancelledError(), nowMono);
}

void Engine::Impl::failPendingWork(ChannelRuntime& rt, const hal::Error& reason) {
  ops::OpError err;
  err.code = reason.code;
  err.message = reason.message;
  endPending(*this, rt, ops::State::Failed, err, clock::monotonicUs());
}

void Engine::Impl::requestClose(ChannelRuntime& rt, uint64_t opSeq) {
  if (rt.state == ChState::Opening) {
    if (rt.inst) rt.inst->cancelOpen = true;
  } else if (rt.state == ChState::Running) {
    cancelPendingWork(rt, clock::monotonicUs());
    // Signal background CAN scheduler / baudrate detector & transport stop atomically under mu.
    if (rt.inst) signalCanBackgroundStop(*rt.inst);
    if (rt.inst && rt.inst->transport) rt.inst->transport->requestStop();
  }
  setState(rt, ChState::Closing, std::nullopt);
  Job job;
  job.type = Job::Type::Close;
  job.opSeq = opSeq;
  pushJob(rt, std::move(job));
}

// ---------------------------------------------------------------- requests ----

ApiResult Engine::createChannel(const Json& body) {
  Impl& d = *impl_;
  Joiner joiner;
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"displayName", "type", "settings", "expectedRevision"}))
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  if (auto e = d.checkRevision(body)) return toResult(*e);
  if (d.project.channels.size() >= kMaxChannels)
    return toResult(quotaError("最多只能有 32 个通道"));
  project::Channel ch;
  if (auto e = project::parseChannelDefinition(body, ch)) return toResult(validationApiError(*e));
  do {
    ch.id = "ch-" + crypto::randomHex(4);
  } while (d.project.findChannel(ch.id) || d.runtimes.count(ch.id));
  project::Project next = d.project;
  next.channels.push_back(ch);
  if (auto e = project::validate(next))
    return toResult(validationApiError(forRequest(*e, next.channels.size() - 1)));
  joiner.list = d.takeFinished();
  d.addRuntime(ch.id);
  d.project = std::move(next);
  ++d.revision;
  d.emit("project.updated", d.projectUpdated("channel.created", ch.id));
  Json out = Json::object();
  out["channel"] = project::toJson(ch);
  out["projectRevision"] = std::to_string(d.revision);
  return okResult(std::move(out), 201);
}
ApiResult Engine::updateChannel(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"displayName", "type", "settings", "expectedRevision"}))
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* old = d.project.findChannel(channelId);
  if (!rt || !old) return toResult(notFound("通道不存在"));
  if (auto e = d.checkRevision(body)) return channelError(*e, channelId);
  if (rt->state != ChState::Stopped)
    return toResult(invalidState(*rt, "只有已停止的通道才能修改"));
  project::Channel ch;
  if (auto e = project::parseChannelDefinition(body, ch))
    return channelError(validationApiError(*e), channelId);
  ch.id = channelId;
  const bool typeChanged = ch.type() != old->type();
  project::Project next = d.project;
  size_t index = 0;
  while (index < next.channels.size() && next.channels[index].id != channelId) ++index;
  next.channels[index] = ch;
  if (auto e = project::validate(next)) {
    if (e->path.compare(0, 8, "parsers[") == 0)
      return channelError(invalidField(typeChanged ? "type" : "settings.dataBits",
                                       "新定义与已绑定的解析不相容，请先解除解析绑定"),
                          channelId);
    return channelError(validationApiError(forRequest(*e, index)), channelId);
  }
  d.project = std::move(next);
  ++d.revision;
  d.emit("project.updated", d.projectUpdated("channel.updated", channelId));
  Json out = Json::object();
  out["channel"] = project::toJson(ch);
  out["projectRevision"] = std::to_string(d.revision);
  return okResult(std::move(out));
}

ApiResult Engine::deleteChannel(const std::string& channelId, const std::string* expectedRevision) {
  Impl& d = *impl_;
  Joiner joiner;
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  const auto it = d.runtimes.find(channelId);
  if (it == d.runtimes.end() || !d.project.findChannel(channelId))
    return toResult(notFound("通道不存在"));
  Json query = Json::object();
  if (expectedRevision) query["expectedRevision"] = *expectedRevision;
  if (auto e = d.checkRevision(query)) return channelError(*e, channelId);
  if (it->second->state != ChState::Stopped)
    return toResult(invalidState(*it->second, "只有已停止的通道才能删除"));
  project::removeChannel(d.project, channelId);
  d.retire(std::move(it->second));
  d.runtimes.erase(it);
  ++d.revision;
  d.emit("project.updated", d.projectUpdated("channel.deleted", channelId));
  joiner.list = d.takeFinished();
  Json out = Json::object();
  out["projectRevision"] = std::to_string(d.revision);
  return okResult(std::move(out));
}

ApiResult Engine::openChannel(const std::string& channelId) {
  Impl& d = *impl_;
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  switch (rt->state) {
    case ChState::Opening:
    case ChState::Closing:
      return toResult(busyError("通道正在打开或关闭，请稍后再试", channelId));
    case ChState::Running: return toResult(invalidState(*rt, "通道已在运行"));
    case ChState::Error: return toResult(invalidState(*rt, "通道处于错误状态，请先关闭"));
    case ChState::Stopped: break;
  }
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);
  const uint64_t seq = d.newOp(ops::Kind::Open, channelId).seq;
  if (rt->inst) {  // defensive: a stopped channel has no instance
    Job reap;
    reap.type = Job::Type::Reap;
    reap.instance = std::move(rt->inst);
    d.pushJob(*rt, std::move(reap));
  }
  rt->inst = std::make_unique<Instance>();
  rt->inst->generation = ++d.nextGeneration;
  rt->inst->type = ch->type();
  d.setState(*rt, ChState::Opening, std::nullopt);
  Job job;
  job.type = Job::Type::Open;
  job.opSeq = seq;
  job.channel = *ch;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

ApiResult Engine::closeChannel(const std::string& channelId) {
  Impl& d = *impl_;
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  ChannelRuntime* rt = d.runtime(channelId);
  if (!rt || !d.project.findChannel(channelId)) return toResult(notFound("通道不存在"));
  if (rt->state == ChState::Closing) return toResult(busyError("通道正在关闭", channelId));
  // Closing is an operation too: honour the advertised global/per-channel caps.
  // Program shutdown closes directly without creating an operation, so a full
  // command queue can never prevent the process from releasing devices on exit.
  if (!d.ops.canCreate(channelId))
    return channelError(quotaError("操作队列已满，请等待已有操作完成"), channelId);
  const uint64_t seq = d.newOp(ops::Kind::Close, channelId).seq;
  if (rt->state == ChState::Stopped) {
    Json result = Json::object();
    result["alreadyStopped"] = true;
    d.opFinish(seq, ops::State::Succeeded, std::move(result), std::nullopt, std::nullopt);
  } else {
    d.requestClose(*rt, seq);
  }
  return d.waitOp(lock, seq);
}

ApiResult Engine::setModemLines(const std::string& channelId, const Json& body) {
  Impl& d = *impl_;
  std::unique_lock<std::mutex> lock(d.mu);
  if (d.shuttingDown) return toResult(shuttingDownError());
  if (!body.is_object()) return toResult(invalidRequest("", "请求体应为 JSON 对象"));
  if (auto k = firstUnknown(body, {"dtr", "rts"}))
    return toResult(invalidRequest(*k, *k + "：未知字段"));
  std::optional<bool> dtr;
  std::optional<bool> rts;
  if (const auto it = body.find("dtr"); it != body.end()) {
    if (!it->is_boolean()) return toResult(invalidRequest("dtr", "dtr 应为布尔值"));
    dtr = it->get<bool>();
  }
  if (const auto it = body.find("rts"); it != body.end()) {
    if (!it->is_boolean()) return toResult(invalidRequest("rts", "rts 应为布尔值"));
    rts = it->get<bool>();
  }
  if (!dtr.has_value() && !rts.has_value())
    return toResult(invalidRequest("", "至少需要提供 dtr 或 rts 中的一项"));
  ChannelRuntime* rt = d.runtime(channelId);
  const project::Channel* ch = d.project.findChannel(channelId);
  if (!rt || !ch) return toResult(notFound("通道不存在"));
  if (ch->type() != project::ChannelType::Serial)
    return toResult(makeError(501, "unsupported", "只有串口通道支持 DTR/RTS 引脚控制", {}, channelId));
  if (rt->state != ChState::Running || !rt->inst || !rt->inst->transport)
    return toResult(invalidState(*rt, "通道未运行，不能控制 DTR/RTS 引脚"));
  if (rts.has_value() && !rt->inst->rtsControllable)
    return channelError(invalidField("rts", "当前串口启用了 RTS/CTS 硬件流控，无法手动切换 RTS 电平"), channelId);
  if (!d.ops.canCreate(channelId)) return channelError(quotaError("操作队列已满"), channelId);
  const uint64_t seq = d.newOp(ops::Kind::SerialLines, channelId).seq;
  Job job;
  job.type = Job::Type::Lines;
  job.opSeq = seq;
  job.dtr = dtr;
  job.rts = rts;
  d.pushJob(*rt, std::move(job));
  return d.waitOp(lock, seq);
}

}  // namespace edt::engine
