#pragma once
// Numbered event history shared by all event streams (docs/API.md "事件流").
// Every event is serialized once, as a complete SSE message "id: N\ndata: {...}\n\n",
// and kept in a bounded history (event count and bytes). Streams pull from the history
// with their own cursor, so there is no per-client queue: a stream whose cursor was
// evicted must resynchronize, and a live stream that falls too far behind is dropped.
// Thread-safe. The engine publishes while holding its own lock (engine lock -> hub lock),
// so a snapshot taken under the engine lock matches lastEventId().

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

#include "core/json.h"

namespace edt::events {

struct Limits {
  size_t historyEvents = 4096;
  size_t historyBytes = 16 * 1024 * 1024;
  size_t maxStreams = 8;
};

class EventHub {
 public:
  explicit EventHub(Limits limits = {});

  // The event object starts with eventId (decimal string), type and timestampUs
  // (decimal string, wall clock), followed by the members of `payload`.
  uint64_t publish(const char* type, const Json& payload, int64_t timestampUs);
  // Fast path for pre-formatted JSON object member fragments (e.g. `"channelId":"..."`).
  // Avoids building intermediate Json trees for high-rate RX/TX data events.
  uint64_t publishJsonFields(const char* type, std::string_view fieldsJson, int64_t timestampUs);

  uint64_t lastEventId() const;   // 0 when nothing was published yet
  uint64_t firstEventId() const;  // lastEventId() + 1 when the history is empty

  enum class Cursor { Ok, Evicted, Invalid };
  // A cursor names the last event the client has; valid range firstEventId()-1 ..
  // lastEventId().
  Cursor checkCursor(uint64_t cursor) const;

  // Appends complete messages with ids in (cursor, limitId] to `out`, stopping after
  // about maxBytes (at least one message), and advances `cursor`.
  Cursor read(uint64_t& cursor, uint64_t limitId, size_t maxBytes, std::string& out) const;
  // Serialized bytes published after `cursor` (0 when caught up).
  size_t lagBytes(uint64_t cursor) const;
  // Blocks until an event after `cursor` exists, wake()/close() is called or the
  // timeout passes.
  void waitFor(uint64_t cursor, int timeoutMs) const;
  void wake();

  // After close() every waiter returns at once and streams end with "shutdown".
  void close();
  bool closed() const;

  bool acquireStream();  // false when maxStreams streams are open
  void releaseStream();
  size_t streamCount() const;
  size_t maxStreams() const { return limits_.maxStreams; }

 private:
  struct Entry {
    uint64_t id;
    std::string text;
    uint64_t endOffset;  // cumulative serialized bytes up to and including this entry
  };
  uint64_t endOffsetOf(uint64_t id) const;  // requires mu_; id in [first-1, last]

  Limits limits_;
  mutable std::mutex mu_;
  mutable std::condition_variable cv_;
  std::deque<Entry> history_;
  uint64_t lastId_ = 0;
  uint64_t evictedEndOffset_ = 0;  // endOffset of the newest evicted entry
  uint64_t totalBytes_ = 0;        // endOffset of the newest entry
  size_t historyBytes_ = 0;        // bytes currently held
  uint64_t wakeups_ = 0;
  bool closed_ = false;
  size_t streams_ = 0;
};

// One SSE control message ("event: <name>\ndata: <json>\n\n"); not numbered.
std::string controlMessage(const char* name, const Json& data);

}  // namespace edt::events
