// HTTP routes, request checks and the event stream (docs/API.md sections 1, 2, 4-12).
//
// Routes are literal patterns or httplib path-parameter patterns ("/:id"), which match
// without std::regex; a literal pattern contains no regex metacharacters, so matching
// it never recurses deeper than the pattern.
#include "webserver/api_server.h"

#include <httplib.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/api_error.h"
#include "core/clock.h"
#include "core/events.h"
#include "core/json.h"
#include "hal/can_transport.h"
#include "hal/transport.h"
#include "webserver/static_files.h"

namespace edt::server {
namespace {

using httplib::Request;
using httplib::Response;

std::mutex& rttPrefMutex() {
  static std::mutex m;
  return m;
}

std::wstring lastJLinkRttPrefPath() {
  std::wstring base;
  PWSTR knownPath = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &knownPath)) &&
      knownPath != nullptr) {
    base.assign(knownPath);
    CoTaskMemFree(knownPath);
  } else {
    if (knownPath != nullptr) CoTaskMemFree(knownPath);
    for (const wchar_t* env : {L"LOCALAPPDATA", L"APPDATA"}) {
      wchar_t buf[MAX_PATH * 4]{};
      const DWORD n = GetEnvironmentVariableW(env, buf, static_cast<DWORD>(std::size(buf)));
      if (n > 0 && n < std::size(buf)) {
        base.assign(buf, n);
        break;
      }
    }
  }
  if (base.empty()) return {};
  while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
  std::wstring dir = base + L"\\LinkScope";
  CreateDirectoryW(dir.c_str(), nullptr);
  dir.append(L"\\last_jlink_rtt.json");
  return dir;
}

Json loadLastJLinkRttPrefUnlocked() {
  const std::wstring path = lastJLinkRttPrefPath();
  if (path.empty()) return Json();
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return Json();
  LARGE_INTEGER sz{};
  std::string raw;
  if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 16384) {
    raw.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    if (!ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr) ||
        got != raw.size()) {
      raw.clear();
    }
  }
  CloseHandle(h);
  if (raw.empty()) return Json();
  try {
    Json parsed = Json::parse(raw);
    if (parsed.is_object()) return parsed;
  } catch (...) {
  }
  return Json();
}

Json loadLastJLinkRttPref() {
  std::lock_guard<std::mutex> lock(rttPrefMutex());
  return loadLastJLinkRttPrefUnlocked();
}

void saveLastJLinkRttPref(const Json& settings) {
  if (!settings.is_object()) return;
  std::lock_guard<std::mutex> lock(rttPrefMutex());
  const std::wstring path = lastJLinkRttPrefPath();
  if (path.empty()) return;
  Json prev = loadLastJLinkRttPrefUnlocked();
  const std::string mode = settings.value("mode", "usb") == "bridge" ? "bridge" : "usb";
  Json next = Json::object();
  next["mode"] = mode;
  next["usb"] = (prev.is_object() && prev.contains("usb") && prev["usb"].is_object())
                    ? prev["usb"]
                    : Json::object();
  next["bridge"] = (prev.is_object() && prev.contains("bridge") && prev["bridge"].is_object())
                       ? prev["bridge"]
                       : Json::object();
  if (mode == "usb") {
    Json u = Json::object();
    u["device"] = settings.value("device", std::string());
    u["interface"] = settings.value("interface", std::string("SWD"));
    u["speedKHz"] = settings.value("speedKHz", 4000);
    u["serialNumber"] = settings.value("serialNumber", std::string());
    u["rttAddress"] = settings.value("rttAddress", std::string());
    u["connectTimeoutMs"] = settings.value("connectTimeoutMs", 10000);
    next["usb"] = std::move(u);
  } else {
    Json b = Json::object();
    b["host"] = settings.value("host", std::string("127.0.0.1"));
    b["port"] = settings.value("port", 19021);
    b["rttAddress"] = settings.value("rttAddress", std::string());
    b["connectTimeoutMs"] = settings.value("connectTimeoutMs", 3000);
    next["bridge"] = std::move(b);
  }
  const std::string text = next.dump();
  const std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
                  written == text.size();
  CloseHandle(h);
  if (ok) {
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
  } else {
    DeleteFileW(tmp.c_str());
  }
}

void maybePersistJLinkRtt(const Json& responseBody) {
  if (!responseBody.is_object()) return;
  const auto it = responseBody.find("channel");
  if (it == responseBody.end() || !it->is_object()) return;
  if (it->value("type", std::string()) != "jlinkRtt") return;
  const auto sit = it->find("settings");
  if (sit != it->end() && sit->is_object()) saveLastJLinkRttPref(*sit);
}

constexpr const char* kJsonType = "application/json; charset=utf-8";
constexpr size_t kMaxJsonDepth = 64;
constexpr size_t kStreamChunkBytes = 256 * 1024;  // events written per provider call
constexpr int kStreamWaitMs = 1000;               // longest wait between session checks

// docs/API.md section 12; sent with every response.
constexpr const char* kCsp =
    "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; "
    "connect-src 'self'; font-src 'self'; base-uri 'none'; form-action 'none'; "
    "frame-ancestors 'none'";

constexpr const char* kSessionExpired = "会话已过期，请从通知区域重新打开";
constexpr const char* kStreamsFull = "事件流数量已达上限，请关闭多余的调试页面后重试";

