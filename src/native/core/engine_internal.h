#pragma once
// Engine internals shared by core/engine*.cpp. Everything here is guarded by
// Engine::Impl::mu unless stated otherwise.
//
// Lock order: SinkProxy::m_ -> Impl::mu -> EventHub's own lock. Nothing waits for a
// thread, a device or a dialog while holding Impl::mu.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/engine.h"
#include "hal/can_transport.h"
#include "protocol/modbus.h"

namespace edt::engine {

class CanDiskLogger;
class CanTxScheduler;
class CanBaudDetector;

enum class ChState { Stopped, Opening, Running, Error, Closing };
const char* toString(ChState s);  // "stopped", "opening", "running", "error", "closing"

// Modbus framing of one byte stream; inactive when neither framer is set.
struct Framer {
  std::unique_ptr<modbus::RtuFramer> rtu;
  std::unique_ptr<modbus::MbapFramer> mbap;

  bool active() const { return rtu || mbap; }
  void feed(const uint8_t* data, size_t len, int64_t nowUs, std::vector<modbus::Frame>& out);
  // Bytes written by this program as one write: RTU frames end with the write.
  void feedWrite(const uint8_t* data, size_t len, int64_t nowUs, std::vector<modbus::Frame>& out);
  void poll(int64_t nowUs, std::vector<modbus::Frame>& out);
  void flush(int64_t nowUs, std::vector<modbus::Frame>& out);
  uint64_t streamOffset() const;
};

struct PeerState {
  hal::Peer peer;
  int64_t connectedAtWallUs = 0;
  Framer rx;  // client requests
  Framer tx;  // our replies
};

// The hal::Sink handed to a transport. Callbacks run on transport I/O threads; each
// one takes m_, then the engine lock, and is dropped when the proxy is detached or
// the channel no longer runs this instance (generation check).
class SinkProxy final : public hal::Sink {
 public:
  SinkProxy(Engine::Impl* impl, std::string channelId, uint64_t generation);
  // Waits for a running callback, then turns all later callbacks into no-ops. Never
  // call with the engine lock held.
  void detach();

  void onReceive(const hal::RxInfo& info, const uint8_t* data, size_t len, int64_t monoUs) override;
  void onTick(int64_t monoUs) override;
  void onPeerConnected(const hal::Peer& peer, int64_t monoUs) override;
  void onPeerDisconnected(uint64_t peerId, const hal::Error& reason, int64_t monoUs) override;
  void onPeerRejected(const hal::Peer& peer, const hal::Error& reason, int64_t monoUs) override;
  void onLineError(const std::vector<std::string>& errors, int64_t monoUs) override;
  void onCanFrame(const hal::CanFrameEvent& ev, int64_t monoUs) override;
  void onCanStatus(const hal::CanDeviceStatus& status, int64_t monoUs) override;
  void onStopped(bool orderly, const hal::Error& reason, int64_t monoUs) override;

 private:
  std::mutex m_;
  bool detached_ = false;
  Engine::Impl* impl_;
  std::string channelId_;
  uint64_t generation_;
};

// One opening or open transport of a channel and everything tied to its stream.
struct Instance {
  uint64_t generation = 0;
  project::ChannelType type = project::ChannelType::Serial;
  // Declared before `transport` so the transport, whose destructor stops its I/O threads,
  // is destroyed first. Both are destroyed without the engine lock.
  std::unique_ptr<SinkProxy> proxy;
  std::unique_ptr<hal::Transport> transport;
  hal::Endpoint endpoint;
  bool endpointKnown = false;           // public network endpoint of a successful open
  bool hasModemLines = false;           // serial channels report live DTR/RTS state
  // nullopt while a line change is in flight or its physical outcome is unknown.
  std::optional<bool> dtr = true;
  std::optional<bool> rts = true;
  bool rtsControllable = true;          // false under hardware RTS/CTS flow control
  std::atomic<bool> cancelOpen{false};  // read by Transport::open() without the lock
  Framer rx, tx;  // serial and tcpClient
  std::unique_ptr<modbus::TransactionTracker> tracker;  // serial (8 data bits), tcpClient
  modbus::Transport mbTransport = modbus::Transport::Rtu;
  std::map<uint64_t, PeerState> peers;  // tcpServer
  std::vector<modbus::Frame> deferredRx;  // RX frames while a request is being written
  // The transaction in progress (rt.modbusOpSeq != 0).
  uint64_t txnOpSeq = 0;
  modbus::Request txnRequest;
  uint16_t txnTid = 0;
  std::vector<uint8_t> txnAdu;
  int64_t txnWrittenUs = 0;

