// Network transports: tcpClient, tcpServer and udp (docs/ARCHITECTURE.md "传输与字节规则").
//
// Non-blocking sockets. One I/O thread per transport runs a select() loop with a 50 ms
// timeout, so the stop flag is seen quickly and onTick() comes at least every 100 ms.
// write() runs on the caller's (worker) thread on the same non-blocking socket.
//
// Behaviour the engine relies on (see also hal/transport.h):
//  * Everything the I/O thread touches lives in a shared_ptr the thread holds, so a
//    thread that did not finish before shutdown() timed out never touches freed memory.
//  * requestStop() only sets flags; the I/O thread and a blocked write() notice them
//    within one 50 ms slice.
//  * onStopped() is decided by a compare-and-swap against requestStop(): once
//    requestStop() has run, onStopped() is never started. A call that was already
//    started just before may still be running or follow shortly after.
//  * tcpServer: when stopping, every connected peer gets onPeerDisconnected("stopping");
//    after a listener failure every peer gets onPeerDisconnected("io_error") and then
//    onStopped(). Connections over maxPeers are reported by onPeerRejected() with
//    peerId 0 and do not take an id from the counter.
//  * TCP writes go out in chunks of at most 64 KiB; bytesWritten counts what the local
//    stack accepted. No progress for 10 s gives write_timeout.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/clock.h"
#include "core/strings.h"
#include "hal/transport.h"

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

namespace edt::hal {
namespace {

constexpr int kSliceMs = 50;                   // select() timeout: bounds stop latency
constexpr int64_t kTickUs = 50'000;            // onTick() cadence (contract: <= 100 ms)
constexpr size_t kSendChunk = 64 * 1024;       // TCP send granularity
constexpr int64_t kWriteStallUs = 10'000'000;  // no send progress for 10 s -> write_timeout
constexpr size_t kTcpRecvBuffer = 64 * 1024;
constexpr int64_t kUdpResolveUs = 10'000'000;  // remote host name lookup limit
constexpr int kResolveCancelled = -1;
constexpr int kResolveTimedOut = -2;

int64_t nowUs() { return edt::clock::monotonicUs(); }

int64_t remainingMs(int64_t deadlineUs) {
  return std::max<int64_t>(0, (deadlineUs - nowUs() + 999) / 1000);
}

Error makeError(const char* code, std::string message) { return Error{code, std::move(message)}; }

Error stoppingError() { return makeError("stopping", "通道正在关闭，发送已中止"); }

Error cancelledError() { return makeError("cancelled", "已取消"); }

WriteResult failedWrite(Error e) {
  WriteResult r;
  r.error = std::move(e);
  return r;
}

std::string sysText(int code) { return str::systemMessage(static_cast<unsigned long>(code)); }

std::string endpointText(const std::string& host, uint16_t port) {
  if (host.find(':') != std::string::npos) return "[" + host + "]:" + std::to_string(port);
  return host + ":" + std::to_string(port);
}

// Socket errors of connect/bind/send/recv mapped to the stable codes of transport.h.
Error socketError(int code, const std::string& what) {
  std::string text = what + "：" + sysText(code);
  switch (code) {
    case WSAECONNREFUSED: return makeError("connection_refused", std::move(text));
    case WSAENETUNREACH:
    case WSAEHOSTUNREACH:
    case WSAENETDOWN: return makeError("network_unreachable", std::move(text));
    case WSAEADDRINUSE: return makeError("address_in_use", std::move(text));
    case WSAEADDRNOTAVAIL: return makeError("address_not_available", std::move(text));
    case WSAEACCES: return makeError("access_denied", std::move(text));
    case WSAECONNRESET:
    case WSAECONNABORTED:
    case WSAENETRESET: return makeError("connection_reset", std::move(text));
    default: return makeError("io_error", std::move(text));
  }
}

struct SockAddr {
  sockaddr_storage storage{};
  int len = 0;
  const sockaddr* get() const { return reinterpret_cast<const sockaddr*>(&storage); }
  int family() const { return storage.ss_family; }
};

std::string hostOf(const sockaddr_storage& ss) {
  char buf[INET6_ADDRSTRLEN] = {};
  if (ss.ss_family == AF_INET) {
    sockaddr_in in;
    std::memcpy(&in, &ss, sizeof in);
    if (!inet_ntop(AF_INET, &in.sin_addr, buf, sizeof buf)) return {};
  } else if (ss.ss_family == AF_INET6) {
    sockaddr_in6 in6;
    std::memcpy(&in6, &ss, sizeof in6);
    if (!inet_ntop(AF_INET6, &in6.sin6_addr, buf, sizeof buf)) return {};
  }
  return buf;
}

uint16_t portOf(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET) {
    sockaddr_in in;
    std::memcpy(&in, &ss, sizeof in);
    return ntohs(in.sin_port);
  }
  if (ss.ss_family == AF_INET6) {
    sockaddr_in6 in6;
    std::memcpy(&in6, &ss, sizeof in6);
    return ntohs(in6.sin6_port);
  }
  return 0;
}

class Socket {
 public:
  Socket() = default;
  explicit Socket(SOCKET s) : s_(s) {}
  ~Socket() { reset(); }
  Socket(Socket&& o) noexcept : s_(o.release()) {}
  Socket& operator=(Socket&& o) noexcept {
    if (this != &o) {
      reset();
      s_ = o.release();
    }
    return *this;
  }
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;
  SOCKET get() const { return s_; }
  bool valid() const { return s_ != INVALID_SOCKET; }
  SOCKET release() {
    SOCKET s = s_;
    s_ = INVALID_SOCKET;
    return s;
  }
  void reset() {
    if (s_ != INVALID_SOCKET) closesocket(s_);
    s_ = INVALID_SOCKET;
  }