constexpr uint64_t kAllEvents = std::numeric_limits<uint64_t>::max();

std::string dumpJson(const Json& j) {
  return j.dump(-1, ' ', false, Json::error_handler_t::replace);
}

void writeResult(Response& res, const ApiResult& r) {
  res.status = r.status;
  res.set_content(dumpJson(r.body), kJsonType);
}

void writeError(Response& res, const ApiError& e) { writeResult(res, toResult(e)); }

ApiError badRequest(const std::string& message, const std::string& field = {}) {
  return makeError(400, "invalid_request", message, field);
}
ApiError notFoundError() { return makeError(404, "not_found", "路径不存在"); }
ApiError unauthorizedError() {
  return makeError(401, "unauthorized", "会话无效，请从通知区域重新打开");
}
ApiError shuttingDownError() {
  return makeError(409, "shutting_down", "程序正在退出，不再接受新的操作");
}
ApiError resyncError(const char* reason, const char* message) {
  ApiError e = makeError(409, "resync_required", message);
  e.extras["reason"] = reason;
  return e;
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  return true;
}

std::string_view trimSpaces(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

// "application/json", optionally with charset=utf-8 (docs/API.md section 1).
bool isJsonContentType(std::string_view value) {
  size_t semi = value.find(';');
  if (!equalsIgnoreCase(trimSpaces(value.substr(0, semi)), "application/json")) return false;
  while (semi != std::string_view::npos) {
    value.remove_prefix(semi + 1);
    semi = value.find(';');
    const std::string_view param = trimSpaces(value.substr(0, semi));
    if (param.empty()) continue;
    const size_t eq = param.find('=');
    if (eq == std::string_view::npos ||
        !equalsIgnoreCase(trimSpaces(param.substr(0, eq)), "charset"))
      return false;
    std::string_view v = trimSpaces(param.substr(eq + 1));
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    if (!equalsIgnoreCase(v, "utf-8")) return false;
  }
  return true;
}

// An event cursor: "0" or digits without a leading zero, at most 64 bits.
bool parseCursor(const std::string& s, uint64_t& out) {
  if (s.empty() || s.size() > 20 || (s.size() > 1 && s[0] == '0')) return false;
  uint64_t v = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return false;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (v > (kAllEvents - digit) / 10) return false;
    v = v * 10 + digit;
  }
  out = v;
  return true;
}

// Request bodies may nest at most kMaxJsonDepth levels. Checked before parsing so that a
// deeply nested document (for example in uiState) never reaches recursive code.
bool depthWithin(const std::string& text, size_t maxDepth) {
  size_t depth = 0;
  bool inString = false, escaped = false;
  for (const char c : text) {
    if (inString) {
      if (escaped) escaped = false;
      else if (c == '\\') escaped = true;
      else if (c == '"') inString = false;
    } else if (c == '"') {
      inString = true;
    } else if (c == '{' || c == '[') {
      if (++depth > maxDepth) return false;
    } else if ((c == '}' || c == ']') && depth > 0) {
      --depth;
    }
  }
  return true;
}

// Parses a JSON object. Syntax errors, invalid UTF-8, repeated member names and too deep
// nesting are refused; the message never quotes the body.
std::optional<ApiError> parseJsonObject(const std::string& text, Json& out) {
  if (!depthWithin(text, kMaxJsonDepth)) return badRequest("请求体嵌套层数过多");
  std::vector<std::set<std::string>> names;  // member names of each open object
  bool repeated = false;
  const Json::parser_callback_t callback = [&](int, Json::parse_event_t event, Json& parsed) {
    if (event == Json::parse_event_t::object_start) {
      names.emplace_back();
    } else if (event == Json::parse_event_t::object_end) {
      if (!names.empty()) names.pop_back();
    } else if (event == Json::parse_event_t::key && !names.empty()) {
      if (!names.back().insert(parsed.get<std::string>()).second) repeated = true;
    }
    return true;
  };
  out = Json::parse(text, callback, false);
  if (out.is_discarded()) return badRequest("请求体不是有效的 JSON");
  if (repeated) return badRequest("请求体有重复的字段");
  if (!out.is_object()) return badRequest("请求体应为 JSON 对象");
  return std::nullopt;
}

enum class Access { Public, Session };
// None: no body allowed. Optional: no body or {}. Required: a JSON object.
enum class BodyRule { None, Optional, Required };

std::optional<ApiError> readBody(const Request& req, BodyRule rule, Json& out) {
  out = Json::object();
  if (req.body.empty()) {
    if (rule == BodyRule::Required) return badRequest("请求体应为 JSON 对象");
    return std::nullopt;
  }
  if (rule == BodyRule::None) return badRequest("该请求不接受请求体");
  if (req.get_header_value_count("Content-Type") != 1 ||
      !isJsonContentType(req.get_header_value("Content-Type")))
    return badRequest("请求体的 Content-Type 应为 application/json");
  if (auto e = parseJsonObject(req.body, out)) return e;
  if (rule == BodyRule::Optional && !out.empty()) {
    const std::string key = out.begin().key();
    return badRequest(key + "：未知字段", key);
  }
  return std::nullopt;
}

