// Channel worker: open, close and cleanup jobs, and Modbus framing set-up
// (docs/API.md section 6, docs/ARCHITECTURE.md "通道状态"). Send and Modbus jobs are in
// engine_send.cpp, stream handling in engine_sink.cpp.
//
// Jobs run on the channel's own worker with the engine lock held. The lock is released
// only around blocking transport calls (open, shutdown) and transport destruction.
#include <utility>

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

void leakTransport(std::unique_ptr<hal::Transport>& t) {
  (void)t.release();
}

// Stops the I/O threads of `inst` and closes its handles; call without the engine lock.
// When the OS did not finish pending I/O in time the transport keeps memory the OS may
// still write to (hal/transport.h), so it is leaked together with its proxy.
bool shutdownUnlocked(Instance& inst, int timeoutMs) {
  stopCanBackgroundTasksUnlocked(inst);
  bool ok = true;
  if (inst.transport) ok = inst.transport->shutdown(timeoutMs);
  if (inst.proxy) inst.proxy->detach();
  if (!ok) {
    leakTransport(inst.transport);  // deliberate leak
    (void)inst.proxy.release();     // late callbacks still find a detached proxy
  }
  return ok;
}

// Moves the instance of `rt` into a cleanup job that runs before anything else queued.
void reapInstance(Engine::Impl& d, ChannelRuntime& rt) {
  if (!rt.inst) return;
  Job reap;
  reap.type = Job::Type::Reap;
  reap.instance = std::move(rt.inst);
  d.pushJob(rt, std::move(reap), true);
}
// After an exception in a job (only allocation failures get there): keep the channel
// consistent and never destroy a transport that may still be in use.
void recoverJob(Engine::Impl& d, ChannelRuntime& rt, Job& job) {
  rt.inflightSeq = 0;
  if (job.instance) {
    leakTransport(job.instance->transport);
    (void)job.instance->proxy.release();
  }
  const hal::Error internal = halError("io_error", "内部错误");
  if ((job.type == Job::Type::Open && rt.state == ChState::Opening) ||
      (job.type == Job::Type::Close && rt.state == ChState::Closing)) {
    reapInstance(d, rt);  // a later close then finishes the channel
    d.setState(rt, ChState::Error, internal);
  }
  if (job.type == Job::Type::Modbus) {
    if (rt.modbusOpSeq == job.opSeq) rt.modbusOpSeq = 0;
    if (rt.inst) {
      if (rt.inst->tracker && rt.inst->tracker->pending())
        rt.inst->tracker->cancel(clock::monotonicUs());
      rt.inst->txnOpSeq = 0;
      rt.inst->deferredRx.clear();
    }
  }
  if (job.opSeq != 0)
    d.opFinish(job.opSeq, ops::State::Failed, nullptr, opError(internal), std::nullopt);
}

}  // namespace

// ---------------------------------------------------------------- worker ----

void Engine::Impl::workerLoop(ChannelRuntime* rt) {
  std::unique_lock<std::mutex> lock(mu);
  for (;;) {
    rt->cv.wait(lock, [rt] { return !rt->jobs.empty() || rt->quit; });
    if (rt->jobs.empty()) break;  // quit, and every accepted job has run
    Job job = std::move(rt->jobs.front());
    rt->jobs.pop_front();
    try {
      switch (job.type) {
        case Job::Type::Open: runOpen(*rt, job, lock); break;
        case Job::Type::Close: runClose(*rt, job, lock); break;
        case Job::Type::Send: runSend(*rt, job, lock); break;
        case Job::Type::Modbus: runModbus(*rt, job, lock); break;
        case Job::Type::Reap: runReap(*rt, job, lock); break;
        case Job::Type::Lines: runLines(*rt, job, lock); break;
        case Job::Type::CanSend: runCanSend(*rt, job, lock); break;
        case Job::Type::CanSubChannelConfig: runCanSubChannelConfig(*rt, job, lock); break;
        case Job::Type::CanSubChannelToggle: runCanSubChannelToggle(*rt, job, lock); break;
        case Job::Type::CanFilters: runCanFilters(*rt, job, lock); break;
        case Job::Type::CanReset: runCanReset(*rt, job, lock); break;
        case Job::Type::CanRepeater: runCanRepeater(*rt, job, lock); break;
      }
    } catch (...) {
      if (!lock.owns_lock()) lock.lock();
      recoverJob(*this, *rt, job);
    }
  }
  // Defensive: every path above leaves a stopped runtime without an instance.
  if (rt->inst && (rt->inst->transport || rt->inst->proxy)) {
    std::unique_ptr<Instance> inst = std::move(rt->inst);
    lock.unlock();
    shutdownUnlocked(*inst, opt.closeTimeoutMs);
    inst.reset();
    lock.lock();
  }
  rt->finished = true;
}