 private:
  SOCKET s_ = INVALID_SOCKET;
};

// Not inheritable by child processes (a leaked socket would keep a port open).
SOCKET newSocket(int family, int type, int protocol) {
  return WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
}

bool setNonBlocking(SOCKET s) {
  u_long on = 1;
  return ioctlsocket(s, FIONBIO, &on) == 0;
}

void setNoDelay(SOCKET s) {
  BOOL on = TRUE;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof on);
  int rcvBuf = 256 * 1024;
  setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof rcvBuf);
}

// select() on one socket for up to `timeoutUs`. Returns >0 ready, 0 timeout, SOCKET_ERROR.
int waitSocket(SOCKET s, bool forWrite, int64_t timeoutUs) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  fd_set except;
  FD_ZERO(&except);
  FD_SET(s, &except);
  timeval tv;
  tv.tv_sec = static_cast<long>(timeoutUs / 1000000);
  tv.tv_usec = static_cast<long>(timeoutUs % 1000000);
  return select(0, forWrite ? nullptr : &set, forWrite ? &set : nullptr, &except, &tv);
}

// IP literal + port without any name lookup. `family` AF_UNSPEC accepts both versions.
bool numericAddress(const std::string& host, uint16_t port, int family, int socktype, bool passive,
                    SockAddr& out) {
  addrinfo hints{};
  hints.ai_family = family;
  hints.ai_socktype = socktype;
  hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | (passive ? AI_PASSIVE : 0);
  addrinfo* res = nullptr;
  const std::string service = std::to_string(port);
  if (getaddrinfo(host.c_str(), service.c_str(), &hints, &res) != 0 || !res) return false;
  bool ok = res->ai_addrlen <= sizeof out.storage;
  if (ok) {
    std::memcpy(&out.storage, res->ai_addr, res->ai_addrlen);
    out.len = static_cast<int>(res->ai_addrlen);
  }
  freeaddrinfo(res);
  return ok;
}

struct ResolveJob {
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  bool abandoned = false;  // the waiter gave up: the helper frees the result
  int error = 0;
  addrinfo* result = nullptr;
};

// host:port to addresses. IP literals are converted at once; names run getaddrinfo() on
// a detached helper thread so `cancel` (20 ms polling) and the deadline are honoured.
// Returns 0, a getaddrinfo() error, kResolveCancelled or kResolveTimedOut.
int resolve(const std::string& host, uint16_t port, int family, int socktype, const std::atomic<bool>& cancel,
            int64_t deadlineUs, std::vector<SockAddr>& out) {
  SockAddr literal;
  if (numericAddress(host, port, family, socktype, false, literal)) {
    out.push_back(literal);
    return 0;
  }
  addrinfo hints{};
  hints.ai_family = family;
  hints.ai_socktype = socktype;
  hints.ai_flags = AI_NUMERICSERV;
  const std::string service = std::to_string(port);
  auto job = std::make_shared<ResolveJob>();
  try {
    std::thread([job, host, service, hints] {
      addrinfo* r = nullptr;
      const int e = getaddrinfo(host.c_str(), service.c_str(), &hints, &r);
      std::lock_guard<std::mutex> lock(job->m);
      if (job->abandoned) {
        if (r) freeaddrinfo(r);
        return;
      }
      job->error = e;
      job->result = r;
      job->done = true;
      job->cv.notify_all();
    }).detach();
  } catch (const std::exception&) {
    return WSA_NOT_ENOUGH_MEMORY;
  }
  addrinfo* res = nullptr;
  int rc = 0;
  {
    std::unique_lock<std::mutex> lock(job->m);
    while (!job->done) {
      if (cancel.load() || nowUs() >= deadlineUs) {
        job->abandoned = true;
        return cancel.load() ? kResolveCancelled : kResolveTimedOut;
      }
      job->cv.wait_for(lock, std::chrono::milliseconds(20));
    }
    rc = job->error;
    res = job->result;
    job->result = nullptr;
  }
  if (rc != 0) return rc;
  for (addrinfo* ai = res; ai; ai = ai->ai_next) {
    if (!ai->ai_addr || ai->ai_addrlen > sizeof(sockaddr_storage)) continue;
    SockAddr a;
    std::memcpy(&a.storage, ai->ai_addr, ai->ai_addrlen);
    a.len = static_cast<int>(ai->ai_addrlen);
    out.push_back(a);
  }
  if (res) freeaddrinfo(res);
  return out.empty() ? WSAHOST_NOT_FOUND : 0;
}

// One-shot "finished" signal with a bounded wait.
class Done {
 public:
  void set() {
    {
      std::lock_guard<std::mutex> lock(m_);
      done_ = true;
    }
    cv_.notify_all();
  }
  bool waitFor(int64_t timeoutMs) {
    std::unique_lock<std::mutex> lock(m_);
    return cv_.wait_for(lock, std::chrono::milliseconds(std::max<int64_t>(timeoutMs, 0)), [&] { return done_; });
  }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  bool done_ = false;
};

// Every sink callback goes through the gate. close() stops new callbacks and waits
// (bounded) for running ones, so none runs after shutdown() returned true.
class SinkGate {
 public:
  void open(Sink* sink) {
    std::lock_guard<std::mutex> lock(m_);
    sink_ = sink;
  }
  template <class F>
  void call(F&& f) {
    Sink* sink = nullptr;
    {
      std::lock_guard<std::mutex> lock(m_);
      if (closed_ || !sink_) return;
      sink = sink_;
      ++active_;
    }
    struct Leave {
      SinkGate* g;
      ~Leave() {
        {
          std::lock_guard<std::mutex> lock(g->m_);
          --g->active_;
        }
        g->cv_.notify_all();
      }
    } leave{this};
    f(*sink);
  }
  bool close(int64_t timeoutMs) {
    std::unique_lock<std::mutex> lock(m_);
    closed_ = true;
    return cv_.wait_for(lock, std::chrono::milliseconds(std::max<int64_t>(timeoutMs, 0)),
                        [&] { return active_ == 0; });
  }