// The checked request handed to a route.
struct Ctx {
  explicit Ctx(const Request& r) : req(r) {}
  const Request& req;
  auth::SessionInfo session;  // Access::Session routes
  Json body = Json::object(); // the parsed body ({} when there was none)
  const std::string& param(const char* name) const { return req.path_params.at(name); }
};

using RouteFn = std::function<void(Ctx&, Response&)>;

// One open event stream. It replays (cursor, replayLimit], sends "ready", then follows
// the history live; the first control message that ends the stream moves it to Done.
struct EventStream {
  enum class Phase { Hello, Replay, Live, Done };
  uint64_t sessionId = 0;
  uint64_t cursor = 0;       // last event written
  uint64_t replayLimit = 0;  // lastEventId() when the stream opened
  Phase phase = Phase::Hello;
  int64_t lastWriteUs = 0;   // monotonic
  std::atomic<bool> released{false};
};

Json reasonJson(const char* reason) {
  Json j = Json::object();
  j["reason"] = reason;
  return j;
}

}  // namespace

struct ApiServer::Impl {
  Impl(engine::Engine& e, auth::SessionManager& s, ServerOptions o)
      : engine(e), sessions(s), opt(std::move(o)) {
    if (opt.updateChecker) {
      updater = opt.updateChecker;
    } else {
      update::Options upOpt;
      upOpt.enableNetwork = false;
      upOpt.persistPrefs = false;
      updater = std::make_shared<update::UpdateChecker>(std::move(upOpt));
    }
  }

  engine::Engine& engine;
  auth::SessionManager& sessions;
  const ServerOptions opt;
  std::shared_ptr<update::UpdateChecker> updater;
  httplib::Server svr;
  std::thread thread;
  std::mutex stateMu;  // start() and stop()
  bool started = false;
  bool stopped = false;
  int port = 0;
  std::string host;    // "127.0.0.1:<port>", set before the listener starts
  std::string origin;  // "http://127.0.0.1:<port>"

  void configure();
  void addRoutes();
  std::optional<ApiError> checkHostOrigin(const Request& req) const;
  std::optional<ApiError> checkRequest(const Request& req, Access access, BodyRule rule,
                                       const char* query, Ctx& ctx);
  httplib::Server::Handler route(Access access, BodyRule rule, const char* query, RouteFn fn);
  void serveStatic(const Request& req, Response& res);
  void exchange(Ctx& c, Response& res);
  void issueTicket(Ctx& c, Response& res);
  void openStream(Ctx& c, Response& res);
  bool pump(EventStream& s, httplib::DataSink& sink);
};

// docs/API.md section 1: Host on every request; POST, PUT and DELETE need the page
// Origin, and any other Origin is refused.
std::optional<ApiError> ApiServer::Impl::checkHostOrigin(const Request& req) const {
  if (req.get_header_value_count("Host") != 1 || req.get_header_value("Host") != host)
    return makeError(403, "forbidden_host", "请求的 Host 不是本机服务地址");
  const size_t origins = req.get_header_value_count("Origin");
  const bool changes = req.method == "POST" || req.method == "PUT" || req.method == "DELETE" ||
                       req.method == "PATCH";
  if (origins > 1 || (origins == 1 && req.get_header_value("Origin") != origin) ||
      (changes && origins == 0))
    return makeError(403, "forbidden_origin", "请求来源不是本机调试页面");
  return std::nullopt;
}

std::optional<ApiError> ApiServer::Impl::checkRequest(const Request& req, Access access,
                                                      BodyRule rule, const char* query,
                                                      Ctx& ctx) {
  if (auto e = checkHostOrigin(req)) return e;
  // HEAD is answered only for page files. A path-parameter route also matches a path
  // with a trailing '/' or an empty segment; both are not API paths.
  if (req.method == "HEAD" || (req.path.size() > 1 && req.path.back() == '/'))
    return notFoundError();
  for (const auto& p : req.path_params)
    if (p.second.empty()) return notFoundError();
  for (auto it = req.params.begin(); it != req.params.end();
       it = req.params.upper_bound(it->first))
    if (!query || it->first != query || req.params.count(it->first) != 1)
      return badRequest("不支持的查询参数");  // the value is never echoed
  if (access == Access::Session) {
    if (req.get_header_value_count("Authorization") != 1) return unauthorizedError();
    switch (sessions.authorize(req.get_header_value("Authorization"), &ctx.session)) {
      case auth::Check::Ok:
        break;
      case auth::Check::Expired:
        return makeError(401, "session_expired", kSessionExpired);
      default:
        return unauthorizedError();
    }
  }
  return readBody(req, rule, ctx.body);
}

httplib::Server::Handler ApiServer::Impl::route(Access access, BodyRule rule, const char* query,
                                                RouteFn fn) {
  return [this, access, rule, query, fn = std::move(fn)](const Request& req, Response& res) {
    Ctx ctx(req);
    if (auto e = checkRequest(req, access, rule, query, ctx)) return writeError(res, *e);
    fn(ctx, res);
  };
}

