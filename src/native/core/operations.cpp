#include "core/operations.h"

namespace edt::ops {

const char* toString(Kind k) {
  switch (k) {
    case Kind::Open: return "open";
    case Kind::Close: return "close";
    case Kind::Send: return "send";
    case Kind::Modbus: return "modbus";
    case Kind::ProjectLoad: return "projectLoad";
    case Kind::ProjectSave: return "projectSave";
    case Kind::SerialLines: return "serialLines";
    case Kind::CanSend: return "canSend";
    case Kind::CanControl: return "canControl";
  }
  return "open";
}

const char* toString(State s) {
  switch (s) {
    case State::Queued: return "queued";
    case State::Running: return "running";
    case State::Succeeded: return "succeeded";
    case State::Failed: return "failed";
    case State::Cancelled: return "cancelled";
  }
  return "queued";
}

Json toJson(const Operation& op) {
  Json j = Json::object();
  j["id"] = op.id;
  j["kind"] = toString(op.kind);
  j["channelId"] = op.channelId.empty() ? Json(nullptr) : Json(op.channelId);
  j["state"] = toString(op.state);
  j["createdAtUs"] = std::to_string(op.createdAtUs);
  j["updatedAtUs"] = std::to_string(op.updatedAtUs);
  j["bytesWritten"] = op.bytesWritten ? Json(*op.bytesWritten) : Json(nullptr);
  j["result"] = op.result;
  if (op.error) {
    Json e = Json::object();
    e["code"] = op.error->code;
    e["message"] = op.error->message;
    if (op.error->extras.is_object())
      for (auto it = op.error->extras.begin(); it != op.error->extras.end(); ++it)
        e[it.key()] = it.value();
    j["error"] = std::move(e);
  } else {
    j["error"] = nullptr;
  }
  return j;
}

OperationStore::OperationStore(Limits limits) : limits_(limits) {}

bool OperationStore::canCreate(const std::string& channelId) const {
  if (pending_ >= limits_.maxPending) return false;
  return channelId.empty() || pendingFor(channelId) < limits_.maxPendingPerChannel;
}

Operation& OperationStore::create(Kind kind, const std::string& channelId, int64_t wallUs) {
  const uint64_t seq = nextSeq_++;
  Operation& op = ops_[seq];
  op.seq = seq;
  op.id = "op-" + std::to_string(seq);
  op.kind = kind;
  op.channelId = channelId;
  op.state = State::Queued;
  op.createdAtUs = wallUs;
  op.updatedAtUs = wallUs;
  op.result = nullptr;
  ++pending_;
  if (!channelId.empty()) ++pendingByChannel_[channelId];
  return op;
}

Operation* OperationStore::findSeq(uint64_t seq) {
  auto it = ops_.find(seq);
  return it == ops_.end() ? nullptr : &it->second;
}

Operation* OperationStore::find(const std::string& id) {
  // "op-" followed by a decimal number without leading zeros.
  if (id.size() < 4 || id.size() > 23 || id.compare(0, 3, "op-") != 0 || id[3] == '0')
    return nullptr;
  uint64_t seq = 0;
  for (size_t i = 3; i < id.size(); ++i) {
    const char c = id[i];
    if (c < '0' || c > '9') return nullptr;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (seq > (UINT64_MAX - digit) / 10) return nullptr;
    seq = seq * 10 + digit;
  }
  return findSeq(seq);
}

void OperationStore::setRunning(Operation& op, int64_t wallUs) {
  if (op.state != State::Queued) return;
  op.state = State::Running;
  op.updatedAtUs = wallUs;
}

bool OperationStore::finish(Operation& op, State terminal, int64_t wallUs, int64_t monoUs) {
  if (isTerminal(op.state) || !isTerminal(terminal)) return false;
  op.state = terminal;
  op.updatedAtUs = wallUs;
  if (pending_ > 0) --pending_;
  if (!op.channelId.empty()) {
    auto it = pendingByChannel_.find(op.channelId);
    if (it != pendingByChannel_.end() && --it->second == 0) pendingByChannel_.erase(it);
  }
  terminalOrder_.emplace_back(op.seq, monoUs);
  return true;
}

size_t OperationStore::pendingFor(const std::string& channelId) const {
  auto it = pendingByChannel_.find(channelId);
  return it == pendingByChannel_.end() ? 0 : it->second;
}

std::vector<const Operation*> OperationStore::nonTerminal() const {
  std::vector<const Operation*> out;
  for (const auto& [seq, op] : ops_)
    if (!isTerminal(op.state)) out.push_back(&op);
  return out;
}

void OperationStore::prune(int64_t nowMonoUs) {
  while (!terminalOrder_.empty() &&
         (terminalOrder_.size() > limits_.maxRetained ||
          nowMonoUs - terminalOrder_.front().second >= limits_.retentionUs)) {
    ops_.erase(terminalOrder_.front().first);
    terminalOrder_.pop_front();
  }
}

}  // namespace edt::ops
