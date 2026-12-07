#pragma once
// Channel engine (docs/ARCHITECTURE.md "后端模块", docs/API.md sections 3 and 5-11):
// the project model and its revision, one runtime per channel, operations and the
// numbered event history. Thread-safe. HTTP handlers call the public methods; none of
// them waits for a device or a file dialog, and none waits longer than opWaitMs for an
// operation to finish (200 with a terminal operation, else 202).
//
// Threads: one worker per channel runs open, close, write and cleanup jobs in
// acceptance order; transport I/O threads deliver data through a sink; one project
// worker shows the file dialogs and reads or writes project files. One engine mutex
// guards all state; events are published while it is held, so a snapshot and the event
// sequence always agree.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "core/api_error.h"
#include "core/events.h"
#include "core/json.h"
#include "core/operations.h"
#include "hal/transport.h"
#include "project/project.h"

namespace edt::engine {

// Fixed limits reported in the snapshot (docs/API.md "快照" limits).
constexpr size_t kMaxJsonBodyBytes = 1024 * 1024;  // encoded request body
constexpr size_t kMaxSendBytes = 1024 * 1024;      // decoded raw send
constexpr size_t kMaxUdpDatagramBytes = 65507;
constexpr size_t kMaxChannels = 32;
constexpr size_t kClientLagBytes = 2 * 1024 * 1024;  // live SSE lag before client_too_slow
constexpr size_t kViewRows = 2000;
constexpr size_t kMaxTcpPeers = 16;

// Native file dialogs for project load and save, called on the project worker thread.
class PathPicker {
 public:
  virtual ~PathPicker() = default;
  // Returns the chosen path. nullopt with an empty *error means the user cancelled;
  // a non-empty *error describes a dialog failure (Chinese).
  virtual std::optional<std::wstring> pickOpen(const std::wstring& currentPath,
                                               std::string* error) = 0;
  virtual std::optional<std::wstring> pickSave(const std::wstring& suggestedName,
                                               const std::wstring& currentPath,
                                               std::string* error) = 0;
  // Generic save-file picker (e.g. real-time CSV/TXT capture logs). Default returns an
  // error so existing test stubs need not override it.
  virtual std::optional<std::wstring> pickSaveFile(const std::wstring& title,
                                                   const std::wstring& filterLabel,
                                                   const std::wstring& filterSpec,
                                                   const std::wstring& defaultExt,
                                                   const std::wstring& suggestedName,
                                                   std::string* error) {
    (void)title;
    (void)filterLabel;
    (void)filterSpec;
    (void)defaultExt;
    (void)suggestedName;
    if (error) *error = "当前环境不支持原生保存文件对话框";
    return std::nullopt;
  }
  // Called from another thread when the program exits: closes an open dialog as
  // cancelled, and every later pick returns cancelled at once. Never undone.
  virtual void cancel() = 0;
};

// Creates the transport of a channel. The default makes the real Win32 transports.
using TransportFactory = std::function<std::unique_ptr<hal::Transport>(
    const project::Channel& channel, std::atomic<uint64_t>* peerIds)>;

struct Options {
  std::string instanceId;               // empty = 32 random lower-case hex digits
  std::shared_ptr<PathPicker> picker;   // null = project dialogs fail with io_error
  TransportFactory transportFactory;    // empty = real transports
  int closeTimeoutMs = 3000;            // transport shutdown before close_timeout
  int opWaitMs = 250;                   // how long a request waits for its operation
  events::Limits eventLimits;
  ops::Limits opLimits;
};

class Engine {
 public:
  explicit Engine(Options options = {});
  ~Engine();  // calls shutdown()
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  const std::string& instanceId() const;
  events::EventHub& hub();

  // GET /snapshot body. `sessionExpiresAtUs` is the caller's session expiry (wall).
  Json snapshot(int64_t sessionExpiresAtUs);

  // Request bodies are parsed JSON objects (open and close take no body). Results carry
  // the HTTP status and body, errors included.
  ApiResult createChannel(const Json& body);
  ApiResult updateChannel(const std::string& channelId, const Json& body);
  // `expectedRevision` is the query parameter, null when it was not given.
  ApiResult deleteChannel(const std::string& channelId, const std::string* expectedRevision);
  ApiResult openChannel(const std::string& channelId);
  ApiResult closeChannel(const std::string& channelId);
  ApiResult setModemLines(const std::string& channelId, const Json& body);
  ApiResult send(const std::string& channelId, const Json& body);
  ApiResult modbusRequest(const std::string& channelId, const Json& body);
  ApiResult sendCanFrame(const std::string& channelId, const Json& body);
  ApiResult canConfigureSubChannel(const std::string& channelId, const Json& body);
  ApiResult canControlSubChannel(const std::string& channelId, const Json& body);
  ApiResult canApplyFilters(const std::string& channelId, const Json& body);
  ApiResult canSetRepeater(const std::string& channelId, const Json& body);
  ApiResult canCalculateBaud(const Json& body);
  ApiResult canStartTxTask(const std::string& channelId, const Json& body);
  ApiResult canStopTxTask(const std::string& channelId);
  ApiResult canStartCapture(const std::string& channelId, const Json& body);
  ApiResult canStopCapture(const std::string& channelId);
  ApiResult canStartBaudDetect(const std::string& channelId, const Json& body);
  ApiResult canStopBaudDetect(const std::string& channelId);
  ApiResult getOperation(const std::string& operationId);
  ApiResult updateSettings(const Json& body);
  ApiResult loadProject(const Json& body);
  ApiResult saveProject(const Json& body);

  // Rejects new requests (409 shutting_down), cancels file dialogs, queued work and
  // transactions, closes every channel, joins all worker threads and closes the event
  // hub so streams end with "shutdown". Idempotent; blocks until done.
  void shutdown();
  bool shuttingDown() const;

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

// Default transport factory (real serial and Winsock transports).
std::unique_ptr<hal::Transport> makeDefaultTransport(const project::Channel& channel,
                                                     std::atomic<uint64_t>* peerIds);

}  // namespace edt::engine