// docs/API.md section 2. The code, the token and their digests never appear in a message.
void ApiServer::Impl::exchange(Ctx& c, Response& res) {
  if (engine.shuttingDown()) return writeError(res, shuttingDownError());
  for (auto it = c.body.begin(); it != c.body.end(); ++it)
    if (it.key() != "code") return writeError(res, badRequest(it.key() + "：未知字段", it.key()));
  const auto code = c.body.find("code");
  if (code == c.body.end()) return writeError(res, badRequest("缺少 code", "code"));
  if (!code->is_string()) return writeError(res, badRequest("code 应为字符串", "code"));
  const std::optional<auth::Exchanged> x = sessions.exchange(code->get_ref<const std::string&>());
  if (!x)
    return writeError(res, makeError(401, "invalid_code",
                                     "启动码无效、已使用或已过期，请从通知区域重新打开"));
  Json out = Json::object();
  out["token"] = x->token;
  out["instanceId"] = engine.instanceId();
  out["expiresAtUs"] = std::to_string(x->session.expiresAtUs);
  writeResult(res, okResult(std::move(out)));
}

// docs/API.md section 10 "签票与开流" steps 1 and 2.
void ApiServer::Impl::issueTicket(Ctx& c, Response& res) {
  events::EventHub& hub = engine.hub();
  if (engine.shuttingDown() || hub.closed()) return writeError(res, shuttingDownError());
  for (auto it = c.body.begin(); it != c.body.end(); ++it)
    if (it.key() != "instanceId" && it.key() != "afterEventId")
      return writeError(res, badRequest(it.key() + "：未知字段", it.key()));
  for (const char* name : {"instanceId", "afterEventId"}) {
    const auto it = c.body.find(name);
    if (it == c.body.end()) return writeError(res, badRequest(std::string("缺少 ") + name, name));
    if (!it->is_string())
      return writeError(res, badRequest(std::string(name) + " 应为字符串", name));
  }
  if (c.body.at("instanceId").get_ref<const std::string&>() != engine.instanceId())
    return writeError(res, resyncError("instance_changed", "后端已重启，请重新同步"));
  uint64_t cursor = 0;
  if (!parseCursor(c.body.at("afterEventId").get_ref<const std::string&>(), cursor))
    return writeError(res, makeError(400, "invalid_field", "afterEventId 应为十进制事件序号",
                                     "afterEventId"));
  switch (hub.checkCursor(cursor)) {
    case events::EventHub::Cursor::Evicted:
      return writeError(res, resyncError("history_evicted", "游标之后的事件已移出历史，请重新同步"));
    case events::EventHub::Cursor::Invalid:
      return writeError(res, resyncError("invalid_cursor", "事件序号超出当前范围，请重新同步"));
    default:
      break;
  }
  if (hub.streamCount() >= hub.maxStreams())
    return writeError(res, makeError(429, "quota_exceeded", kStreamsFull));
  const auth::Ticket t = sessions.issueTicket(c.session, cursor);
  Json out = Json::object();
  out["ticket"] = t.ticket;
  out["expiresAtUs"] = std::to_string(t.expiresAtUs);
  writeResult(res, okResult(std::move(out)));
}

// docs/API.md section 10 step 3. The ticket is in the query string, so nothing here
// logs the request target.
void ApiServer::Impl::openStream(Ctx& c, Response& res) {
  const std::string ticket = c.req.get_param_value("ticket");
  std::optional<auth::TicketClaim> claim;
  if (!ticket.empty()) claim = sessions.redeemTicket(ticket);
  if (!claim)
    return writeError(res, makeError(401, "invalid_ticket", "事件流票据无效、已使用或已过期"));
  events::EventHub& hub = engine.hub();
  if (engine.shuttingDown() || hub.closed()) return writeError(res, shuttingDownError());
  if (!hub.acquireStream()) return writeError(res, makeError(429, "quota_exceeded", kStreamsFull));
  auto s = std::make_shared<EventStream>();
  const auto release = [this, s](bool) {
    if (!s->released.exchange(true)) engine.hub().releaseStream();
  };
  try {
    s->sessionId = claim->session.sessionId;
    s->cursor = claim->afterEventId;
    s->replayLimit = hub.lastEventId();
    s->lastWriteUs = clock::monotonicUs();
    res.status = 200;
    res.set_chunked_content_provider(
        "text/event-stream",
        [this, s](size_t, httplib::DataSink& sink) {
          try {
            return pump(*s, sink);
          } catch (...) {
            return false;  // ends the response; the releaser still runs
          }
        },
        release);
  } catch (...) {
    release(false);
    throw;
  }
}