  struct CanRuntimeState {
    bool active = false;
    std::string driverMode;
    uint8_t channelCount = 1;
    hal::CanDeviceHardwareInfo hardwareInfo;
    hal::CanDeviceStatus status;
    hal::CanRepeaterMode repeaterMode = hal::CanRepeaterMode::Disabled;
    std::array<zqwl::BusState, 4> lastBusState{};
    std::array<uint8_t, 4> lastTec{};
    std::array<uint8_t, 4> lastRec{};
    std::array<std::atomic<uint64_t>, 4> rxFrameCounter{};
    std::shared_ptr<CanDiskLogger> logger;
    std::shared_ptr<CanTxScheduler> txScheduler;
    std::shared_ptr<CanBaudDetector> baudDetector;
  } can;
};

struct Job {
  enum class Type {
    Open,
    Close,
    Send,
    Modbus,
    Reap,
    Lines,
    CanSend,
    CanSubChannelConfig,
    CanSubChannelToggle,
    CanFilters,
    CanReset,
    CanRepeater,
  };
  Type type = Type::Open;
  uint64_t opSeq = 0;              // 0: no operation (shutdown close, reap)
  project::Channel channel;        // Open
  std::vector<uint8_t> data;       // Send
  uint64_t peerId = 0;             // Send (tcpServer)
  std::optional<bool> dtr, rts;     // Lines: serialized on the channel worker
  modbus::Request request;         // Modbus
  int64_t timeoutUs = 0;           // Modbus
  int64_t maxResponseUs = 0;       // Modbus, 0 = none
  std::unique_ptr<Instance> instance;  // Reap
  zqwl::CanFrame canFrame;
  uint8_t canSubChannel = 0;
  bool canEnabled = false;
  bool canSaveToFlash = false;
  bool canFilterEnabled = false;
  bool canAllSubChannels = false;
  project::CanSubChannelConfig canSubConfig;
  std::vector<project::CanFilterRule> canFilters;
  hal::CanRepeaterMode canRepeaterMode = hal::CanRepeaterMode::Disabled;
};

struct ChannelRuntime {
  std::string id;
  ChState state = ChState::Stopped;
  std::optional<hal::Error> reason;
  uint64_t rxBytes = 0, txBytes = 0, rxEvents = 0, txEvents = 0;
  std::unique_ptr<Instance> inst;
  uint64_t modbusOpSeq = 0;   // non-terminal modbus operation (modbusBusy)
  uint64_t inflightSeq = 0;   // operation whose write is running without the lock
  std::deque<Job> jobs;
  std::condition_variable cv;
  bool quit = false;      // set when deleted, replaced by a load or at shutdown
  bool finished = false;  // worker returned (set under the lock as its last action)
  std::thread worker;
};

using RuntimeMap = std::map<std::string, std::unique_ptr<ChannelRuntime>>;

// Joins finished runtimes after the engine lock is released (declare before the lock).
struct Joiner {
  std::vector<std::unique_ptr<ChannelRuntime>> list;
  ~Joiner() {
    for (auto& rt : list)
      if (rt && rt->worker.joinable()) rt->worker.join();
  }
};

struct ProjectJob {
  enum class Type { Load, Save };
  Type type = Type::Load;
  uint64_t opSeq = 0;
  uint64_t expectedRevision = 0;
  project::Project snapshot;  // Save: the project at expectedRevision
  bool saveAs = false;
  std::wstring currentPath;
  std::wstring suggestedName;
};

struct ProjectFileInfo {
  std::wstring path;
  std::string name;      // file name, UTF-8
  std::string pathUtf8;  // full path, UTF-8
};
// {"name", "path"} or null.
Json toJson(const std::optional<ProjectFileInfo>& f);
ProjectFileInfo makeProjectFileInfo(const std::wstring& path);

// ---------------------------------------------------------------- helpers ----

// First member of `o` not in `allowed`, or nullopt if there is none.
std::optional<std::string> firstUnknown(const Json& o, std::initializer_list<const char*> allowed);
// Canonical non-negative decimal ("0" or no leading zeros, at most 20 digits).
bool parseDecimal(const std::string& s, uint64_t& out);
Json endpointJson(const hal::Endpoint& ep);
Json modemLinesJson(const Instance& inst);
Json peerJson(const PeerState& p);  // {peerId, remoteAddress, remotePort, connectedAtUs}
Json reasonJson(const std::optional<hal::Error>& e);  // {"code","message"} or null
ApiError invalidRequest(const std::string& field, const std::string& message);
ApiError invalidField(const std::string& field, const std::string& message);
ApiError notFound(const std::string& message);
ApiError shuttingDownError();
ApiError quotaError(const std::string& message);
ApiError invalidState(const ChannelRuntime& rt, const std::string& message);
ApiError busyError(const std::string& message, const std::string& channelId);
// A project validation error: invalid_request for a missing, unknown or wrongly typed
// member (docs/API.md "错误"), invalid_field for a bad value; `field` is its path.
ApiError validationApiError(const project::ValidationError& e);
// toResult(e) with e.channelId set to `channelId` when the error names no channel.
ApiResult channelError(ApiError e, const std::string& channelId);

// ---------------------------------------------------------------- Impl ----

struct Engine::Impl {
  explicit Impl(Options o);