 private:
  std::mutex m_;
  std::condition_variable cv_;
  Sink* sink_ = nullptr;
  int active_ = 0;
  bool closed_ = false;
};

// stop: requestStop() was called (writes refused, I/O threads exit).
// state: 0 running, 1 stop requested, 2 stopped on its own. Whoever moves it away from 0
// first decides whether onStopped() is reported.
struct Lifecycle {
  std::atomic<bool> stop{false};
  std::atomic<int> state{0};
  void requestStop() {
    stop.store(true);
    int expected = 0;
    state.compare_exchange_strong(expected, 1);
  }
  bool claimSelfStop() {
    int expected = 0;
    return state.compare_exchange_strong(expected, 2);
  }
};

// Waits for the thread's `done` until the deadline; joins on success. On timeout the
// thread is detached: it holds its own shared state, so nothing it uses is freed.
bool finishThread(std::thread& t, Done& done, int64_t deadlineUs) {
  if (!t.joinable()) return true;
  if (t.get_id() == std::this_thread::get_id()) {  // never join yourself
    t.detach();
    return false;
  }
  if (done.waitFor(remainingMs(deadlineUs))) {
    t.join();
    return true;
  }
  t.detach();
  return false;
}

// State shared between a transport object and its I/O thread.
struct NetCore {
  Lifecycle life;
  SinkGate gate;
  Done ioDone;
  std::atomic<bool> noThread{false};  // start() could not create the I/O thread
};

// Without an I/O thread nothing is received, so writes fail visibly instead.
std::optional<Error> threadMissing(const NetCore& c) {
  if (!c.noThread.load()) return std::nullopt;
  return makeError("io_error", "无法启动网络通道的 I/O 线程");
}

class NetTransport : public Transport {
 public:
  void requestStop() override { core_->life.requestStop(); }

  bool shutdown(int timeoutMs) override {
    if (shutDown_) return result_;
    shutDown_ = true;
    core_->life.requestStop();
    const int64_t deadline = nowUs() + int64_t{std::max(timeoutMs, 0)} * 1000;
    bool ok = finishThread(io_, core_->ioDone, deadline);
    ok = core_->gate.close(remainingMs(deadline)) && ok;
    if (ok) closeSockets();  // otherwise the late thread may still use them
    result_ = ok;
    return ok;
  }

 protected:
  explicit NetTransport(std::shared_ptr<NetCore> core) : core_(std::move(core)) {}
  template <class F>
  void startThread(Sink* sink, F&& body) {
    core_->gate.open(sink);
    try {
      io_ = std::thread(std::forward<F>(body));
    } catch (...) {
      core_->noThread.store(true);
      // The engine catches start() failures and marks the open operation failed.
      // Reporting only on a later write would leave a receive-only channel running
      // forever with no I/O thread.
      throw;
    }
  }
  virtual void closeSockets() = 0;

 private:
  std::shared_ptr<NetCore> core_;
  std::thread io_;
  bool shutDown_ = false;
  bool result_ = true;
};

// Sends everything on a non-blocking stream socket in chunks; returns early on `stop`,
// on an error, or when the peer accepted nothing for kWriteStallUs.
WriteResult sendStream(SOCKET s, const uint8_t* data, size_t len, const std::atomic<bool>& stop) {
  WriteResult r;
  int64_t lastProgressUs = nowUs();
  while (r.bytesWritten < len) {
    if (stop.load()) {
      r.error = stoppingError();
      return r;
    }
    const int chunk = static_cast<int>(std::min(len - r.bytesWritten, kSendChunk));
    const int n = send(s, reinterpret_cast<const char*>(data + r.bytesWritten), chunk, 0);
    if (n > 0) {
      r.bytesWritten += static_cast<size_t>(n);
      lastProgressUs = nowUs();
      continue;
    }
    if (n == SOCKET_ERROR) {
      const int e = WSAGetLastError();
      if (e != WSAEWOULDBLOCK) {
        r.error = socketError(e, "发送失败");
        return r;
      }
    }
    if (nowUs() - lastProgressUs >= kWriteStallUs) {
      r.error = makeError("write_timeout", "发送超时：对方 10 秒内未接收数据，已发送 " +
                                               std::to_string(r.bytesWritten) + " 字节");
      return r;
    }
    waitSocket(s, true, kSliceMs * 1000);
  }
  return r;
}

// Emits onTick() when kTickUs passed since the last one.
void maybeTick(SinkGate& gate, int64_t& lastTickUs) {
  const int64_t t = nowUs();
  if (t - lastTickUs < kTickUs) return;
  lastTickUs = t;
  gate.call([&](Sink& k) { k.onTick(t); });
}

Error bindError(int e, const std::string& address, uint16_t port) {
  const std::string where = endpointText(address, port);
  switch (e) {
    case WSAEADDRINUSE:
      return makeError("address_in_use", "端口 " + std::to_string(port) + " 已被占用（" + where + "）：" + sysText(e));
    case WSAEADDRNOTAVAIL:
      return makeError("address_not_available", "本机没有地址 " + address + "：" + sysText(e));
    case WSAEACCES:
      return makeError("access_denied",
                       "无权使用 " + where + "（端口可能被系统保留或被其他程序独占）：" + sysText(e));
    default: return socketError(e, "绑定 " + where + " 失败");
  }
}