// Writes the next part of an event stream (docs/API.md "帧格式"): ": ok", the replay,
// "ready", then live events, heartbeats when idle, and one closing control message.
// Never writes empty data, which would end the chunked response without its last chunk.
bool ApiServer::Impl::pump(EventStream& s, httplib::DataSink& sink) {
  using Phase = EventStream::Phase;
  using Cursor = events::EventHub::Cursor;
  events::EventHub& hub = engine.hub();
  if (s.phase == Phase::Done) {
    sink.done();
    return true;
  }
  std::string out;
  bool last = false;
  const auto finish = [&](const char* name, const Json& data) {
    out += events::controlMessage(name, data);
    last = true;
  };
  if (s.phase == Phase::Hello) {
    out = ": ok\n\n";
    s.phase = Phase::Replay;
  } else if (!sessions.sessionValid(s.sessionId)) {
    finish("session_expired", Json::object());
  } else if (s.phase == Phase::Replay) {
    if (s.cursor < s.replayLimit &&
        hub.read(s.cursor, s.replayLimit, kStreamChunkBytes, out) != Cursor::Ok) {
      finish("resync_required", reasonJson("history_evicted"));
    } else if (s.cursor >= s.replayLimit) {
      Json ready = Json::object();
      ready["instanceId"] = engine.instanceId();
      ready["eventId"] = std::to_string(s.cursor);
      out += events::controlMessage("ready", ready);
      s.phase = Phase::Live;
    }
  } else if (hub.closed()) {
    // The program is exiting: deliver what is left, then "shutdown".
    bool more = s.cursor < hub.lastEventId();
    if (more)
      more = hub.read(s.cursor, kAllEvents, kStreamChunkBytes, out) == Cursor::Ok &&
             s.cursor < hub.lastEventId();
    if (!more) finish("shutdown", Json::object());
  } else if (hub.lagBytes(s.cursor) > engine::kClientLagBytes) {
    finish("resync_required", reasonJson("client_too_slow"));
  } else if (s.cursor < hub.lastEventId() &&
             hub.read(s.cursor, kAllEvents, kStreamChunkBytes, out) != Cursor::Ok) {
    finish("resync_required", reasonJson("client_too_slow"));  // overtaken by eviction
  }
  if (out.empty()) {
    const int64_t idleMs = (clock::monotonicUs() - s.lastWriteUs) / 1000;
    if (idleMs < opt.heartbeatMs) {
      // Wakes for a new event, wake() or close(); at most kStreamWaitMs so the session
      // and a closed connection are noticed in time.
      const int64_t waitMs = std::min<int64_t>(kStreamWaitMs, opt.heartbeatMs - idleMs);
      hub.waitFor(s.cursor, static_cast<int>(waitMs));
      return true;
    }
    Json beat = Json::object();
    beat["serverTimeUs"] = std::to_string(clock::wallUs());
    out = events::controlMessage("heartbeat", beat);
  }
  if (!sink.write(out.data(), out.size())) return false;
  s.lastWriteUs = clock::monotonicUs();
  if (last) {
    s.phase = Phase::Done;
    sink.done();
  }
  return true;
}

// docs/API.md section 12. Only whitelisted top-level files; the request path must be
// exactly "/" or "/<name>".
void ApiServer::Impl::serveStatic(const Request& req, Response& res) {
  if (auto e = checkHostOrigin(req)) return writeError(res, *e);
  const std::string& name = req.path_params.at("file");
  const char* file = req.path == "/" + name ? web::findStaticFile(name) : nullptr;
  if (!file) return writeError(res, notFoundError());
  const bool allowGzip =
      req.has_header("Accept-Encoding") && web::acceptsGzip(req.get_header_value("Accept-Encoding"));
  std::optional<web::StaticContent> content =
      web::readStaticResponse(opt.webRoot, file, allowGzip);
  if (!content) return writeError(res, makeError(500, "internal_error", "无法读取页面文件"));
  res.status = 200;
  if (content->gzipped) {
    res.set_header("Content-Encoding", "gzip");
    res.set_header("Vary", "Accept-Encoding");
  }
  res.set_content(std::move(content->body), web::contentTypeFor(file));
}

