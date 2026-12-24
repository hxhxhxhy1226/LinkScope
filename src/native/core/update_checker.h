#pragma once
// Native background update checker using Windows WinHTTP against GitHub Releases.
// Browser pages remain strictly same-origin (CSP connect-src 'self'): the page only
// talks to local /api/v1/updates*, while this module performs optional read-only HTTPS
// checks in the native service with bounded timeouts, atomic preference storage, and
// zero telemetry.

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "core/json.h"

namespace edt::update {

inline constexpr const char* kDefaultRepoOwner = "hxhxhxhy1226";
inline constexpr const char* kDefaultRepoName = "LinkScope";
inline constexpr const char* kDefaultReleasesUrl =
    "https://github.com/hxhxhxhy1226/LinkScope/releases/latest";
inline constexpr const char* kAllowedUrlPrefix =
    "https://github.com/hxhxhxhy1226/LinkScope/";

struct SemVer {
  uint32_t major = 0;
  uint32_t minor = 0;
  uint32_t patch = 0;
  std::string prerelease;  // empty for stable release

  std::string canonical() const;
};

// Parses "v1.2.3", "1.2.3", "1.2.3-rc.1+build". Returns nullopt on malformed input.
std::optional<SemVer> parseSemVer(std::string_view text);

// SemVer 2.0.0 precedence comparison: <0 if a < b, 0 if equal, >0 if a > b.
int compareSemVer(const SemVer& a, const SemVer& b);

// Returns true only when `url` is a safe HTTPS URL under kAllowedUrlPrefix.
bool isAllowedReleaseUrl(std::string_view url);

struct ReleaseInfo {
  std::string version;       // normalized "X.Y.Z" (or "X.Y.Z-pre")
  std::string tag;           // e.g. "v0.9.8"
  std::string name;          // e.g. "LinkScope v0.9.8"
  std::string publishedAt;   // ISO-8601 UTC string from GitHub, if present
  std::string releaseUrl;    // verified GitHub Release HTML URL
  std::string downloadUrl;   // verified direct asset URL (preferred: LinkScope-*-win64.exe)
  std::string downloadName;  // asset filename
  uint64_t downloadSize = 0;
  std::string notes;         // plain-text release notes (capped at 8 KiB)
};

// Parses GitHub REST API `/releases/latest` JSON payload into ReleaseInfo.
// Rejects drafts, prereleases, invalid tags, and sanitizes untrusted URLs.
std::optional<ReleaseInfo> parseGitHubReleaseJson(std::string_view body,
                                                  std::string* error = nullptr);

// Extracts ReleaseInfo from a `Location` redirect URL like
// `https://github.com/<owner>/<repo>/releases/tag/v0.9.9` (used when API is rate-limited).
std::optional<ReleaseInfo> parseGitHubRedirectLocation(std::string_view location);

struct FetchOutcome {
  bool ok = false;
  std::optional<ReleaseInfo> release;
  std::string error;  // Chinese user-facing reason when !ok
};

using Fetcher = std::function<FetchOutcome(const std::string& currentVersion,
                                           const std::atomic<bool>& stopRequested)>;

// Default production fetcher using Windows WinHTTP (system proxy + TLS + bounded timeouts).
FetchOutcome fetchLatestFromGitHub(const std::string& currentVersion,
                                   const std::atomic<bool>& stopRequested);

struct UpdateSnapshot {
  std::string currentVersion;
  bool autoCheck = true;
  bool checking = false;
  std::string status = "idle";  // idle | checking | up_to_date | update_available | error
  bool updateAvailable = false;
  std::string ignoredVersion;
  bool dismissed = false;
  int64_t checkedAtUs = 0;  // UTC wall microseconds, 0 if never checked
  std::string error;
  std::optional<ReleaseInfo> latest;

  Json toJson() const;
};

struct Options {
  std::string currentVersion;
  bool enableNetwork = false;     // true in shipped app; false in unit tests / dev_server
  bool persistPrefs = true;       // false to run fully in-memory (tests)
  std::wstring prefsPath;         // empty -> %LOCALAPPDATA%\LinkScope\update_prefs.json
  int64_t cacheTtlUs = 6LL * 3600 * 1000000;  // 6 hours
  Fetcher fetcher;                // empty -> fetchLatestFromGitHub when enableNetwork is true
  std::function<void(const UpdateSnapshot&)> onChanged;
};

class UpdateChecker {
 public:
  explicit UpdateChecker(Options options);
  ~UpdateChecker();
  UpdateChecker(const UpdateChecker&) = delete;
  UpdateChecker& operator=(const UpdateChecker&) = delete;

  // Starts an automatic background check if autoCheck is enabled, network/fetcher is
  // configured, and cached data is absent or expired. Never blocks.
  void startAutoCheck();

  // Triggers a background check (returns immediately with current snapshot).
  // When `force` is false and cache is fresh, returns the cached snapshot without network I/O.
  UpdateSnapshot triggerCheck(bool force);

  UpdateSnapshot snapshot() const;
  UpdateSnapshot setAutoCheck(bool enabled);
  UpdateSnapshot dismissVersion(const std::string& version);
  void setOnChanged(std::function<void(const UpdateSnapshot&)> callback);

  // Signals any active check to stop, clears callbacks, and waits up to `waitMs` for
  // an in-flight worker to finish. Idempotent.
  void stop(int waitMs = 5000);

 private:
  struct State;
  std::shared_ptr<State> state_;

  void launchCheckLocked(bool manual);
};

}  // namespace edt::update