  Options opt;
  std::string instanceId;
  events::EventHub hub;
  std::mutex mu;
  std::condition_variable opCv;  // notified whenever an operation finishes
  ops::OperationStore ops;
  project::Project project;
  uint64_t projectGeneration = 0;  // increments on successful load, even for the same project ID
  uint64_t revision = 1;
  uint64_t savedRevision = 0;  // 0 = null (never loaded or saved)
  uint64_t baseline = 1;       // revision of the last load or save; dirty = revision != baseline
  std::optional<ProjectFileInfo> projectFile;
  RuntimeMap runtimes;
  std::vector<std::unique_ptr<ChannelRuntime>> retired;  // workers still draining
  std::atomic<uint64_t> peerIds{0};
  uint64_t nextGeneration = 0;
  bool shuttingDown = false;
  bool shutdownDone = false;
  std::mutex shutdownMu;  // serializes shutdown() callers; taken before mu

  std::thread projectWorker;
  std::deque<ProjectJob> projectJobs;
  std::condition_variable projectCv;
  bool projectBusy = false;  // a load or save is queued or running
  bool projectQuit = false;
  std::atomic<bool> captureDialogBusy{false};

  // ---- events and operations (mu held) ----
  void emit(const char* type, Json payload);
  ops::Operation& newOp(ops::Kind kind, const std::string& channelId);  // emits
  void opRunning(uint64_t seq);                                         // emits
  // Finishes a non-terminal operation (emits, notifies opCv); ignored when terminal.
  void opFinish(uint64_t seq, ops::State state, Json result, std::optional<ops::OpError> error,
                std::optional<size_t> bytesWritten);
  ops::OpError cancelledError() const;
  // Waits up to opWaitMs for the operation, then 200 (terminal) or 202 with it.
  ApiResult waitOp(std::unique_lock<std::mutex>& lock, uint64_t seq);
  // Checks body.expectedRevision: present (else invalid_request), a string (else
  // invalid_request), a canonical decimal (else invalid_field) and equal to revision
  // (else revision_conflict).
  std::optional<ApiError> checkRevision(const Json& body, uint64_t* parsed = nullptr) const;
  ApiError revisionConflict() const;

  // ---- JSON (mu held) ----
  Json channelJson(const ChannelRuntime& rt) const;
  Json canRuntimeJson(const ChannelRuntime& rt) const;
  Json channelsJson() const;
  Json projectUpdated(const char* cause, const std::string& channelId) const;
  Json snapshotLocked(int64_t sessionExpiresAtUs) const;

  // ---- runtimes (mu held) ----
  ChannelRuntime* runtime(const std::string& id);
  ChannelRuntime& addRuntime(const std::string& id);  // into `runtimes`; starts its worker
  // Inserts a stopped runtime into `into` and starts its worker; throws on a duplicate ID
  // or when the thread cannot be created (then nothing is inserted).
  ChannelRuntime& addRuntime(RuntimeMap& into, const std::string& id);
  void retire(std::unique_ptr<ChannelRuntime> rt);
  // Moves runtimes whose worker has returned out of `retired`; join them unlocked.
  std::vector<std::unique_ptr<ChannelRuntime>> takeFinished();
  void setState(ChannelRuntime& rt, ChState s, std::optional<hal::Error> reason);
  void pushJob(ChannelRuntime& rt, Job job, bool front = false);
  // Cancels queued send, Modbus and line-control jobs and the waiting transaction.
  void cancelPendingWork(ChannelRuntime& rt, int64_t nowMono);
  // Fails those queued jobs and the waiting transaction with `reason`.
  void failPendingWork(ChannelRuntime& rt, const hal::Error& reason);
  void requestClose(ChannelRuntime& rt, uint64_t opSeq);  // state must not be stopped/closing