void ApiServer::Impl::addRoutes() {
  using A = Access;
  using B = BodyRule;
  using E = engine::Engine;
  E& e = engine;
  // Routes that pass the body and/or the path ID straight to the engine.
  const auto withBody = [&](ApiResult (E::*fn)(const Json&)) {
    return route(A::Session, B::Required, nullptr,
                 [&e, fn](Ctx& c, Response& res) { writeResult(res, (e.*fn)(c.body)); });
  };
  const auto withId = [&](ApiResult (E::*fn)(const std::string&), BodyRule rule) {
    return route(A::Session, rule, nullptr,
                 [&e, fn](Ctx& c, Response& res) { writeResult(res, (e.*fn)(c.param("id"))); });
  };
  const auto withIdBody = [&](ApiResult (E::*fn)(const std::string&, const Json&)) {
    return route(A::Session, B::Required, nullptr, [&e, fn](Ctx& c, Response& res) {
      writeResult(res, (e.*fn)(c.param("id"), c.body));
    });
  };

  svr.Post("/api/v1/session/exchange", route(A::Public, B::Required, nullptr,
                                             [this](Ctx& c, Response& res) { exchange(c, res); }));
  svr.Get("/api/v1/snapshot", route(A::Session, B::None, nullptr, [&e](Ctx& c, Response& res) {
            Json snap = e.snapshot(c.session.expiresAtUs);
            if (Json pref = loadLastJLinkRttPref(); pref.is_object() && !pref.empty()) {
              snap["lastJLinkRtt"] = std::move(pref);
            }
            writeResult(res, okResult(std::move(snap)));
          }));
  svr.Get("/api/v1/serial-ports", route(A::Session, B::None, nullptr, [](Ctx&, Response& res) {
            std::unordered_map<std::string, hal::CanDeviceInfo> canByPort;
            for (const hal::CanDeviceInfo& d : hal::enumerateCanDevices()) {
              std::string upper = d.portName;
              for (char& ch : upper)
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
              if (!upper.empty()) canByPort.emplace(std::move(upper), d);
            }
            Json ports = Json::array();
            for (const hal::SerialPortInfo& p : hal::enumerateSerialPorts()) {
              Json item = Json::object();
              item["portName"] = p.portName;
              item["friendlyName"] = p.friendlyName;
              std::string upper = p.portName;
              for (char& ch : upper)
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
              const auto it = canByPort.find(upper);
              if (it != canByPort.end()) {
                item["isCanDevice"] = true;
                item["canModelCode"] = it->second.modelCode;
                item["canChannelCount"] = it->second.channelCount;
                item["canDeviceType"] = it->second.zlgDeviceType;
                item["canDeviceIndex"] = it->second.deviceIndex;
              } else {
                item["isCanDevice"] = false;
              }
              ports.push_back(std::move(item));
            }
            Json body = Json::object();
            body["ports"] = std::move(ports);
            writeResult(res, okResult(std::move(body)));
          }));
  svr.Get("/api/v1/can-devices", route(A::Session, B::None, nullptr, [](Ctx&, Response& res) {
            Json devs = Json::array();
            for (const hal::CanDeviceInfo& d : hal::enumerateCanDevices()) {
              Json item = Json::object();
              item["vid"] = d.vid;
              item["pid"] = d.pid;
              item["portName"] = d.portName;
              item["friendlyName"] = d.friendlyName;
              item["modelCode"] = d.modelCode;
              item["modelName"] = d.modelName;
              item["channelCount"] = d.channelCount;
              item["supportsCanFd"] = d.supportsCanFd;
              item["zlgDeviceType"] = d.zlgDeviceType;
              item["deviceIndex"] = d.deviceIndex;
              devs.push_back(std::move(item));
            }
            const hal::ZlgDllStatus dll = hal::probeZlgCanDll();
            Json dllJson = Json::object();
            dllJson["available"] = dll.available;
            dllJson["path"] = dll.path;
            dllJson["message"] = dll.message;
            Json body = Json::object();
            body["devices"] = std::move(devs);
            body["zlgDll"] = std::move(dllJson);
            writeResult(res, okResult(std::move(body)));
          }));
  svr.Post("/api/v1/jlink-devices/search",
           route(A::Session, B::Required, nullptr, [](Ctx& c, Response& res) {
             std::string manufacturer, core, query;
             size_t limit = 300;
             for (const auto& [k, v] : c.body.items()) {
               if (k == "manufacturer") {
                 if (!v.is_string() || v.get<std::string>().size() > 128)
                   return writeError(res, badRequest("manufacturer 须为不超过 128 字符的字符串"));
                 manufacturer = v.get<std::string>();
               } else if (k == "core") {
                 if (!v.is_string() || v.get<std::string>().size() > 64)
                   return writeError(res, badRequest("core 须为不超过 64 字符的字符串"));
                 core = v.get<std::string>();
               } else if (k == "query") {
                 if (!v.is_string() || v.get<std::string>().size() > 128)
                   return writeError(res, badRequest("query 须为不超过 128 字符的字符串"));
                 query = v.get<std::string>();
               } else if (k == "limit") {
                 if (!v.is_number_integer()) return writeError(res, badRequest("limit 须为整数"));
                 const int64_t n = v.get<int64_t>();
                 if (n < 1 || n > 500) return writeError(res, badRequest("limit 须在 1–500 之间"));
                 limit = static_cast<size_t>(n);
               } else {
                 return writeError(res, badRequest("未知字段：" + k));
               }
             }
             const hal::JLinkDeviceCatalog cat = hal::queryJLinkDevices(manufacturer, core, query, limit);
             Json devs = Json::array();
             for (const hal::JLinkDeviceInfo& d : cat.devices) {
               Json item = Json::object();
               item["manufacturer"] = d.manufacturer;
               item["name"] = d.name;
               item["core"] = d.core;
               item["flashKB"] = d.flashKB;
               item["ramKB"] = d.ramKB;
               devs.push_back(std::move(item));
             }
             Json body = Json::object();
             body["source"] = cat.source;
             body["total"] = cat.total;
             body["matched"] = cat.matched;
             body["manufacturers"] = cat.manufacturers;
             body["cores"] = cat.cores;
             body["devices"] = std::move(devs);
             writeResult(res, okResult(std::move(body)));
           }));
  svr.Post("/api/v1/can/calc-baud", withBody(&E::canCalculateBaud));
  svr.Post("/api/v1/channels",
           route(A::Session, B::Required, nullptr, [&e](Ctx& c, Response& res) {
             ApiResult r = e.createChannel(c.body);
             if (r.status >= 200 && r.status < 300) maybePersistJLinkRtt(r.body);
             writeResult(res, std::move(r));
           }));
  svr.Put("/api/v1/channels/:id",
          route(A::Session, B::Required, nullptr, [&e](Ctx& c, Response& res) {
            ApiResult r = e.updateChannel(c.param("id"), c.body);
            if (r.status >= 200 && r.status < 300) maybePersistJLinkRtt(r.body);
            writeResult(res, std::move(r));
          }));
  svr.Delete("/api/v1/channels/:id",
             route(A::Session, B::None, "expectedRevision", [&e](Ctx& c, Response& res) {
               const std::string revision = c.req.get_param_value("expectedRevision");
               const bool given = c.req.has_param("expectedRevision");
               writeResult(res, e.deleteChannel(c.param("id"), given ? &revision : nullptr));
             }));
  svr.Post("/api/v1/channels/:id/open", withId(&E::openChannel, B::Optional));
  svr.Post("/api/v1/channels/:id/close", withId(&E::closeChannel, B::Optional));
  svr.Post("/api/v1/channels/:id/lines", withIdBody(&E::setModemLines));
  svr.Post("/api/v1/channels/:id/send", withIdBody(&E::send));
  svr.Post("/api/v1/channels/:id/modbus/requests", withIdBody(&E::modbusRequest));
  svr.Post("/api/v1/channels/:id/can/send", withIdBody(&E::sendCanFrame));
  svr.Post("/api/v1/channels/:id/can/subchannel", withIdBody(&E::canConfigureSubChannel));
  svr.Post("/api/v1/channels/:id/can/control", withIdBody(&E::canControlSubChannel));
  svr.Post("/api/v1/channels/:id/can/filters", withIdBody(&E::canApplyFilters));
  svr.Post("/api/v1/channels/:id/can/repeater", withIdBody(&E::canSetRepeater));
  svr.Post("/api/v1/channels/:id/can/tx-task/start", withIdBody(&E::canStartTxTask));
  svr.Post("/api/v1/channels/:id/can/tx-task/stop", withId(&E::canStopTxTask, B::Optional));
  svr.Post("/api/v1/channels/:id/can/capture/start", withIdBody(&E::canStartCapture));
  svr.Post("/api/v1/channels/:id/can/capture/stop", withId(&E::canStopCapture, B::Optional));
  svr.Post("/api/v1/channels/:id/can/detect-baud/start", withIdBody(&E::canStartBaudDetect));
  svr.Post("/api/v1/channels/:id/can/detect-baud/stop", withId(&E::canStopBaudDetect, B::Optional));
  svr.Get("/api/v1/operations/:id", withId(&E::getOperation, B::None));
  svr.Post("/api/v1/events-ticket", route(A::Session, B::Required, nullptr,
                                          [this](Ctx& c, Response& res) { issueTicket(c, res); }));
  svr.Get("/api/v1/events", route(A::Public, B::None, "ticket",
                                  [this](Ctx& c, Response& res) { openStream(c, res); }));
  svr.Put("/api/v1/projects/settings", withBody(&E::updateSettings));
  svr.Post("/api/v1/projects/load", withBody(&E::loadProject));
  svr.Post("/api/v1/projects/save", withBody(&E::saveProject));
  svr.Get("/api/v1/updates", route(A::Session, B::None, nullptr, [this](Ctx&, Response& res) {
            writeResult(res, okResult(updater->snapshot().toJson()));
          }));
  svr.Post("/api/v1/updates/check",
           route(A::Session, B::Required, nullptr, [this](Ctx& c, Response& res) {
             if (engine.shuttingDown()) return writeError(res, shuttingDownError());
             bool force = true;
             for (const auto& [k, v] : c.body.items()) {
               if (k == "force") {
                 if (!v.is_boolean())
                   return writeError(res, makeError(400, "invalid_field", "force 应为布尔值", "force"));
                 force = v.get<bool>();
               } else {
                 return writeError(res, badRequest(k + "：未知字段", k));
               }
             }
             writeResult(res, okResult(updater->triggerCheck(force).toJson()));
           }));
  svr.Put("/api/v1/updates/settings",
          route(A::Session, B::Required, nullptr, [this](Ctx& c, Response& res) {
            if (engine.shuttingDown()) return writeError(res, shuttingDownError());
            bool hasAuto = false;
            bool autoCheck = true;
            for (const auto& [k, v] : c.body.items()) {
              if (k == "autoCheck") {
                if (!v.is_boolean())
                  return writeError(res, makeError(400, "invalid_field", "autoCheck 应为布尔值",
                                                   "autoCheck"));
                hasAuto = true;
                autoCheck = v.get<bool>();
              } else {
                return writeError(res, badRequest(k + "：未知字段", k));
              }
            }
            if (!hasAuto) return writeError(res, badRequest("缺少 autoCheck", "autoCheck"));
            writeResult(res, okResult(updater->setAutoCheck(autoCheck).toJson()));
          }));
  svr.Post("/api/v1/updates/dismiss",
           route(A::Session, B::Required, nullptr, [this](Ctx& c, Response& res) {
             if (engine.shuttingDown()) return writeError(res, shuttingDownError());
             bool hasVersion = false;
             std::string version;
             for (const auto& [k, v] : c.body.items()) {
               if (k == "version") {
                 if (!v.is_string())
                   return writeError(res, makeError(400, "invalid_field", "version 应为字符串",
                                                    "version"));
                 hasVersion = true;
                 version = v.get<std::string>();
               } else {
                 return writeError(res, badRequest(k + "：未知字段", k));
               }
             }
             if (!hasVersion) return writeError(res, badRequest("缺少 version", "version"));
             if (!version.empty() && !update::parseSemVer(version))
               return writeError(res, makeError(400, "invalid_field", "version 不是有效的版本号",
                                                "version"));
             writeResult(res, okResult(updater->dismissVersion(version).toJson()));
           }));
  // One path segment; "/" gives an empty name (index.html).
  svr.Get("/:file", [this](const Request& req, Response& res) { serveStatic(req, res); });
}