// Creates a non-blocking socket bound exclusively to address:port; `bound` gets the
// actual address (port 0 = system-assigned).
std::optional<Error> bindSocket(const std::string& address, uint16_t port, int type, int protocol, Socket& out,
                                SockAddr& bound) {
  SockAddr a;
  if (!numericAddress(address, port, AF_UNSPEC, type, true, a))
    return makeError("address_not_available", "本地地址无效：" + address);
  Socket s(newSocket(a.family(), type, protocol));
  if (!s.valid()) return socketError(WSAGetLastError(), "创建套接字失败");
  BOOL on = TRUE;
  if (setsockopt(s.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof on) != 0)
    return socketError(WSAGetLastError(), "设置端口独占失败");
  if (bind(s.get(), a.get(), a.len) != 0) return bindError(WSAGetLastError(), address, port);
  if (!setNonBlocking(s.get())) return socketError(WSAGetLastError(), "设置非阻塞模式失败");
  int len = sizeof bound.storage;
  if (getsockname(s.get(), reinterpret_cast<sockaddr*>(&bound.storage), &len) != 0)
    return socketError(WSAGetLastError(), "读取本地端口失败");
  bound.len = len;
  out = std::move(s);
  return std::nullopt;
}

// ------------------------------------------------------------------ tcpClient ----

class TcpClientTransport final : public NetTransport {
 public:
  explicit TcpClientTransport(const project::TcpClientSettings& s) : TcpClientTransport(s, std::make_shared<Shared>()) {}
  ~TcpClientTransport() override { shutdown(2000); }

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override;
  void start(Sink* sink) override {
    startThread(sink, [sh = sh_] { ioLoop(sh); });
  }
  WriteResult write(uint64_t peerId, const uint8_t* data, size_t len) override;

 private:
  struct Shared : NetCore {
    Socket sock;
    std::mutex endMutex;
    std::optional<Error> ended;  // why the connection ended on its own
  };
  TcpClientTransport(const project::TcpClientSettings& s, std::shared_ptr<Shared> sh)
      : NetTransport(sh), settings_(s), sh_(std::move(sh)) {}
  static void ioLoop(const std::shared_ptr<Shared>& sh);
  std::optional<Error> connectOne(const SockAddr& a, const std::atomic<bool>& cancel, int64_t deadlineUs,
                                  Socket& out) const;
  Error timeoutError() const {
    return makeError("connect_timeout", "连接超时（" + std::to_string(settings_.connectTimeoutMs) + " ms）");
  }
  void closeSockets() override { sh_->sock.reset(); }

  project::TcpClientSettings settings_;
  std::shared_ptr<Shared> sh_;
};

std::optional<Error> TcpClientTransport::open(const std::atomic<bool>& cancel, Endpoint& endpoint) {
  if (!initNetworking()) return makeError("io_error", "网络初始化失败（WSAStartup）");
  if (cancel.load()) return cancelledError();
  const int64_t deadline = nowUs() + int64_t{settings_.connectTimeoutMs} * 1000;
  std::vector<SockAddr> addrs;
  const int rc = resolve(settings_.host, settings_.port, AF_UNSPEC, SOCK_STREAM, cancel, deadline, addrs);
  if (rc == kResolveCancelled) return cancelledError();
  if (rc == kResolveTimedOut) {
    Error e = timeoutError();
    e.message += "：解析主机 " + settings_.host + " 未完成";
    return e;
  }
  if (rc != 0) return makeError("host_not_found", "无法解析主机 " + settings_.host + "：" + sysText(rc));
  std::optional<Error> last;
  for (const SockAddr& a : addrs) {
    Socket s;
    last = connectOne(a, cancel, deadline, s);
    if (!last) {
      setNoDelay(s.get());
      endpoint.localAddress.clear();
      endpoint.localPort = 0;
      sockaddr_storage ss{};
      int len = sizeof ss;
      if (getsockname(s.get(), reinterpret_cast<sockaddr*>(&ss), &len) == 0) {
        endpoint.localAddress = hostOf(ss);
        endpoint.localPort = portOf(ss);
      }
      endpoint.remoteAddress = hostOf(a.storage);
      endpoint.remotePort = portOf(a.storage);
      sh_->sock = std::move(s);
      return std::nullopt;
    }
    if (last->code == "cancelled" || last->code == "connect_timeout") return last;
  }
  return last ? *last : timeoutError();
}

std::optional<Error> TcpClientTransport::connectOne(const SockAddr& a, const std::atomic<bool>& cancel,
                                                    int64_t deadlineUs, Socket& out) const {
  const std::string where = endpointText(hostOf(a.storage), portOf(a.storage));
  Socket s(newSocket(a.family(), SOCK_STREAM, IPPROTO_TCP));
  if (!s.valid()) return socketError(WSAGetLastError(), "创建套接字失败");
  if (!setNonBlocking(s.get())) return socketError(WSAGetLastError(), "设置非阻塞模式失败");
  if (connect(s.get(), a.get(), a.len) != 0) {
    const int e = WSAGetLastError();
    if (e != WSAEWOULDBLOCK) return socketError(e, "连接 " + where + " 失败");
  }
  for (;;) {
    if (cancel.load()) return cancelledError();
    const int64_t leftUs = deadlineUs - nowUs();
    if (leftUs <= 0) return timeoutError();
    const int n = waitSocket(s.get(), true, std::min<int64_t>(leftUs, kSliceMs * 1000));
    if (n == SOCKET_ERROR) return socketError(WSAGetLastError(), "连接 " + where + " 失败");
    if (n == 0) continue;
    int soError = 0;
    int optLen = sizeof soError;
    if (getsockopt(s.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soError), &optLen) != 0)
      soError = WSAGetLastError();
    if (soError == WSAETIMEDOUT) return timeoutError();
    if (soError != 0) return socketError(soError, "连接 " + where + " 失败");
    out = std::move(s);
    return std::nullopt;
  }
}

