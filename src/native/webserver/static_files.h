#pragma once
// Page resources (docs/API.md section 12). Only the top-level .html, .css, .js, .svg and
// .ico files that were in web/ at build time are served (web_manifest.h); every other
// path is 404.
//
// In standalone single-file mode (empty webRoot), resources are served directly from the
// gzip-compressed build-time embedded bundle inside the executable (zero-copy gzip when
// the browser advertises Accept-Encoding: gzip, or inflated on the fly otherwise). When
// an explicit disk `root` is configured (dev server / tests), files are read from `root`.

#include <optional>
#include <string>
#include <string_view>

namespace edt::web {

struct StaticContent {
  std::string body;
  bool gzipped = false;
};

// The whitelisted file for a request path segment ("" names index.html), or nullptr.
// Names match exactly, case included.
const char* findStaticFile(const std::string& name);

// Content type by extension of a whitelisted name (docs/API.md section 12).
const char* contentTypeFor(const std::string& name);

// True if an HTTP Accept-Encoding header permits gzip encoding (not q=0).
bool acceptsGzip(std::string_view acceptEncoding);

// Reads `name` from directory `root` (or from embedded assets if `root` is empty).
// Returns uncompressed raw bytes, or nullopt if missing, unreadable or > 4 MiB.
std::optional<std::string> readStaticFile(const std::wstring& root, const char* name);

// Reads `name` for HTTP response delivery. When `root` is empty and `allowGzip` is true,
// returns the pre-compressed gzip payload directly with `gzipped = true`.
std::optional<StaticContent> readStaticResponse(const std::wstring& root, const char* name,
                                                bool allowGzip);

// True if `name` is embedded in this executable (e.g. "index.html").
bool hasEmbeddedAsset(const char* name);

// "<directory of the executable>\web", or "" if the executable path is unavailable.
std::wstring defaultWebRoot();

}  // namespace edt::web