void ApiServer::Impl::configure() {
  using httplib::Server;
  svr.new_task_queue = [n = opt.threads, queued = opt.maxQueuedConnections] {
    return new httplib::ThreadPool(n, queued);  // a full queue closes the new connection
  };
  svr.set_payload_max_length(engine::kMaxJsonBodyBytes);
  svr.set_tcp_nodelay(true);
  svr.set_idle_interval(0, 100 * 1000);  // the accept loop polls every 1 ms by default
  svr.set_socket_options([](socket_t sock) {
    // No other process may bind the same address while the service runs.
    const BOOL on = TRUE;
    setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on),
               sizeof(on));
  });
  // No logger: the event-stream URL carries the ticket.

  svr.set_pre_routing_handler([](const Request& req, Response&) {
    // `req` is httplib's own non-const object. A POST, PUT or DELETE without
    // Content-Length or Transfer-Encoding has no body (RFC 9112 section 6.3); without
    // this httplib would read until the connection closes. Range requests are ignored.
    Request& r = const_cast<Request&>(req);
    const bool maySendBody = r.method == "POST" || r.method == "PUT" ||
                             r.method == "DELETE" || r.method == "PATCH";
    if (maySendBody && !r.has_header("Content-Length") && !r.has_header("Transfer-Encoding"))
      r.set_header("Content-Length", "0");
    r.ranges.clear();
    return Server::HandlerResponse::Unhandled;
  });
  // Called for every response with status >= 400 (write_response_core). Routes always set
  // a JSON body, so only httplib's own errors (no route, body too large, bad syntax) are
  // filled in here. Runs outside httplib's try/catch, so it must not throw.
  svr.set_error_handler([this](const Request& req, Response& res) {
    try {
      if (!res.body.empty() || res.content_provider_) return Server::HandlerResponse::Unhandled;
      ApiError e;
      if (res.status == 404 || res.status == 413) {
        if (auto hostOrigin = checkHostOrigin(req))
          e = *hostOrigin;
        else if (res.status == 404)
          e = notFoundError();
        else
          e = makeError(413, "payload_too_large", "请求体超过 1 MiB");
      } else if (res.status >= 500) {
        e = makeError(500, "internal_error", "服务内部错误");
      } else {
        e = makeError(res.status, "invalid_request", "请求格式不正确");
      }
      writeError(res, e);
      return Server::HandlerResponse::Handled;
    } catch (...) {
      return Server::HandlerResponse::Unhandled;
    }
  });

  // An exception from a route: 500 without the exception text, never a partial stream.
  svr.set_exception_handler([](const Request&, Response& res, std::exception_ptr) {
    res.status = 500;
    res.content_provider_ = nullptr;  // the resource releaser stays and still runs
    res.is_chunked_content_provider_ = false;
    res.content_length_ = 0;
    try {
      res.headers.clear();
      res.body.clear();
      writeError(res, makeError(500, "internal_error", "服务内部错误"));
    } catch (...) {
    }
  });

  // docs/API.md section 12: on every response, errors and the event stream included.
  svr.set_post_routing_handler([](const Request&, Response& res) {
    try {
      res.set_header("Content-Security-Policy", kCsp);
      res.set_header("X-Content-Type-Options", "nosniff");
      res.set_header("Referrer-Policy", "no-referrer");
      res.set_header("Cache-Control", "no-store");
      res.set_header("Cross-Origin-Opener-Policy", "same-origin");
      res.set_header("Cross-Origin-Resource-Policy", "same-origin");
    } catch (...) {
    }
  });

  addRoutes();
}