void TcpClientTransport::ioLoop(const std::shared_ptr<Shared>& sh) {
  constexpr int64_t kCoalesceWindowUs = 5'000;   // 5 ms max micro-batching during sustained streaming
  constexpr size_t kCoalesceBytes = 16 * 1024;   // flush early once 16 KiB accumulated
  constexpr int64_t kBurstProbeUs = 25'000;      // >= 6 reads within 25 ms activates streaming coalescing
  constexpr int kBurstReadThreshold = 6;

  std::vector<uint8_t> buf(kTcpRecvBuffer);
  const SOCKET s = sh->sock.get();
  int64_t lastTickUs = nowUs();
  int64_t probeStartUs = lastTickUs;
  int probeReads = 0;
  bool burstMode = false;
  size_t pending = 0;
  int64_t pendingStartUs = 0;
  bool orderly = false;
  std::optional<Error> end;

  const auto flushPending = [&](int64_t t) {
    if (pending == 0) return;
    const size_t nbytes = pending;
    pending = 0;
    sh->gate.call([&](Sink& k) { k.onReceive(RxInfo{}, buf.data(), nbytes, t); });
  };

  while (!sh->life.stop.load()) {
    int64_t waitUs = int64_t{kSliceMs} * 1000;
    if (pending > 0) {
      const int64_t elapsed = nowUs() - pendingStartUs;
      if (elapsed >= kCoalesceWindowUs) {
        flushPending(nowUs());
        maybeTick(sh->gate, lastTickUs);
        continue;
      }
      waitUs = std::min<int64_t>(waitUs, kCoalesceWindowUs - elapsed);
    }
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    timeval tv{0, static_cast<long>(std::max<int64_t>(1000, waitUs))};
    const int n = select(0, &rd, nullptr, nullptr, &tv);
    if (sh->life.stop.load()) break;
    if (n == SOCKET_ERROR) {
      flushPending(nowUs());
      end = socketError(WSAGetLastError(), "等待数据失败");
      break;
    }
    const int64_t now = nowUs();
    if (n > 0) {
      if (now - probeStartUs >= kBurstProbeUs) {
        burstMode = probeReads >= kBurstReadThreshold;
        probeStartUs = now;
        probeReads = 0;
      }
      ++probeReads;
      if (!burstMode && probeReads >= kBurstReadThreshold) burstMode = true;

      if (pending == 0) pendingStartUs = now;
      bool gotEof = false;
      std::optional<Error> recvErr;
      while (pending < buf.size() && !sh->life.stop.load()) {
        const int got = recv(s, reinterpret_cast<char*>(buf.data() + pending),
                             static_cast<int>(buf.size() - pending), 0);
        if (got > 0) {
          pending += static_cast<size_t>(got);
          continue;
        }
        if (got == 0) {
          gotEof = true;
        } else {
          const int err = WSAGetLastError();
          if (err != WSAEWOULDBLOCK) recvErr = socketError(err, "连接中断");
        }
        break;
      }
      const bool shouldFlush = gotEof || recvErr || !burstMode ||
                               pending >= kCoalesceBytes ||
                               (now - pendingStartUs) >= kCoalesceWindowUs;
      if (shouldFlush) flushPending(now);
      if (gotEof) {
        orderly = true;
        end = makeError("connection_closed", "对方已关闭连接");
        break;
      }
      if (recvErr) {
        end = std::move(recvErr);
        break;
      }
    } else {
      if (pending > 0 && (now - pendingStartUs) >= kCoalesceWindowUs) flushPending(now);
      if (now - probeStartUs >= kBurstProbeUs) {
        burstMode = false;
        probeStartUs = now;
        probeReads = 0;
      }
    }
    maybeTick(sh->gate, lastTickUs);
  }
  if (!sh->life.stop.load()) flushPending(nowUs());
  if (end) {
    {
      std::lock_guard<std::mutex> lock(sh->endMutex);
      sh->ended = end;
    }
    if (sh->life.claimSelfStop()) {
      const int64_t t = nowUs();
      sh->gate.call([&](Sink& k) { k.onStopped(orderly, *end, t); });
    }
  }
  sh->ioDone.set();
}

WriteResult TcpClientTransport::write(uint64_t, const uint8_t* data, size_t len) {
  if (sh_->life.stop.load()) return failedWrite(stoppingError());
  if (auto e = threadMissing(*sh_)) return failedWrite(*e);
  {
    std::lock_guard<std::mutex> lock(sh_->endMutex);
    if (sh_->ended) return failedWrite(*sh_->ended);
  }
  if (!sh_->sock.valid()) return failedWrite(makeError("io_error", "连接尚未建立"));
  return sendStream(sh_->sock.get(), data, len, sh_->life.stop);
}

// ------------------------------------------------------------------ tcpServer ----

class TcpServerTransport final : public NetTransport {
 public:
  TcpServerTransport(const project::TcpServerSettings& s, std::atomic<uint64_t>* peerIds, size_t maxPeers)
      : TcpServerTransport(s, std::make_shared<Shared>(), peerIds, maxPeers) {}
  ~TcpServerTransport() override { shutdown(2000); }

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override;
  void start(Sink* sink) override {
    startThread(sink, [sh = sh_] { ioLoop(sh); });
  }
  WriteResult write(uint64_t peerId, const uint8_t* data, size_t len) override;