  // ---- worker (engine_lifecycle.cpp) ----
  void workerLoop(ChannelRuntime* rt);
  void runOpen(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runClose(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runReap(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runSend(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runLines(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runModbus(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runCanSend(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runCanSubChannelConfig(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runCanSubChannelToggle(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runCanFilters(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runCanReset(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void runCanRepeater(ChannelRuntime& rt, Job& job, std::unique_lock<std::mutex>& lock);
  void setupFraming(ChannelRuntime& rt, Instance& inst, const project::Channel& ch);

  // ---- stream handling (engine_sink.cpp, mu held) ----
  bool bound(const ChannelRuntime& rt) const;
  void handleRx(ChannelRuntime& rt, Instance& inst, std::vector<modbus::Frame>& frames, int64_t nowMono);
  void classifyRx(ChannelRuntime& rt, Instance& inst, modbus::Frame& f, int64_t nowMono);
  void replayDeferred(ChannelRuntime& rt, Instance& inst, int64_t nowMono);
  void handleTx(ChannelRuntime& rt, Instance& inst, std::vector<modbus::Frame>& frames, int64_t nowMono);
  void emitPeerFrames(ChannelRuntime& rt, const PeerState& peer, const char* direction,
                      std::vector<modbus::Frame>& frames);
  // modbus.frame; transactionId comes from the frame (TCP frames with a header).
  void emitFrame(const ChannelRuntime& rt, const modbus::Frame& f, const char* direction,
                 const std::string& peerId, const std::string& operationId);
  void flushAll(ChannelRuntime& rt, Instance& inst, int64_t nowMono);
  void resolveTxn(ChannelRuntime& rt, Instance& inst, const modbus::Outcome& outcome);
  void emitTxData(ChannelRuntime& rt, const Instance* inst, const Job& job, const hal::WriteResult& wr);

  // Sink callbacks, already locked and checked to belong to the current instance.
  void onReceive(ChannelRuntime& rt, Instance& inst, const hal::RxInfo& info, const uint8_t* data,
                 size_t len, int64_t monoUs);
  void onTick(ChannelRuntime& rt, Instance& inst, int64_t monoUs);
  void onPeerConnected(ChannelRuntime& rt, Instance& inst, const hal::Peer& peer, int64_t monoUs);
  void onPeerDisconnected(ChannelRuntime& rt, Instance& inst, uint64_t peerId, const hal::Error& reason,
                          int64_t monoUs);
  void onPeerRejected(ChannelRuntime& rt, Instance& inst, const hal::Peer& peer, const hal::Error& reason);
  void onLineError(ChannelRuntime& rt, Instance& inst, const std::vector<std::string>& errors);
  void onCanFrame(ChannelRuntime& rt, Instance& inst, const hal::CanFrameEvent& ev, int64_t monoUs);
  void onCanStatus(ChannelRuntime& rt, Instance& inst, const hal::CanDeviceStatus& status,
                   int64_t monoUs);
  void emitCanFrameEvent(ChannelRuntime& rt, const hal::CanFrameEvent& ev,
                         const std::string& operationId);
  void logCanFrameIfCapturing(Instance& inst, const hal::CanFrameEvent& ev);
  Json canTxTaskJson(const Instance& inst) const;
  Json canCaptureJson(const Instance& inst) const;
  Json canDetectJson(const Instance& inst) const;
  void onStopped(ChannelRuntime& rt, Instance& inst, bool orderly, const hal::Error& reason, int64_t monoUs);

  // ---- project worker (engine_project.cpp) ----
  void projectLoop();
  void runLoad(ProjectJob& job, std::unique_lock<std::mutex>& lock);
  void runSave(ProjectJob& job, std::unique_lock<std::mutex>& lock);
};

// "p-<n>" for a peer ID; parsePeerId() accepts exactly ^p-[1-9][0-9]*$.
std::string peerIdString(uint64_t peerId);
bool parsePeerId(const std::string& s, uint64_t& out);

// Non-blocking atomic stop signal (safe under Impl::mu) and unlocked join+close (call without mu).
void signalCanBackgroundStop(Instance& inst);
void stopCanBackgroundTasksUnlocked(Instance& inst);

}  // namespace edt::engine
