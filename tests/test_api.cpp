// ApiServer over real HTTP on 127.0.0.1 (docs/API.md). Launch codes, tokens and
// tickets are compared with CHECK only and never printed; no httplib logger is set
// (the event-stream URL carries the ticket). Every wait is bounded.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <httplib.h>

#include "core/auth.h"
#include "core/bytes.h"
#include "core/clock.h"
#include "core/engine.h"
#include "core/events.h"
#include "core/gzip.h"
#include "core/json.h"
#include "testing.h"
#include "web_manifest.h"
#include "webserver/api_server.h"

using namespace edt;

namespace {

constexpr size_t kNpos = std::string::npos;
constexpr size_t kMiB = 1024 * 1024;
const char* const kJsonType = "application/json; charset=utf-8";
const std::string kNull = "(null)";  // str() of a non-string
const char* const kCsp =
    "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; "
    "connect-src 'self'; font-src 'self'; base-uri 'none'; form-action 'none'; "
    "frame-ancestors 'none'";

struct WsaInit {
  WsaInit() {
    WSADATA d{};
    WSAStartup(MAKEWORD(2, 2), &d);
  }
  ~WsaInit() { WSACleanup(); }
} wsaInit;

int64_t nowMs() { return edt::clock::monotonicUs() / 1000; }

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool contains(const std::string& s, const std::string& part) { return s.find(part) != kNpos; }

bool allDigits(const std::string& s) {
  if (s.empty()) return false;
  for (const char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

bool hasHighByte(const std::string& s) {
  for (const char c : s)
    if (static_cast<unsigned char>(c) >= 0x80) return true;
  return false;
}

bool isHex32(const std::string& s) {
  if (s.size() != 32) return false;
  for (const char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  return true;
}

bool isBase64Url(const std::string& s) {
  if (s.empty()) return false;
  for (const char c : s)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') return false;
  return true;
}

Json parseJson(const std::string& text) { return Json::parse(text, nullptr, false); }

const Json& field(const Json& j, const char* name) {
  static const Json missing;
  if (!j.is_object()) return missing;
  const auto it = j.find(name);
  return it == j.end() ? missing : *it;
}

std::string str(const Json& j) { return j.is_string() ? j.get<std::string>() : kNull; }

int64_t toI64(const std::string& s) { return std::strtoll(s.c_str(), nullptr, 10); }

std::wstring env(const wchar_t* name) {
  wchar_t buf[4096];
  const DWORD n = GetEnvironmentVariableW(name, buf, 4096);
  return n > 0 && n < 4096 ? std::wstring(buf, n) : std::wstring();
}

// The page directory: EDT_WEB_ROOT (set by CTest), else <EDT_SOURCE_DIR>\web.
std::wstring webRoot() {
  std::wstring root = env(L"EDT_WEB_ROOT");
  if (root.empty()) {
    const std::wstring src = env(L"EDT_SOURCE_DIR");
    root = src.empty() ? std::wstring(L"web") : src + L"\\web";
  }
  return root;
}

// The file as it is on disk now ("" if unreadable). Manifest names are ASCII.
std::string readDisk(const std::wstring& root, const char* name) {
  std::wstring path = root + L"\\";
  for (const char* p = name; *p; ++p) path += static_cast<wchar_t>(static_cast<unsigned char>(*p));
  const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  std::string out;
  if (h == INVALID_HANDLE_VALUE) return out;
  char buf[65536];
  DWORD got = 0;
  while (ReadFile(h, buf, sizeof buf, &got, nullptr) && got > 0) out.append(buf, got);
  CloseHandle(h);
  return out;
}

// docs/API.md section 12.
std::string expectedType(const std::string& name) {
  const auto ends = [&name](const char* ext) {
    const size_t n = std::strlen(ext);
    return name.size() >= n && name.compare(name.size() - n, n, ext) == 0;
  };
  if (ends(".html")) return "text/html; charset=utf-8";
  if (ends(".css")) return "text/css; charset=utf-8";
  if (ends(".js")) return "text/javascript; charset=utf-8";
  if (ends(".svg")) return "image/svg+xml";
  if (ends(".ico")) return "image/x-icon";
  return "application/octet-stream";
}

// A chunk-size line: hex digits, optionally followed by ";extension".
bool parseHex(const std::string& s, size_t& out) {
  out = 0;
  size_t digits = 0;
  for (const char c : s) {
    int v = 0;
    if (c >= '0' && c <= '9') v = c - '0';
    else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
    else if (c == ';' && digits > 0) break;
    else return false;
    if (++digits > 8) return false;
    out = out * 16 + static_cast<size_t>(v);
  }
  return digits > 0;
}

// Moves complete chunks from `in` to `out`. True once the last chunk was consumed.
bool decodeChunks(std::string& in, std::string& out, bool& bad) {
  for (;;) {
    const size_t eol = in.find("\r\n");
    if (eol == kNpos) return false;
    size_t size = 0;
    if (!parseHex(in.substr(0, eol), size)) {
      bad = true;
      return false;
    }
    if (size == 0) {
      if (in.size() < eol + 4) return false;
      if (in.compare(eol + 2, 2, "\r\n") != 0) {
        bad = true;
        return false;
      }
      in.erase(0, eol + 4);
      return true;
    }
    if (in.size() < eol + 2 + size + 2) return false;
    out.append(in, eol + 2, size);
    in.erase(0, eol + 2 + size + 2);
  }
}

struct Resp {
  int status = 0;
  std::vector<std::pair<std::string, std::string>> headers;  // names in lower case
  std::string body;

  size_t count(const char* name) const {
    size_t n = 0;
    for (const auto& h : headers)
      if (h.first == name) ++n;
    return n;
  }
  std::string header(const char* name) const {
    for (const auto& h : headers)
      if (h.first == name) return h.second;
    return std::string();
  }
};

Resp fromClient(const httplib::Result& r) {
  Resp out;
  if (!r) return out;
  out.status = r->status;
  for (const auto& h : r->headers) out.headers.emplace_back(lower(h.first), h.second);
  out.body = r->body;
  return out;
}

bool readable(SOCKET s, int ms) {
  fd_set set;
  FD_ZERO(&set);
  FD_SET(s, &set);
  timeval tv{};
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  return select(0, &set, nullptr, nullptr, &tv) > 0;
}

// A blocking socket connected to 127.0.0.1:port within `ms`, or INVALID_SOCKET.
SOCKET connectLoopback(int port, int ms) {
  SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return s;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<u_short>(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  u_long nonBlocking = 1;
  ioctlsocket(s, FIONBIO, &nonBlocking);
  bool ok = connect(s, reinterpret_cast<const sockaddr*>(&a), static_cast<int>(sizeof a)) == 0;
  if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
    fd_set w, e;
    FD_ZERO(&w);
    FD_ZERO(&e);
    FD_SET(s, &w);
    FD_SET(s, &e);
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    ok = select(0, nullptr, &w, &e, &tv) > 0 && FD_ISSET(s, &w) && !FD_ISSET(s, &e);
  }
  nonBlocking = 0;
  ioctlsocket(s, FIONBIO, &nonBlocking);
  if (!ok) {
    closesocket(s);
    return INVALID_SOCKET;
  }
  return s;
}

// One raw HTTP/1.1 connection; `buf` holds received bytes not consumed yet.
class Conn {
 public:
  explicit Conn(int port, int connectMs = 2000) : s_(connectLoopback(port, connectMs)) {}
  ~Conn() { close(); }
  Conn(const Conn&) = delete;
  Conn& operator=(const Conn&) = delete;

  bool ok() const { return s_ != INVALID_SOCKET; }
  void close() {
    if (s_ != INVALID_SOCKET) closesocket(s_);
    s_ = INVALID_SOCKET;
  }
  bool write(const std::string& data) {
    size_t done = 0;
    while (ok() && done < data.size()) {
      const int n = ::send(s_, data.data() + done,
                           static_cast<int>(std::min<size_t>(data.size() - done, 65536)), 0);
      if (n <= 0) return false;
      done += static_cast<size_t>(n);
    }
    return ok();
  }
  // Appends the next received bytes to buf. False on timeout, end of stream or error.
  bool more(int64_t deadlineMs) {
    if (!ok() || eof_) return false;
    const int64_t left = deadlineMs - nowMs();
    if (left <= 0 || !readable(s_, static_cast<int>(left))) return false;
    char tmp[65536];
    const int n = recv(s_, tmp, static_cast<int>(sizeof tmp), 0);
    if (n <= 0) {
      eof_ = true;
      return false;
    }
    buf.append(tmp, static_cast<size_t>(n));
    return true;
  }
  // Reads one response; a reply to HEAD (`head`) has no body.
  bool read(Resp& r, bool head = false, int ms = 5000) {
    const int64_t deadline = nowMs() + ms;
    r = Resp();
    if (!readHead(r, deadline)) return false;
    return head || readBody(r, deadline);
  }
  bool readHead(Resp& r, int64_t deadline) {
    size_t end = 0;
    while ((end = buf.find("\r\n\r\n")) == kNpos)
      if (!more(deadline)) return false;
    const std::string head = buf.substr(0, end);
    buf.erase(0, end + 4);
    if (head.size() < 12 || head.compare(0, 9, "HTTP/1.1 ") != 0) return false;
    r.status = std::atoi(head.substr(9, 3).c_str());
    size_t pos = head.find("\r\n");
    while (pos != kNpos) {
      const size_t next = head.find("\r\n", pos + 2);
      const std::string line =
          head.substr(pos + 2, next == kNpos ? std::string::npos : next - pos - 2);
      const size_t colon = line.find(':');
      if (colon != kNpos) {
        size_t v = colon + 1;
        while (v < line.size() && line[v] == ' ') ++v;
        r.headers.emplace_back(lower(line.substr(0, colon)), line.substr(v));
      }
      pos = next;
    }
    return r.status >= 100;
  }
  bool readBody(Resp& r, int64_t deadline) {
    if (lower(r.header("transfer-encoding")) == "chunked") {
      bool bad = false;
      while (!decodeChunks(buf, r.body, bad))
        if (bad || !more(deadline)) return false;
      return true;
    }
    if (r.count("content-length") > 0) {
      const size_t n = static_cast<size_t>(toI64(r.header("content-length")));
      while (buf.size() < n)
        if (!more(deadline)) return false;
      r.body = buf.substr(0, n);
      buf.erase(0, n);
      return true;
    }
    while (more(deadline)) {
    }
    r.body = buf;
    buf.clear();
    return eof_;
  }

  std::string buf;

 private:
  SOCKET s_;
  bool eof_ = false;
};

// A request with the given header lines; Content-Length only for a non-empty body.
std::string requestText(const char* method, const std::string& target,
                        const std::vector<std::string>& lines,
                        const std::string& body = std::string()) {
  std::string out = std::string(method) + " " + target + " HTTP/1.1\r\n";
  for (const std::string& l : lines) out += l + "\r\n";
  if (!body.empty()) out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  return out + "\r\n" + body;
}

// GET /api/v1/events over a raw socket. `text` collects the decoded stream; a refused
// request leaves its status and error body in `head`.
class Stream {
 public:
  Stream(int port, const std::string& hostLine, const std::string& ticket) : c_(port) {
    const int64_t deadline = nowMs() + 5000;
    if (!c_.ok() ||
        !c_.write("GET /api/v1/events?ticket=" + ticket + " HTTP/1.1\r\n" + hostLine +
                  "\r\n\r\n") ||
        !c_.readHead(head, deadline))
      return;
    if (head.status != 200) {
      c_.readBody(head, deadline);
      return;
    }
    ended_ = decodeChunks(c_.buf, text, bad_);
  }

  bool open() const { return head.status == 200 && !bad_; }
  bool ended() const { return ended_; }
  // Position of `needle` in text at or after `from`, reading for up to `ms`; kNpos if
  // it did not arrive.
  size_t waitFor(const std::string& needle, int ms, size_t from = 0) {
    const int64_t deadline = nowMs() + ms;
    for (;;) {
      const size_t at = text.find(needle, from);
      if (at != kNpos || ended_ || bad_ || !step(deadline)) return at;
    }
  }
  // True if the response ended with its last chunk within `ms`.
  bool waitEnd(int ms) {
    const int64_t deadline = nowMs() + ms;
    while (!ended_ && !bad_ && step(deadline)) {
    }
    return ended_;
  }
  void close() { c_.close(); }

  Resp head;
  std::string text;

 private:
  bool step(int64_t deadline) {
    if (!c_.more(deadline)) return false;
    ended_ = decodeChunks(c_.buf, text, bad_);
    return true;
  }

  Conn c_;
  bool ended_ = false;
  bool bad_ = false;
};

const char* const kReady = "\n\nevent: ready\n";

// Parsed data of the stream message whose first line is `first`, at or after `from`;
// discarded if there is none. Every message follows ": ok\n\n" or another message.
Json messageData(const std::string& text, const std::string& first, size_t from = 0) {
  const std::string prefix = "\n\n" + first + "\ndata: ";
  const size_t at = text.find(prefix, from);
  if (at == kNpos) return Json(Json::value_t::discarded);
  const size_t start = at + prefix.size();
  const size_t end = text.find("\n\n", start);
  if (end == kNpos) return Json(Json::value_t::discarded);
  return parseJson(text.substr(start, end - start));
}

Json controlData(const std::string& text, const char* name, size_t from = 0) {
  return messageData(text, std::string("event: ") + name, from);
}

Json eventData(const std::string& text, uint64_t id) {
  return messageData(text, "id: " + std::to_string(id));
}

std::string eventLine(uint64_t id) { return "\n\nid: " + std::to_string(id) + "\n"; }

// docs/API.md section 12, on every response; never a CORS header.
void checkSecurityHeaders(const Resp& r) {
  const std::pair<const char*, const char*> expected[] = {
      {"content-security-policy", kCsp},
      {"x-content-type-options", "nosniff"},
      {"referrer-policy", "no-referrer"},
      {"cache-control", "no-store"},
      {"cross-origin-opener-policy", "same-origin"},
      {"cross-origin-resource-policy", "same-origin"},
  };
  for (const auto& h : expected) {
    CHECK_EQ(std::string(h.first) + ": " + std::to_string(r.count(h.first)),
             std::string(h.first) + ": 1");
    CHECK_EQ(r.header(h.first), std::string(h.second));
  }
  for (const auto& h : r.headers) CHECK(h.first.compare(0, 15, "access-control-") != 0);
}

// Checks an error response (docs/API.md "错误格式") and returns its "error" object.
// None of `secrets` may appear in the body; the message is Chinese and names no code.
Json checkError(const Resp& r, int status, const char* code,
                const std::vector<std::string>& secrets = {}) {
  CHECK_EQ(r.status, status);
  CHECK_EQ(r.header("content-type"), std::string(kJsonType));
  for (const std::string& s : secrets) CHECK(s.empty() || !contains(r.body, s));
  const Json j = parseJson(r.body);
  CHECK(j.is_object() && j.size() == 1 && j.contains("error"));
  const Json e = j.at("error");
  CHECK_EQ(str(field(e, "code")), std::string(code));
  const std::string message = str(field(e, "message"));
  CHECK(message != kNull && hasHighByte(message));
  CHECK(!contains(message, code));
  CHECK(allDigits(str(field(e, "timestampUs"))));
  CHECK(e.contains("channelId") && e.contains("field"));
  CHECK(field(e, "channelId").is_null() || field(e, "channelId").is_string());
  CHECK(field(e, "field").is_null() || field(e, "field").is_string());
  checkSecurityHeaders(r);
  return e;
}

// The `field` of a 400 error, or kNull.
std::string badField(const Resp& r, const char* code = "invalid_request",
                     const std::vector<std::string>& secrets = {}) {
  return str(field(checkError(r, 400, code, secrets), "field"));
}

std::string codeBody(const std::string& code) {
  Json j = Json::object();
  j["code"] = code;
  return j.dump();
}

std::string ticketBody(const std::string& instanceId, const std::string& after) {
  Json j = Json::object();
  j["instanceId"] = instanceId;
  j["afterEventId"] = after;
  return j.dump();
}

// POST /channels body for a loopback TCP server on a system-assigned port.
std::string channelBody(const std::string& rev, const char* extraKey = nullptr) {
  Json settings = Json::object();
  settings["localAddress"] = "127.0.0.1";
  settings["localPort"] = 0;
  Json j = Json::object();
  j["displayName"] = "api test";
  j["type"] = "tcpServer";
  j["settings"] = std::move(settings);
  j["expectedRevision"] = rev;
  if (extraKey) j[extraKey] = 1;
  return j.dump();
}

struct HttpLinesProbe {
  std::atomic<int> calls{0};
  std::atomic<bool> dtr{true}, rts{true}, throwDtr{false};
  std::atomic<int> rtsFailure{0};  // 1: io_error, 2: device_lost
};

// A serial HAL substitute: every HTTP open/line operation below stays in memory.
class HttpLinesTransport final : public hal::Transport {
 public:
  HttpLinesTransport(std::shared_ptr<HttpLinesProbe> probe, bool hardware)
      : probe_(std::move(probe)), hardware_(hardware) {}
  std::optional<hal::Error> open(const std::atomic<bool>& cancel, hal::Endpoint& ep) override {
    if (cancel) return hal::Error{"cancelled", "测试打开已取消"};
    ep = hal::Endpoint{};
    probe_->dtr = true;
    probe_->rts = !hardware_;
    return std::nullopt;
  }
  void start(hal::Sink*) override {}
  hal::WriteResult write(uint64_t, const uint8_t*, size_t len) override {
    hal::WriteResult result;
    result.bytesWritten = len;
    return result;
  }
  std::optional<hal::Error> setModemLines(std::optional<bool> dtr, std::optional<bool> rts) override {
    if (rts.has_value() && hardware_)
      return hal::Error{"unsupported_settings", "硬件流控不允许手动 RTS"};
    ++probe_->calls;
    if (dtr.has_value()) {
      probe_->dtr = *dtr;
      if (probe_->throwDtr) throw std::runtime_error("DTR changed before failure");
    }
    if (rts.has_value()) {
      probe_->rts = *rts;
      if (probe_->rtsFailure == 1) return hal::Error{"io_error", "测试 RTS 控制失败，结果未知"};
      if (probe_->rtsFailure == 2) return hal::Error{"device_lost", "测试串口已断开"};
    }
    return std::nullopt;
  }
  void requestStop() override {}
  bool shutdown(int) override { return true; }

 private:
  std::shared_ptr<HttpLinesProbe> probe_;
  bool hardware_;
};

struct Setup {
  events::Limits eventLimits;
  auth::Limits authLimits;
  engine::TransportFactory transportFactory;  // default: real network HAL; line tests inject a mock
  int heartbeatMs = 200;
  std::wstring root = webRoot();
  std::shared_ptr<update::UpdateChecker> updateChecker;
};

// Engine (real transports, no path picker), session manager and server on 127.0.0.1.
class Server {
 public:
  explicit Server(Setup s = Setup()) : root(s.root) {
    engine::Options o;
    o.eventLimits = s.eventLimits;
    o.transportFactory = s.transportFactory;
    eng = std::make_unique<engine::Engine>(o);
    sess = std::make_unique<auth::SessionManager>(s.authLimits);
    edt::server::ServerOptions so;
    so.webRoot = s.root;
    so.heartbeatMs = s.heartbeatMs;
    so.updateChecker = s.updateChecker;
    api = std::make_unique<edt::server::ApiServer>(*eng, *sess, so);
    std::string error;
    port = api->start(&error);
    CHECK(port > 0);
    host = "127.0.0.1:" + std::to_string(port);
    origin = "http://" + host;
  }
  ~Server() {
    eng->shutdown();
    api->stop(1000);
  }
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  Resp request(const char* method, const std::string& target,
               const std::string& body = {}, bool authenticated = true,
               bool includeOrigin = true, const std::vector<std::string>& extras = {}) {
    std::vector<std::string> lines{"Host: " + host};
    if (includeOrigin) lines.push_back("Origin: " + origin);
    if (authenticated && !token.empty()) lines.push_back("Authorization: Bearer " + token);
    if (!body.empty()) lines.push_back("Content-Type: application/json");
    lines.insert(lines.end(), extras.begin(), extras.end());
    return raw(method, target, lines, body);
  }

  Resp raw(const char* method, const std::string& target,
           const std::vector<std::string>& lines, const std::string& body = {}) {
    Conn c(port);
    CHECK(c.ok());
    CHECK(c.write(requestText(method, target, lines, body)));
    Resp r;
    CHECK(c.read(r, std::strcmp(method, "HEAD") == 0));
    return r;
  }

  void login() {
    const std::string code = sess->issueLaunchCode();
    const Resp r = request("POST", "/api/v1/session/exchange", codeBody(code), false);
    CHECK_EQ(r.status, 200);
    const Json j = parseJson(r.body);
    CHECK(j.is_object());
    token = str(field(j, "token"));
    CHECK(token != kNull && token.size() == 43 && isBase64Url(token));
    CHECK(isHex32(str(field(j, "instanceId"))));
    CHECK(allDigits(str(field(j, "expiresAtUs"))));
    checkSecurityHeaders(r);
  }

  Json snapshot() {
    const Resp r = request("GET", "/api/v1/snapshot");
    CHECK_EQ(r.status, 200);
    checkSecurityHeaders(r);
    const Json j = parseJson(r.body);
    CHECK(j.is_object());
    return j;
  }

  std::string ticket(const std::string& after) {
    const Resp r = request("POST", "/api/v1/events-ticket", ticketBody(eng->instanceId(), after));
    CHECK_EQ(r.status, 200);
    const Json j = parseJson(r.body);
    const std::string t = str(field(j, "ticket"));
    CHECK(t.size() == 43 && isBase64Url(t));
    CHECK(allDigits(str(field(j, "expiresAtUs"))));
    return t;
  }

  Json waitOperation(const Resp& initial) {
    CHECK(initial.status == 200 || initial.status == 202);
    Json op = field(parseJson(initial.body), "operation");
    CHECK(op.is_object());
    const std::string id = str(field(op, "id"));
    const int64_t deadline = nowMs() + 5000;
    while (str(field(op, "state")) == "queued" || str(field(op, "state")) == "running") {
      CHECK(nowMs() < deadline);
      sleepMs(10);
      const Resp r = request("GET", "/api/v1/operations/" + id);
      CHECK_EQ(r.status, 200);
      op = field(parseJson(r.body), "operation");
    }
    return op;
  }

  int port = 0;
  std::wstring root;
  std::string host, origin, token;
  std::unique_ptr<engine::Engine> eng;
  std::unique_ptr<auth::SessionManager> sess;
  std::unique_ptr<edt::server::ApiServer> api;
};

}  // namespace

EDT_TEST(http_exchange_is_single_use_and_authenticates_snapshot) {
  Server s;
  const std::string code = s.sess->issueLaunchCode();
  const Resp r = s.request("POST", "/api/v1/session/exchange", codeBody(code), false);
  CHECK_EQ(r.status, 200);
  const Json j = parseJson(r.body);
  s.token = str(field(j, "token"));
  CHECK(s.token.size() == 43 && isBase64Url(s.token));
  CHECK(isHex32(str(field(j, "instanceId"))));
  CHECK(toI64(str(field(j, "expiresAtUs"))) - clock::wallUs() > 7LL * 3600 * 1000000);
  checkError(s.request("POST", "/api/v1/session/exchange", codeBody(code), false),
             401, "invalid_code", {code, s.token});
  checkError(s.request("GET", "/api/v1/snapshot", {}, false), 401, "unauthorized", {s.token});
  checkError(s.raw("GET", "/api/v1/snapshot", {"Host: " + s.host, "Authorization: Bearer bad"}),
             401, "unauthorized");
  const Json snap = s.snapshot();
  CHECK(str(field(snap, "instanceId")) == s.eng->instanceId());
  CHECK_EQ(str(field(snap, "eventId")), std::string("0"));
  CHECK_EQ(str(field(snap, "projectRevision")), std::string("1"));
  CHECK_EQ(str(field(snap, "projectGeneration")), std::string("0"));
  CHECK(field(snap, "savedRevision").is_null());
  CHECK(field(snap, "dirty") == false);
  CHECK(field(snap, "channels").is_array() && field(snap, "channels").empty());
  CHECK(field(snap, "operations").is_array() && field(snap, "operations").empty());
  CHECK_EQ(field(field(snap, "limits"), "maxSendBytes"), Json(kMiB));
  CHECK_EQ(field(field(snap, "limits"), "maxChannels"), Json(32));
  CHECK(field(field(snap, "capabilities"), "autoReconnect") == false);
  CHECK(!contains(snap.dump(), s.token) && !contains(snap.dump(), code));
}

EDT_TEST(http_host_and_origin_are_checked_on_pages_errors_and_api) {
  Server s;
  s.login();
  const std::string code = s.sess->issueLaunchCode();
  checkError(s.raw("GET", "/", {"Host: localhost:" + std::to_string(s.port)}),
             403, "forbidden_host");
  checkError(s.raw("GET", "/missing", {"Host: localhost:" + std::to_string(s.port)}),
             403, "forbidden_host");
  checkError(s.raw("GET", "/", {"Host: " + s.host, "Host: " + s.host}),
             403, "forbidden_host");
  checkError(s.raw("GET", "/", {"Host: " + s.host, "Origin: https://example.test"}),
             403, "forbidden_origin");
  checkError(s.raw("POST", "/api/v1/session/exchange", {"Host: " + s.host,
              "Content-Type: application/json"}, codeBody(code)), 403, "forbidden_origin", {code});
  checkError(s.raw("POST", "/api/v1/session/exchange", {"Host: " + s.host,
              "Origin: " + s.origin, "Origin: " + s.origin,
              "Content-Type: application/json"}, codeBody(code)), 403, "forbidden_origin", {code});
  const Resp page = s.request("GET", "/", {}, false, false);
  CHECK_EQ(page.status, 200);
  checkSecurityHeaders(page);
}

EDT_TEST(http_static_manifest_is_served_offline_with_exact_types) {
  Server s;
  for (const char* const* f = web::kStaticFiles; *f; ++f) {
    const Resp r = s.request("GET", "/" + std::string(*f), {}, false, false);
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.header("content-type"), expectedType(*f));
    CHECK_EQ(r.body, readDisk(s.root, *f));
    checkSecurityHeaders(r);
  }
  const Resp page = s.request("GET", "/", {}, false, false);
  CHECK_EQ(page.body, readDisk(s.root, "index.html"));
  const Resp head = s.request("HEAD", "/index.html", {}, false, false);
  CHECK_EQ(head.status, 200);
  CHECK(head.body.empty());
  CHECK_EQ(head.header("content-type"), std::string("text/html; charset=utf-8"));
  checkSecurityHeaders(head);
  for (const char* path : {"/docs/API.md", "/../CMakeLists.txt", "/%2e%2e/CMakeLists.txt",
                          "/index.html/", "/nested/app.js", "/README.md"})
    checkError(s.request("GET", path, {}, false, false), 404, "not_found");
}

EDT_TEST(http_json_objects_utf8_depth_duplicate_fields_and_content_type) {
  Server s;
  s.login();
  for (const std::string& body : {std::string("[1]"), std::string("null"), std::string("{"),
                                  std::string("{\"expectedRevision\":\"1\",\"expectedRevision\":\"1\"}"),
                                  std::string("{\"expectedRevision\":\"1\",\"projectName\":\"\xFF\"}"),
                                  std::string("{\"expectedRevision\":\"1\",\"uiState\":") +
                                      std::string(70, '[') + "0" + std::string(70, ']') + "}"})
    checkError(s.request("PUT", "/api/v1/projects/settings", body), 400, "invalid_request");
  checkError(s.raw("POST", "/api/v1/session/exchange", {"Host: " + s.host,
              "Origin: " + s.origin, "Content-Type: text/plain"}, "{}"), 400, "invalid_request");
  checkError(s.raw("POST", "/api/v1/session/exchange", {"Host: " + s.host,
              "Origin: " + s.origin, "Content-Type: application/json; charset=gbk"}, "{}"),
             400, "invalid_request");
  checkError(s.request("POST", "/api/v1/channels"), 400, "invalid_request");
  CHECK_EQ(badField(s.request("POST", "/api/v1/channels", channelBody("1", "unexpected"))),
           std::string("unexpected"));
  CHECK_EQ(badField(s.request("POST", "/api/v1/session/exchange", "{\"code\":7}", false)),
           std::string("code"));
  checkError(s.request("GET", "/api/v1/snapshot", "{}"), 400, "invalid_request");
  const Json before = s.snapshot();
  CHECK_EQ(str(field(before, "projectRevision")), std::string("1"));
  CHECK(field(before, "channels").empty());
}

EDT_TEST(http_body_limit_and_unknown_query_parameters) {
  Server s;
  s.login();
  // The body includes JSON overhead: maxJsonBodyBytes limits encoded bytes.
  std::string body = "{\"expectedRevision\":\"1\",\"projectName\":\"" + std::string(kMiB, 'x') + "\"}";
  httplib::Client client("127.0.0.1", s.port);
  client.set_connection_timeout(2);
  client.set_read_timeout(3);
  client.set_write_timeout(3);
  const Resp huge = fromClient(client.Put("/api/v1/projects/settings",
      {{"Origin", s.origin}, {"Authorization", "Bearer " + s.token}}, body, "application/json"));
  checkError(huge, 413, "payload_too_large", {s.token});
  checkError(s.request("GET", "/api/v1/snapshot?unknown=1"), 400, "invalid_request");
  checkError(s.request("GET", "/api/v1/events?ticket=one&ticket=two", {}, false),
             400, "invalid_request");
  checkError(s.request("GET", "/api/v1/events?token=secret", {}, false), 400, "invalid_request", {"secret"});
  const Resp apiHead = s.request("HEAD", "/api/v1/snapshot");
  CHECK_EQ(apiHead.status, 404);
  CHECK(apiHead.body.empty());  // HEAD never carries even an error response body
  checkSecurityHeaders(apiHead);
  checkError(s.request("GET", "/api/v1/snapshot/"), 404, "not_found");
}

EDT_TEST(http_channel_revision_lifecycle_and_listener_peer_requirement) {
  Server s;
  s.login();
  const Resp created = s.request("POST", "/api/v1/channels", channelBody("1"));
  CHECK_EQ(created.status, 201);
  Json j = parseJson(created.body);
  const std::string id = str(field(field(j, "channel"), "id"));
  CHECK(id.compare(0, 3, "ch-") == 0 && id.size() == 11);
  CHECK_EQ(str(field(j, "projectRevision")), std::string("2"));
  checkError(s.request("POST", "/api/v1/channels", channelBody("1")), 409, "revision_conflict");
  CHECK_EQ(Json(field(s.snapshot(), "channels").at(0).at("state")), Json("stopped"));
  const Json opened = s.waitOperation(s.request("POST", "/api/v1/channels/" + id + "/open"));
  CHECK_EQ(field(opened, "state"), Json("succeeded"));
  CHECK_EQ(field(opened, "kind"), Json("open"));
  CHECK(field(opened, "bytesWritten").is_null());
  CHECK(field(field(field(opened, "result"), "endpoint"), "localPort").get<int>() > 0);
  const Json snap = s.snapshot();
  CHECK_EQ(field(snap, "channels").at(0).at("state"), Json("running"));
  CHECK(field(snap, "channels").at(0).at("peers").empty());
  CHECK_EQ(str(field(snap, "projectRevision")), std::string("2"));
  checkError(s.request("POST", "/api/v1/channels/" + id + "/send", "{\"encoding\":\"hex\",\"data\":\"00 FF\"}"),
             400, "invalid_field");
  checkError(s.request("POST", "/api/v1/channels/" + id + "/send", "{\"encoding\":\"hex\",\"data\":\"0\",\"peerId\":\"p-9\"}"),
             400, "invalid_data");
  checkError(s.request("POST", "/api/v1/channels/" + id + "/send", "{\"encoding\":\"hex\",\"data\":\"00\",\"peerId\":\"p-9\"}"),
             409, "peer_not_connected");
  checkError(s.request("PUT", "/api/v1/channels/" + id, channelBody("2")), 409, "invalid_state");
  checkError(s.request("DELETE", "/api/v1/channels/" + id + "?expectedRevision=2"), 409, "invalid_state");
  const Json closed = s.waitOperation(s.request("POST", "/api/v1/channels/" + id + "/close", "{}"));
  CHECK_EQ(field(closed, "state"), Json("succeeded"));
  CHECK(field(field(closed, "result"), "alreadyStopped") == false);
  const Json repeated = s.waitOperation(s.request("POST", "/api/v1/channels/" + id + "/close"));
  CHECK(field(field(repeated, "result"), "alreadyStopped") == true);
  checkError(s.request("POST", "/api/v1/channels/" + id + "/send", "{\"encoding\":\"hex\",\"data\":\"0\"}"),
             409, "invalid_state");
  CHECK_EQ(s.request("PUT", "/api/v1/channels/" + id, channelBody("2")).status, 200);
  CHECK_EQ(s.request("DELETE", "/api/v1/channels/" + id + "?expectedRevision=3").status, 200);
  const Json last = s.snapshot();
  CHECK(field(last, "channels").empty());
  CHECK_EQ(str(field(last, "projectRevision")), std::string("4"));
  checkError(s.request("GET", "/api/v1/operations/op-does-not-exist"), 404, "not_found");
}

EDT_TEST(http_serial_enumeration_is_read_only_and_channel_quota_is_explicit) {
  Server s;
  s.login();
  const Resp ports = s.request("GET", "/api/v1/serial-ports");
  CHECK_EQ(ports.status, 200);
  CHECK(field(parseJson(ports.body), "ports").is_array());
  for (int i = 0; i < 32; ++i)
    CHECK_EQ(s.request("POST", "/api/v1/channels", channelBody(std::to_string(i + 1))).status, 201);
  checkError(s.request("POST", "/api/v1/channels", channelBody("33")), 429, "quota_exceeded");
  CHECK_EQ(field(s.snapshot(), "channels").size(), size_t{32});
}

EDT_TEST(http_tcp_server_exchanges_exact_binary_bytes_with_selected_independent_peer) {
  Server s;
  s.login();
  const Resp created = s.request("POST", "/api/v1/channels", channelBody("1"));
  CHECK_EQ(created.status, 201);
  const std::string id = str(field(field(parseJson(created.body), "channel"), "id"));
  const Json opened = s.waitOperation(s.request("POST", "/api/v1/channels/" + id + "/open"));
  CHECK_EQ(field(opened, "state"), Json("succeeded"));
  const int port = field(field(field(opened, "result"), "endpoint"), "localPort").get<int>();
  const auto waitPeers = [&](size_t count) {
    const int64_t deadline = nowMs() + 2000;
    Json peers;
    do {
      peers = field(s.snapshot(), "channels").at(0).at("peers");
      if (peers.size() == count) return peers;
      sleepMs(10);
    } while (nowMs() < deadline);
    FAIL("independent TCP peer was not reported");
  };
  Conn first(port);
  CHECK(first.ok());
  const std::string firstPeer = str(field(waitPeers(1).at(0), "peerId"));
  Conn second(port);
  CHECK(second.ok());
  const Json peers = waitPeers(2);
  const std::string secondPeer = str(field(peers.at(1), "peerId"));
  CHECK(firstPeer != secondPeer);
  const Json before = s.snapshot();
  const std::string t = s.ticket(str(field(before, "eventId")));
  Stream stream(s.port, "Host: " + s.host, t);
  CHECK(stream.open() && stream.waitFor(kReady, 2000) != kNpos);
  const char known[] = {'\0', static_cast<char>(0xFF), 'A', '\r', '\n'};
  const std::string payload(known, sizeof known);
  CHECK(first.write(payload));
  const int64_t deadline = nowMs() + 2000;
  Json snap;
  do {
    snap = s.snapshot();
    if (snap.at("channels").at(0).at("counters").at("rxBytes") == "5") break;
    sleepMs(10);
  } while (nowMs() < deadline);
  CHECK_EQ(snap.at("channels").at(0).at("counters").at("rxBytes"), Json("5"));
  const Json tx = s.waitOperation(s.request("POST", "/api/v1/channels/" + id + "/send",
      Json{{"encoding", "base64"}, {"data", "AP9BDQo="}, {"peerId", secondPeer}}.dump()));
  CHECK_EQ(field(tx, "state"), Json("succeeded"));
  CHECK_EQ(field(tx, "bytesWritten"), Json(5));
  CHECK_EQ(field(field(tx, "result"), "peerId"), Json(secondPeer));
  CHECK(second.more(nowMs() + 2000));
  while (second.buf.size() < payload.size()) CHECK(second.more(nowMs() + 2000));
  CHECK_EQ(second.buf, payload);  // independent socket confirms the actual bytes
  CHECK(!first.more(nowMs() + 150));  // no implicit broadcast to the other peer
  const Json after = s.snapshot();
  CHECK_EQ(after.at("channels").at(0).at("counters").at("txBytes"), Json("5"));
  CHECK(stream.waitFor(eventLine(static_cast<uint64_t>(toI64(str(field(after, "eventId"))))), 2000) != kNpos);
  std::string rxBytes, txBytes;
  const uint64_t start = static_cast<uint64_t>(toI64(str(field(before, "eventId")))) + 1;
  const uint64_t end = static_cast<uint64_t>(toI64(str(field(after, "eventId"))));
  for (uint64_t seq = start; seq <= end; ++seq) {
    const Json event = eventData(stream.text, seq);
    if (field(event, "type") != "data") continue;
    const auto decoded = bytes::parseBase64(str(field(event, "data")));
    CHECK(decoded.has_value());
    CHECK_EQ(field(event, "byteCount"), Json(decoded->size()));
    const std::string raw(decoded->begin(), decoded->end());
    if (field(event, "direction") == "rx") {
      rxBytes += raw;
      CHECK_EQ(field(event, "peerId"), Json(firstPeer));
    } else {
      txBytes += raw;
      CHECK_EQ(field(event, "peerId"), Json(secondPeer));
      CHECK_EQ(field(event, "operationId"), field(tx, "id"));
    }
  }
  CHECK_EQ(rxBytes, payload);
  CHECK_EQ(txBytes, payload);
  CHECK(field(s.waitOperation(s.request("POST", "/api/v1/channels/" + id + "/close")), "state") == "succeeded");
}

EDT_TEST(http_modbus_preview_and_unsupported_transport_are_truthful) {
  Server s;
  s.login();
  CHECK_EQ(s.request("POST", "/api/v1/channels", channelBody("1")).status, 201);
  const std::string serverId = str(field(s.snapshot(), "channels").at(0).at("id"));
  const std::string request = "{\"unitId\":1,\"functionCode\":3,\"address\":0,\"quantity\":2,\"preview\":true}";
  checkError(s.request("POST", "/api/v1/channels/" + serverId + "/modbus/requests", request),
             501, "unsupported");
  const std::string serial = "{\"displayName\":\"offline preview\",\"type\":\"serial\",\"settings\":{"
      "\"portName\":\"COM9999\",\"baudRate\":19200,\"dataBits\":8,\"parity\":\"even\","
      "\"stopBits\":1,\"flowControl\":\"none\"},\"expectedRevision\":\"2\"}";
  const Resp r = s.request("POST", "/api/v1/channels", serial);
  CHECK_EQ(r.status, 201);
  const std::string id = str(field(field(parseJson(r.body), "channel"), "id"));
  const Resp preview = s.request("POST", "/api/v1/channels/" + id + "/modbus/requests", request);
  CHECK_EQ(preview.status, 200);
  CHECK_EQ(Json(field(field(parseJson(preview.body), "preview"), "adu")), Json("01 03 00 00 00 02 C4 0B"));
  CHECK(field(s.snapshot(), "operations").empty());
  CHECK_EQ(Json(field(s.snapshot(), "channels").at(1).at("state")), Json("stopped"));
}

EDT_TEST(http_sse_replays_then_ready_and_follows_live_without_numbering_controls) {
  Server s;
  s.login();
  for (int i = 0; i < 3; ++i) s.eng->hub().publish("probe", Json{{"value", i}}, clock::wallUs());
  const std::string t = s.ticket("1");
  Stream stream(s.port, "Host: " + s.host, t);
  CHECK(stream.open());
  CHECK_EQ(stream.head.header("content-type"), std::string("text/event-stream"));
  checkSecurityHeaders(stream.head);
  CHECK(stream.waitFor(kReady, 2000) != kNpos);
  CHECK(stream.text.compare(0, 6, ": ok\n\n") == 0);
  CHECK(stream.text.find(eventLine(1)) == kNpos);
  CHECK(stream.text.find(eventLine(2)) < stream.text.find(eventLine(3)));
  CHECK(stream.text.find(eventLine(3)) < stream.text.find(kReady));
  CHECK_EQ(Json(field(controlData(stream.text, "ready"), "eventId")), Json("3"));
  CHECK_EQ(Json(field(eventData(stream.text, 2), "eventId")), Json("2"));
  CHECK_EQ(Json(field(eventData(stream.text, 2), "value")), Json(1));
  s.eng->hub().publish("probe", Json{{"value", "live\ntext"}}, clock::wallUs());
  CHECK(stream.waitFor(eventLine(4), 2000) != kNpos);
  CHECK_EQ(Json(field(eventData(stream.text, 4), "value")), Json("live\ntext"));
  CHECK(stream.waitFor("event: heartbeat\n", 1500) != kNpos);
  CHECK(allDigits(str(field(controlData(stream.text, "heartbeat"), "serverTimeUs"))));
  CHECK(!contains(stream.text, s.token) && !contains(stream.text, t));
  Stream reuse(s.port, "Host: " + s.host, t);
  checkError(reuse.head, 401, "invalid_ticket", {t, s.token});
  stream.close();
  const int64_t deadline = nowMs() + 2500;
  while (s.eng->hub().streamCount() > 0 && nowMs() < deadline) sleepMs(20);
  CHECK_EQ(s.eng->hub().streamCount(), size_t{0});
}

EDT_TEST(http_sse_signing_rejects_changed_evicted_and_future_cursors) {
  Setup setup;
  setup.eventLimits.historyEvents = 2;
  Server s(setup);
  s.login();
  for (int i = 0; i < 4; ++i) s.eng->hub().publish("probe", Json::object(), clock::wallUs());
  const auto sign = [&](const std::string& instance, const std::string& after) {
    return s.request("POST", "/api/v1/events-ticket", ticketBody(instance, after));
  };
  CHECK_EQ(Json(field(checkError(sign("other-instance", "4"), 409, "resync_required"), "reason")),
           Json("instance_changed"));
  CHECK_EQ(Json(field(checkError(sign(s.eng->instanceId(), "0"), 409, "resync_required"), "reason")),
           Json("history_evicted"));
  CHECK_EQ(Json(field(checkError(sign(s.eng->instanceId(), "5"), 409, "resync_required"), "reason")),
           Json("invalid_cursor"));
  for (const char* cursor : {"01", "-1", "1.0", "18446744073709551616"})
    checkError(sign(s.eng->instanceId(), cursor), 400, "invalid_field");
  const std::string t = s.ticket("2");
  s.eng->hub().publish("probe", Json::object(), clock::wallUs());
  Stream stream(s.port, "Host: " + s.host, t);
  CHECK(stream.open());
  CHECK(stream.waitFor("event: resync_required\n", 2000) != kNpos);
  CHECK_EQ(Json(field(controlData(stream.text, "resync_required"), "reason")), Json("history_evicted"));
  CHECK(stream.waitEnd(2000));
  CHECK(!contains(stream.text, kReady));
}

EDT_TEST(http_sse_quotas_do_not_block_commands_and_release_after_close) {
  Setup setup;
  setup.eventLimits.maxStreams = 2;
  Server s(setup);
  s.login();
  const std::string t1 = s.ticket("0"), t2 = s.ticket("0");
  Stream first(s.port, "Host: " + s.host, t1);
  Stream second(s.port, "Host: " + s.host, t2);
  CHECK(first.open() && second.open());
  CHECK(first.waitFor(kReady, 2000) != kNpos);
  CHECK(second.waitFor(kReady, 2000) != kNpos);
  checkError(s.request("POST", "/api/v1/events-ticket", ticketBody(s.eng->instanceId(), "0")),
             429, "quota_exceeded");
  CHECK_EQ(s.request("POST", "/api/v1/channels", channelBody("1")).status, 201);
  CHECK(first.waitFor(eventLine(1), 2000) != kNpos);
  CHECK(second.waitFor(eventLine(1), 2000) != kNpos);
  first.close();
  const int64_t deadline = nowMs() + 2500;
  while (s.eng->hub().streamCount() == 2 && nowMs() < deadline) sleepMs(20);
  CHECK_EQ(s.eng->hub().streamCount(), size_t{1});
  const std::string t3 = s.ticket("1");
  Stream third(s.port, "Host: " + s.host, t3);
  CHECK(third.open() && third.waitFor(kReady, 2000) != kNpos);
  second.close();
  third.close();
}

EDT_TEST(http_sse_live_lag_disconnects_only_that_stream_and_keeps_api_responsive) {
  Server s;
  s.login();
  const std::string t = s.ticket("0");
  Stream lagging(s.port, "Host: " + s.host, t);
  CHECK(lagging.open() && lagging.waitFor(kReady, 2000) != kNpos);
  // One shared-history entry larger than the allowed live lag makes the condition
  // deterministic, independent of how much the local socket receive buffer accepts.
  s.eng->hub().publish("probe", Json{{"text", std::string(3 * kMiB, 'x')}}, clock::wallUs());
  const int64_t before = nowMs();
  const Json snap = s.snapshot();
  CHECK(nowMs() - before < 1000);
  CHECK_EQ(str(field(snap, "eventId")), std::string("1"));
  const std::string fresh = s.ticket("1");
  Stream following(s.port, "Host: " + s.host, fresh);
  CHECK(following.open() && following.waitFor(kReady, 2000) != kNpos);
  CHECK(lagging.waitFor("event: resync_required\n", 2000) != kNpos);
  CHECK_EQ(Json(field(controlData(lagging.text, "resync_required"), "reason")), Json("client_too_slow"));
  CHECK(lagging.waitEnd(1000));
  s.eng->hub().publish("probe", Json{{"value", "still following"}}, clock::wallUs());
  CHECK(following.waitFor(eventLine(2), 2000) != kNpos);
  CHECK_EQ(Json(field(eventData(following.text, 2), "value")), Json("still following"));
  following.close();
}

EDT_TEST(http_expired_sessions_close_streams_and_refuse_further_operations) {
  Setup setup;
  setup.authLimits.sessionTtlUs = 400000;
  Server s(setup);
  s.login();
  const std::string t = s.ticket("0");
  Stream stream(s.port, "Host: " + s.host, t);
  CHECK(stream.open());
  CHECK(stream.waitFor(kReady, 2000) != kNpos);
  CHECK(stream.waitFor("event: session_expired\n", 2500) != kNpos);
  CHECK(stream.waitEnd(1000));
  checkError(s.request("POST", "/api/v1/channels", channelBody("1")),
             401, "session_expired", {s.token, t});
  CHECK(field(s.eng->snapshot(0), "channels").empty());
}

EDT_TEST(http_sse_tickets_expire_and_shutdown_delivers_control_event) {
  Setup setup;
  setup.authLimits.ticketTtlUs = 100000;
  Server s(setup);
  s.login();
  const std::string old = s.ticket("0");
  sleepMs(150);
  Stream expired(s.port, "Host: " + s.host, old);
  checkError(expired.head, 401, "invalid_ticket", {old, s.token});
  const std::string t = s.ticket("0");
  Stream stream(s.port, "Host: " + s.host, t);
  CHECK(stream.open() && stream.waitFor(kReady, 2000) != kNpos);
  s.eng->shutdown();
  CHECK(stream.waitFor("event: shutdown\n", 2000) != kNpos);
  CHECK(stream.waitEnd(1000));
  checkError(s.request("POST", "/api/v1/channels", channelBody("1")), 409, "shutting_down");
}

EDT_TEST(http_modem_lines_validation_and_v070_capabilities) {
  Server s;
  s.login();
  const Json snap0 = s.snapshot();
  CHECK(field(field(snap0, "capabilities"), "loopSend") == true);
  CHECK(field(field(snap0, "capabilities"), "waveform") == true);

  // Create TCP server channel (non-serial) and serial channel (stopped).
  CHECK_EQ(s.request("POST", "/api/v1/channels", channelBody("1")).status, 201);
  const std::string tcpId = str(field(s.snapshot(), "channels").at(0).at("id"));
  const std::string serialReq = R"({"displayName":"serial lines","type":"serial","settings":{"portName":"COM9999","baudRate":115200,"dataBits":8,"parity":"none","stopBits":1,"flowControl":"none"},"expectedRevision":"2"})";
  CHECK_EQ(s.request("POST", "/api/v1/channels", serialReq).status, 201);
  const std::string serId = str(field(s.snapshot(), "channels").at(1).at("id"));

  // Auth, Origin, unknown fields, empty body, wrong types, non-serial 501, stopped 409.
  checkError(s.request("POST", "/api/v1/channels/" + serId + "/lines", R"({"dtr":true})", false),
             401, "unauthorized", {s.token});
  checkError(s.request("POST", "/api/v1/channels/ch-missing/lines", R"({"dtr":true})"),
             404, "not_found");
  checkError(s.request("POST", "/api/v1/channels/" + serId + "/lines", R"({})"),
             400, "invalid_request");
  checkError(s.request("POST", "/api/v1/channels/" + serId + "/lines", R"({"dtr":1})"),
             400, "invalid_request");
  checkError(s.request("POST", "/api/v1/channels/" + serId + "/lines", R"({"dtr":true,"extra":false})"),
             400, "invalid_request");
  checkError(s.request("POST", "/api/v1/channels/" + tcpId + "/lines", R"({"dtr":false})"),
             501, "unsupported");
  checkError(s.request("POST", "/api/v1/channels/" + serId + "/lines", R"({"dtr":false})"),
             409, "invalid_state");
  const std::string linesPath = "/api/v1/channels/" + serId + "/lines";
  checkError(s.request("POST", linesPath, R"({"dtr":true})", true, false),
             403, "forbidden_origin");
  checkError(s.raw("POST", linesPath, {"Host: localhost:" + std::to_string(s.port),
      "Origin: " + s.origin, "Authorization: Bearer " + s.token, "Content-Type: application/json"},
      R"({"dtr":true})"), 403, "forbidden_host");
  checkError(s.raw("POST", linesPath, {"Host: " + s.host, "Origin: https://example.test",
      "Authorization: Bearer " + s.token, "Content-Type: application/json"}, R"({"dtr":true})"),
      403, "forbidden_origin");
  for (const char* body : {"[]", R"({"dtr":null})", R"({"rts":null})", R"({"rts":"false"})",
                           R"({"rts":0})", R"({"dtr":false,"rts":1})"})
    checkError(s.request("POST", linesPath, body), 400, "invalid_request");

  // PUT /api/v1/projects/settings accepts multiSend and emits project.updated.
  const Resp msOk = s.request("PUT", "/api/v1/projects/settings",
      R"({"expectedRevision":"3","multiSend":{"hexMode":true,"appendNewline":false,"appendChecksum":true,"numpadShortcut":true,"periodMs":500,"activePage":0,"pages":[[{"enabled":true,"name":"指令0","data":"AA 55 C9 01 01"}]]}})");
  CHECK_EQ(msOk.status, 200);
  const Json snapAfter = s.snapshot();
  CHECK_EQ(str(field(snapAfter, "projectRevision")), std::string("4"));
  CHECK_EQ(str(field(snapAfter, "projectGeneration")), std::string("0"));
  CHECK_EQ(snapAfter.at("project").at("multiSend").at("periodMs"), Json(500));
  CHECK_EQ(snapAfter.at("project").at("multiSend").at("pages").at(0).at(0).at("name"), Json("指令0"));
}

EDT_TEST(http_modem_lines_mock_success_partial_unknown_failure_and_hardware_combined_gate) {
  auto probe = std::make_shared<HttpLinesProbe>();
  Setup setup;
  setup.transportFactory = [probe](const project::Channel& ch, std::atomic<uint64_t>*) {
    const auto& serial = std::get<project::SerialSettings>(ch.settings);
    return std::make_unique<HttpLinesTransport>(probe, serial.flowControl == project::FlowControl::Hardware);
  };
  Server s(setup);
  s.login();
  const auto addSerial = [&](const char* flow) {
    const Json request{{"displayName", "HTTP serial mock"}, {"type", "serial"},
        {"settings", {{"portName", "COM1"}, {"baudRate", 115200}, {"dataBits", 8},
                      {"parity", "none"}, {"stopBits", 1}, {"flowControl", flow}}},
        {"expectedRevision", s.snapshot().at("projectRevision")}};
    const Resp created = s.request("POST", "/api/v1/channels", request.dump());
    CHECK_EQ(created.status, 201);
    return parseJson(created.body).at("channel").at("id").get<std::string>();
  };
  const std::string id = addSerial("none");
  const std::string path = "/api/v1/channels/" + id;
  CHECK_EQ(s.waitOperation(s.request("POST", path + "/open")).at("state"), Json("succeeded"));
  Stream stream(s.port, "Host: " + s.host, s.ticket(s.snapshot().at("eventId").get<std::string>()));
  CHECK(stream.open() && stream.waitFor(kReady, 2000) != kNpos);
  const Json both = s.waitOperation(s.request("POST", path + "/lines", R"({"dtr":false,"rts":false})"));
  CHECK_EQ(both.at("kind"), Json("serialLines"));
  CHECK_EQ(both.at("state"), Json("succeeded"));
  CHECK(both.at("bytesWritten").is_null());
  CHECK_EQ(both.at("result").at("modemLines"),
           (Json{{"dtr", false}, {"rts", false}, {"rtsControllable", true}}));
  CHECK_EQ(s.snapshot().at("channels").at(0).at("modemLines"), both.at("result").at("modemLines"));
  CHECK_EQ(s.waitOperation(s.request("POST", path + "/lines", R"({"rts":true})")).at("state"), Json("succeeded"));

  probe->rtsFailure = 1;
  const Json partial = s.waitOperation(s.request("POST", path + "/lines", R"({"dtr":true,"rts":false})"));
  CHECK_EQ(partial.at("state"), Json("failed"));
  CHECK_EQ(partial.at("error").at("code"), Json("io_error"));
  CHECK(partial.at("bytesWritten").is_null());
  CHECK(partial.at("result").is_null());
  CHECK_EQ(s.snapshot().at("channels").at(0).at("state"), Json("running"));
  CHECK_EQ(s.snapshot().at("channels").at(0).at("modemLines"),
           (Json{{"dtr", true}, {"rts", nullptr}, {"rtsControllable", true}}));
  CHECK_EQ(probe->dtr.load(), true);
  CHECK_EQ(probe->rts.load(), false);
  CHECK_EQ(probe->calls.load(), 5);  // two combined jobs + one single; no retries
  CHECK(stream.waitFor("\"type\":\"channel.lines\"", 2000) != kNpos);
  CHECK(stream.waitFor("\"rts\":null", 2000) != kNpos);
  probe->rtsFailure = 0;
  CHECK_EQ(s.waitOperation(s.request("POST", path + "/lines", R"({"rts":true})")).at("state"), Json("succeeded"));
  probe->throwDtr = true;
  const Json uncertain = s.waitOperation(s.request("POST", path + "/lines", R"({"dtr":false})"));
  CHECK_EQ(uncertain.at("state"), Json("failed"));
  CHECK_EQ(uncertain.at("error").at("code"), Json("io_error"));
  CHECK(uncertain.at("result").is_null());
  CHECK(uncertain.at("bytesWritten").is_null());
  CHECK_EQ(s.snapshot().at("channels").at(0).at("modemLines"),
           (Json{{"dtr", nullptr}, {"rts", true}, {"rtsControllable", true}}));
  CHECK_EQ(probe->dtr.load(), false);
  probe->throwDtr = false;
  CHECK_EQ(s.waitOperation(s.request("POST", path + "/lines", R"({"dtr":true})")).at("state"), Json("succeeded"));
  probe->rtsFailure = 2;
  const Json lost = s.waitOperation(s.request("POST", path + "/lines", R"({"rts":false})"));
  CHECK_EQ(lost.at("state"), Json("failed"));
  CHECK_EQ(lost.at("error").at("code"), Json("device_lost"));
  CHECK(lost.at("result").is_null());
  CHECK(lost.at("bytesWritten").is_null());
  CHECK_EQ(s.snapshot().at("channels").at(0).at("state"), Json("error"));
  CHECK(s.snapshot().at("channels").at(0).at("modemLines").is_null());
  checkError(s.request("POST", path + "/lines", R"({"dtr":true})"), 409, "invalid_state");
  CHECK_EQ(s.waitOperation(s.request("POST", path + "/close")).at("state"), Json("succeeded"));
  stream.close();

  probe->rtsFailure = 0;
  const std::string hardwareId = addSerial("hardware");
  const std::string hardwarePath = "/api/v1/channels/" + hardwareId;
  CHECK_EQ(s.waitOperation(s.request("POST", hardwarePath + "/open")).at("state"), Json("succeeded"));
  const int before = probe->calls.load();
  const Json blocked = checkError(s.request("POST", hardwarePath + "/lines", R"({"dtr":false,"rts":false})"),
                                  400, "invalid_field");
  CHECK_EQ(blocked.at("field"), Json("rts"));
  CHECK_EQ(probe->calls.load(), before);
  CHECK_EQ(probe->dtr.load(), true);
  CHECK_EQ(s.snapshot().at("channels").at(1).at("modemLines"),
           (Json{{"dtr", true}, {"rts", false}, {"rtsControllable", false}}));
  const Json dtr = s.waitOperation(s.request("POST", hardwarePath + "/lines", R"({"dtr":false})"));
  CHECK_EQ(dtr.at("state"), Json("succeeded"));
  CHECK_EQ(dtr.at("result").at("modemLines"),
           (Json{{"dtr", false}, {"rts", false}, {"rtsControllable", false}}));
  CHECK_EQ(s.waitOperation(s.request("POST", hardwarePath + "/close")).at("state"), Json("succeeded"));
}

EDT_TEST(http_jlink_device_catalog_search_and_validation) {
  Server s;
  s.login();
  checkError(s.request("POST", "/api/v1/jlink-devices/search", R"({"query":"STM32F103C8"})", false),
             401, "unauthorized", {s.token});
  checkError(s.request("POST", "/api/v1/jlink-devices/search", R"({"unknownKey":1})"),
             400, "invalid_request");
  checkError(s.request("POST", "/api/v1/jlink-devices/search", R"({"limit":0})"),
             400, "invalid_request");

  const Resp r = s.request("POST", "/api/v1/jlink-devices/search",
                           R"({"manufacturer":"ST","query":"STM32F103C8","limit":20})");
  CHECK_EQ(r.status, 200);
  checkSecurityHeaders(r);
  const Json j = parseJson(r.body);
  CHECK(j.at("source") == Json("jlink_dll") || j.at("source") == Json("builtin"));
  CHECK(j.at("total").get<int>() >= 20);
  CHECK(j.at("matched").get<int>() >= 1);
  CHECK(j.at("manufacturers").is_array() && !j.at("manufacturers").empty());
  CHECK(j.at("cores").is_array() && !j.at("cores").empty());
  const auto& devices = j.at("devices");
  CHECK(devices.is_array() && !devices.empty());
  CHECK_EQ(devices.at(0).at("name"), Json("STM32F103C8"));
  CHECK_EQ(devices.at(0).at("manufacturer"), Json("ST"));
}

EDT_TEST(http_embedded_static_assets_serve_raw_and_gzip_identically) {
  Setup setup;
  setup.root.clear();  // standalone single-file mode: no external web/ directory
  Server s(setup);
  const std::wstring diskRoot = webRoot();

  for (const char* const* f = web::kStaticFiles; *f; ++f) {
    const std::string expected = readDisk(diskRoot, *f);
    CHECK(!expected.empty());

    // Without Accept-Encoding: gzip -> server inflates on the fly to exact raw bytes
    const Resp rawResp = s.request("GET", "/" + std::string(*f), {}, false, false);
    CHECK_EQ(rawResp.status, 200);
    CHECK_EQ(rawResp.header("content-type"), expectedType(*f));
    CHECK(rawResp.header("content-encoding").empty());
    CHECK_EQ(rawResp.body, expected);
    checkSecurityHeaders(rawResp);

    // With Accept-Encoding: gzip -> zero-copy pre-compressed payload that inflates identically
    const Resp gzResp = s.request("GET", "/" + std::string(*f), {}, false, false,
                                  {"Accept-Encoding: br, gzip, deflate"});
    CHECK_EQ(gzResp.status, 200);
    CHECK_EQ(gzResp.header("content-type"), expectedType(*f));
    CHECK_EQ(gzResp.header("content-encoding"), std::string("gzip"));
    CHECK_EQ(gzResp.header("vary"), std::string("Accept-Encoding"));
    const auto inflated = edt::gzip::decompressToString(
        reinterpret_cast<const uint8_t*>(gzResp.body.data()), gzResp.body.size());
    CHECK(inflated.has_value());
    CHECK_EQ(*inflated, expected);
    checkSecurityHeaders(gzResp);
  }

  // Root "/" serves index.html; gzip;q=0 refuses compression; HEAD works cleanly.
  const Resp rootResp = s.request("GET", "/", {}, false, false);
  CHECK_EQ(rootResp.status, 200);
  CHECK_EQ(rootResp.body, readDisk(diskRoot, "index.html"));

  const Resp qZero = s.request("GET", "/index.html", {}, false, false,
                               {"Accept-Encoding: gzip;q=0"});
  CHECK_EQ(qZero.status, 200);
  CHECK(qZero.header("content-encoding").empty());
  CHECK_EQ(qZero.body, readDisk(diskRoot, "index.html"));

  const Resp headGz = s.request("HEAD", "/index.html", {}, false, false,
                                {"Accept-Encoding: gzip"});
  CHECK_EQ(headGz.status, 200);
  CHECK(headGz.body.empty());
  CHECK_EQ(headGz.header("content-encoding"), std::string("gzip"));
}

EDT_TEST(http_updates_routes_auth_validation_and_workflow) {
  update::Options upOpt;
  upOpt.currentVersion = "0.9.8";
  upOpt.persistPrefs = false;
  upOpt.fetcher = [](const std::string&, const std::atomic<bool>&) {
    update::FetchOutcome out;
    update::ReleaseInfo r;
    r.version = "0.9.9";
    r.tag = "v0.9.9";
    r.name = "LinkScope v0.9.9";
    r.publishedAt = "2026-12-25T08:00:00Z";
    r.releaseUrl = "https://github.com/hxhxhxhy1226/LinkScope/releases/tag/v0.9.9";
    r.downloadUrl = "https://github.com/hxhxhxhy1226/LinkScope/releases/download/v0.9.9/LinkScope-0.9.9-win64.exe";
    r.downloadName = "LinkScope-0.9.9-win64.exe";
    r.downloadSize = 1860000;
    r.notes = "模拟更新说明";
    out.ok = true;
    out.release = std::move(r);
    return out;
  };
  Setup setup;
  setup.updateChecker = std::make_shared<update::UpdateChecker>(std::move(upOpt));
  Server s(setup);
  s.login();

  // Auth / Origin / Host gates + strict validation.
  checkError(s.request("GET", "/api/v1/updates", {}, false), 401, "unauthorized", {s.token});
  checkError(s.request("POST", "/api/v1/updates/check", R"({"force":true})", true, false),
             403, "forbidden_origin");
  checkError(s.request("POST", "/api/v1/updates/check", R"({"force":"yes"})"),
             400, "invalid_field");
  checkError(s.request("POST", "/api/v1/updates/check", R"({"extra":1})"),
             400, "invalid_request");
  checkError(s.request("PUT", "/api/v1/updates/settings", R"({})"),
             400, "invalid_request");
  checkError(s.request("PUT", "/api/v1/updates/settings", R"({"autoCheck":1})"),
             400, "invalid_field");
  checkError(s.request("POST", "/api/v1/updates/dismiss", R"({"version":"not-a-ver"})"),
             400, "invalid_field");

  // Trigger check -> poll GET /updates -> verify update_available & CSP strictly intact.
  const Resp checkResp = s.request("POST", "/api/v1/updates/check", R"({"force":true})");
  CHECK_EQ(checkResp.status, 200);
  checkSecurityHeaders(checkResp);

  Json latestState;
  const int64_t deadline = nowMs() + 2000;
  while (nowMs() < deadline) {
    const Resp getResp = s.request("GET", "/api/v1/updates");
    CHECK_EQ(getResp.status, 200);
    checkSecurityHeaders(getResp);
    latestState = parseJson(getResp.body);
    if (!latestState.at("checking").get<bool>()) break;
    sleepMs(15);
  }
  CHECK_EQ(latestState.at("status"), Json("update_available"));
  CHECK_EQ(latestState.at("updateAvailable"), Json(true));
  CHECK_EQ(latestState.at("dismissed"), Json(false));
  CHECK_EQ(latestState.at("latest").at("version"), Json("0.9.9"));

  // Dismiss version -> dismissed=true; clear -> dismissed=false.
  const Resp disResp = s.request("POST", "/api/v1/updates/dismiss", R"({"version":"0.9.9"})");
  CHECK_EQ(disResp.status, 200);
  CHECK_EQ(parseJson(disResp.body).at("dismissed"), Json(true));
  const Resp clrResp = s.request("POST", "/api/v1/updates/dismiss", R"({"version":""})");
  CHECK_EQ(clrResp.status, 200);
  CHECK_EQ(parseJson(clrResp.body).at("dismissed"), Json(false));

  // Toggle autoCheck preference.
  const Resp setResp = s.request("PUT", "/api/v1/updates/settings", R"({"autoCheck":false})");
  CHECK_EQ(setResp.status, 200);
  CHECK_EQ(parseJson(setResp.body).at("autoCheck"), Json(false));
}

EDT_TEST_MAIN()