 private:
  struct PeerConn {
    Peer info;
    Socket sock;  // closed when the last user (I/O thread or a write) lets go
  };
  struct Shared : NetCore {
    Socket listener;
    std::atomic<uint64_t>* peerIds = nullptr;
    size_t maxPeers = 0;
    std::mutex peersMutex;
    std::map<uint64_t, std::shared_ptr<PeerConn>> peers;
  };
  TcpServerTransport(const project::TcpServerSettings& s, std::shared_ptr<Shared> sh, std::atomic<uint64_t>* peerIds,
                     size_t maxPeers)
      : NetTransport(sh), settings_(s), sh_(std::move(sh)) {
    static std::atomic<uint64_t> fallbackIds{0};
    sh_->peerIds = peerIds ? peerIds : &fallbackIds;
    sh_->maxPeers = std::min<size_t>(maxPeers, FD_SETSIZE - 1);  // listener + peers fit one fd_set
  }
  static void ioLoop(const std::shared_ptr<Shared>& sh);
  static std::optional<Error> acceptAll(Shared& sh);
  static void readPeer(Shared& sh, const std::shared_ptr<PeerConn>& p, std::vector<uint8_t>& buf);
  void closeSockets() override {
    std::map<uint64_t, std::shared_ptr<PeerConn>> peers;
    {
      std::lock_guard<std::mutex> lock(sh_->peersMutex);
      peers.swap(sh_->peers);
    }
    peers.clear();
    sh_->listener.reset();
  }

  project::TcpServerSettings settings_;
  std::shared_ptr<Shared> sh_;
};

std::optional<Error> TcpServerTransport::open(const std::atomic<bool>& cancel, Endpoint& endpoint) {
  if (!initNetworking()) return makeError("io_error", "网络初始化失败（WSAStartup）");
  if (cancel.load()) return cancelledError();
  Socket s;
  SockAddr bound;
  if (auto e = bindSocket(settings_.localAddress, settings_.localPort, SOCK_STREAM, IPPROTO_TCP, s, bound)) return e;
  if (listen(s.get(), SOMAXCONN) != 0)
    return socketError(WSAGetLastError(), "监听 " + endpointText(settings_.localAddress, settings_.localPort) + " 失败");
  endpoint.localAddress = hostOf(bound.storage);
  endpoint.localPort = portOf(bound.storage);
  endpoint.remoteAddress.clear();
  endpoint.remotePort = 0;
  sh_->listener = std::move(s);
  return std::nullopt;
}

WriteResult TcpServerTransport::write(uint64_t peerId, const uint8_t* data, size_t len) {
  if (sh_->life.stop.load()) return failedWrite(stoppingError());
  if (auto e = threadMissing(*sh_)) return failedWrite(*e);
  std::shared_ptr<PeerConn> p;
  {
    std::lock_guard<std::mutex> lock(sh_->peersMutex);
    auto it = sh_->peers.find(peerId);
    if (it != sh_->peers.end()) p = it->second;
  }
  if (!p) return failedWrite(makeError("peer_not_connected", "连接 p-" + std::to_string(peerId) + " 不存在或已断开"));
  WriteResult r = sendStream(p->sock.get(), data, len, sh_->life.stop);
  r.remoteAddress = p->info.remoteAddress;
  r.remotePort = p->info.remotePort;
  return r;
}

void TcpServerTransport::ioLoop(const std::shared_ptr<Shared>& sh) {
  std::vector<uint8_t> buf(kTcpRecvBuffer);
  int64_t lastTickUs = nowUs();
  std::optional<Error> failure;
  while (!sh->life.stop.load()) {
    std::vector<std::shared_ptr<PeerConn>> peers;
    {
      std::lock_guard<std::mutex> lock(sh->peersMutex);
      for (auto& entry : sh->peers) peers.push_back(entry.second);
    }
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(sh->listener.get(), &rd);
    for (auto& p : peers) FD_SET(p->sock.get(), &rd);
    timeval tv{0, kSliceMs * 1000};
    const int n = select(0, &rd, nullptr, nullptr, &tv);
    if (sh->life.stop.load()) break;
    if (n == SOCKET_ERROR) {
      failure = socketError(WSAGetLastError(), "等待连接失败");
      break;
    }
    if (n > 0) {
      for (auto& p : peers)
        if (FD_ISSET(p->sock.get(), &rd)) readPeer(*sh, p, buf);
      if (FD_ISSET(sh->listener.get(), &rd)) {
        failure = acceptAll(*sh);
        if (failure) break;
      }
    }
    maybeTick(sh->gate, lastTickUs);
  }
  // Stop or listener failure: every connection still open ends now.
  std::map<uint64_t, std::shared_ptr<PeerConn>> remaining;
  {
    std::lock_guard<std::mutex> lock(sh->peersMutex);
    remaining.swap(sh->peers);
  }
  const Error reason = failure ? makeError("io_error", "监听失败，连接已断开：" + failure->message)
                               : makeError("stopping", "通道已关闭，连接已断开");
  for (auto& entry : remaining) {
    const int64_t t = nowUs();
    sh->gate.call([&](Sink& k) { k.onPeerDisconnected(entry.first, reason, t); });
  }
  if (failure && sh->life.claimSelfStop()) {
    const int64_t t = nowUs();
    sh->gate.call([&](Sink& k) { k.onStopped(false, *failure, t); });
  }
  sh->ioDone.set();
}

