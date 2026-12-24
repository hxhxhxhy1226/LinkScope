#pragma once
// Local HTTP service (docs/ARCHITECTURE.md "本机服务与安全", docs/API.md). Listens on
// 127.0.0.1 with a system-assigned port, maps /api/v1 to the engine and the session
// manager and serves the page whitelist.
//
// Every request is checked for Host; POST, PUT and DELETE need the page Origin and any
// other Origin is refused; API requests need the Bearer session except the exchange and
// the ticket-opened event stream. Checks run after httplib has read the request body
// (at most 1 MiB), so a rejected request never leaves body bytes on a keep-alive
// connection. No CORS headers are ever sent.

#include <cstddef>
#include <memory>
#include <string>

#include "core/auth.h"
#include "core/engine.h"
#include "core/update_checker.h"

namespace edt::server {

struct ServerOptions {
  std::wstring webRoot;              // directory with the page files
  size_t threads = 32;               // worker threads; an open event stream holds one
  size_t maxQueuedConnections = 64;  // accepted connections waiting for a thread
  int heartbeatMs = 5000;            // idle time before an event-stream heartbeat
  std::shared_ptr<update::UpdateChecker> updateChecker;  // null -> offline in-memory instance
};

class ApiServer {
 public:
  // `engine` and `sessions` must outlive the server.
  ApiServer(engine::Engine& engine, auth::SessionManager& sessions, ServerOptions options);
  ~ApiServer();  // stop()
  ApiServer(const ApiServer&) = delete;
  ApiServer& operator=(const ApiServer&) = delete;

  // Binds 127.0.0.1 on a system-assigned port and serves on a background thread.
  // Returns the port, or 0 with *error set (Chinese). Call once.
  int start(std::string* error);
  // If the engine's event hub is closed, first lets open event streams deliver their
  // last events and "shutdown" (up to graceMs). Then stops accepting, ends open
  // connections and joins the threads. Idempotent.
  void stop(int graceMs = 1000);
  int port() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace edt::server
