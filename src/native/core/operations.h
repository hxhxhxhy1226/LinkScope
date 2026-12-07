#pragma once
// Operation objects (docs/API.md "操作"): open, close, send, modbus, projectLoad and
// projectSave requests that finish asynchronously. Not thread-safe: the engine guards
// the store with its own lock.
//
// Quotas: at most 64 non-terminal operations in total and 16 per channel. Terminal
// operations are kept for 10 minutes, at most 4096 (oldest terminal first). IDs are
// "op-<n>" with n counting from 1 for the life of the process.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/json.h"

namespace edt::ops {

enum class Kind { Open, Close, Send, Modbus, ProjectLoad, ProjectSave, SerialLines, CanSend, CanControl };
enum class State { Queued, Running, Succeeded, Failed, Cancelled };
const char* toString(Kind k);   // "open", "close", "send", "modbus", "projectLoad", "projectSave"
const char* toString(State s);  // "queued", "running", "succeeded", "failed", "cancelled"
inline bool isTerminal(State s) { return s != State::Queued && s != State::Running; }

struct OpError {
  std::string code;
  std::string message;           // Chinese, no credentials
  Json extras = Json::object();  // e.g. exceptionCode, exceptionName, field
};

struct Operation {
  uint64_t seq = 0;
  std::string id;
  Kind kind = Kind::Open;
  std::string channelId;  // empty for project operations (-> null)
  State state = State::Queued;
  int64_t createdAtUs = 0;  // wall clock
  int64_t updatedAtUs = 0;  // wall clock
  std::optional<size_t> bytesWritten;  // send/modbus once terminal
  Json result;                         // null unless set
  std::optional<OpError> error;
};

// {id, kind, channelId, state, createdAtUs, updatedAtUs, bytesWritten, result, error}
Json toJson(const Operation& op);

struct Limits {
  size_t maxPending = 64;
  size_t maxPendingPerChannel = 16;
  size_t maxRetained = 4096;
  int64_t retentionUs = 600LL * 1000000;
};

class OperationStore {
 public:
  explicit OperationStore(Limits limits = {});

  // Quota check for a new operation of `channelId` ("" = project operation).
  bool canCreate(const std::string& channelId) const;
  // Creates a queued operation. The reference stays valid until the operation is pruned
  // (never while it is non-terminal).
  Operation& create(Kind kind, const std::string& channelId, int64_t wallUs);
  Operation* find(const std::string& id);
  Operation* findSeq(uint64_t seq);

  // State changes. finish() may be called once per operation; later calls are ignored
  // and return false.
  void setRunning(Operation& op, int64_t wallUs);
  bool finish(Operation& op, State terminal, int64_t wallUs, int64_t monoUs);

  size_t pendingCount() const { return pending_; }
  size_t pendingFor(const std::string& channelId) const;
  // Non-terminal operations in creation order.
  std::vector<const Operation*> nonTerminal() const;
  // Drops terminal operations older than the retention time or beyond maxRetained.
  void prune(int64_t nowMonoUs);
  // Load the limits used by snapshots.
  const Limits& limits() const { return limits_; }

 private:
  Limits limits_;
  uint64_t nextSeq_ = 1;
  std::map<uint64_t, Operation> ops_;
  std::deque<std::pair<uint64_t, int64_t>> terminalOrder_;  // (seq, mono time of finish)
  size_t pending_ = 0;
  std::map<std::string, size_t> pendingByChannel_;
};

}  // namespace edt::ops