std::optional<Error> TcpServerTransport::acceptAll(Shared& sh) {
  for (int i = 0; i < 64 && !sh.life.stop.load(); ++i) {
    sockaddr_storage ss{};
    int len = sizeof ss;
    Socket c(accept(sh.listener.get(), reinterpret_cast<sockaddr*>(&ss), &len));
    if (!c.valid()) {
      const int e = WSAGetLastError();
      if (e == WSAEWOULDBLOCK) return std::nullopt;
      if (e == WSAECONNRESET) continue;  // the client gave up before accept()
      return socketError(e, "接受连接失败");
    }
    SetHandleInformation(reinterpret_cast<HANDLE>(c.get()), HANDLE_FLAG_INHERIT, 0);
    Peer peer;
    peer.remoteAddress = hostOf(ss);
    peer.remotePort = portOf(ss);
    size_t count = 0;
    {
      std::lock_guard<std::mutex> lock(sh.peersMutex);
      count = sh.peers.size();
    }
    const int64_t t = nowUs();
    if (count >= sh.maxPeers) {
      c.reset();  // accept and close at once
      const Error reason = makeError("peer_limit", "连接数已达上限（" + std::to_string(sh.maxPeers) + "），已拒绝 " +
                                                       endpointText(peer.remoteAddress, peer.remotePort));
      sh.gate.call([&](Sink& k) { k.onPeerRejected(peer, reason, t); });
      continue;
    }
    setNonBlocking(c.get());
    setNoDelay(c.get());
    peer.peerId = sh.peerIds->fetch_add(1) + 1;
    auto conn = std::make_shared<PeerConn>();
    conn->info = peer;
    conn->sock = std::move(c);
    {
      std::lock_guard<std::mutex> lock(sh.peersMutex);
      sh.peers[peer.peerId] = conn;
    }
    sh.gate.call([&](Sink& k) { k.onPeerConnected(peer, t); });
  }
  return std::nullopt;
}

void TcpServerTransport::readPeer(Shared& sh, const std::shared_ptr<PeerConn>& p, std::vector<uint8_t>& buf) {
  size_t total = 0;
  bool disconnected = false;
  Error reason;
  while (total < buf.size() && !sh.life.stop.load()) {
    const int got = recv(p->sock.get(), reinterpret_cast<char*>(buf.data() + total),
                         static_cast<int>(buf.size() - total), 0);
    if (got > 0) {
      total += static_cast<size_t>(got);
      continue;
    }
    if (got == 0) {
      disconnected = true;
      reason = makeError("connection_closed", "对方已关闭连接");
    } else {
      const int e = WSAGetLastError();
      if (e != WSAEWOULDBLOCK) {
        disconnected = true;
        reason = socketError(e, "连接中断");
        if (reason.code != "connection_reset") reason.code = "io_error";
      }
    }
    break;
  }
  if (total > 0) {
    RxInfo info;
    info.peerId = p->info.peerId;
    info.remoteAddress = p->info.remoteAddress;
    info.remotePort = p->info.remotePort;
    const int64_t t = nowUs();
    sh.gate.call([&](Sink& k) { k.onReceive(info, buf.data(), total, t); });
  }
  if (!disconnected) return;
  {
    std::lock_guard<std::mutex> lock(sh.peersMutex);
    sh.peers.erase(p->info.peerId);
  }
  const int64_t t = nowUs();
  sh.gate.call([&](Sink& k) { k.onPeerDisconnected(p->info.peerId, reason, t); });
}

// ------------------------------------------------------------------------ udp ----

class UdpTransport final : public NetTransport {
 public:
  UdpTransport(const project::UdpSettings& s, size_t maxDatagram) : UdpTransport(s, std::make_shared<Shared>(), maxDatagram) {}
  ~UdpTransport() override { shutdown(2000); }

  std::optional<Error> open(const std::atomic<bool>& cancel, Endpoint& endpoint) override;
  void start(Sink* sink) override {
    startThread(sink, [sh = sh_] { ioLoop(sh); });
  }
  WriteResult write(uint64_t peerId, const uint8_t* data, size_t len) override;

 private:
  struct Shared : NetCore {
    Socket sock;
    size_t maxDatagram = 0;
  };
  UdpTransport(const project::UdpSettings& s, std::shared_ptr<Shared> sh, size_t maxDatagram)
      : NetTransport(sh), settings_(s), sh_(std::move(sh)) {
    sh_->maxDatagram = std::min<size_t>(maxDatagram, 65535);
  }
  static void ioLoop(const std::shared_ptr<Shared>& sh);
  void closeSockets() override { sh_->sock.reset(); }

  project::UdpSettings settings_;
  std::shared_ptr<Shared> sh_;
  bool hasRemote_ = false;
  SockAddr remote_;
  std::string remoteHost_;  // numeric destination for WriteResult
  uint16_t remotePort_ = 0;
};

std::optional<Error> UdpTransport::open(const std::atomic<bool>& cancel, Endpoint& endpoint) {
  if (!initNetworking()) return makeError("io_error", "网络初始化失败（WSAStartup）");
  if (cancel.load()) return cancelledError();
  Socket s;
  SockAddr bound;
  if (auto e = bindSocket(settings_.localAddress, settings_.localPort, SOCK_DGRAM, IPPROTO_UDP, s, bound)) return e;
  // Without this an ICMP "port unreachable" for an earlier send makes recvfrom() fail.
  BOOL reportReset = FALSE;
  DWORD unused = 0;
  WSAIoctl(s.get(), SIO_UDP_CONNRESET, &reportReset, sizeof reportReset, nullptr, 0, &unused, nullptr, nullptr);
  if (settings_.hasRemote()) {
    SockAddr literal;
    if (numericAddress(settings_.remoteAddress, settings_.remotePort, AF_UNSPEC, SOCK_DGRAM, false, literal) &&
        literal.family() != bound.family())
      return makeError("host_not_found", "远端地址 " + settings_.remoteAddress + " 与本地地址 " +
                                             settings_.localAddress + " 的 IP 版本不一致");
    std::vector<SockAddr> addrs;
    const int rc = resolve(settings_.remoteAddress, settings_.remotePort, bound.family(), SOCK_DGRAM, cancel,
                           nowUs() + kUdpResolveUs, addrs);
    if (rc == kResolveCancelled) return cancelledError();
    if (rc == kResolveTimedOut) return makeError("host_not_found", "解析远端主机 " + settings_.remoteAddress + " 超时");
    if (rc != 0)
      return makeError("host_not_found", "无法解析远端主机 " + settings_.remoteAddress + "：" + sysText(rc));
    remote_ = addrs.front();
    remoteHost_ = hostOf(remote_.storage);
    remotePort_ = portOf(remote_.storage);
    hasRemote_ = true;
  }
  endpoint.localAddress = hostOf(bound.storage);
  endpoint.localPort = portOf(bound.storage);
  endpoint.remoteAddress = settings_.hasRemote() ? settings_.remoteAddress : std::string();
  endpoint.remotePort = settings_.hasRemote() ? settings_.remotePort : uint16_t{0};
  sh_->sock = std::move(s);
  return std::nullopt;
}

