#include "webserver/static_files.h"

#include <windows.h>

#include <cctype>
#include <cstring>

#include "core/gzip.h"
#include "core/strings.h"
#include "web_manifest.h"
#include "webserver/embedded_assets.h"

namespace edt::web {
namespace {

constexpr LONGLONG kMaxFileBytes = 4 * 1024 * 1024;

bool endsWith(const std::string& s, const char* suffix) {
  const size_t n = std::strlen(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

std::string_view trimWs(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

bool isZeroQValue(std::string_view params) {
  size_t pos = 0;
  while (pos < params.size()) {
    const size_t semi = params.find(';', pos);
    const std::string_view part =
        trimWs(params.substr(pos, semi == std::string_view::npos ? std::string_view::npos
                                                                 : semi - pos));
    const size_t eq = part.find('=');
    if (eq != std::string_view::npos && equalsIgnoreCase(trimWs(part.substr(0, eq)), "q")) {
      std::string_view v = trimWs(part.substr(eq + 1));
      bool sawDigit = false;
      bool nonZero = false;
      for (const char c : v) {
        if (c >= '1' && c <= '9') {
          sawDigit = true;
          nonZero = true;
        } else if (c == '0') {
          sawDigit = true;
        }
      }
      if (sawDigit && !nonZero) return true;
    }
    if (semi == std::string_view::npos) break;
    pos = semi + 1;
  }
  return false;
}

std::optional<std::string> readDiskFile(const std::wstring& root, const char* name) {
  if (root.empty() || !name) return std::nullopt;
  std::wstring path = root;
  if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
  path += str::widen(name);
  const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return std::nullopt;
  std::optional<std::string> result;
  LARGE_INTEGER size{};
  if (GetFileSizeEx(h, &size) && size.QuadPart >= 0 && size.QuadPart <= kMaxFileBytes) {
    std::string body(static_cast<size_t>(size.QuadPart), '\0');
    size_t total = 0;
    bool ok = true;
    while (ok && total < body.size()) {
      DWORD got = 0;
      ok = ReadFile(h, &body[total], static_cast<DWORD>(body.size() - total), &got, nullptr) &&
           got > 0;
      total += got;
    }
    if (ok) result = std::move(body);
  }
  CloseHandle(h);
  return result;
}

}  // namespace

const char* findStaticFile(const std::string& name) {
  const std::string wanted = name.empty() ? std::string("index.html") : name;
  for (const char* const* f = kStaticFiles; *f; ++f)
    if (wanted == *f) return *f;
  return nullptr;
}

const char* contentTypeFor(const std::string& name) {
  if (endsWith(name, ".html")) return "text/html; charset=utf-8";
  if (endsWith(name, ".css")) return "text/css; charset=utf-8";
  if (endsWith(name, ".js")) return "text/javascript; charset=utf-8";
  if (endsWith(name, ".svg")) return "image/svg+xml";
  if (endsWith(name, ".ico")) return "image/x-icon";
  return "application/octet-stream";
}

bool acceptsGzip(std::string_view acceptEncoding) {
  size_t pos = 0;
  while (pos < acceptEncoding.size()) {
    const size_t comma = acceptEncoding.find(',', pos);
    const std::string_view item = trimWs(acceptEncoding.substr(
        pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
    if (!item.empty()) {
      const size_t semi = item.find(';');
      const std::string_view coding =
          trimWs(item.substr(0, semi == std::string_view::npos ? std::string_view::npos : semi));
      if (equalsIgnoreCase(coding, "gzip") || equalsIgnoreCase(coding, "x-gzip")) {
        if (semi == std::string_view::npos || !isZeroQValue(item.substr(semi + 1))) return true;
      }
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return false;
}

bool hasEmbeddedAsset(const char* name) {
  return name != nullptr && assets::findWebAsset(name) != nullptr;
}

std::optional<std::string> readStaticFile(const std::wstring& root, const char* name) {
  if (!name) return std::nullopt;
  if (!root.empty()) return readDiskFile(root, name);
  const assets::EmbeddedAsset* asset = assets::findWebAsset(name);
  if (!asset || !asset->gzData) return std::nullopt;
  return gzip::decompressToString(asset->gzData, asset->gzSize,
                                  static_cast<size_t>(kMaxFileBytes));
}

std::optional<StaticContent> readStaticResponse(const std::wstring& root, const char* name,
                                                bool allowGzip) {
  if (!name) return std::nullopt;
  if (!root.empty()) {
    auto body = readDiskFile(root, name);
    if (!body) return std::nullopt;
    return StaticContent{std::move(*body), false};
  }
  const assets::EmbeddedAsset* asset = assets::findWebAsset(name);
  if (!asset || !asset->gzData) return std::nullopt;
  if (allowGzip) {
    return StaticContent{
        std::string(reinterpret_cast<const char*>(asset->gzData), asset->gzSize), true};
  }
  auto body = gzip::decompressToString(asset->gzData, asset->gzSize,
                                       static_cast<size_t>(kMaxFileBytes));
  if (!body) return std::nullopt;
  return StaticContent{std::move(*body), false};
}

std::wstring defaultWebRoot() {
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = GetModuleFileNameW(nullptr, &buf[0], static_cast<DWORD>(buf.size()));
    if (n == 0) return std::wstring();
    if (n < buf.size()) {
      buf.resize(n);
      break;
    }
    if (buf.size() >= 32768) return std::wstring();
    buf.resize(buf.size() * 2);
  }
  const size_t slash = buf.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return std::wstring();
  return buf.substr(0, slash + 1) + L"web";
}

}  // namespace edt::web
