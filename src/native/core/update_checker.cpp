#include "core/update_checker.h"

#include <windows.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "core/clock.h"
#include "core/strings.h"
#include "edt_version.h"

namespace edt::update {
namespace {

constexpr size_t kMaxApiBodyBytes = 256 * 1024;
constexpr size_t kMaxNotesBytes = 8 * 1024;
constexpr int kResolveTimeoutMs = 2500;
constexpr int kConnectTimeoutMs = 3500;
constexpr int kSendTimeoutMs = 3500;
constexpr int kReceiveTimeoutMs = 4500;

std::string_view trimAscii(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

bool parseUInt32Strict(std::string_view s, uint32_t& out) {
  if (s.empty() || s.size() > 10) return false;
  if (s.size() > 1 && s[0] == '0') return false;
  uint64_t value = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + static_cast<uint64_t>(c - '0');
    if (value > std::numeric_limits<uint32_t>::max()) return false;
  }
  out = static_cast<uint32_t>(value);
  return true;
}

bool isNumericIdent(std::string_view s) {
  if (s.empty()) return false;
  for (const char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

int comparePrerelease(std::string_view a, std::string_view b) {
  size_t pa = 0;
  size_t pb = 0;
  while (pa < a.size() || pb < b.size()) {
    if (pa >= a.size()) return -1;
    if (pb >= b.size()) return 1;
    const size_t da = a.find('.', pa);
    const size_t db = b.find('.', pb);
    const std::string_view ia =
        a.substr(pa, da == std::string_view::npos ? std::string_view::npos : da - pa);
    const std::string_view ib =
        b.substr(pb, db == std::string_view::npos ? std::string_view::npos : db - pb);
    const bool na = isNumericIdent(ia);
    const bool nb = isNumericIdent(ib);
    if (na && nb) {
      if (ia.size() != ib.size()) return ia.size() < ib.size() ? -1 : 1;
      const int cmp = ia.compare(ib);
      if (cmp != 0) return cmp < 0 ? -1 : 1;
    } else if (na != nb) {
      return na ? -1 : 1;  // SemVer 2.0.0: numeric identifiers have lower precedence
    } else {
      const int cmp = ia.compare(ib);
      if (cmp != 0) return cmp < 0 ? -1 : 1;
    }
    pa = da == std::string_view::npos ? a.size() : da + 1;
    pb = db == std::string_view::npos ? b.size() : db + 1;
  }
  return 0;
}

std::string lowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

bool endsWithIgnoreCase(std::string_view s, std::string_view suffix) {
  if (s.size() < suffix.size()) return false;
  const std::string_view tail = s.substr(s.size() - suffix.size());
  return lowerAscii(tail) == lowerAscii(suffix);
}

bool startsWithIgnoreCase(std::string_view s, std::string_view prefix) {
  if (s.size() < prefix.size()) return false;
  const std::string_view head = s.substr(0, prefix.size());
  return lowerAscii(head) == lowerAscii(prefix);
}

// Normalizes CRLF -> LF, trims outer blank lines, and truncates safely on a UTF-8 codepoint boundary.
std::string sanitizeNotes(std::string_view raw) {
  std::string out;
  out.reserve(std::min(raw.size(), kMaxNotesBytes));
  for (size_t i = 0; i < raw.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (c == '\r') {
      if (i + 1 < raw.size() && raw[i + 1] == '\n') continue;
      out.push_back('\n');
      continue;
    }
    if (c == '\0') continue;
    out.push_back(static_cast<char>(c));
    if (out.size() >= kMaxNotesBytes) break;
  }
  // Avoid cutting inside a multi-byte UTF-8 sequence.
  while (!out.empty() && !str::isValidUtf8(out)) out.pop_back();
  while (!out.empty() && (out.front() == '\n' || out.front() == ' ' || out.front() == '\t'))
    out.erase(out.begin());
  while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\t'))
    out.pop_back();
  return out;
}

std::wstring defaultPrefsPath() {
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
  dir.append(L"\\update_prefs.json");
  return dir;
}

void ensureParentDir(const std::wstring& filePath) {
  const size_t slash = filePath.find_last_of(L"\\/");
  if (slash == std::wstring::npos || slash == 0) return;
  const std::wstring parent = filePath.substr(0, slash);
  CreateDirectoryW(parent.c_str(), nullptr);
}

bool parseI64(const std::string& s, int64_t& out) {
  if (s.empty() || s.size() > 20) return false;
  int64_t v = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return false;
    const int digit = c - '0';
    if (v > (std::numeric_limits<int64_t>::max() - digit) / 10) return false;
    v = v * 10 + digit;
  }
  out = v;
  return true;
}

struct WinHttpHandle {
  HINTERNET h = nullptr;
  WinHttpHandle() = default;
  explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
  ~WinHttpHandle() { reset(); }
  WinHttpHandle(const WinHttpHandle&) = delete;
  WinHttpHandle& operator=(const WinHttpHandle&) = delete;
  void reset(HINTERNET next = nullptr) {
    if (h) WinHttpCloseHandle(h);
    h = next;
  }
  explicit operator bool() const { return h != nullptr; }
};

struct RawHttpReply {
  bool ok = false;
  DWORD statusCode = 0;
  std::string body;
  std::string location;
  std::string error;
};

RawHttpReply winHttpRequest(const wchar_t* method, const wchar_t* host, const wchar_t* path,
                            const wchar_t* extraHeaders, const std::wstring& userAgent,
                            bool allowRedirects, bool readBody,
                            const std::atomic<bool>& stopRequested) {
  RawHttpReply reply;
  if (stopRequested.load()) {
    reply.error = "已取消检查更新";
    return reply;
  }
#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
  WinHttpHandle session(WinHttpOpen(userAgent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  if (!session) {
    session.reset(WinHttpOpen(userAgent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  }
#else
  WinHttpHandle session(WinHttpOpen(userAgent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
#endif
  if (!session) {
    reply.error = "无法初始化网络请求组件";
    return reply;
  }
  WinHttpSetTimeouts(session.h, kResolveTimeoutMs, kConnectTimeoutMs, kSendTimeoutMs,
                     kReceiveTimeoutMs);

  WinHttpHandle conn(WinHttpConnect(session.h, host, INTERNET_DEFAULT_HTTPS_PORT, 0));
  if (!conn) {
    reply.error = "无法连接到 GitHub 更新服务器";
    return reply;
  }

  WinHttpHandle req(WinHttpOpenRequest(conn.h, method, path, nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
  if (!req) {
    reply.error = "无法创建更新请求";
    return reply;
  }
  if (!allowRedirects) {
    DWORD disable = WINHTTP_DISABLE_REDIRECTS;
    WinHttpSetOption(req.h, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable));
  }

  if (stopRequested.load()) {
    reply.error = "已取消检查更新";
    return reply;
  }

  const BOOL sent = WinHttpSendRequest(req.h, extraHeaders ? extraHeaders : WINHTTP_NO_ADDITIONAL_HEADERS,
                                       extraHeaders ? static_cast<DWORD>(-1L) : 0,
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
  if (!sent || !WinHttpReceiveResponse(req.h, nullptr)) {
    const DWORD err = GetLastError();
    if (err == ERROR_WINHTTP_TIMEOUT) {
      reply.error = "检查更新超时，请稍后重试或检查网络代理";
    } else if (err == ERROR_WINHTTP_NAME_NOT_RESOLVED || err == ERROR_WINHTTP_CANNOT_CONNECT) {
      reply.error = "无法连接更新服务器（离线或网络受限）";
    } else if (err == ERROR_WINHTTP_SECURE_FAILURE) {
      reply.error = "更新服务器 TLS 安全校验失败";
    } else {
      reply.error = "检查更新失败：" + str::systemMessage(err);
    }
    return reply;
  }

  DWORD statusCode = 0;
  DWORD statusSize = sizeof(statusCode);
  if (!WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize,
                           WINHTTP_NO_HEADER_INDEX)) {
    reply.error = "无法读取更新服务器响应状态";
    return reply;
  }
  reply.statusCode = statusCode;

  // Read Location header if present (used for redirect fallback).
  DWORD locBytes = 0;
  WinHttpQueryHeaders(req.h, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
                      &locBytes, WINHTTP_NO_HEADER_INDEX);
  if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && locBytes > 0 && locBytes <= 4096) {
    std::wstring locW(locBytes / sizeof(wchar_t), L'\0');
    if (WinHttpQueryHeaders(req.h, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                            locW.data(), &locBytes, WINHTTP_NO_HEADER_INDEX)) {
      while (!locW.empty() && locW.back() == L'\0') locW.pop_back();
      reply.location = str::narrow(locW);
    }
  }

  if (readBody) {
    std::string body;
    for (;;) {
      if (stopRequested.load()) {
        reply.error = "已取消检查更新";
        return reply;
      }
      DWORD avail = 0;
      if (!WinHttpQueryDataAvailable(req.h, &avail)) {
        reply.error = "读取更新响应失败";
        return reply;
      }
      if (avail == 0) break;
      const size_t chunk = std::min<size_t>(avail, 16384);
      if (body.size() + chunk > kMaxApiBodyBytes) {
        reply.error = "更新服务器响应超出大小限制";
        return reply;
      }
      const size_t offset = body.size();
      body.resize(offset + chunk);
      DWORD got = 0;
      if (!WinHttpReadData(req.h, &body[offset], static_cast<DWORD>(chunk), &got)) {
        reply.error = "读取更新响应数据失败";
        return reply;
      }
      body.resize(offset + got);
      if (got == 0) break;
    }
    reply.body = std::move(body);
  }

  reply.ok = true;
  return reply;
}

Json releaseToJson(const ReleaseInfo& r) {
  Json j = Json::object();
  j["version"] = r.version;
  j["tag"] = r.tag;
  j["name"] = r.name;
  j["publishedAt"] = r.publishedAt;
  j["releaseUrl"] = r.releaseUrl;
  j["downloadUrl"] = r.downloadUrl;
  j["downloadName"] = r.downloadName;
  j["downloadSize"] = r.downloadSize;
  j["notes"] = r.notes;
  return j;
}

std::optional<ReleaseInfo> releaseFromJson(const Json& j) {
  if (!j.is_object()) return std::nullopt;
  const std::string ver = j.value("version", std::string());
  const auto parsed = parseSemVer(ver);
  if (!parsed) return std::nullopt;
  ReleaseInfo r;
  r.version = parsed->canonical();
  r.tag = j.value("tag", "v" + r.version);
  r.name = j.value("name", "LinkScope " + r.tag);
  r.publishedAt = j.value("publishedAt", std::string());
  const std::string rUrl = j.value("releaseUrl", std::string());
  r.releaseUrl = isAllowedReleaseUrl(rUrl) ? rUrl : std::string(kDefaultReleasesUrl);
  const std::string dUrl = j.value("downloadUrl", std::string());
  if (isAllowedReleaseUrl(dUrl)) {
    r.downloadUrl = dUrl;
    r.downloadName = j.value("downloadName", std::string());
    if (j.contains("downloadSize") && j["downloadSize"].is_number_unsigned()) {
      r.downloadSize = j["downloadSize"].get<uint64_t>();
    }
  }
  r.notes = sanitizeNotes(j.value("notes", std::string()));
  return r;
}

bool isNewerVersion(std::string_view current, std::string_view candidate) {
  const auto cur = parseSemVer(current);
  const auto lat = parseSemVer(candidate);
  if (!cur || !lat) return false;
  return compareSemVer(*cur, *lat) < 0;
}

}  // namespace

std::string SemVer::canonical() const {
  std::string out = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
  if (!prerelease.empty()) {
    out.push_back('-');
    out.append(prerelease);
  }
  return out;
}

std::optional<SemVer> parseSemVer(std::string_view text) {
  text = trimAscii(text);
  if (text.empty() || text.size() > 64) return std::nullopt;
  if (text.front() == 'v' || text.front() == 'V') text.remove_prefix(1);
  // Strip optional +build metadata
  const size_t plus = text.find('+');
  if (plus != std::string_view::npos) text = text.substr(0, plus);
  // Split optional -prerelease
  std::string_view core = text;
  std::string_view pre;
  const size_t dash = text.find('-');
  if (dash != std::string_view::npos) {
    core = text.substr(0, dash);
    pre = text.substr(dash + 1);
    if (pre.empty()) return std::nullopt;
    for (const char c : pre) {
      const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-';
      if (!ok) return std::nullopt;
    }
    if (pre.front() == '.' || pre.back() == '.' || pre.find("..") != std::string_view::npos)
      return std::nullopt;
  }
  const size_t d1 = core.find('.');
  if (d1 == std::string_view::npos) return std::nullopt;
  const size_t d2 = core.find('.', d1 + 1);
  if (d2 == std::string_view::npos || core.find('.', d2 + 1) != std::string_view::npos)
    return std::nullopt;

  SemVer v;
  if (!parseUInt32Strict(core.substr(0, d1), v.major) ||
      !parseUInt32Strict(core.substr(d1 + 1, d2 - d1 - 1), v.minor) ||
      !parseUInt32Strict(core.substr(d2 + 1), v.patch)) {
    return std::nullopt;
  }
  v.prerelease.assign(pre);
  return v;
}

int compareSemVer(const SemVer& a, const SemVer& b) {
  if (a.major != b.major) return a.major < b.major ? -1 : 1;
  if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
  if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
  if (a.prerelease.empty() && b.prerelease.empty()) return 0;
  if (a.prerelease.empty()) return 1;   // stable > prerelease
  if (b.prerelease.empty()) return -1;
  return comparePrerelease(a.prerelease, b.prerelease);
}

bool isAllowedReleaseUrl(std::string_view url) {
  const std::string_view prefix(kAllowedUrlPrefix);
  if (url.size() <= prefix.size() || url.size() > 512) return false;
  if (url.substr(0, prefix.size()) != prefix) return false;
  if (url.find("..") != std::string_view::npos) return false;
  for (const char c : url) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u <= 0x20 || u >= 0x7F || c == '"' || c == '\'' || c == '<' || c == '>' || c == '\\')
      return false;
  }
  return true;
}

std::optional<ReleaseInfo> parseGitHubReleaseJson(std::string_view body, std::string* error) {
  const Json doc = Json::parse(body.begin(), body.end(), nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) {
    if (error) *error = "更新信息格式无效";
    return std::nullopt;
  }
  if (doc.value("draft", false) || doc.value("prerelease", false)) {
    if (error) *error = "当前仅找到预发布或草稿版本";
    return std::nullopt;
  }
  const std::string tag = doc.value("tag_name", std::string());
  const auto semver = parseSemVer(tag);
  if (!semver || !semver->prerelease.empty()) {
    if (error) *error = "发布版本号格式无效";
    return std::nullopt;
  }

  ReleaseInfo info;
  info.version = semver->canonical();
  info.tag = tag;
  info.name = doc.value("name", std::string());
  if (info.name.empty()) info.name = "LinkScope " + info.tag;
  info.publishedAt = doc.value("published_at", std::string());
  const std::string htmlUrl = doc.value("html_url", std::string());
  info.releaseUrl = isAllowedReleaseUrl(htmlUrl)
                        ? htmlUrl
                        : (std::string(kAllowedUrlPrefix) + "releases/tag/" + info.tag);
  info.notes = sanitizeNotes(doc.value("body", std::string()));

  // Pick best downloadable asset: prefer LinkScope-*-win64.exe, then any .exe, then .zip.
  if (doc.contains("assets") && doc["assets"].is_array()) {
    int bestRank = 0;
    for (const auto& asset : doc["assets"]) {
      if (!asset.is_object()) continue;
      const std::string name = asset.value("name", std::string());
      const std::string url = asset.value("browser_download_url", std::string());
      if (name.empty() || !isAllowedReleaseUrl(url)) continue;
      int rank = 0;
      if (startsWithIgnoreCase(name, "linkscope-") && endsWithIgnoreCase(name, ".exe")) rank = 3;
      else if (endsWithIgnoreCase(name, ".exe")) rank = 2;
      else if (endsWithIgnoreCase(name, ".zip")) rank = 1;
      if (rank > bestRank) {
        bestRank = rank;
        info.downloadName = name;
        info.downloadUrl = url;
        info.downloadSize = asset.contains("size") && asset["size"].is_number_unsigned()
                                ? asset["size"].get<uint64_t>()
                                : 0;
      }
    }
  }
  return info;
}

std::optional<ReleaseInfo> parseGitHubRedirectLocation(std::string_view location) {
  location = trimAscii(location);
  const std::string expectedPrefix = std::string(kAllowedUrlPrefix) + "releases/tag/";
  if (!isAllowedReleaseUrl(location)) return std::nullopt;
  if (location.size() <= expectedPrefix.size() ||
      location.substr(0, expectedPrefix.size()) != expectedPrefix) {
    return std::nullopt;
  }
  std::string_view tagView = location.substr(expectedPrefix.size());
  const size_t cut = tagView.find_first_of("/?#");
  if (cut != std::string_view::npos) tagView = tagView.substr(0, cut);
  const auto semver = parseSemVer(tagView);
  if (!semver || !semver->prerelease.empty()) return std::nullopt;

  ReleaseInfo info;
  info.version = semver->canonical();
  info.tag.assign(tagView);
  info.name = "LinkScope " + info.tag;
  info.releaseUrl = expectedPrefix + info.tag;
  info.downloadName = "LinkScope-" + info.version + "-win64.exe";
  info.downloadUrl = std::string(kAllowedUrlPrefix) + "releases/download/" + info.tag + "/" +
                     info.downloadName;
  return info;
}

FetchOutcome fetchLatestFromGitHub(const std::string& currentVersion,
                                   const std::atomic<bool>& stopRequested) {
  FetchOutcome out;
  const std::wstring ua =
      L"LinkScope/" + str::widen(currentVersion.empty() ? std::string(EDT_VERSION_STRING) : currentVersion);
  const std::wstring apiPath =
      L"/repos/" + str::widen(kDefaultRepoOwner) + L"/" + str::widen(kDefaultRepoName) + L"/releases/latest";
  const wchar_t* apiHeaders =
      L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";

  const RawHttpReply apiReply =
      winHttpRequest(L"GET", L"api.github.com", apiPath.c_str(), apiHeaders, ua, true, true,
                     stopRequested);
  if (apiReply.ok && apiReply.statusCode == 200) {
    std::string parseErr;
    auto parsed = parseGitHubReleaseJson(apiReply.body, &parseErr);
    if (parsed) {
      out.ok = true;
      out.release = std::move(*parsed);
      return out;
    }
    out.error = parseErr.empty() ? "无法解析最新版本信息" : parseErr;
    return out;
  }

  // Fallback when GitHub REST API is rate-limited (403/429) or returns 404/5xx:
  // probe the public web /releases/latest redirect (no API rate limit).
  if (!stopRequested.load() &&
      (apiReply.statusCode == 403 || apiReply.statusCode == 429 || !apiReply.ok)) {
    const std::wstring webPath =
        L"/" + str::widen(kDefaultRepoOwner) + L"/" + str::widen(kDefaultRepoName) + L"/releases/latest";
    const RawHttpReply redir = winHttpRequest(L"HEAD", L"github.com", webPath.c_str(), nullptr, ua,
                                              false, false, stopRequested);
    if (redir.ok && (redir.statusCode == 301 || redir.statusCode == 302) && !redir.location.empty()) {
      auto parsed = parseGitHubRedirectLocation(redir.location);
      if (parsed) {
        out.ok = true;
        out.release = std::move(*parsed);
        return out;
      }
    }
  }

  if (apiReply.ok) {
    if (apiReply.statusCode == 404) {
      out.error = "仓库尚未发布可用版本";
    } else if (apiReply.statusCode == 403 || apiReply.statusCode == 429) {
      out.error = "GitHub 更新查询频率受限，请稍后再试";
    } else {
      out.error = "更新服务器返回 HTTP " + std::to_string(apiReply.statusCode);
    }
  } else {
    out.error = apiReply.error.empty() ? "检查更新失败" : apiReply.error;
  }
  return out;
}

Json UpdateSnapshot::toJson() const {
  Json j = Json::object();
  j["currentVersion"] = currentVersion;
  j["autoCheck"] = autoCheck;
  j["checking"] = checking;
  j["status"] = status;
  j["updateAvailable"] = updateAvailable;
  if (ignoredVersion.empty()) j["ignoredVersion"] = nullptr;
  else j["ignoredVersion"] = ignoredVersion;
  j["dismissed"] = dismissed;
  if (checkedAtUs > 0) j["checkedAtUs"] = std::to_string(checkedAtUs);
  else j["checkedAtUs"] = nullptr;
  if (error.empty()) j["error"] = nullptr;
  else j["error"] = error;
  if (latest) j["latest"] = releaseToJson(*latest);
  else j["latest"] = nullptr;
  return j;
}

struct UpdateChecker::State {
  mutable std::mutex mu;
  std::condition_variable doneCv;
  std::atomic<bool> stopping{false};

  std::string currentVersion;
  bool enableNetwork = false;
  bool persistPrefs = true;
  std::wstring prefsPath;
  int64_t cacheTtlUs = 6LL * 3600 * 1000000;
  Fetcher fetcher;
  std::function<void(const UpdateSnapshot&)> onChanged;

  bool autoCheck = true;
  bool checking = false;
  bool inFlight = false;
  std::string ignoredVersion;
  int64_t checkedAtUs = 0;
  std::string lastError;
  std::optional<ReleaseInfo> latest;

  void loadPrefsUnlocked();
  void savePrefsUnlocked() const;
  UpdateSnapshot buildSnapshotUnlocked() const;
  bool canFetchUnlocked() const { return static_cast<bool>(fetcher) || enableNetwork; }
};

void UpdateChecker::State::loadPrefsUnlocked() {
  if (!persistPrefs || prefsPath.empty()) return;
  HANDLE h = CreateFileW(prefsPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  LARGE_INTEGER sz{};
  std::string raw;
  if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 64 * 1024) {
    raw.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    if (!ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr) ||
        got != raw.size()) {
      raw.clear();
    }
  }
  CloseHandle(h);
  if (raw.empty()) return;
  const Json doc = Json::parse(raw, nullptr, false);
  if (doc.is_discarded() || !doc.is_object()) return;
  if (doc.contains("autoCheck") && doc["autoCheck"].is_boolean()) {
    autoCheck = doc["autoCheck"].get<bool>();
  }
  if (doc.contains("ignoredVersion") && doc["ignoredVersion"].is_string()) {
    const auto parsed = parseSemVer(doc["ignoredVersion"].get<std::string>());
    if (parsed) ignoredVersion = parsed->canonical();
  }
  if (doc.contains("checkedAtUs") && doc["checkedAtUs"].is_string()) {
    int64_t ts = 0;
    if (parseI64(doc["checkedAtUs"].get<std::string>(), ts)) checkedAtUs = ts;
  }
  if (doc.contains("latest") && doc["latest"].is_object()) {
    latest = releaseFromJson(doc["latest"]);
  }
}

void UpdateChecker::State::savePrefsUnlocked() const {
  if (!persistPrefs || prefsPath.empty()) return;
  ensureParentDir(prefsPath);
  Json doc = Json::object();
  doc["autoCheck"] = autoCheck;
  doc["ignoredVersion"] = ignoredVersion;
  doc["checkedAtUs"] = checkedAtUs > 0 ? std::to_string(checkedAtUs) : std::string();
  if (latest) doc["latest"] = releaseToJson(*latest);
  else doc["latest"] = nullptr;

  const std::string text = doc.dump(-1, ' ', false, Json::error_handler_t::replace);
  const std::wstring tmp =
      prefsPath + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  const bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
                  written == text.size();
  CloseHandle(h);
  if (ok) {
    MoveFileExW(tmp.c_str(), prefsPath.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
  } else {
    DeleteFileW(tmp.c_str());
  }
}

UpdateSnapshot UpdateChecker::State::buildSnapshotUnlocked() const {
  UpdateSnapshot s;
  s.currentVersion = currentVersion;
  s.autoCheck = autoCheck;
  s.checking = checking;
  s.ignoredVersion = ignoredVersion;
  s.checkedAtUs = checkedAtUs;
  s.error = lastError;
  s.latest = latest;
  if (latest && isNewerVersion(currentVersion, latest->version)) {
    s.updateAvailable = true;
    s.dismissed = !ignoredVersion.empty() && ignoredVersion == latest->version;
  }
  if (checking) {
    s.status = "checking";
  } else if (s.updateAvailable) {
    s.status = "update_available";
  } else if (!lastError.empty()) {
    s.status = "error";
  } else if (latest.has_value() || checkedAtUs > 0) {
    s.status = "up_to_date";
  } else {
    s.status = "idle";
  }
  return s;
}

UpdateChecker::UpdateChecker(Options options) : state_(std::make_shared<State>()) {
  state_->currentVersion =
      options.currentVersion.empty() ? std::string(EDT_VERSION_STRING) : std::move(options.currentVersion);
  state_->enableNetwork = options.enableNetwork;
  state_->persistPrefs = options.persistPrefs;
  state_->prefsPath = options.prefsPath.empty() && options.persistPrefs ? defaultPrefsPath()
                                                                        : std::move(options.prefsPath);
  state_->cacheTtlUs = std::max<int64_t>(0, options.cacheTtlUs);
  state_->fetcher = std::move(options.fetcher);
  state_->onChanged = std::move(options.onChanged);
  std::lock_guard<std::mutex> lock(state_->mu);
  state_->loadPrefsUnlocked();
}

UpdateChecker::~UpdateChecker() { stop(5000); }

void UpdateChecker::launchCheckLocked(bool manual) {
  if (state_->stopping.load() || state_->inFlight || !state_->canFetchUnlocked()) return;
  state_->checking = true;
  state_->inFlight = true;
  if (manual) state_->lastError.clear();

  Fetcher fn = state_->fetcher ? state_->fetcher : Fetcher(fetchLatestFromGitHub);
  const std::string curVer = state_->currentVersion;
  std::shared_ptr<State> st = state_;

  try {
    std::thread([st, fn = std::move(fn), curVer, manual]() {
      FetchOutcome result;
      try {
        result = fn(curVer, st->stopping);
      } catch (...) {
        result.ok = false;
        result.error = "检查更新时发生内部异常";
      }

      std::function<void(const UpdateSnapshot&)> cb;
      UpdateSnapshot snap;
      {
        std::lock_guard<std::mutex> lock(st->mu);
        st->checking = false;
        st->inFlight = false;
        if (!st->stopping.load()) {
          if (result.ok && result.release) {
            st->latest = std::move(*result.release);
            st->checkedAtUs = clock::wallUs();
            st->lastError.clear();
            st->savePrefsUnlocked();
          } else {
            if (manual || !st->latest.has_value()) {
              st->lastError = result.error.empty() ? "检查更新失败" : result.error;
            }
          }
          cb = st->onChanged;
          snap = st->buildSnapshotUnlocked();
        }
      }
      st->doneCv.notify_all();
      if (cb) {
        try {
          cb(snap);
        } catch (...) {
        }
      }
    }).detach();
  } catch (...) {
    state_->checking = false;
    state_->inFlight = false;
    state_->lastError = "无法启动更新检查线程";
  }
}

void UpdateChecker::startAutoCheck() {
  std::lock_guard<std::mutex> lock(state_->mu);
  if (state_->stopping.load() || !state_->autoCheck || !state_->canFetchUnlocked()) return;
  const int64_t now = clock::wallUs();
  const bool fresh = state_->latest.has_value() && state_->checkedAtUs > 0 && now >= state_->checkedAtUs &&
                     (now - state_->checkedAtUs) < state_->cacheTtlUs;
  if (!fresh) launchCheckLocked(false);
}

UpdateSnapshot UpdateChecker::triggerCheck(bool force) {
  std::lock_guard<std::mutex> lock(state_->mu);
  if (state_->stopping.load()) return state_->buildSnapshotUnlocked();
  if (!state_->canFetchUnlocked()) {
    if (force) state_->lastError = "当前运行模式未启用在线更新检查";
    return state_->buildSnapshotUnlocked();
  }
  const int64_t now = clock::wallUs();
  const bool fresh = !force && state_->latest.has_value() && state_->checkedAtUs > 0 &&
                     now >= state_->checkedAtUs && (now - state_->checkedAtUs) < state_->cacheTtlUs;
  if (!fresh && !state_->inFlight) launchCheckLocked(true);
  return state_->buildSnapshotUnlocked();
}

UpdateSnapshot UpdateChecker::snapshot() const {
  std::lock_guard<std::mutex> lock(state_->mu);
  return state_->buildSnapshotUnlocked();
}

UpdateSnapshot UpdateChecker::setAutoCheck(bool enabled) {
  std::function<void(const UpdateSnapshot&)> cb;
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_->mu);
    state_->autoCheck = enabled;
    state_->savePrefsUnlocked();
    snap = state_->buildSnapshotUnlocked();
    cb = state_->onChanged;
  }
  if (cb) {
    try {
      cb(snap);
    } catch (...) {
    }
  }
  return snap;
}

UpdateSnapshot UpdateChecker::dismissVersion(const std::string& version) {
  std::function<void(const UpdateSnapshot&)> cb;
  UpdateSnapshot snap;
  {
    std::lock_guard<std::mutex> lock(state_->mu);
    if (version.empty()) {
      state_->ignoredVersion.clear();
    } else if (const auto parsed = parseSemVer(version)) {
      state_->ignoredVersion = parsed->canonical();
    }
    state_->savePrefsUnlocked();
    snap = state_->buildSnapshotUnlocked();
    cb = state_->onChanged;
  }
  if (cb) {
    try {
      cb(snap);
    } catch (...) {
    }
  }
  return snap;
}

void UpdateChecker::setOnChanged(std::function<void(const UpdateSnapshot&)> callback) {
  std::lock_guard<std::mutex> lock(state_->mu);
  if (!state_->stopping.load()) state_->onChanged = std::move(callback);
}

void UpdateChecker::stop(int waitMs) {
  state_->stopping.store(true);
  std::unique_lock<std::mutex> lock(state_->mu);
  state_->onChanged = nullptr;
  if (state_->inFlight && waitMs > 0) {
    state_->doneCv.wait_for(lock, std::chrono::milliseconds(waitMs),
                            [this] { return !state_->inFlight; });
  }
  if (!state_->inFlight) state_->fetcher = nullptr;
}

}  // namespace edt::update
