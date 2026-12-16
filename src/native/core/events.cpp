#include "core/events.h"

#include <chrono>

namespace edt::events {
namespace {

std::string dumpCompact(const Json& j) {
  // Never throws on invalid UTF-8 (replaced with U+FFFD); output has no raw newlines.
  return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}

}  // namespace

EventHub::EventHub(Limits limits) : limits_(limits) {}

uint64_t EventHub::publish(const char* type, const Json& payload, int64_t timestampUs) {
  std::lock_guard<std::mutex> lock(mu_);
  const uint64_t id = lastId_ + 1;
  Json ev = Json::object();
  ev["eventId"] = std::to_string(id);
  ev["type"] = type;
  ev["timestampUs"] = std::to_string(timestampUs);
  if (payload.is_object())
    for (auto it = payload.begin(); it != payload.end(); ++it) ev[it.key()] = it.value();
  std::string text = "id: " + std::to_string(id) + "\ndata: " + dumpCompact(ev) + "\n\n";
  lastId_ = id;
  totalBytes_ += text.size();
  historyBytes_ += text.size();
  history_.push_back(Entry{id, std::move(text), totalBytes_});
  while (!history_.empty() &&
         (history_.size() > limits_.historyEvents || historyBytes_ > limits_.historyBytes)) {
    evictedEndOffset_ = history_.front().endOffset;
    historyBytes_ -= history_.front().text.size();
    history_.pop_front();
  }
  cv_.notify_all();
  return id;
}

uint64_t EventHub::publishJsonFields(const char* type, std::string_view fieldsJson,
                                     int64_t timestampUs) {
  std::lock_guard<std::mutex> lock(mu_);
  const uint64_t id = lastId_ + 1;
  const std::string idStr = std::to_string(id);
  const std::string tsStr = std::to_string(timestampUs);
  const std::string_view typeSv(type);
  std::string text;
  text.reserve(idStr.size() * 2 + typeSv.size() + tsStr.size() + fieldsJson.size() + 64);
  text.append("id: ");
  text.append(idStr);
  text.append("\ndata: {\"eventId\":\"");
  text.append(idStr);
  text.append("\",\"type\":\"");
  text.append(typeSv);
  text.append("\",\"timestampUs\":\"");
  text.append(tsStr);
  text.push_back('"');
  if (!fieldsJson.empty()) {
    text.push_back(',');
    text.append(fieldsJson);
  }
  text.append("}\n\n");
  lastId_ = id;
  totalBytes_ += text.size();
  historyBytes_ += text.size();
  history_.push_back(Entry{id, std::move(text), totalBytes_});
  while (!history_.empty() &&
         (history_.size() > limits_.historyEvents || historyBytes_ > limits_.historyBytes)) {
    evictedEndOffset_ = history_.front().endOffset;
    historyBytes_ -= history_.front().text.size();
    history_.pop_front();
  }
  cv_.notify_all();
  return id;
}

uint64_t EventHub::lastEventId() const {
  std::lock_guard<std::mutex> lock(mu_);
  return lastId_;
}

uint64_t EventHub::firstEventId() const {
  std::lock_guard<std::mutex> lock(mu_);
  return history_.empty() ? lastId_ + 1 : history_.front().id;
}

EventHub::Cursor EventHub::checkCursor(uint64_t cursor) const {
  std::lock_guard<std::mutex> lock(mu_);
  const uint64_t first = history_.empty() ? lastId_ + 1 : history_.front().id;
  if (cursor > lastId_) return Cursor::Invalid;
  if (cursor + 1 < first) return Cursor::Evicted;
  return Cursor::Ok;
}

uint64_t EventHub::endOffsetOf(uint64_t id) const {
  if (history_.empty() || id < history_.front().id) return evictedEndOffset_;
  return history_[static_cast<size_t>(id - history_.front().id)].endOffset;
}

EventHub::Cursor EventHub::read(uint64_t& cursor, uint64_t limitId, size_t maxBytes,
                                std::string& out) const {
  std::lock_guard<std::mutex> lock(mu_);
  const uint64_t first = history_.empty() ? lastId_ + 1 : history_.front().id;
  if (cursor > lastId_) return Cursor::Invalid;
  if (cursor + 1 < first) return Cursor::Evicted;
  size_t planned = 0;
  uint64_t scan = cursor;
  while (scan < lastId_ && scan < limitId) {
    const Entry& e = history_[static_cast<size_t>(scan + 1 - first)];
    if (planned > 0 && planned + e.text.size() > maxBytes) break;
    planned += e.text.size();
    scan = e.id;
  }
  if (planned > 0) out.reserve(out.size() + planned);
  while (cursor < scan) {
    const Entry& e = history_[static_cast<size_t>(cursor + 1 - first)];
    out.append(e.text);
    cursor = e.id;
  }
  return Cursor::Ok;
}

size_t EventHub::lagBytes(uint64_t cursor) const {
  std::lock_guard<std::mutex> lock(mu_);
  if (cursor >= lastId_) return 0;
  const uint64_t first = history_.empty() ? lastId_ + 1 : history_.front().id;
  if (cursor + 1 < first) return static_cast<size_t>(totalBytes_ - evictedEndOffset_);
  return static_cast<size_t>(totalBytes_ - endOffsetOf(cursor));
}

void EventHub::waitFor(uint64_t cursor, int timeoutMs) const {
  std::unique_lock<std::mutex> lock(mu_);
  const uint64_t wakeups = wakeups_;
  cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
               [&] { return closed_ || lastId_ > cursor || wakeups_ != wakeups; });
}

void EventHub::wake() {
  std::lock_guard<std::mutex> lock(mu_);
  ++wakeups_;
  cv_.notify_all();
}

void EventHub::close() {
  std::lock_guard<std::mutex> lock(mu_);
  closed_ = true;
  cv_.notify_all();
}

bool EventHub::closed() const {
  std::lock_guard<std::mutex> lock(mu_);
  return closed_;
}

bool EventHub::acquireStream() {
  std::lock_guard<std::mutex> lock(mu_);
  if (closed_ || streams_ >= limits_.maxStreams) return false;
  ++streams_;
  return true;
}

void EventHub::releaseStream() {
  std::lock_guard<std::mutex> lock(mu_);
  if (streams_ > 0) --streams_;
}

size_t EventHub::streamCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return streams_;
}

std::string controlMessage(const char* name, const Json& data) {
  return std::string("event: ") + name + "\ndata: " + dumpCompact(data) + "\n\n";
}

}  // namespace edt::events