void UdpTransport::ioLoop(const std::shared_ptr<Shared>& sh) {
  const size_t cap = sh->maxDatagram;
  std::vector<uint8_t> buf(std::max<size_t>(cap, 1));
  const SOCKET s = sh->sock.get();
  int64_t lastTickUs = nowUs();
  std::optional<Error> failure;
  while (!sh->life.stop.load() && !failure) {
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    timeval tv{0, kSliceMs * 1000};
    const int n = select(0, &rd, nullptr, nullptr, &tv);
    if (sh->life.stop.load()) break;
    if (n == SOCKET_ERROR) {
      failure = socketError(WSAGetLastError(), "等待数据报失败");
      break;
    }
    // Drain what is queued, but keep ticking during a flood.
    for (int i = 0; n > 0 && i < 256 && !sh->life.stop.load(); ++i) {
      sockaddr_storage from{};
      int fromLen = sizeof from;
      const int got = recvfrom(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(cap), 0,
                               reinterpret_cast<sockaddr*>(&from), &fromLen);
      RxInfo info;
      size_t len = 0;
      if (got >= 0) {
        len = static_cast<size_t>(got);
      } else {
        const int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) break;
        if (e == WSAECONNRESET || e == WSAENETRESET) continue;  // ICMP reports for earlier sends
        if (e != WSAEMSGSIZE) {
          failure = socketError(e, "接收数据报失败");
          break;
        }
        info.truncated = true;  // the buffer holds the first `cap` bytes, the rest is lost
        len = cap;
      }
      info.remoteAddress = hostOf(from);
      info.remotePort = portOf(from);
      const int64_t t = nowUs();
      sh->gate.call([&](Sink& k) { k.onReceive(info, buf.data(), len, t); });
      maybeTick(sh->gate, lastTickUs);
    }
    maybeTick(sh->gate, lastTickUs);
  }
  if (failure && sh->life.claimSelfStop()) {
    const int64_t t = nowUs();
    sh->gate.call([&](Sink& k) { k.onStopped(false, *failure, t); });
  }
  sh->ioDone.set();
}

WriteResult UdpTransport::write(uint64_t, const uint8_t* data, size_t len) {
  if (sh_->life.stop.load()) return failedWrite(stoppingError());
  if (auto e = threadMissing(*sh_)) return failedWrite(*e);
  if (!hasRemote_) return failedWrite(makeError("no_remote", "未配置远端地址，无法发送"));
  WriteResult r;
  r.remoteAddress = remoteHost_;
  r.remotePort = remotePort_;
  const auto tooLarge = [&] {
    return makeError("datagram_too_large", "数据报过大：" + std::to_string(len) + " 字节，上限 " +
                                               std::to_string(sh_->maxDatagram) + " 字节");
  };
  if (len > sh_->maxDatagram) {
    r.error = tooLarge();
    return r;
  }
  if (!sh_->sock.valid()) {
    r.error = makeError("io_error", "套接字尚未打开");
    return r;
  }
  static const char kEmpty = 0;
  const char* bytes = data ? reinterpret_cast<const char*>(data) : &kEmpty;
  const int64_t startUs = nowUs();
  for (;;) {
    const int n = sendto(sh_->sock.get(), bytes, static_cast<int>(len), 0, remote_.get(), remote_.len);
    if (n != SOCKET_ERROR) {
      r.bytesWritten = static_cast<size_t>(n);
      if (r.bytesWritten < len) r.error = makeError("io_error", "数据报未完整发送");
      return r;
    }
    const int e = WSAGetLastError();
    if (e == WSAEMSGSIZE) {
      r.error = tooLarge();
      return r;
    }
    if (e != WSAEWOULDBLOCK) {
      r.error = socketError(e, "发送数据报到 " + endpointText(remoteHost_, remotePort_) + " 失败");
      return r;
    }
    if (sh_->life.stop.load()) {
      r.error = stoppingError();
      return r;
    }
    if (nowUs() - startUs >= kWriteStallUs) {
      r.error = makeError("write_timeout", "发送超时：10 秒内无法发出数据报");
      return r;
    }
    waitSocket(sh_->sock.get(), true, kSliceMs * 1000);
  }
}

}  // namespace

bool initNetworking() {
  static const bool ok = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return ok;
}

std::unique_ptr<Transport> makeTcpClientTransport(const project::TcpClientSettings& settings) {
  return std::make_unique<TcpClientTransport>(settings);
}

std::unique_ptr<Transport> makeTcpServerTransport(const project::TcpServerSettings& settings,
                                                  std::atomic<uint64_t>* peerIds, size_t maxPeers) {
  return std::make_unique<TcpServerTransport>(settings, peerIds, maxPeers);
}

std::unique_ptr<Transport> makeUdpTransport(const project::UdpSettings& settings, size_t maxDatagram) {
  return std::make_unique<UdpTransport>(settings, maxDatagram);
}

}  // namespace edt::hal