// ---------------------------------------------------------------- open ----

void Engine::Impl::runOpen(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock) {
  if (rt.state != ChState::Opening || !rt.inst) {
    // Closed before the job started: the Close job queued behind it stops the channel.
    opFinish(job.opSeq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  opRunning(job.opSeq);
  // rt.inst stays in place while unlocked: during opening only this worker replaces it.
  Instance* inst = rt.inst.get();
  std::unique_ptr<hal::Transport> transport;
  std::optional<hal::Error> err;
  hal::Endpoint ep;
  lock.unlock();
  try {
    transport = opt.transportFactory(job.channel, &peerIds);
    if (!transport)
      err = halError("io_error", "无法创建通道");
    else
      err = transport->open(inst->cancelOpen, ep);
  } catch (...) {
    err = halError("io_error", "无法创建通道");
  }
  if (err) transport.reset();  // a failed open() already released what it acquired
  lock.lock();

  if (rt.state != ChState::Opening || rt.inst.get() != inst) {
    // Closed while opening. A transport that did open (never started) goes to the
    // queued Close job, which shuts it down.
    if (transport && rt.inst.get() == inst) inst->transport = std::move(transport);
    if (transport) {
      lock.unlock();
      transport.reset();
      lock.lock();
    }
    opFinish(job.opSeq, ops::State::Cancelled, nullptr, cancelledError(), std::nullopt);
    return;
  }
  if (err) {
    std::unique_ptr<Instance> gone = std::move(rt.inst);  // holds no transport or proxy
    setState(rt, ChState::Error, *err);
    opFinish(job.opSeq, ops::State::Failed, nullptr, opError(*err), std::nullopt);
    return;
  }
  inst->transport = std::move(transport);
  if (const auto* serial = std::get_if<project::SerialSettings>(&job.channel.settings)) {
    inst->hasModemLines = true;
    inst->dtr = true;
    inst->rtsControllable = serial->flowControl != project::FlowControl::Hardware;
    inst->rts = inst->rtsControllable;
  }
  if (const auto* can = std::get_if<project::CanFdSettings>(&job.channel.settings)) {
    inst->can.active = true;
    inst->can.driverMode = can->driverMode;
    inst->can.channelCount = can->channelCount;
    for (auto& c : inst->can.rxFrameCounter) c.store(0, std::memory_order_relaxed);
    if (hal::CanTransport* ct = inst->transport->asCanTransport()) {
      inst->can.hardwareInfo = ct->deviceInfo();
      inst->can.status = ct->latestStatus();
      inst->can.repeaterMode = ct->repeaterMode();
    }
  }
  const auto* rtt = std::get_if<project::JLinkRttSettings>(&job.channel.settings);
  inst->endpointKnown = inst->type != project::ChannelType::Serial &&
                        inst->type != project::ChannelType::CanFd &&
                        (!rtt || rtt->mode == "bridge");
  if (inst->endpointKnown) inst->endpoint = std::move(ep);
  setupFraming(rt, *inst, job.channel);
  inst->proxy = std::make_unique<SinkProxy>(this, rt.id, inst->generation);
  try {
    // Under the lock: callbacks wait for it. Publish Running only after start()
    // succeeds, so a failed I/O thread never produces a false running event.
    inst->transport->start(inst->proxy.get());
  } catch (...) {
    const hal::Error e = halError("io_error", "无法启动通道的接收线程");
    reapInstance(*this, rt);
    setState(rt, ChState::Error, e);
    opFinish(job.opSeq, ops::State::Failed, nullptr, opError(e), std::nullopt);
    return;
  }
  setState(rt, ChState::Running, std::nullopt);
  Json result = Json::object();
  result["endpoint"] = inst->endpointKnown ? endpointJson(inst->endpoint) : Json(nullptr);
  opFinish(job.opSeq, ops::State::Succeeded, std::move(result), std::nullopt, std::nullopt);
}

// ---------------------------------------------------------------- close ----

void Engine::Impl::runClose(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock) {
  opRunning(job.opSeq);
  Json stopped = Json::object();
  stopped["alreadyStopped"] = false;
  if (!rt.inst || !rt.inst->transport) {
    // Error state, or closed before the transport opened: nothing to stop.
    std::unique_ptr<Instance> gone = std::move(rt.inst);
    setState(rt, ChState::Stopped, std::nullopt);
    opFinish(job.opSeq, ops::State::Succeeded, std::move(stopped), std::nullopt, std::nullopt);
    return;
  }
  Instance* inst = rt.inst.get();
  lock.unlock();
  stopCanBackgroundTasksUnlocked(*inst);
  // Callbacks may still deliver until shutdown() returns; they see state closing.
  const bool ok = inst->transport->shutdown(opt.closeTimeoutMs);
  if (inst->proxy) inst->proxy->detach();
  lock.lock();
  std::unique_ptr<Instance> gone = std::move(rt.inst);
  if (!ok) {
    // The OS may still write to the transport's buffers: keep them for good.
    leakTransport(gone->transport);
    (void)gone->proxy.release();
  }
  flushAll(rt, *gone, clock::monotonicUs());
  for (const auto& entry : gone->peers) {
    Json j = Json::object();
    j["channelId"] = rt.id;
    j["peerId"] = peerIdString(entry.first);
    j["reason"] = reasonJson(halError("stopping", "通道已关闭"));
    emit("peer.disconnected", std::move(j));
  }
  gone->peers.clear();
  if (ok) {
    setState(rt, ChState::Stopped, std::nullopt);
    opFinish(job.opSeq, ops::State::Succeeded, std::move(stopped), std::nullopt, std::nullopt);
  } else {
    const hal::Error e = halError("close_timeout", "关闭通道超时，系统未及时结束未完成的 I/O");
    setState(rt, ChState::Error, e);
    opFinish(job.opSeq, ops::State::Failed, nullptr, opError(e), std::nullopt);
  }
  lock.unlock();
  gone.reset();  // the transport's destructor runs without the lock
  lock.lock();
}

void Engine::Impl::runReap(ChannelRuntime&, Job& job, std::unique_lock<std::mutex>& lock) {
  std::unique_ptr<Instance> inst = std::move(job.instance);
  if (!inst) return;
  lock.unlock();
  shutdownUnlocked(*inst, opt.closeTimeoutMs);
  inst.reset();
  lock.lock();
}

// ---------------------------------------------------------------- framing ----

// Serial (8 data bits): RTU framers and a transaction tracker. tcpClient: MBAP framers
// and a tracker. tcpServer: MBAP framers per connection, made in onPeerConnected.
// RTT, UDP and serial with other data bits carry raw data only.
void Engine::Impl::setupFraming(ChannelRuntime&, Instance& inst, const project::Channel& ch) {
  switch (ch.type()) {
    case project::ChannelType::Serial: {
      const auto& s = std::get<project::SerialSettings>(ch.settings);
      if (s.dataBits != 8) break;
      const modbus::RtuTiming timing = modbus::rtuTiming(s.baudRate, project::bitsPerCharacter(s));
      inst.rx.rtu = std::make_unique<modbus::RtuFramer>(timing, modbus::Role::Undetermined);
      inst.tx.rtu = std::make_unique<modbus::RtuFramer>(timing, modbus::Role::Request);
      inst.tracker = std::make_unique<modbus::TransactionTracker>(modbus::Transport::Rtu);
      inst.mbTransport = modbus::Transport::Rtu;
      break;
    }
    case project::ChannelType::TcpClient:
      inst.rx.mbap = std::make_unique<modbus::MbapFramer>(modbus::Role::Response);
      inst.tx.mbap = std::make_unique<modbus::MbapFramer>(modbus::Role::Request);
      inst.tracker = std::make_unique<modbus::TransactionTracker>(modbus::Transport::Tcp);
      inst.mbTransport = modbus::Transport::Tcp;
      break;
    case project::ChannelType::TcpServer:
      inst.mbTransport = modbus::Transport::Tcp;
      break;
    case project::ChannelType::Udp:
    case project::ChannelType::JLinkRtt:
    case project::ChannelType::CanFd:
      break;
  }
}

}  // namespace edt::engine