ApiServer::ApiServer(engine::Engine& engine, auth::SessionManager& sessions, ServerOptions options)
    : impl_(std::make_unique<Impl>(engine, sessions, std::move(options))) {
  impl_->configure();
}

ApiServer::~ApiServer() { stop(0); }

int ApiServer::start(std::string* error) {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.stateMu);
  const auto fail = [error](const char* message) {
    if (error) *error = message;
    return 0;
  };
  if (d.started || d.stopped) return fail("本机服务只能启动一次");
  d.started = true;
  const int port = d.svr.bind_to_any_port("127.0.0.1");
  if (port <= 0) return fail("无法在 127.0.0.1 上监听端口");
  d.port = port;
  d.host = "127.0.0.1:" + std::to_string(port);
  d.origin = "http://" + d.host;
  try {
    d.thread = std::thread([&d] { d.svr.listen_after_bind(); });
  } catch (...) {
    return fail("无法启动本机服务线程");
  }
  // stop() only takes effect once the accept loop runs.
  d.svr.wait_until_ready();
  return port;
}

void ApiServer::stop(int graceMs) {
  Impl& d = *impl_;
  std::lock_guard<std::mutex> lock(d.stateMu);
  if (d.stopped) return;
  d.stopped = true;
  if (!d.thread.joinable()) return;
  events::EventHub& hub = d.engine.hub();
  if (hub.closed()) {
    // Streams deliver their last events and "shutdown", then end on their own.
    const int64_t graceUs = static_cast<int64_t>(std::max(graceMs, 0)) * 1000;
    const int64_t deadline = clock::monotonicUs() + graceUs;
    while (hub.streamCount() > 0 && clock::monotonicUs() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  d.svr.stop();  // closes the listening socket; open responses end after their next step
  hub.wake();    // event streams waiting for news return at once
  d.thread.join();
}

int ApiServer::port() const { return impl_->port; }

}  // namespace edt::server
